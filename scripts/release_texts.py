"""Texterna som ska följa med varje nedladdning (GPL): LICENSE.txt, THIRD-PARTY.txt och SOURCE.txt."""
import glob, json, os, re, shutil, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VERSION = re.search(r"project\(WidelaneCodec VERSION ([\d.]+)", open(os.path.join(ROOT, "CMakeLists.txt"), encoding="utf-8").read())[1]


def check_version():
    on_site = json.load(open(os.path.join(ROOT, "website", "info.json"), encoding="utf-8"))["versions"][0]["version"]
    if on_site != VERSION:
        sys.exit(f"CMakeLists.txt har version {VERSION} men website/info.json har {on_site}. De måste vara lika.")


def third_party(build):
    """Licenser för koden som är inbyggd i programmen."""
    deps = os.path.join(build, "_deps")
    parts = ["WLC Player and WLC Batch Transcoder use these libraries, built into the programs.\n"]
    for name, folder in {"bc7enc": "bc7enc-src", "imgui": "imgui-src", "lz4": "lz4-src/lib", "JSON for Modern C++": "json-src"}.items():
        found = glob.glob(os.path.join(deps, folder, "LICENSE*"))
        if not found:
            sys.exit(f"Licensen för {name} saknas i {folder}")
        parts.append(f"==================== {name} ====================\n" + open(found[0], encoding="utf-8", errors="replace").read())
    return "\n".join(parts)


def write(folder, build, system, links, builder):
    """system: windows eller mac. links: källkoden till exakt de biblioteksversioner som ligger i paketet."""
    os.makedirs(folder, exist_ok=True)
    shutil.copy(os.path.join(ROOT, "companion-module", "LICENSE"), os.path.join(folder, "LICENSE.txt"))  # GPL 3
    source = (f"WLC Player and WLC Batch Transcoder {VERSION}\nCopyright (C) 2026 Widelane\n\n"
              "These programs are free software under the GNU General Public License,\n"
              "version 3 or later. There is no warranty. See LICENSE.txt.\n\n"
              "Source code for exactly this version, with build instructions:\n"
              f"https://github.com/babyrave95-byte/widelane-codec-source/tree/{system}-{VERSION}\n\n"
              "The programs include FFmpeg, x264, x265 and other libraries. Their licences\n"
              + ("are in the Licenses folder" if system == "windows" else "are in the Licenses folder inside each app (Contents/Resources/Licenses)") + " and in THIRD-PARTY.txt.\n"
              "Source code for the exact library versions in this package:\n\n"
              + "\n".join(sorted(links)) + f"\n\n{builder}\n")
    for name, text in {"SOURCE.txt": source, "THIRD-PARTY.txt": third_party(build)}.items():
        with open(os.path.join(folder, name), "w", encoding="utf-8", newline="\r\n" if system == "windows" else "\n") as f:
            f.write(text)
