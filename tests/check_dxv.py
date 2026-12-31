#!/usr/bin/env python3
"""Kontrollerar DXV3-kodaren: FFmpeg ska kunna läsa varje bild utan fel och bilden ska likna källan.

  python3 tests/check_dxv.py <byggmapp>
"""
import json, os, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

TOOL = os.path.join(os.path.abspath(sys.argv[1]), "wlc-transcode")
if os.name == "nt": TOOL += ".exe"
WORK = tempfile.mkdtemp(prefix="wlc_dxv_")
KINDS = {"dxv": ("_dxv.mov", b"1TXD"), "dxvalpha": ("_dxv_alpha.mov", b"5TXD"),
         "dxvhq": ("_dxv_hq.mov", b"6GCY"), "dxvhqalpha": ("_dxv_hq_alpha.mov", b"01GY")}
# namn, ffmpeg-källa, storlek, lägsta PSNR för färg (normal, hög) och alfa
# Halverad färg ger 25 dB på de skarpa färgkanterna i "rorelse", oavsett kodare.
CASES = [("rorelse", "testsrc2=s={s}:r=25:d=0.4,format=rgba", "1280x720", 30, 25, 0),
         ("toning", "gradients=s={s}:r=25:d=0.4:c0=0x102040:c1=0xE0C0A0:nb_colors=2:seed=1,format=rgba", "1920x1080", 44, 48, 0),
         ("alfa", "gradients=s={s}:r=25:d=0.4:c0=0x103050:c1=0xD0B090:nb_colors=2:seed=2,format=rgba,geq=r='r(X,Y)':g='g(X,Y)':b='b(X,Y)':a='mod(X*2+N*8,256)'", "640x360", 34, 34, 34),
         ("brus", "color=c=gray:s={s}:r=25:d=0.4,format=rgba,noise=alls=100:allf=t", "1920x1080", 10, 10, 0),
         ("svart", "color=c=black:s={s}:r=25:d=0.4,format=rgba", "3840x2160", 60, 60, 0),
         ("540", "gradients=s={s}:r=25:d=0.4:c0=0x2040C0:c1=0xE02010:nb_colors=2:seed=3,format=rgba", "960x540", 40, 44, 0),
         ("udda", "gradients=s={s}:r=25:d=0.4:c0=0x102040:c1=0xE0C0A0:nb_colors=2:seed=4,format=rgba", "1001x563", 40, 40, 0),
         ("liten", "gradients=s={s}:r=25:d=0.4:c0=0x102040:c1=0xE0C0A0:nb_colors=2:seed=5,format=rgba", "38x22", 25, 25, 0)]


def run(*a):
    r = subprocess.run(a, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if r.returncode: raise RuntimeError((r.stdout + r.stderr).decode(errors="replace").strip()[-300:])
    return r.stderr.decode(errors="replace"), r.stdout


def case(c):
    name, src, size, normal, high, alpha = c
    lines = []
    master = os.path.join(WORK, name + ".mov")
    run("ffmpeg", "-v", "error", "-y", "-f", "lavfi", "-i", src.format(s=size), "-c:v", "png", master)
    for kind, (suffix, tag) in KINDS.items():
        bad = []
        out = os.path.join(WORK, name + suffix)
        try:
            run(TOOL, kind, WORK, master)
            err, _ = run("ffmpeg", "-v", "error", "-i", out, "-f", "null", "-")
            if err: bad.append("FFmpeg: " + err.strip()[:200])
            v = json.loads(run("ffprobe", "-v", "error", "-count_frames", "-show_streams", "-of", "json", out)[1])["streams"][0]
            if (v["codec_name"], v["codec_tag_string"], v["nb_read_frames"], f"{v['width']}x{v['height']}") != ("dxv", "DXD3", "10", size):
                bad.append("fel uppgifter i filen")
            if open(out, "rb").read().find(tag + b"\x04\0\0\0") < 0: bad.append("fel texturformat")
            # Läs tillbaka med WLC och jämför färgen över svart, och alfan för sig.
            run(TOOL, "prores4444", os.path.join(WORK, "back"), out)
            back = os.path.join(WORK, "back", name + suffix[:-4] + "_prores4444.mov")
            has_alpha = kind.endswith("alpha")
            pre = "premultiply=inplace=1," if has_alpha else ""
            m = "scale=in_color_matrix=%s:flags=accurate_rnd+full_chroma_int," % ("bt709" if int(size.split("x")[1]) > 576 else "smpte170m")
            graph = f"[0:v]format=gbrap,{pre}format=gbrp[a];[1:v]{m}format=gbrap,{pre}format=gbrp[b];[a][b]psnr"
            psnr = lambda g: float(re.search(r"average:(inf|[\d.]+)", run("ffmpeg", "-i", master, "-i", back, "-lavfi", g, "-f", "null", "-")[0])[1])
            color = psnr(graph)
            if color < (high if "hq" in kind else normal): bad.append("färg för dålig")
            text = f"{color:.1f} dB"
            if has_alpha and alpha:
                got = psnr("[0:v]alphaextract[a];[1:v]alphaextract,format=gray[b];[a][b]psnr")
                if got < alpha: bad.append("alfa för dålig")
                text += f", alfa {got:.1f} dB"
        except Exception as e:
            bad.append(str(e)); text = "-"
        lines.append((f"{'FEL ' if bad else 'ok  '} {name:8} {size:10} {kind:11} {text}  " + "; ".join(bad), bool(bad)))
    return lines


os.makedirs(os.path.join(WORK, "back"))
with ThreadPoolExecutor(3) as pool:
    results = [x for part in pool.map(case, CASES) for x in part]
for line, _ in results: print(line)
failed = any(b for _, b in results)
print("DXV FAIL" if failed else "DXV PASS")
sys.exit(failed)
