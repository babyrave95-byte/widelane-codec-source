#!/usr/bin/env python3
"""Kontrollerar NotchLC-kodaren: kända färger, alfa, mått, bildfrekvens och ljud, lästa med FFmpegs avkodare.

  python3 tests/check_notchlc.py <byggmapp>
"""
import array, json, os, subprocess, sys, tempfile

BUILD = os.path.abspath(sys.argv[1])
COLORS = [(235, 20, 20), (20, 200, 40), (30, 40, 220), (128, 128, 128), (240, 240, 240), (200, 160, 30), (0, 0, 0), (255, 255, 255)]
N, bad = 12, []


def run(*a, **k):
    r = subprocess.run(a, stdout=subprocess.PIPE, stderr=subprocess.PIPE, **k)
    if r.returncode:
        sys.exit((r.stdout + r.stderr).decode(errors="replace")[-600:])
    return r.stdout


def center(raw, w, h, size, i, row, unpack):
    x, y = int((i + 0.5) * (w // 8)), int(h * (0.25 + 0.5 * row))
    return unpack(raw, (y * w + x) * size)


print(run(os.path.join(BUILD, "notchlc-test"), "sizes").decode().strip())
with tempfile.TemporaryDirectory() as d:
    for w, h, rate, matrix in ((1920, 1080, "25", "bt709"), (1918, 1078, "30000/1001", "rgb"), (720, 576, "50", "bt709")):
        line = lambda a: b"".join(bytes(COLORS[min(7, x // (w // 8))]) + bytes([a]) for x in range(w))
        pic = line(255) * (h // 2) + line(128) * (h - h // 2)
        src = os.path.join(d, f"bars{w}.mov")
        codec = ["-c:v", "png"] if matrix == "rgb" else ["-vf", "scale=out_color_matrix=bt709:out_range=tv,format=yuva444p10le", "-c:v", "prores_ks",
                 "-profile:v", "4444", "-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709", "-color_range", "tv"]
        run("ffmpeg", "-v", "error", "-y", "-f", "rawvideo", "-pix_fmt", "rgba", "-s", f"{w}x{h}", "-r", rate, "-i", "-", "-f", "lavfi", "-i",
            "sine=440:r=48000:d=0.2", *codec, "-c:a", "pcm_s24le", src, input=pic * N)
        run(os.path.join(BUILD, "wlc-transcode"), "notchlc", d, src)
        out = os.path.join(d, f"bars{w}_notchlc.mov")
        v = json.loads(run("ffprobe", "-v", "error", "-show_streams", "-of", "json", out))["streams"][0]
        if (v["codec_name"], v["width"], v["height"], v["r_frame_rate"], v["nb_frames"]) != ("notchlc", w, h, rate if "/" in rate else rate + "/1", str(N)):
            bad.append(f"{w}: filhuvudet {v['codec_name']} {v['width']}x{v['height']} {v['r_frame_rate']} {v['nb_frames']}")
        sound = [run("ffmpeg", "-v", "error", "-i", f, "-map", "0:a", "-ac", "1", "-f", "s16le", "-") for f in (src, out)]
        if sound[0] != sound[1]:
            bad.append(f"{w}: ljudet är inte exakt")
        rgb = run("ffmpeg", "-v", "error", "-i", out, "-frames:v", "1", "-vf",
                  "setparams=colorspace=smpte170m:range=pc,scale=in_color_matrix=bt601:in_range=pc:flags=accurate_rnd+full_chroma_int,format=rgb24", "-f", "rawvideo", "-")
        worst = 0
        for i, want in enumerate(COLORS):
            for row in (0, 1):
                got = center(rgb, w, h, 3, i, row, lambda b, at: tuple(b[at:at + 3]))
                worst = max(worst, max(abs(a - b) for a, b in zip(got, want)))
        # FFmpegs alfa är fel för halvgenomskinliga block, så alfan läses med vår avkodare.
        planes = run(os.path.join(BUILD, "notchlc-test"), out, "0")
        alpha = planes[w * h * 6:]
        a = [center(alpha, w, h, 2, i, row, lambda b, at: int.from_bytes(b[at:at + 2], "little") / 4095 * 255) for i in range(8) for row in (0, 1)]
        alpha_error = max(max(abs(x - 255) for x in a[::2]), max(abs(x - 128) for x in a[1::2]))
        print(f"{w}x{h} {rate} {matrix}: största färgfel {worst} av 255, alfafel {alpha_error:.1f}")
        if worst > 2 or alpha_error > 1.5:
            bad.append(f"{w}: färg eller alfa utanför gränsen")
    # disguise spelar bara okomprimerat ljud i 16 bitar stereo, 44,1 eller 48 kHz. Fler kanaler behålls.
    for name, codec, rate, channels, want in (("pcm24", "pcm_s24le", 48000, 2, (48000, 2)), ("cd", "pcm_s16le", 44100, 2, (44100, 2)), ("aac", "aac", 48000, 2, (48000, 2)),
                                              ("hog", "pcm_s24le", 96000, 2, (48000, 2)), ("mono", "pcm_s24le", 48000, 1, (48000, 2)), ("atta", "pcm_s24le", 48000, 8, (48000, 8))):
        src = os.path.join(d, name + ".mov")
        run("ffmpeg", "-v", "error", "-y", "-f", "lavfi", "-i", "color=red:s=64x64:r=25:d=1", "-f", "lavfi", "-i", f"sine=440:r={rate}:d=1", "-c:v", "prores_ks",
            "-ac", str(channels), "-c:a", codec, src)
        said = run(os.path.join(BUILD, "wlc-transcode"), "notchlc", d, src).decode()
        out = os.path.join(d, name + "_notchlc.mov")
        a = json.loads(run("ffprobe", "-v", "error", "-select_streams", "a", "-show_streams", "-of", "json", out))["streams"][0]
        got = (int(a["sample_rate"]), a["channels"])
        level = [max(abs(x) for x in array.array("h", run("ffmpeg", "-v", "error", "-i", f, "-map", "0:a", "-f", "s16le", "-"))) for f in (src, out)]
        print(f"ljud {name}: {a['codec_tag_string']} {got[0]} Hz {got[1]} kanaler, toppnivå {level[0]} blev {level[1]}")
        if a["codec_tag_string"] != ("sowt" if channels == 2 or channels == 1 else "lpcm") or got != want or abs(level[0] - level[1]) > level[0] * 0.02 or abs(float(a["duration"]) - 1) > 0.05 or ("channels" in said) != (channels > 2):
            bad.append(f"ljud {name}")
print("FAIL: " + "; ".join(bad) if bad else "PASS")
sys.exit(bool(bad))
