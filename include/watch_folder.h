#pragma once
// Mappbevakning för WLC Batch Transcoder: hittar filer i en mapp som inte är konverterade än.
// Mappen läses av en egen tråd, så att en långsam nätverksdisk aldrig stoppar fönstret.
#include "wlc_transcode.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

bool is_supported_video_ext(const std::filesystem::path& p);

struct WatchSettings {
    std::string folder;                  // mappen som bevakas, med undermappar
    std::string output;                  // tom = bredvid källan
    TargetCodec codec = TargetCodec::WLC1;
};

struct WatchedFile {
    std::string input, output;
};

// Själva letandet, utan tråd och klocka så att det kan testas.
class WatchScanner {
public:
    using Clock = std::chrono::steady_clock;
    // En fil är färdigkopierad när storlek och ändringstid stått still så här länge.
    static constexpr std::chrono::seconds SETTLE{5};

    explicit WatchScanner(WatchSettings settings) : settings_(std::move(settings)) {}

    // Läser mappen en gång och lämnar de filer som ska konverteras nu. Varje version av en fil lämnas bara en gång.
    std::vector<WatchedFile> scan(Clock::time_point now, const std::atomic<bool>* quit = nullptr);
    const std::string& status() const { return status_; }

private:
    struct Seen {
        std::uintmax_t size = 0;
        std::filesystem::file_time_type changed;
        Clock::time_point since;
        bool handled = false;            // lämnad till kön, eller konverterad redan
        bool earlier = false;            // konverterad redan innan bevakningen såg den
        bool present = true;
    };
    WatchSettings settings_;
    std::map<std::string, Seen> seen_;
    std::string status_ = "Looking for files...";
};

class WatchFolder {
public:
    ~WatchFolder() { stop(); }
    void start(const WatchSettings& settings);
    void stop();
    bool active() const { return thread_.joinable(); }
    std::vector<WatchedFile> take();     // nya filer sedan förra gången
    std::string status();

private:
    std::thread thread_;
    std::atomic<bool> quit_{false};
    std::mutex m_;
    std::condition_variable wake_;
    std::vector<WatchedFile> found_;
    std::string status_;
};
