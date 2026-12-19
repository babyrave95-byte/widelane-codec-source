#pragma once
// Snabb väg för WLC1 i spelaren. Codecen (wlc1.cpp) och filformatet är orörda: här finns bara
// läsning från disk och uppackning till minne som spelaren äger.
#include "wlc1.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <lz4.h>

#if defined(_WIN32)
#include <windows.h>
#include <malloc.h>
#endif

namespace wlc1stream {

constexpr uint32_t CHUNK = 256 * 1024;       // samma bitstorlek som i wlc1.cpp
constexpr uint32_t STORED = 0x80000000u;

// Största möjliga grafikbuffert för ett huvud. 0 = ogiltigt. Samma gräns som wlc1::unpack.
inline uint64_t max_raw_size(const wlc1::Header& h, uint32_t* groups_out = nullptr) {
    wlc1::Plane planes[4];
    const uint32_t groups = wlc1::layout(h, planes);
    if (!groups) return 0;
    uint64_t pixels = 0;
    for (uint32_t i = 0; i < h.planes; ++i) pixels += uint64_t(planes[i].blocks_x) * planes[i].blocks_y * 64;
    if (groups_out) *groups_out = groups;
    return uint64_t(groups) * 16 + pixels + 16;
}

// Läser och kontrollerar huvudet. Samma kontroller som wlc1::unpack.
inline bool read_header(const uint8_t* packet, size_t size, wlc1::Header& h) {
    if (!wlc1::is_packet(packet, size)) return false;
    std::memcpy(&h, packet, sizeof h);
    uint32_t groups = 0;
    const uint64_t most = max_raw_size(h, &groups);
    return most && h.raw_size % 16 == 0 && h.raw_size >= uint64_t(groups) * 16 && h.raw_size <= most &&
           h.chunks == (uint64_t(h.raw_size) + CHUNK - 1) / CHUNK && size >= sizeof h + size_t(h.chunks) * 4;
}

// Packar upp till dst, som rymmer h.raw_size byte. dst skrivs bara framåt och läses aldrig, eftersom
// minne som delas med grafikkortet är mycket långsamt att läsa. LZ4 går därför via 'scratch'.
inline bool unpack_to(const uint8_t* packet, size_t size, const wlc1::Header& h, uint8_t* dst, std::vector<uint8_t>& scratch) {
    if (scratch.size() < CHUNK) scratch.resize(CHUNK);
    size_t at = sizeof h + size_t(h.chunks) * 4;
    for (uint32_t i = 0; i < h.chunks; ++i) {
        uint32_t s;
        std::memcpy(&s, packet + sizeof h + size_t(i) * 4, 4);
        const uint32_t n = h.raw_size - i * CHUNK < CHUNK ? h.raw_size - i * CHUNK : CHUNK, len = s & ~STORED;
        if (len > size - at) return false;
        const uint8_t* from = packet + at;
        if (s & STORED) {
            if (len != n) return false;
        } else {
            if (LZ4_decompress_safe(reinterpret_cast<const char*>(from), reinterpret_cast<char*>(scratch.data()), int(len), int(n)) != int(n)) return false;
            from = scratch.data();
        }
        std::memcpy(dst + size_t(i) * CHUNK, from, n);
        at += len;
    }
    return true;
}

#if defined(_WIN32)
// Läser bitar ur en fil till ett minne som återanvänds. Stora filer läses förbi Windows filcache:
// de får ändå inte plats där, och cachen kostar en extra kopia och mycket kärntid. Mindre filer
// går via cachen som förut, så att korta loopar spelas från minnet även på långsamma diskar.
class FrameReader {
public:
    static constexpr uint64_t DIRECT_FROM = 2ull << 30; // 2 GB
    FrameReader() = default;
    FrameReader(const FrameReader&) = delete;
    FrameReader& operator=(const FrameReader&) = delete;
    ~FrameReader() { close(); }

    bool open(const std::string& utf8) {
        close();
        const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
        if (n <= 0) return false;
        std::wstring path(size_t(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &path[0], n);
        if (!open_handle(path.c_str(), FILE_FLAG_SEQUENTIAL_SCAN)) return false;
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file_, &size)) { close(); return false; }
        size_ = uint64_t(size.QuadPart);
        if (size_ >= DIRECT_FROM) {
            const HANDLE cached = file_;
            if (open_handle(path.c_str(), FILE_FLAG_NO_BUFFERING)) { CloseHandle(cached); direct_ = true; }
            else file_ = cached;
        }
        return true;
    }

    void close() {
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
        file_ = INVALID_HANDLE_VALUE;
        _aligned_free(data_);
        data_ = nullptr;
        capacity_ = 0;
        size_ = 0;
        direct_ = false;
    }

    bool is_open() const { return file_ != INVALID_HANDLE_VALUE; }

    // Pekaren gäller till nästa anrop. nullptr = läsfel.
    const uint8_t* read(uint64_t pos, size_t bytes) {
        if (!bytes || pos > size_ || bytes > size_ - pos) return nullptr;
        // Direktläsning kräver hela sektorer. 4 kB räcker för alla vanliga diskar.
        const uint64_t from = direct_ ? pos & ~uint64_t(ALIGN - 1) : pos;
        const size_t lead = size_t(pos - from);
        size_t want = lead + bytes;
        if (direct_) want = (want + ALIGN - 1) & ~size_t(ALIGN - 1);
        if (want > capacity_) {
            _aligned_free(data_);
            capacity_ = (want + want / 4 + ALIGN - 1) & ~size_t(ALIGN - 1);
            data_ = static_cast<uint8_t*>(_aligned_malloc(capacity_, ALIGN));
            if (!data_) { capacity_ = 0; return nullptr; }
        }
        size_t got = 0;
        while (got < lead + bytes) {
            OVERLAPPED at{};
            at.Offset = DWORD(from + got);
            at.OffsetHigh = DWORD((from + got) >> 32);
            DWORD n = 0;
            if (!ReadFile(file_, data_ + got, DWORD(want - got), &n, &at) || !n) return nullptr;
            got += n;
            if (direct_ && got < lead + bytes && got % ALIGN) return nullptr;
        }
        return data_ + lead;
    }

private:
    static constexpr size_t ALIGN = 4096;
    bool open_handle(const wchar_t* path, DWORD flags) {
        const HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, flags, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        file_ = h;
        return true;
    }
    HANDLE file_ = INVALID_HANDLE_VALUE;
    uint8_t* data_ = nullptr;
    size_t capacity_ = 0;
    uint64_t size_ = 0;
    bool direct_ = false;
};
#endif

} // namespace wlc1stream
