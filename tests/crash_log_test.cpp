// Prov av loggen: programmet startar sig självt, kraschar på olika sätt och läser vad som står i loggen nästa gång.
#include "crash_log.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#if defined(_WIN32)
#include <windows.h>
#else
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

static volatile int depth = 0;
static int deeper(int n) { volatile char room[4096]; room[0] = char(n); depth = depth + 1; return deeper(n + 1) + room[0]; }

static int child(const std::string& how) {
#if defined(_WIN32)
    if (!std::freopen("NUL", "w", stderr)) return 9;
#endif
    crashlog::start("Crash Test", "1.2.3");
    std::cerr << "a warning " << 42 << "\n";
    std::clog << "an ordinary line\n";
    const char* home = std::getenv(
#if defined(_WIN32)
        "USERPROFILE");
#else
        "HOME");
#endif
    std::clog << "a film " << (home ? home : "") << "/films/a.mov\n";
    for (int i = 0; i < 1000; ++i) std::cerr << "over and over\n";
    crashlog::state("Output", "on");
    crashlog::state("Output", "on");
    if (how == "memory") { volatile int* p = reinterpret_cast<int*>(8); *p = 1; }
    if (how == "thread") std::thread([] { volatile int* p = reinterpret_cast<int*>(8); *p = 1; }).join();
    if (how == "stack") return deeper(0);
    if (how == "throw") throw std::runtime_error("no such film");
    if (how == "quit") std::_Exit(0);
    if (how == "hang") { crashlog::alive(); std::this_thread::sleep_for(std::chrono::milliseconds(6500)); std::_Exit(0); }
    if (how == "last") std::cout << crashlog::last_time() << std::endl;
    crashlog::stop();
    return 0;
}

static std::string run(const std::string& self, const char* how) {
    std::cout << "- " << how << std::endl;
#if defined(_WIN32)
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);   // ingen felruta mitt i provet
    std::string cmd = "\"" + self + "\" " + how;
    STARTUPINFOA s{};
    s.cb = sizeof s;
    PROCESS_INFORMATION p{};
    if (!CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &s, &p)) throw std::runtime_error("could not start");
    WaitForSingleObject(p.hProcess, INFINITE);
#else
    const pid_t pid = fork();
    if (pid == 0) { if (!std::freopen("/dev/null", "w", stderr)) _exit(9); execl(self.c_str(), self.c_str(), how, nullptr); _exit(9); }
    waitpid(pid, nullptr, 0);
#endif
    return how;
}

static std::vector<fs::path> files(const fs::path& dir, const char* end) {
    std::vector<fs::path> r;
    for (const auto& e : fs::directory_iterator(dir)) {
        const std::string n = e.path().filename().string();
        if (n.size() > std::strlen(end) && n.compare(n.size() - std::strlen(end), std::string::npos, end) == 0) r.push_back(e.path());
    }
    return r;
}
static std::string read(const fs::path& p) { std::ifstream f(p, std::ios::binary); return {std::istreambuf_iterator<char>(f), {}}; }

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) != "--show") return child(argv[1]);
    const fs::path dir = fs::temp_directory_path() / ("crash-log-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
#if defined(_WIN32)
    _putenv_s("WL_LOG_DIR", dir.string().c_str());
#else
    setenv("WL_LOG_DIR", dir.c_str(), 1);
#endif
    int bad = 0;
    auto check = [&](bool ok, const std::string& what, const std::string& text) { if (!ok) { ++bad; std::cout << "FAILED: " << what << "\n" << text << "\n"; } };
    const std::string self = fs::absolute(argv[0]).string();
    run(self, "fine");
    const std::string good = read(files(dir, ".txt").at(0));
    for (const char* s : {"Crash Test 1.2.3, started", "warning a warning 42", "info    an ordinary line", "a film ~/films/a.mov", "the same again, 100 times so far", "Output: on", "Closed."}) check(good.find(s) != std::string::npos, s, good);
    check(good.find("Output: on") == good.rfind("Output: on"), "the state is written once", good);
    check(good.size() < 1500, "short", good);
    run(self, "last");
    check(files(dir, "crashed.txt").empty(), "nothing has crashed yet", "");
    const std::pair<const char*, const char*> ways[] = {{"memory", "fault inside the program itself"}, {"thread", "fault inside the program itself"}, {"stack", ""}, {"throw", "no such film"},
                                                       {"quit", "No fault was written down"}, {"hang", "stopped answering"}};
    size_t n = 0;
    for (const auto& [how, says] : ways) {
        for (const auto& f : files(dir, "crashed.txt")) fs::remove(f);
        run(self, how);
        run(self, "last");      // tittar efter vad som hände, och berättar
        const auto found = files(dir, "crashed.txt");
        check(found.size() == 1, std::string(how) + ": one crashed log", std::to_string(found.size()));
        if (found.empty()) continue;
        const std::string text = read(found[0]), wrong = text.substr(std::min(text.size(), text.find("What went wrong")));
        check(wrong.find(says) != std::string::npos && !wrong.empty(), std::string(how) + ": " + says, text);
        if (n++ < 4) check(text.find("crash-log-test") != std::string::npos || text.find(fs::path(self).stem().string()) != std::string::npos, std::string(how) + ": where in the program", text);
        std::cout << "  " << wrong.substr(0, wrong.find('\n')) << std::endl;
        if (argc > 1) std::cout << text << std::endl;
#if defined(_WIN32)
        if (n <= 4) check(!files(dir, "crashed.dmp").empty(), std::string(how) + ": a crash dump", "");
        for (const auto& f : files(dir, ".dmp")) fs::remove(f);
#endif
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
    std::cout << (bad ? "FAILED" : "OK") << std::endl;
    return bad ? 1 : 0;
}
