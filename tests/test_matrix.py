#!/usr/bin/env python3
"""Kör alla kombinationer mellan formaten i batch-transcodern och kontrollerar resultatet.

  python3 tests/test_matrix.py <sökväg till wlc-transcode> [arbetsmapp]

Kontrollerar per fil: antal bilder, bildfrekvens, färg (kända fält), alfa och ljudinnehåll.
Kräver ffmpeg/ffprobe i PATH. WLC1/WLC2 läses tillbaka via ProRes 4444.
"""
import array, json, os, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

TOOL = os.path.abspath(sys.argv[1])
WORK = os.path.abspath(sys.argv[2]) if len(sys.argv) > 2 else tempfile.mkdtemp(prefix="wlc_matrix_")
CODECS = {"wlc1": "_wlc1.mov", "wlc2": "_wlc2.wlc",
          "prores4444": "_prores4444.mov", "prores422": "_prores422hq.mov",
          "hap": "_hap.mov", "hapalpha": "_hap_alpha.mov", "h264": "_h264.mp4", "notchlc": "_notchlc.mov",
          "dxv": "_dxv.mov", "dxvalpha": "_dxv_alpha.mov", "dxvhq": "_dxv_hq.mov", "dxvhqalpha": "_dxv_hq_alpha.mov"}
ALPHA = {"wlc1", "wlc2", "prores4444", "hapalpha", "notchlc", "dxvalpha", "dxvhqalpha"}
W, H, N, RATE = 1280, 720, 30, 48000
COLORS = [(235, 20, 20), (20, 200, 40), (30, 40, 220), (128, 128, 128), (240, 240, 240), (200, 160, 30), (16, 16, 16), (20, 180, 190)]
SECONDS = N * 1001 / 30000


def run(*a, **k):
    r = subprocess.run(a, stdout=subprocess.PIPE, stderr=subprocess.PIPE, **k)
    if r.returncode:
        raise RuntimeError((r.stdout.decode(errors="replace") + r.stderr.decode(errors="replace")).strip()[-400:])
    return r.stdout


def convert(codec, src, outdir):
    os.makedirs(outdir, exist_ok=True)
    run(TOOL, codec, outdir, src)
    return os.path.join(outdir, os.path.splitext(os.path.basename(src))[0] + CODECS[codec])


def make_master(path):
    raw = bytearray()
    bar = W // len(COLORS)
    top = b"".join(bytes(c) + b"\xff" for c in COLORS for _ in range(bar))
    low = b"".join(bytes(c) + b"\x80" for c in COLORS for _ in range(bar))
    raw = top * (H // 2) + low * (H // 2)
    run("ffmpeg", "-v", "error", "-y", "-f", "rawvideo", "-pix_fmt", "rgba", "-s", f"{W}x{H}", "-r", "30000/1001", "-i", "-",
        "-f", "lavfi", "-i", f"sine=440:r={RATE}:d={SECONDS}", "-f", "lavfi", "-i", f"sine=1000:r={RATE}:d={SECONDS}",
        "-filter_complex", "[0:v]scale=out_color_matrix=bt709:out_range=tv,format=yuva444p10le,"
        "setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv[v];[1][2]join=2:stereo,asplit[a][b];[b]pan=mono|c0=c0[m]",
        "-map", "[v]", "-map", "[a]", "-map", "[m]", "-c:v", "prores_ks", "-profile:v", "4444", "-c:a", "pcm_s24le",
        path, input=bytes(raw) * N)


def audio(path, track):
    d = run("ffmpeg", "-v", "error", "-i", path, "-map", f"0:a:{track}", "-f", "s16le", "-c:a", "pcm_s16le", "-")
    return array.array("h", d)


def check(codec, path, ref_audio, alpha_in, aac_in, outdir, was_notch):
    doubled = was_notch or codec == "notchlc"  # NotchLC gör mono till stereo
    alpha_tol = 2
    bad = []
    probe = path
    if codec.startswith("wlc") or codec == "notchlc" or codec.startswith("dxv"):  # FFmpeg läser fel matris och alfa i NotchLC, och kan inte göra om YCoCg
        probe = convert("prores4444", path, outdir)
    info = json.loads(run("ffprobe", "-v", "error", "-count_frames", "-show_streams", "-of", "json", probe))["streams"]
    v = [s for s in info if s["codec_type"] == "video"][0]
    a = [s for s in info if s["codec_type"] == "audio"]
    if int(v["nb_read_frames"]) != N: bad.append(f"frames {v['nb_read_frames']}")
    if v["avg_frame_rate"] != "30000/1001": bad.append(f"fps {v['avg_frame_rate']}")
    if v.get("color_space") != "bt709" or v.get("color_primaries") != "bt709" or v.get("color_transfer") != "bt709":
        bad.append("color tags %s/%s/%s" % (v.get("color_space"), v.get("color_primaries"), v.get("color_transfer")))
    if len(a) != 2: bad.append(f"audio tracks {len(a)}")
    elif [s["channels"] for s in a] != ([2, 2] if doubled else [2, 1]): bad.append("audio channels")
    # Färg: mittpixeln i varje fält, sista bilden
    px = run("ffmpeg", "-v", "error", "-i", probe, "-vf", f"select=eq(n\\,{N-1}),scale=in_color_matrix=bt709:flags=accurate_rnd+full_chroma_int",
             "-frames:v", "1", "-f", "rawvideo", "-pix_fmt", "rgba", "-")
    worst = 0
    for row, want_a in ((H // 4, 255), (H * 3 // 4, 128)):
        for i, c in enumerate(COLORS):
            o = (row * W + i * (W // len(COLORS)) + W // len(COLORS) // 2) * 4
            worst = max(worst, *(abs(px[o + k] - c[k]) for k in range(3)))
            if codec in ALPHA and alpha_in and abs(px[o + 3] - want_a) > alpha_tol: bad.append(f"alpha {px[o+3]}!={want_a}")
    if worst > 8: bad.append(f"color error {worst}")
    for t in range(min(2, len(a))):
        got, ref = audio(probe, t), ref_audio[t]
        ch = 2 - t
        if t == 1 and doubled:
            if got[::2] != got[1::2]: bad.append("audio 1 differs between left and right")
            got = got[::2]
        if abs(len(got) - len(ref)) > (3000 if aac_in or codec == "h264" else 0) * ch:
            bad.append(f"audio {t} length {len(got)//ch} vs {len(ref)//ch}")
        n = min(len(got), len(ref))
        if aac_in or codec == "h264":
            lo, hi = n // 5, n * 4 // 5
            err = sum((got[i] - ref[i]) ** 2 for i in range(lo, hi)) / max(1, sum(ref[i] ** 2 for i in range(lo, hi)))
            if err > 0.01: bad.append(f"audio {t} error {err:.3f}")
        elif got[:n] != ref[:n]:
            bad.append(f"audio {t} not bit exact")
    return worst, sorted(set(bad))


def main():
    os.makedirs(WORK, exist_ok=True)
    master = os.path.join(WORK, "master.mov")
    make_master(master)
    ref = [audio(master, 0), audio(master, 1)]
    sources = {c: convert(c, master, os.path.join(WORK, "src")) for c in CODECS}
    failed = 0
    print("%-11s" % "from \\ to" + "".join("%-11s" % c for c in CODECS) + "  (siffra = största färgfel av 255)")

    def row(item):
        s, path = item
        line, notes = "%-11s" % s, []
        for c in CODECS:
            d = os.path.join(WORK, "from_" + s)
            try:
                out = convert(c, path, d)
                worst, bad = check(c, out, ref, s in ALPHA, s == "h264", os.path.join(d, "check"), s == "notchlc")
            except Exception as e:
                worst, bad = -1, [str(e)]
            line += "%-11s" % (("FAIL" if bad else "ok") + f" {worst}")
            if bad: notes.append(f"   {s} -> {c}: " + "; ".join(bad))
        return line, notes

    with ThreadPoolExecutor(3) as pool:  # tre källor åt gången, konverteraren använder själv flera trådar
        for line, notes in pool.map(row, sources.items()):
            failed += len(notes)
            print(line); [print(x) for x in notes]
    total = len(CODECS) ** 2
    print(f"{total-failed}/{total} OK")
    sys.exit(1 if failed else 0)


main()
