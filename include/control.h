#pragma once
// Fjärrstyrning från Bitfocus Companion, gemensam för WLC Player och WLC Batch Transcoder.
// Ett JSON-dokument per rad över TCP, samma upplägg som i WL TIMER och WL Cue.
// Ut: hello, sedan state när något ändras, och ping så att en död länk märks.
// In: { id, cmd, args }, besvaras med { type: "reply", id, ok, error }.
// Nätverket sköts i en egen tråd. Kommandon utförs av huvudtråden i update(), så att uppspelningen aldrig rörs från två håll.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

namespace control {

// En fil i programmens datamapp, där inställningarna sparas.
std::filesystem::path data_path(const std::string& file);

enum class Access { Off, ThisComputer, Network };

class Remote {
public:
    // Den första lediga porten bland first_port ... first_port + ports - 1 används, så att flera fönster kan styras var för sig.
    Remote(std::string app, int first_port, int ports) : app_(std::move(app)), first_port_(first_port), ports_(ports) {}
    ~Remote() { stop(); }

    void start();                        // läser det sparade valet. Från början får bara samma dator styra, eftersom det inte finns något lösenord.
    void stop();
    void set_access(Access a);           // sparar valet och startar om länken
    Access access() const { return access_; }

    // Utför kommandon som väntar. Handlern kastar std::runtime_error för det som inte går att göra. Returnerar true om något utfördes.
    // "urgent" är ett kommando som alltid utförs, även om programmet stått still (till exempel med en öppen filruta).
    using Handler = std::function<void(const std::string& cmd, const nlohmann::json& args)>;
    bool update(const Handler& handler, const std::string& urgent = "");
    bool due(std::chrono::milliseconds interval);          // dags att skicka läget igen?
    void publish(const nlohmann::json& state);

    int port() const { return port_; }   // 0 = ingen port öppen
    bool connected() const { return clients_ > 0; }
    std::string status() const;          // adress och port att skriva in i Companion, eller vad som är fel

private:
    struct Request { uint64_t client; std::string line; std::chrono::steady_clock::time_point at; };
    void run();
    void restart();

    const std::string app_;
    const int first_port_, ports_;
    Access access_ = Access::Off;
    std::thread thread_;
    std::atomic<bool> quit_{false};
    std::atomic<int> port_{0}, clients_{0};
    std::chrono::steady_clock::time_point next_state_{};
    std::vector<std::string> addresses_;

    std::mutex m_;                       // skyddar allt nedanför
    std::vector<Request> requests_;
    std::vector<std::pair<uint64_t, std::string>> replies_;
    std::string state_;
    uint64_t state_version_ = 0;
};

// Läser ett argument: true, false eller "toggle".
bool on_off(const nlohmann::json& args, bool now);
double number(const nlohmann::json& args, const char* key);

}
