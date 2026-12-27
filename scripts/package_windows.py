#!/usr/bin/env python3
"""Gör fristående program för Windows: kopierar in alla DLL-filer och packar varje program i en egen zip.

Körs i MSYS2 (CLANG64) efter bygget, normalt av .github/workflows/windows.yml:
  python scripts/package_windows.py <byggmapp>
"""
import os, re, shutil, subprocess, sys

import release_texts
from release_texts import VERSION

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.abspath(sys.argv[1])
OUT = os.path.join(BUILD, "paket")
PREFIX = subprocess.run(["cygpath", "-m", os.environ["MINGW_PREFIX"]], check=True, stdout=subprocess.PIPE, text=True).stdout.strip()
APPS = {"WLC Player": "logo.png", "WLC Batch Transcoder": "Batchlogo.png"}
DYNAMIC = ["SDL3.dll"]  # sdl2-compat laddar SDL3 under körning
# MSYS2:s Mesa ritar på processorn. Programmen ska använda grafikkortets egen drivrutin, som följer med Windows.
NEVER = {"opengl32.dll", "libgallium_wgl.dll"}


def imports(path):
    text = subprocess.run(["objdump", "-p", path], check=True, stdout=subprocess.PIPE, text=True, errors="replace").stdout
    return re.findall(r"DLL Name: (\S+)", text)


def collect(start):
    available = {name.lower(): name for name in os.listdir(os.path.join(PREFIX, "bin")) if name.lower() not in NEVER}
    found, todo = {}, [start] + [os.path.join(PREFIX, "bin", name) for name in DYNAMIC if name.lower() in available]
    for path in todo[1:]:
        found[os.path.basename(path)] = path
    while todo:
        for name in imports(todo.pop()):
            real = available.get(name.lower())
            if real and real not in found:  # allt annat följer med Windows
                found[real] = os.path.join(PREFIX, "bin", real)
                todo.append(found[real])
    return found


def owners_of(libraries):
    # pacman vet vilket paket varje fil kommer från.
    unix = subprocess.run(["cygpath", "-u", *libraries], check=True, stdout=subprocess.PIPE, text=True).stdout.split("\n")
    return sorted(set(subprocess.run(["pacman", "-Qoq", *[p for p in unix if p]], check=True, stdout=subprocess.PIPE, text=True).stdout.split()))


def licenses(packages, folder):
    for package in packages:
        name = re.sub(r"^mingw-w64-clang-x86_64-", "", package)
        source = os.path.join(PREFIX, "share", "licenses", name)
        if os.path.isdir(source):
            shutil.copytree(source, os.path.join(folder, name), dirs_exist_ok=True)


def source_links(packages):
    database = subprocess.run(["cygpath", "-m", "/var/lib/pacman/local"], check=True, stdout=subprocess.PIPE, text=True).stdout.strip()
    links = set()
    for package in packages:
        version = subprocess.run(["pacman", "-Q", package], check=True, stdout=subprocess.PIPE, text=True).stdout.split()[1]
        text = open(os.path.join(database, f"{package}-{version}", "desc"), encoding="utf-8").read()
        base = re.search(r"%BASE%\n(.+)", text)[1]
        links.add(f"https://repo.msys2.org/mingw/sources/{base}-{version.replace(':', '~')}.src.tar.zst")
    return links


release_texts.check_version()
shutil.rmtree(OUT, ignore_errors=True)
for app, logo in APPS.items():
    folder = os.path.join(OUT, app)
    os.makedirs(folder)
    exe = os.path.join(folder, app + ".exe")
    shutil.copy(os.path.join(BUILD, app + ".exe"), exe)
    shutil.copy(os.path.join(ROOT, logo), os.path.join(folder, logo))
    libraries = collect(exe)
    for name, path in libraries.items():
        shutil.copy(path, os.path.join(folder, name))
    packages = owners_of(list(libraries.values()))
    licenses(packages, os.path.join(folder, "Licenses"))
    release_texts.write(folder, BUILD, "windows", source_links(packages), "The libraries were built by MSYS2. Some packages share one source package. Build recipes: https://github.com/msys2/MINGW-packages")
    archive = shutil.make_archive(os.path.join(OUT, f"{app.replace(' ', '-')}-{VERSION}-win-x64"), "zip", OUT, app)
    print(f"{os.path.basename(archive)}: {len(libraries)} DLL-filer, {os.path.getsize(archive) / 1e6:.0f} MB")
