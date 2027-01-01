#include "crash_log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <streambuf>
#include <thread>
#include <vector>

#include <csignal>
#if defined(_WIN32)
#include <windows.h>
#include <dbghelp.h>
#include <psapi.h>
#include <shellapi.h>
#else
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/utsname.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif
extern char** environ;
#endif

namespace fs = std::filesystem;

namespace crashlog {
namespace {

constexpr size_t MAX_BYTES = 5000000, KEEP = 20;
const char* const CLOSED = "Closed.";

fs::path dir, file, last_file;
std::string program, why_last, home;
std::mutex mtx;
std::string last_text;
uint64_t same = 0;
std::map<std::string, std::string> states;
std::atomic<size_t> written{0};
std::atomic<bool> on{false}, crashing{false};
std::atomic<int64_t> beat{0};           // när huvudslingan senast gick runt, 0 = inte än

int64_t steady_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

std::tm local(std::time_t t) {
    std::tm r{};
#if defined(_WIN32)
    localtime_s(&r, &t);
#else
    localtime_r(&t, &r);
#endif
    return r;
}
std::string time_text(const char* format, std::time_t t = std::time(nullptr)) {
    const std::tm tm = local(t);
    char b[64];
    b[std::strftime(b, sizeof b, format, &tm)] = 0;
    return b;
}

// ---------- filen ----------
// Öppen hela tiden, så att en krasch kan skriva i den utan att be om minne. Låst, så att en annan kopia av programmet ser att den används.

#if defined(_WIN32)
HANDLE out = INVALID_HANDLE_VALUE;
void raw(const char* s, size_t n) { DWORD done; if (out != INVALID_HANDLE_VALUE) WriteFile(out, s, DWORD(n), &done, nullptr); }
bool open_file() {
    out = CreateFileW(file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    return out != INVALID_HANDLE_VALUE;
}
void close_file() { CloseHandle(out); out = INVALID_HANDLE_VALUE; }
bool in_use(const fs::path& p) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ | DELETE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return true;
    CloseHandle(h);
    return false;
}
int64_t up_ms() { return int64_t(GetTickCount64()); }
#else
int out = -1;
void raw(const char* s, size_t n) { if (out >= 0) { const ssize_t done = ::write(out, s, n); (void)done; } }
bool open_file() {
    out = ::open(file.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (out >= 0) flock(out, LOCK_EX | LOCK_NB);
    return out >= 0;
}
void close_file() { ::close(out); out = -1; }
bool in_use(const fs::path& p) {
    const int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return true;
    const bool taken = flock(fd, LOCK_EX | LOCK_NB) != 0;
    ::close(fd);
    return taken;
}
int64_t up_ms() {
#if defined(__APPLE__)
    timeval boot{};
    size_t n = sizeof boot;
    int key[2] = {CTL_KERN, KERN_BOOTTIME};
    if (sysctl(key, 2, &boot, &n, nullptr, 0) != 0) return INT64_MAX;
    return (int64_t(std::time(nullptr)) - boot.tv_sec) * 1000;
#else
    timespec t{};
    clock_gettime(CLOCK_BOOTTIME, &t);
    return int64_t(t.tv_sec) * 1000;
#endif
}
#endif

// Loggen kan skickas till andra: skriv ~ i stället för hemmappen, som ofta har användarens namn.
std::string tidy(std::string s) {
    if (home.size() < 4) return s;
    std::string other = home;
    std::replace(other.begin(), other.end(), '\\', '/');
    for (const std::string& h : {home, other})
        for (size_t i = 0; (i = s.find(h, i)) != std::string::npos; ++i)
            if (i + h.size() == s.size() || s[i + h.size()] == '/' || s[i + h.size()] == '\\') s.replace(i, h.size(), "~");
    return s;
}

void put(const std::string& s) {
    if (written > MAX_BYTES) return;
    raw(s.data(), s.size());
    if ((written += s.size()) > MAX_BYTES) {
        const char full[] = "The log is full. Nothing more is written.\n";
        raw(full, sizeof full - 1);
    }
}

void line(const char* level, std::string text) {
    if (!on) return;
    text = tidy(std::move(text));
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.pop_back();
    if (text.empty()) return;
    if (text.size() > 4000) text.resize(4000);
    std::lock_guard<std::mutex> lock(mtx);
    if (text == last_text) {            // samma fel hundra gånger i sekunden får inte fylla filen
        ++same;
        uint64_t n = same;
        while (n % 10 == 0) n /= 10;
        if (n == 1) put(time_text("%H:%M:%S") + "  ...      the same again, " + std::to_string(same) + " times so far\n");
        return;
    }
    last_text = text;
    same = 0;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count() % 1000;
    char head[40];
    std::snprintf(head, sizeof head, "%s.%03d  %-8s", time_text("%H:%M:%S").c_str(), int(ms), level);
    std::string s = head;
    for (char c : text) { s += c; if (c == '\n') s += "                      "; }
    put(s + "\n");
}

// std::cerr och std::clog: som förut, och dessutom i loggen en rad i taget.
class Tee : public std::streambuf {
public:
    Tee(std::ostream& stream, const char* level) : stream_(stream), before_(stream.rdbuf(this)), level_(level) {}
    void undo() { stream_.rdbuf(before_); }
protected:
    int overflow(int c) override { const char b = char(c); if (c != EOF) xsputn(&b, 1); return c == EOF ? 0 : c; }
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        before_->sputn(s, n);
        thread_local std::map<const Tee*, std::string> parts;   // varje tråd samlar sina egna rader
        std::string& part = parts[this];
        for (std::streamsize i = 0; i < n; ++i) {
            if (s[i] != '\n') part += s[i];
            else { line(level_, part); part.clear(); }
        }
        return n;
    }
    int sync() override { return before_->pubsync(); }
private:
    std::ostream& stream_;
    std::streambuf* before_;
    const char* level_;
};
Tee* tees[2] = {};

// ---------- krascher ----------
// Här får inget minne begäras: det kan vara minnet som är trasigt.

struct Small {      // en rad text i ett fast minne
    char b[512];
    size_t n = 0;
    Small& s(const char* t) { while (*t && n < sizeof b) b[n++] = *t++; return *this; }
    Small& hex(uint64_t v) {
        char d[16]; int k = 0;
        do d[k++] = "0123456789abcdef"[v & 15]; while (v >>= 4);
        s("0x");
        while (k && n < sizeof b) b[n++] = d[--k];
        return *this;
    }
    void out() { raw(b, n); n = 0; }
};

char thrown[300];   // texten i felet som ingen tog hand om

[[noreturn]] void on_terminate() {
    try {
        if (auto e = std::current_exception()) std::rethrow_exception(e);
        std::snprintf(thrown, sizeof thrown, "std::terminate was called");
    } catch (const std::exception& e) { std::snprintf(thrown, sizeof thrown, "%s", tidy(e.what()).c_str()); } catch (...) { std::snprintf(thrown, sizeof thrown, "unknown exception"); }
    std::abort();
}

// "21:45:12  CRASH   ..." som next_why() letar efter. Klockan räknas ut i förväg av vakttråden.
char clock_now[16] = "--:--:--";
void headline(const char* what, const char* more) {
    Small t;
    t.s(clock_now).s("  CRASH   ").s(what);
    if (*more) t.s(": ").s(more);
    t.s("\n").out();
}

#if defined(_WIN32)
char module_name[MAX_PATH];
void address(uint64_t a) {
    HMODULE m = nullptr;
    Small t;
    t.s("    ");
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(a), &m) && GetModuleFileNameA(m, module_name, MAX_PATH)) {
        const char* base = std::strrchr(module_name, '\\');
        t.s(base ? base + 1 : module_name).s(" + ").hex(a - reinterpret_cast<uint64_t>(m));
    } else t.hex(a);
    t.s("\n").out();
}
void walk(CONTEXT c) {
#if defined(_M_X64) || defined(__x86_64__)
    for (int i = 0; i < 48 && c.Rip; ++i) {
        address(c.Rip);
        DWORD64 base = 0;
        const auto f = RtlLookupFunctionEntry(c.Rip, &base, nullptr);
        if (f) {
            void* data = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, f, &c, &data, &frame, nullptr);
        } else {
            if (IsBadReadPtr(reinterpret_cast<void*>(c.Rsp), 8)) return;
            c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp);
            c.Rsp += 8;
        }
    }
#endif
}

using WriteDump = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION, PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
WriteDump write_dump = nullptr;
wchar_t dump_file[1024];

const char* name_of(DWORD code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION: return "a fault inside the program itself (access violation)";
        case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
        case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction (the processor may be too old)";
        case EXCEPTION_INT_DIVIDE_BY_ZERO: return "division by zero";
        case EXCEPTION_IN_PAGE_ERROR: return "a file could not be read any more (the disk or network drive went away)";
        default: return "a fault inside the program itself";
    }
}
struct Job { EXCEPTION_POINTERS* e; DWORD thread; const char* more; };
DWORD WINAPI write_crash(void* p) {     // i en egen tråd: stacken kan vara slut i den som kraschade
    const Job& j = *static_cast<Job*>(p);
    const DWORD code = j.e->ExceptionRecord->ExceptionCode;
    headline(*j.more ? "the program stopped itself" : name_of(code), j.more);
    Small t;
    t.s("  code ").hex(code);
    if (code == EXCEPTION_ACCESS_VIOLATION && j.e->ExceptionRecord->NumberParameters > 1)
        t.s(j.e->ExceptionRecord->ExceptionInformation[0] == 1 ? ", writing to " : ", reading from ").hex(j.e->ExceptionRecord->ExceptionInformation[1]);
    t.s("\n").out();
    if (write_dump) {       // först, för att gå igenom stacken kan misslyckas
        HANDLE f = CreateFileW(dump_file, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            MINIDUMP_EXCEPTION_INFORMATION info{j.thread, j.e, FALSE};
            write_dump(GetCurrentProcess(), GetCurrentProcessId(), f, MINIDUMP_TYPE(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules), &info, nullptr, nullptr);
            CloseHandle(f);
        }
    }
    walk(*j.e->ContextRecord);
    return 0;
}
void crashed(EXCEPTION_POINTERS* e, const char* more) {
    if (crashing.exchange(true)) return;
    Job j{e, GetCurrentThreadId(), more};
    if (HANDLE t = CreateThread(nullptr, 0, write_crash, &j, 0, nullptr)) WaitForSingleObject(t, 20000);
}
LONG WINAPI on_exception(EXCEPTION_POINTERS* e) {
    // Ett C++-fel som ingen tar hand om (clang och gcc). Låt det gå vidare till on_terminate, som vet vad felet heter.
    if (e->ExceptionRecord->ExceptionCode == 0x20474343 && !(e->ExceptionRecord->ExceptionFlags & EXCEPTION_NONCONTINUABLE)) return EXCEPTION_CONTINUE_EXECUTION;
    crashed(e, "");
    return EXCEPTION_CONTINUE_SEARCH;
}
void on_abort(int) {
    CONTEXT c{};
    RtlCaptureContext(&c);
    EXCEPTION_RECORD r{};
    r.ExceptionCode = 0xE0000001;
    EXCEPTION_POINTERS e{&r, &c};
    crashed(&e, *thrown ? thrown : "abort");
}

// Windows stängs av eller användaren loggar ut: programmet får inget annat besked än så här.
LRESULT CALLBACK session_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_ENDSESSION && w) { line("info", "Windows is shutting down or the user logs out."); stop(); }
    return DefWindowProcW(h, m, w, l);
}
void watch_session() {
    WNDCLASSW c{};
    c.lpfnWndProc = session_proc;
    c.hInstance = GetModuleHandleW(nullptr);
    c.lpszClassName = L"WidelaneLogSession";
    RegisterClassW(&c);
    if (!CreateWindowExW(WS_EX_TOOLWINDOW, c.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, c.hInstance, nullptr)) return;
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
}

void catch_crashes() {
    if (HMODULE d = LoadLibraryW(L"dbghelp.dll")) write_dump = reinterpret_cast<WriteDump>(reinterpret_cast<void*>(GetProcAddress(d, "MiniDumpWriteDump")));
    wcsncpy(dump_file, fs::path(file).replace_extension(".dmp").c_str(), 1023);
    SetUnhandledExceptionFilter(on_exception);
    std::signal(SIGABRT, on_abort);
    ULONG room = 32768;
    SetThreadStackGuarantee(&room);
    std::thread(watch_session).detach();
}
#else
const char* name_of(int sig) {
    switch (sig) {
        case SIGSEGV: case SIGBUS: return "a fault inside the program itself (segmentation fault), or a file it was reading went away";
        case SIGILL: case SIGTRAP: return "illegal instruction, or a check in the system stopped it";
        case SIGFPE: return "division by zero";
        default: return "the program stopped itself";
    }
}
std::atomic<int> fatal{0};        // signalen som har skrivits ned
void on_signal(int sig, siginfo_t* info, void*) {
    if (!crashing.exchange(true)) {
        headline(name_of(sig), sig == SIGABRT ? (*thrown ? thrown : "abort") : "");
        Small t;
        t.s("  signal ").hex(uint64_t(sig)).s(", address ").hex(reinterpret_cast<uint64_t>(info->si_addr)).s("\n").out();
        void* frames[48];
        backtrace_symbols_fd(frames, backtrace(frames, 48), out);
    }
    // Sedan får systemet göra sitt: macOS skriver en egen rapport.
    std::signal(sig, SIG_DFL);
    fatal = sig;
    if (info->si_code <= 0 || sig == SIGABRT) if (raise(sig) != 0) kill(getpid(), sig);
}
void catch_crashes() {
    static char room[65536];        // en egen stack, för när den vanliga är slut
    stack_t s{};
    s.ss_sp = room;
    s.ss_size = sizeof room;
    sigaltstack(&s, nullptr);
    void* warm[2];
    backtrace(warm, 2);             // laddar det som behövs nu, medan det är tillåtet
    struct sigaction a{};
    a.sa_sigaction = on_signal;
    a.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&a.sa_mask);
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP}) sigaction(sig, &a, nullptr);
}
#endif

// ---------- om datorn ----------

std::string computer() {
    std::string s;
#if defined(_WIN32)
    HKEY k;
    auto value = [&](const wchar_t* path, const wchar_t* name) {
        wchar_t b[256] = L"";
        DWORD n = sizeof b - 2;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &k) == ERROR_SUCCESS) { RegQueryValueExW(k, name, nullptr, nullptr, reinterpret_cast<BYTE*>(b), &n); RegCloseKey(k); }
        return fs::path(b).u8string();
    };
    const wchar_t* win = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    s = "Windows build " + value(win, L"CurrentBuildNumber") + " (" + value(win, L"DisplayVersion") + "), " + value(L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString");
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    GlobalMemoryStatusEx(&m);
    const uint64_t memory = m.ullTotalPhys;
#else
    utsname u{};
    uname(&u);
    s = std::string(u.sysname) + " " + u.release + " " + u.machine;
#if defined(__APPLE__)
    auto value = [](const char* name) { char b[256] = ""; size_t n = sizeof b - 1; sysctlbyname(name, b, &n, nullptr, 0); return std::string(b); };
    s = "macOS " + value("kern.osproductversion") + ", " + value("hw.model") + ", " + value("machdep.cpu.brand_string");
#endif
    const uint64_t memory = uint64_t(sysconf(_SC_PHYS_PAGES)) * uint64_t(sysconf(_SC_PAGESIZE));
#endif
    return s + ", " + std::to_string(std::thread::hardware_concurrency()) + " threads, " + std::to_string((memory + (1u << 29)) >> 30) + " GB memory";
}
uint64_t memory_mb() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS m{};
    return GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m) ? m.PagefileUsage >> 20 : 0;
#elif defined(__APPLE__)
    task_vm_info_data_t m{};
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&m), &n) == KERN_SUCCESS ? m.phys_footprint >> 20 : 0;
#else
    std::ifstream f("/proc/self/statm");
    uint64_t all = 0, mine = 0;
    f >> all >> mine;
    return mine * uint64_t(sysconf(_SC_PAGESIZE)) >> 20;
#endif
}

void watch() {
    bool still = false;
    for (int n = 1;; ++n) {
        std::snprintf(clock_now, sizeof clock_now, "%s", time_text("%H:%M:%S").c_str());
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if (!on) return;
#if !defined(_WIN32)
        // Ett riktigt fel kommer tillbaka så fort on_signal är klar. En signal som skickats utifrån gör inte det, och på macOS syns inte skillnaden.
        if (const int sig = fatal) kill(getpid(), sig);
#endif
        const int64_t b = beat, gone = b ? steady_ms() - b : 0;
        if (gone > 5000 && !still) { still = true; line("warning", "The window does not answer. (Normal while a file window is open.)"); }
        if (gone < 1000 && still) { still = false; line("info", "The window answers again."); }
        if (n % 600 == 0) line("info", "Running for " + std::to_string(n / 60) + " min. Memory " + std::to_string(memory_mb()) + " MB.");
    }
}

// ---------- gångerna före ----------

fs::path folder() {
#if defined(_WIN32)
    if (const wchar_t* d = _wgetenv(L"WL_LOG_DIR")) return d;
    const wchar_t* base = _wgetenv(L"LOCALAPPDATA");
    return base ? fs::path(base) / "Widelane" / "Logs" / program : fs::path();
#else
    if (const char* d = std::getenv("WL_LOG_DIR")) return d;
    const char* home = std::getenv("HOME");
    if (!home) return {};
#if defined(__APPLE__)
    return fs::path(home) / "Library" / "Logs" / "Widelane" / program;
#else
    return fs::path(home) / ".local" / "state" / "Widelane" / program;
#endif
#endif
}

// "2027-01-01 21.45.12.txt", kanske med " 2" om två kopior startade samtidigt. Inget annat rörs.
bool is_log(const std::string& n) {
    return n.size() >= 23 && n[4] == '-' && n[7] == '-' && n[10] == ' ' && n[13] == '.' && n[16] == '.' && n.substr(n.size() - 4) == ".txt" &&
           std::all_of(n.begin(), n.begin() + 4, [](unsigned char c) { return std::isdigit(c); });
}

void look_back() {
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(dir)) if (is_log(e.path().filename().u8string())) files.push_back(e.path());
    std::sort(files.begin(), files.end());
    for (const auto& f : files) {
        const std::string stem = f.stem().u8string();
        if (stem.find("crashed") != std::string::npos || in_use(f)) continue;
        std::vector<std::string> lines;
        {
            std::ifstream in(f, std::ios::binary);
            for (std::string l; std::getline(in, l);) if (!l.empty()) lines.push_back(l);
        }
        if (!lines.empty() && lines.back().find(CLOSED) != std::string::npos) continue;
        std::string said, last;
        for (const auto& l : lines) {
            if (l.size() < 9 || l[2] != ':' || l[5] != ':') continue;
            last = l;
            if (const size_t at = l.find("  CRASH   "); at != std::string::npos && at < 14) said = l.substr(at + 10);
        }
        std::error_code ec;
        const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(fs::file_time_type::clock::now() - fs::last_write_time(f, ec)).count();
        if (!said.empty()) said[0] = char(std::toupper(static_cast<unsigned char>(said[0])));
        else if (age > up_ms()) said = "The computer was restarted or lost power while the program was running.";
        else if (last.find("does not answer") != std::string::npos) said = "The program had stopped answering and was forced to quit.";
        else said = "No fault was written down. It was probably forced to quit, or the computer lost power.";
        const fs::path to = dir / fs::u8path(stem + " crashed.txt");
        {
            std::ofstream o(f, std::ios::binary | std::ios::app);
            o << "\n=== This session did not end as it should ===\nWhat went wrong: " << said << "\nLast sign of life: " << last << "\n";
        }
        fs::rename(f, to, ec);
        fs::rename(dir / fs::u8path(stem + ".dmp"), dir / fs::u8path(stem + " crashed.dmp"), ec);
#if defined(__APPLE__)
        // macOS egen rapport har namnen på allt som kördes. Den heter "WL Cue-2027-01-01-225628.ips" efter när det kraschade: ta den första efter att gången började.
        if (const char* home = std::getenv("HOME"); home && !std::getenv("WL_LOG_DIR")) {
            auto digits = [](const std::string& t) { std::string d; for (char c : t) if (c >= '0' && c <= '9' && d.size() < 14) d += c; return d; };
            fs::path report;
            std::string when;
            for (const auto& e : fs::directory_iterator(fs::path(home) / "Library/Logs/DiagnosticReports", ec)) {
                const std::string n = e.path().filename().string();
                if (n.rfind(program + "-", 0) != 0 || e.path().extension() != ".ips") continue;
                const std::string d = digits(n.substr(program.size()));
                if (d.size() == 14 && d >= digits(stem) && (when.empty() || d < when)) { when = d; report = e.path(); }
            }
            if (!report.empty()) fs::copy_file(report, dir / fs::u8path(stem + " crashed.ips"), fs::copy_options::overwrite_existing, ec);
        }
#endif
        last_file = to;
        why_last = stem.substr(0, 10) + " " + stem.substr(11, 2) + ":" + stem.substr(14, 2) + ". " + said;
    }
    for (size_t i = 0; files.size() > KEEP && i < files.size() - KEEP; ++i) {
        std::error_code ec;
        if (in_use(files[i]) && fs::exists(files[i], ec)) continue;
        std::string stem = files[i].stem().u8string();
        for (const char* end : {".txt", " crashed.txt", ".dmp", " crashed.dmp", " crashed.ips"}) fs::remove(dir / fs::u8path(stem + end), ec);
    }
}

}   // namespace

void start(const char* name, const char* version) {
    program = name;
#if defined(__APPLE__)
    // Efter en krasch frågar macOS annars om fönstren ska öppnas igen, och programmet väntar tills någon svarar. Måste göras innan fönstren finns.
    if (CFBundleGetIdentifier(CFBundleGetMainBundle())) {
        CFPreferencesSetAppValue(CFSTR("ApplePersistenceIgnoreState"), kCFBooleanTrue, kCFPreferencesCurrentApplication);
        CFPreferencesAppSynchronize(kCFPreferencesCurrentApplication);
    }
#endif
    try {
#if defined(_WIN32)
        if (const wchar_t* h = _wgetenv(L"USERPROFILE")) home = fs::path(h).u8string();
#else
        if (const char* h = std::getenv("HOME")) home = h;
#endif
        dir = folder();
        if (dir.empty()) return;
        fs::create_directories(dir);
        look_back();
        const std::string stem = time_text("%Y-%m-%d %H.%M.%S");
        bool open = false;
        for (int i = 1; i < 10 && !open; ++i) { file = dir / fs::u8path(stem + (i > 1 ? " " + std::to_string(i) : "") + ".txt"); open = open_file(); }
        if (!open) return;
    } catch (const std::exception& e) { std::cerr << "No log: " << e.what() << "\n"; return; }
    put(program + " " + version + ", started " + time_text("%Y-%m-%d %H:%M:%S") + "\n" + computer() + "\n\n");
    on = true;
    std::snprintf(clock_now, sizeof clock_now, "%s", time_text("%H:%M:%S").c_str());
    std::set_terminate(on_terminate);
    catch_crashes();
    tees[0] = new Tee(std::cerr, "warning");
    tees[1] = new Tee(std::clog, "info");
    std::thread(watch).detach();
    if (!why_last.empty()) info("The session before this one did not end as it should. See " + last_file.filename().u8string());
}

void stop() {
    if (!on.exchange(false)) return;
    for (Tee*& t : tees) if (t) t->undo();      // tas inte bort: en annan tråd kan vara inne i den
    std::lock_guard<std::mutex> lock(mtx);
    const std::string s = time_text("%H:%M:%S") + "  " + CLOSED + "\n";
    raw(s.data(), s.size());
    close_file();
}

void info(const std::string& text) { line("info", text); }
void warn(const std::string& text) { line("warning", text); }
void state(const char* what, const std::string& text) {
    if (!on) return;
    {
        std::lock_guard<std::mutex> lock(mtx);
        std::string& before = states[what];
        if (before == text) return;
        before = text;
    }
    line("info", std::string(what) + ": " + text);
}
void alive() { beat = steady_ms(); }
const std::string& last_time() { return why_last; }
void dismiss() { why_last.clear(); }

void show() {
    std::error_code ec;
    const fs::path& which = !why_last.empty() && fs::exists(last_file, ec) ? last_file : file;
    if (which.empty()) return;
#if defined(_WIN32)
    ShellExecuteW(nullptr, L"open", L"explorer.exe", (L"/select,\"" + which.wstring() + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
#else
    std::string path = which.string(), parent = which.parent_path().string();
#if defined(__APPLE__)
    char open[] = "/usr/bin/open", reveal[] = "-R";
    char* args[] = {open, reveal, path.data(), nullptr};
#else
    char open[] = "/usr/bin/xdg-open";
    char* args[] = {open, parent.data(), nullptr};
#endif
    pid_t child;
    posix_spawn(&child, args[0], nullptr, nullptr, args, environ);
#endif
}

}
