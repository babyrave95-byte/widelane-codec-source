#include "watch_folder.h"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <set>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace fs = std::filesystem;

static std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

bool is_supported_video_ext(const fs::path& p) {
    const std::string ext = lower(p.extension().string());
    return ext == ".wlc" || ext == ".wlc2" || ext == ".mov" || ext == ".mp4" || ext == ".mkv" || ext == ".avi" ||
           ext == ".mxf" || ext == ".webm" || ext == ".m4v" || ext == ".ts";
}

// Namnet utan ändelsen som transcodern sätter ("Clip_wlc1.mov" -> "Clip"), eller tomt om filen heter något annat.
static std::string converted_from(const std::string& name) {
    for (int i = 0; i < int(TargetCodec::Count); ++i) {
        const std::string end = codec_suffix_and_ext(TargetCodec(i));
        if (name.size() > end.size() && name.compare(name.size() - end.size(), end.size(), end) == 0)
            return name.substr(0, name.size() - end.size());
    }
    return {};
}

// I Windows går det att se om något program fortfarande skriver i filen.
static bool still_written(const fs::path& p) {
#if defined(_WIN32)
    const HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return true;
    CloseHandle(h);
#else
    (void)p;
#endif
    return false;
}

std::vector<WatchedFile> WatchScanner::scan(Clock::time_point now, const std::atomic<bool>* quit) {
    std::vector<WatchedFile> out;
    std::error_code ec;
    const fs::path root(settings_.folder);
    if (!fs::is_directory(root, ec)) { status_ = "The watch folder cannot be found. Waiting for it."; return out; }
    if (!settings_.output.empty() && !fs::is_directory(settings_.output, ec)) { status_ = "The output folder cannot be found. Waiting for it."; return out; }
    const bool beside = settings_.output.empty() || fs::equivalent(root, settings_.output, ec);

    // 1. Allt som ligger i mappen. Utmappen hoppas över om den ligger inuti.
    struct File { fs::path path; std::uintmax_t size; fs::file_time_type changed; };
    std::vector<File> files;
    std::set<std::string> names;          // mapp + namn, för att känna igen våra egna filer
    std::map<std::string, int> same;      // mapp + namn utan ändelse, för filer som skulle få samma utnamn
    bool complete = true;
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
    if (ec) { status_ = "The watch folder cannot be read. Trying again."; return out; }
    while (it != end) {
        if (quit && *quit) return {};
        const fs::path p = it->path();
        std::error_code e;
        const bool hidden = p.filename().string().rfind('.', 0) == 0; // även Macs "._namn" på nätverksdiskar
        if (it->is_directory(e)) {
            if (hidden || (!beside && fs::equivalent(p, settings_.output, e))) it.disable_recursion_pending();
        } else if (!hidden && is_supported_video_ext(p) && it->is_regular_file(e)) {
            std::error_code e1, e2;
            File f{p, fs::file_size(p, e1), fs::last_write_time(p, e2)};
            if (!e1 && !e2) {
                names.insert(lower(p.string()));
                if (converted_from(p.filename().string()).empty()) ++same[lower((p.parent_path() / p.stem()).string())];
                files.push_back(std::move(f));
            }
        }
        it.increment(ec);
        if (ec) { complete = false; break; }
    }

    // 2. Vilka av dem ska konverteras?
    int converted = 0, waiting = 0, skipped = 0;
    for (auto& [name, s] : seen_) s.present = false;
    for (const File& f : files) {
        if (quit && *quit) return {};
        const std::string name = f.path.filename().string(), key = f.path.string();
        const std::string from = converted_from(name);
        if (!from.empty()) {
            // Våra egna filer får aldrig konverteras en gång till, för då tar det aldrig slut.
            const fs::path base = f.path.parent_path() / from;
            bool ours = false;
            for (const char* ext : {".wlc", ".wlc2", ".mov", ".mp4", ".mkv", ".avi", ".mxf", ".webm", ".m4v", ".ts"}) {
                const std::string tail = "_" + std::string(ext + 1);
                ours = ours || names.count(lower(base.string() + ext)) ||
                       (from.size() > tail.size() && lower(from).compare(from.size() - tail.size(), tail.size(), tail) == 0 &&
                        names.count(lower((f.path.parent_path() / (from.substr(0, from.size() - tail.size()) + ext)).string())));
            }
            if (ours) continue;
            if (beside) { ++skipped; continue; }
        }

        // Undermapparna behålls i utmappen, så att två filer med samma namn inte skriver över varandra.
        // Finns både Clip.mov och Clip.mp4 får ändelsen följa med i namnet av samma skäl.
        fs::path dir = f.path.parent_path();
        if (!beside) {
            const fs::path sub = dir.lexically_relative(root);
            dir = settings_.output;
            if (!sub.empty() && sub != ".") dir /= sub;
        }
        std::string stem = f.path.stem().string();
        const auto twins = same.find(lower((f.path.parent_path() / stem).string()));
        if (twins != same.end() && twins->second > 1) stem += "_" + f.path.extension().string().substr(1);
        const fs::path target = dir / (stem + codec_suffix_and_ext(settings_.codec));

        auto [entry, is_new] = seen_.try_emplace(key);
        Seen& s = entry->second;
        s.present = true;
        if (is_new || s.size != f.size || s.changed != f.changed) {
            s.size = f.size;
            s.changed = f.changed;
            s.since = now;
            s.handled = s.earlier = false;
        }
        if (s.handled) { converted += s.earlier; continue; }
        // Konverterad sedan tidigare, om inte källan har bytts ut mot en nyare.
        std::error_code e;
        const auto made = fs::last_write_time(target, e);
        if (!e && made >= f.changed) { s.handled = s.earlier = true; ++converted; continue; }
        if (f.size == 0 || now - s.since < SETTLE || still_written(f.path)) { ++waiting; continue; }
        s.handled = true;
        out.push_back({key, target.string()});
    }
    // Glöm filer som tagits bort, så att de märks om de kommer tillbaka.
    if (complete)
        for (auto i = seen_.begin(); i != seen_.end();) i = i->second.present ? std::next(i) : seen_.erase(i);

    status_ = "Watching for new files";
    if (converted) status_ += " | " + std::to_string(converted) + " already converted";
    if (waiting) status_ += " | " + std::to_string(waiting) + " still being copied";
    if (skipped) status_ += " | " + std::to_string(skipped) + " skipped, named like a converted file";
    return out;
}

void WatchFolder::start(const WatchSettings& settings) {
    stop();
    quit_ = false;
    {
        std::lock_guard<std::mutex> lock(m_);
        status_ = "Looking for files...";
    }
    thread_ = std::thread([this, settings] {
        WatchScanner scanner(settings);
        while (!quit_) {
            const auto t0 = WatchScanner::Clock::now();
            std::vector<WatchedFile> found;
            std::string status;
            try {
                found = scanner.scan(t0, &quit_);
                status = scanner.status();
            } catch (const std::exception&) { // till exempel ett filnamn som systemet inte kan läsa
                status = "The watch folder cannot be read. Trying again.";
            }
            // En stor mapp på en långsam disk läses mer sällan, så att bevakningen aldrig belastar datorn.
            const auto pause = std::max<WatchScanner::Clock::duration>(std::chrono::seconds(2), (WatchScanner::Clock::now() - t0) * 10);
            std::unique_lock<std::mutex> lock(m_);
            found_.insert(found_.end(), found.begin(), found.end());
            status_ = status;
            wake_.wait_for(lock, pause, [this] { return quit_.load(); });
        }
    });
}

void WatchFolder::stop() {
    {
        std::lock_guard<std::mutex> lock(m_);
        quit_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
    found_.clear();
}

std::vector<WatchedFile> WatchFolder::take() {
    std::lock_guard<std::mutex> lock(m_);
    return std::exchange(found_, {});
}

std::string WatchFolder::status() {
    std::lock_guard<std::mutex> lock(m_);
    return status_;
}
