#include "control.h"

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <SDL.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>

using nlohmann::json;

namespace control {

using Clock = std::chrono::steady_clock;

static constexpr size_t MAX_CLIENTS = 16;                // ryms i select på alla system
static constexpr size_t MAX_LINE = 65536;
static constexpr size_t MAX_WAITING = 256;               // kommandon som huvudtråden inte hunnit med
static constexpr size_t MAX_UNSENT = 1024 * 1024;        // en mottagare som slutat läsa får inte fylla minnet
static constexpr auto PING = std::chrono::seconds(2);
static constexpr auto RETRY = std::chrono::seconds(3);
static constexpr auto TOO_OLD = std::chrono::milliseconds(1500); // en knapptryckning ska inte komma långt efteråt

// ---------- det som skiljer nätverk på Windows från andra system ----------
#if defined(_WIN32)
using Socket = SOCKET;
static const Socket NONE = INVALID_SOCKET;
static void close_socket(Socket s) { closesocket(s); }
static bool would_block() { return WSAGetLastError() == WSAEWOULDBLOCK; }
static void non_blocking(Socket s) { u_long on = 1; ioctlsocket(s, FIONBIO, &on); }
static void init_sockets() {
    static const int started = [] { WSADATA d; return WSAStartup(MAKEWORD(2, 2), &d); }();
    (void)started;
}
static const int SEND_FLAGS = 0;
#else
using Socket = int;
static const Socket NONE = -1;
static void close_socket(Socket s) { ::close(s); }
static bool would_block() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
static void non_blocking(Socket s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
static void init_sockets() {}
#if defined(MSG_NOSIGNAL)
static const int SEND_FLAGS = MSG_NOSIGNAL;
#else
static const int SEND_FLAGS = 0;
#endif
#endif

static void set_flag(Socket s, int level, int name) {
    const int on = 1;
    setsockopt(s, level, name, reinterpret_cast<const char*>(&on), sizeof on);
}

static Socket bind_to(uint32_t address, int port) {
    const Socket s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == NONE) return NONE;
#if defined(_WIN32)
    set_flag(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE); // annars kan två program dela porten, och slumpen avgör vem som får kommandona
#else
    set_flag(s, SOL_SOCKET, SO_REUSEADDR);
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(uint16_t(port));
    a.sin_addr.s_addr = htonl(address);
    if (::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0) return s;
    close_socket(s);
    return NONE;
}

static Socket open_listener(Access access, int port) {
    // På Mac kan ett fönster ha porten för den egna datorn och ett annat samma port för nätverket. Pröva därför den andra adressen också.
    const uint32_t mine = access == Access::Network ? INADDR_ANY : INADDR_LOOPBACK;
    const Socket other = bind_to(access == Access::Network ? INADDR_LOOPBACK : INADDR_ANY, port);
    if (other == NONE) return NONE;
    close_socket(other);
    const Socket s = bind_to(mine, port);
    if (s == NONE) return NONE;
    if (::listen(s, 8) != 0) { close_socket(s); return NONE; }
    non_blocking(s);
    return s;
}

static std::vector<std::string> local_addresses() {
    init_sockets();
    std::vector<std::string> out;
    auto add = [&](const sockaddr* a) {
        char text[INET_ADDRSTRLEN] = "";
        inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(a)->sin_addr, text, sizeof text);
        const std::string s = text;
        if (!s.empty() && s.rfind("127.", 0) != 0 && std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
    };
#if defined(_WIN32)
    char host[256] = "";
    addrinfo hints{}, *list = nullptr;
    hints.ai_family = AF_INET;
    if (gethostname(host, sizeof host) == 0 && getaddrinfo(host, nullptr, &hints, &list) == 0) {
        for (auto* a = list; a; a = a->ai_next) add(a->ai_addr);
        freeaddrinfo(list);
    }
#else
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0) {
        for (auto* a = list; a; a = a->ifa_next)
            if (a->ifa_addr && a->ifa_addr->sa_family == AF_INET && (a->ifa_flags & IFF_UP)) add(a->ifa_addr);
        freeifaddrs(list);
    }
#endif
    return out;
}

// Filnamn kan innehålla ogiltig UTF-8, och det får inte stoppa länken.
static std::string text(const json& j) { return j.dump(-1, ' ', false, json::error_handler_t::replace) + "\n"; }

// ---------- inställningen, som hör till datorn ----------
std::filesystem::path data_path(const std::string& file) {
    if (const char* own = std::getenv("WLC_DATA")) return std::filesystem::u8path(own) / file; // egna inställningar för testerna
    char* dir = SDL_GetPrefPath("Widelane", "WLC");
    if (!dir) return {};
    const std::string s = dir;
    SDL_free(dir);
    return std::filesystem::u8path(s) / file;
}

static std::filesystem::path config_path() { return data_path("companion.txt"); }

static const char* const KEYS[] = {"off", "computer", "network"};

void Remote::start() {
    access_ = Access::ThisComputer;
    std::string saved;
    std::ifstream(config_path()) >> saved;
    for (int i = 0; i < 3; ++i) if (saved == KEYS[i]) access_ = Access(i);
    restart();
}

void Remote::set_access(Access a) {
    access_ = a;
    std::ofstream(config_path(), std::ios::trunc) << KEYS[int(a)] << "\n";
    restart();
}

void Remote::restart() {
    stop();
    if (access_ == Access::Off) return;
    init_sockets();
    addresses_ = access_ == Access::Network ? local_addresses() : std::vector<std::string>{"127.0.0.1"};
    quit_ = false;
    thread_ = std::thread([this] { run(); });
}

void Remote::stop() {
    quit_ = true;
    if (thread_.joinable()) thread_.join();
    port_ = clients_ = 0;
    std::lock_guard<std::mutex> lock(m_);
    requests_.clear();
    replies_.clear();
}

std::string Remote::status() const {
    if (access_ == Access::Off) return "off";
    if (!port_) return ports_ > 1 ? "no free port" : "port " + std::to_string(first_port_) + " is used by another program";
    return (addresses_.empty() ? "no network found" : addresses_.front()) + " port " + std::to_string(port_) + (connected() ? ", connected" : ", not connected");
}

// ---------- kommandon ----------
bool Remote::update(const Handler& handler, const std::string& urgent) {
    std::vector<Request> waiting;
    {
        std::lock_guard<std::mutex> lock(m_);
        waiting.swap(requests_);
    }
    for (const Request& r : waiting) {
        const json j = json::parse(r.line, nullptr, false); // redan kontrollerad: ett objekt med texten "cmd"
        const std::string cmd = j["cmd"].get<std::string>();
        json reply = {{"type", "reply"}, {"id", j.contains("id") ? j["id"] : json()}, {"ok", true}};
        try {
            if (Clock::now() - r.at > TOO_OLD && cmd != urgent) throw std::runtime_error(app_ + " was busy, so the button press was skipped");
            handler(cmd, j.contains("args") && j["args"].is_object() ? j["args"] : json::object());
        } catch (const std::exception& e) {
            reply["ok"] = false;
            reply["error"] = e.what();
        }
        std::lock_guard<std::mutex> lock(m_);
        replies_.push_back({r.client, text(reply)});
    }
    if (waiting.empty()) return false;
    next_state_ = {}; // visa resultatet direkt på knapparna
    return true;
}

bool Remote::due(std::chrono::milliseconds interval) {
    const auto now = Clock::now();
    if (access_ == Access::Off || now < next_state_) return false;
    next_state_ = now + interval;
    return true;
}

void Remote::publish(const json& state) {
    std::string line = text({{"type", "state"}, {"data", state}});
    std::lock_guard<std::mutex> lock(m_);
    if (line == state_) return;
    state_ = std::move(line);
    ++state_version_;
}

bool on_off(const json& args, bool now) {
    const auto it = args.find("on");
    if (it != args.end() && it->is_boolean()) return it->get<bool>();
    if (it != args.end() && *it == "toggle") return !now;
    throw std::runtime_error("on must be true, false or toggle");
}

double number(const json& args, const char* key) {
    const auto it = args.find(key);
    if (it == args.end() || !it->is_number() || !std::isfinite(it->get<double>())) throw std::runtime_error(std::string(key) + " must be a number");
    return it->get<double>();
}

// ---------- nätverkstråden ----------
void Remote::run() {
    struct Client {
        uint64_t id;
        Socket socket;
        std::string in, out;
        uint64_t sent = 0;                                // senaste versionen av läget
        bool dead = false;
    };
    const std::string hello = text({{"type", "hello"}, {"protocol", 1}, {"app", app_}, {"version", WLC_VERSION}});
    std::vector<Client> clients;
    Socket listener = NONE;
    uint64_t next_id = 1;
    auto next_try = Clock::now(), next_ping = Clock::now() + PING;

    auto read = [&](Client& c) {
        char buf[8192];
        for (;;) {
            const auto n = ::recv(c.socket, buf, sizeof buf, 0);
            if (n == 0 || (n < 0 && !would_block())) { c.dead = true; return; }
            if (n < 0) break;
            c.in.append(buf, size_t(n));
            if (c.in.size() > MAX_LINE * 4) break;        // resten får vänta till nästa varv
        }
        size_t from = 0;
        for (size_t end; (end = c.in.find('\n', from)) != std::string::npos; from = end + 1) {
            std::string line = c.in.substr(from, end - from);
            if (line.find_first_not_of(" \t\r") == std::string::npos) continue;
            // Allt annat än vårt eget format är inte till oss, till exempel en webbsida som försöker nå porten.
            const json j = line.size() > MAX_LINE ? json() : json::parse(line, nullptr, false);
            if (!j.is_object() || !j.contains("cmd") || !j["cmd"].is_string()) { c.dead = true; return; }
            std::lock_guard<std::mutex> lock(m_);
            if (requests_.size() >= MAX_WAITING) { c.dead = true; return; }
            requests_.push_back({c.id, std::move(line), Clock::now()});
        }
        c.in.erase(0, from);
        if (c.in.size() > MAX_LINE) c.dead = true;
    };

    while (!quit_) {
        const auto t = Clock::now();
        if (listener == NONE && t >= next_try) {
            for (int p = first_port_; p < first_port_ + ports_ && listener == NONE; ++p) {
                listener = open_listener(access_, p);
                if (listener != NONE) port_ = p;
            }
            next_try = t + RETRY;
        }
        if (listener == NONE) { std::this_thread::sleep_for(std::chrono::milliseconds(50)); continue; }

        {
            std::lock_guard<std::mutex> lock(m_);
            for (auto& [id, line] : replies_)
                for (auto& c : clients) if (c.id == id) c.out += line;
            replies_.clear();
            // Den som inte hunnit läsa förra läget får bara det senaste när den är ikapp.
            for (auto& c : clients) if (c.out.empty() && c.sent != state_version_) { c.out = state_; c.sent = state_version_; }
        }
        if (t >= next_ping) {
            next_ping = t + PING;
            for (auto& c : clients) c.out += "{\"type\":\"ping\"}\n";
        }

        fd_set readable, writable;
        FD_ZERO(&readable);
        FD_ZERO(&writable);
        FD_SET(listener, &readable);
        Socket top = listener;
        for (auto& c : clients) {
            FD_SET(c.socket, &readable);
            if (!c.out.empty()) FD_SET(c.socket, &writable);
            top = std::max(top, c.socket);
        }
        // Utan någon ansluten räcker det att titta efter nya några gånger i sekunden.
        timeval wait{0, clients.empty() ? 200000 : 20000};
        if (::select(int(top) + 1, &readable, &writable, nullptr, &wait) < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        for (auto& c : clients) {
            if (FD_ISSET(c.socket, &readable)) read(c);
            if (!c.dead && FD_ISSET(c.socket, &writable)) {
                const auto n = ::send(c.socket, c.out.data(), int(std::min<size_t>(c.out.size(), 1 << 20)), SEND_FLAGS);
                if (n > 0) c.out.erase(0, size_t(n));
                else if (n < 0 && !would_block()) c.dead = true;
            }
            if (c.out.size() > MAX_UNSENT) c.dead = true;
        }
        if (FD_ISSET(listener, &readable)) {
            const Socket s = ::accept(listener, nullptr, nullptr);
            if (s != NONE && clients.size() >= MAX_CLIENTS) close_socket(s);
            else if (s != NONE) {
                non_blocking(s);
                set_flag(s, IPPROTO_TCP, TCP_NODELAY);
                set_flag(s, SOL_SOCKET, SO_KEEPALIVE);
#if defined(SO_NOSIGPIPE)
                set_flag(s, SOL_SOCKET, SO_NOSIGPIPE);    // Mac: en bruten länk får inte avsluta programmet
#endif
                Client c;
                c.id = next_id++;
                c.socket = s;
                c.out = hello;
                clients.push_back(std::move(c));
            }
        }
        for (auto& c : clients) if (c.dead) close_socket(c.socket);
        clients.erase(std::remove_if(clients.begin(), clients.end(), [](const Client& c) { return c.dead; }), clients.end());
        clients_ = int(clients.size());
    }
    for (auto& c : clients) close_socket(c.socket);
    if (listener != NONE) close_socket(listener);
}

}
