// Mappbevakningen: rätt filer, en gång var, och aldrig de egna.
#include "watch_folder.h"

#include <algorithm>
#include <cstdio>
#include <fstream>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

static int failures = 0;
static WatchScanner::Clock::time_point now{};

static void write(const fs::path& p, const std::string& text = "x", std::chrono::seconds age = 60s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary | std::ios::trunc) << text;
    fs::last_write_time(p, fs::file_time_type::clock::now() - age);
}

// "källa>resultat" för varje fil, med vägar från testmappen
static std::string scan(WatchScanner& s, const fs::path& base, std::chrono::seconds later = 0s) {
    now += later;
    std::vector<std::string> rows;
    for (const auto& f : s.scan(now))
        rows.push_back(fs::path(f.input).lexically_relative(base).generic_string() + ">" + fs::path(f.output).lexically_relative(base).generic_string());
    std::sort(rows.begin(), rows.end());
    std::string all;
    for (const auto& r : rows) all += (all.empty() ? "" : " ") + r;
    return all;
}

static void expect(const char* what, const std::string& got, const std::string& want) {
    if (got == want) return;
    std::printf("FAIL %s\n  got:  %s\n  want: %s\n", what, got.c_str(), want.c_str());
    ++failures;
}

int main() {
    const fs::path base = fs::temp_directory_path() / ("wlc-watch-" + std::to_string(std::chrono::system_clock::now().time_since_epoch().count()));
    const fs::path in = base / "in", out = base / "out";
    fs::create_directories(in);
    fs::create_directories(out);
    {
        WatchScanner s({in.string(), "", TargetCodec::WLC1});
        write(in / "Åska.mov");
        write(in / "text.txt");
        write(in / "._b.mov");
        write(in / ".dold/c.mov");
        write(in / "tom.mov", "");
        expect("the first look only notes the files", scan(s, base), "");
        write(in / "Åska.mov", "xx");
        expect("a file that grows is still being copied", scan(s, base, 5s), "");
        expect("not yet", scan(s, base, 4s), "");
        expect("ready", scan(s, base, 1s), "in/Åska.mov>in/Åska_wlc1.mov");
        expect("only once", scan(s, base, 60s), "");
        write(in / "Åska_wlc1.mov", "klar", 0s);
        scan(s, base);
        expect("never our own file", scan(s, base, 60s), "");
        write(in / "Åska.mov", "ny version", -5s);
        scan(s, base);
        expect("a replaced file is converted again", scan(s, base, 6s), "in/Åska.mov>in/Åska_wlc1.mov");
        fs::remove(in / "Åska.mov");
        scan(s, base);
        expect("our file is left alone without its source too", scan(s, base, 60s), "");
        expect("and that is said", s.status().find("1 skipped") != std::string::npos ? "" : s.status(), "");
    }
    fs::remove_all(in);
    write(in / "klar.mov");
    write(out / "klar_wlc2.wlc", "x", 0s);
    write(in / "a/klipp.mov");
    write(in / "b/klipp.mov");
    write(in / "tva.mov");
    write(in / "tva.mp4");
    write(in / "leverans_h264.mp4");
    {
        WatchScanner s({in.string(), out.string(), TargetCodec::WLC2});
        scan(s, base);
        expect("own output folder", scan(s, base, 6s),
               "in/a/klipp.mov>out/a/klipp_wlc2.wlc in/b/klipp.mov>out/b/klipp_wlc2.wlc in/leverans_h264.mp4>out/leverans_h264_wlc2.wlc "
               "in/tva.mov>out/tva_mov_wlc2.wlc in/tva.mp4>out/tva_mp4_wlc2.wlc");
        expect("already converted", s.status().find("1 already converted") != std::string::npos ? "" : s.status(), "");
        fs::rename(in, base / "borta");
        expect("folder gone", scan(s, base, 6s), "");
        expect("and that is said", s.status().find("cannot be found") != std::string::npos ? "" : s.status(), "");
        fs::rename(base / "borta", in);
        scan(s, base);
        expect("back again, nothing is done twice", scan(s, base, 6s), "");
    }
    fs::remove_all(in);
    write(in / "ny.mov");
    write(in / "klart/gammal_wlc1.mov");
    {
        WatchScanner s({in.string(), (in / "klart").string(), TargetCodec::HAP});
        scan(s, base);
        expect("output folder inside the watch folder", scan(s, base, 6s), "in/ny.mov>in/klart/ny_hap.mov");
    }
    fs::remove_all(base);
    std::puts(failures ? "watch-folder-test FAILED" : "watch-folder-test OK");
    return failures ? 1 : 0;
}
