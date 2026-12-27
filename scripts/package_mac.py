#!/usr/bin/env python3
"""Gör fristående program för macOS: bygger in alla bibliotek, signerar lokalt och packar varje app i en egen dmg.

  python3 scripts/package_mac.py            # resultatet hamnar i build-release/paket
"""
import json, os, re, shutil, subprocess, sys

import release_texts
from release_texts import VERSION

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build-release")
OUT = os.path.join(BUILD, "paket")
APPS = {"WLC Player": "wlc-player", "WLC Batch Transcoder": "wlc-gui"}


def run(*args):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE, text=True).stdout


def is_system(path):
    return path.startswith(("/usr/lib/", "/System/"))


def references(path):
    own = run("otool", "-D", path).splitlines()[1:]
    return [line.split(" (")[0].strip() for line in run("otool", "-L", path).splitlines()[1:] if line.split(" (")[0].strip() not in own]


def rpaths(path):
    return re.findall(r"cmd LC_RPATH.*?path (.*?) \\(offset", run("otool", "-l", path), re.S)


def resolve(ref, origin):
    folder = os.path.dirname(origin)
    if ref.startswith("@rpath/"):
        places = [os.path.join(r.replace("@loader_path", folder), ref[7:]) for r in rpaths(origin)]
        places += [os.path.join(folder, ref[7:]), os.path.join("/opt/homebrew/lib", ref[7:])]
    else:
        places = [ref.replace("@loader_path", folder)]
    for place in places:
        if os.path.exists(place):
            return os.path.realpath(place)
    sys.exit(f"Hittar inte {ref}, som behövs av {origin}")


def copy_license(library, folder):
    # /opt/homebrew/Cellar/<namn>/<version>/lib/...
    parts = library.split("/Cellar/")
    if len(parts) != 2:
        return
    name, version = parts[1].split("/")[:2]
    top = os.path.join(parts[0], "Cellar", name, version)
    for file in os.listdir(top):
        if re.match(r"(LICEN[SC]E|COPYING|NOTICE|COPYRIGHT)", file, re.I) and os.path.isfile(os.path.join(top, file)):
            os.makedirs(os.path.join(folder, name), exist_ok=True)
            shutil.copy(os.path.join(top, file), os.path.join(folder, name, file))


def source_links(libraries):
    formulas = sorted({path.split("/Cellar/")[1].split("/")[0] for path in libraries if "/Cellar/" in path})
    links = set()
    for formula in json.loads(run("brew", "info", "--json=v2", "--formula", *formulas))["formulae"]:
        installed = formula["installed"][0]["version"].split("_")[0]
        if formula["versions"]["stable"] != installed:
            sys.exit(f"{formula['name']} {installed} är inte Homebrews senaste version, så länken till källkoden stämmer inte. Kör brew upgrade.")
        source = formula["urls"]["stable"]
        commit = f" (commit {source['revision']})" if source.get("revision") else ""
        links.add(f"{formula['name']} {installed}\n  {source['url']}{commit}")
    return links


def bundle(app_name):
    app = os.path.join(OUT, app_name + ".app")
    shutil.copytree(os.path.join(BUILD, app_name + ".app"), app, symlinks=True)
    main = os.path.join(app, "Contents", "MacOS", app_name)
    frameworks = os.path.join(app, "Contents", "Frameworks")
    licenses = os.path.join(app, "Contents", "Resources", "Licenses")
    os.makedirs(frameworks)
    copied = {}  # verklig fil -> namn i appen

    def add(source, name):
        if source not in copied:
            copied[source] = name
            target = os.path.join(frameworks, name)
            shutil.copy(source, target)
            os.chmod(target, 0o755)
            copy_license(source, licenses)
            fix(target, source)
        return copied[source]

    def fix(target, origin):
        for ref in references(origin):
            if is_system(ref):
                continue
            name = add(resolve(ref, origin), os.path.basename(ref))
            run("install_name_tool", "-change", ref, "@executable_path/../Frameworks/" + name, target)
        if target != main:
            run("install_name_tool", "-id", "@executable_path/../Frameworks/" + os.path.basename(target), target)

    fix(main, main)
    if any(name.startswith("libSDL2") for name in copied.values()):  # sdl2-compat laddar SDL3 under körning
        sdl3 = "/opt/homebrew/opt/sdl3/lib/libSDL3.dylib"
        if os.path.exists(sdl3):
            add(os.path.realpath(sdl3), "libSDL3.dylib")
    for name in copied.values():
        run("codesign", "--force", "--sign", "-", os.path.join(frameworks, name))
    run("codesign", "--force", "--deep", "--sign", "-", app)
    run("codesign", "--verify", "--deep", "--strict", app)
    disk = os.path.join(OUT, app_name + " disk")
    os.makedirs(disk)
    run("ditto", app, os.path.join(disk, app_name + ".app"))
    os.symlink("/Applications", os.path.join(disk, "Applications"))
    release_texts.write(os.path.join(disk, "Licences and source"), BUILD, "mac", source_links(copied), "The libraries were built by Homebrew. Build recipes: https://github.com/Homebrew/homebrew-core")
    archive = os.path.join(OUT, f"{app_name.replace(' ', '-')}-{VERSION}-mac-arm64.dmg")
    run("hdiutil", "create", "-quiet", "-volname", app_name, "-srcfolder", disk, "-format", "UDZO", "-ov", archive)
    print(f"{archive}: {len(copied)} bibliotek, {os.path.getsize(archive) / 1e6:.0f} MB")


release_texts.check_version()
shutil.rmtree(OUT, ignore_errors=True)
os.makedirs(OUT)
run("cmake", "-S", ROOT, "-B", BUILD, "-DWLC_PORTABLE=ON")
run("cmake", "--build", BUILD, "-j", "8", "--target", *APPS.values())
for app_name in APPS:
    bundle(app_name)
