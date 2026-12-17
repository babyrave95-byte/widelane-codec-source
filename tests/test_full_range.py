#!/usr/bin/env python3
"""Källor med fullt ljusomfång ska räknas om till videoomfång i ProRes, inte bara kopieras.

  python3 tests/test_full_range.py <wlc-transcode>
"""
import array, os, subprocess, sys, tempfile

TOOL, failed = os.path.abspath(sys.argv[1]), 0
with tempfile.TemporaryDirectory() as work:
    for pix in ("yuv444p12le", "yuva444p10le", "yuv422p10le", "yuv420p"):
        depth = 12 if "12" in pix else 10 if "10" in pix else 8
        code = round(0.7 * (2 ** depth - 1))
        src = os.path.join(work, pix + ".mkv")
        subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", f"color=s=320x240:r=25:d=0.2,format={pix},setparams=range=pc:colorspace=bt709,geq=lum={code}:cb={2 ** (depth - 1)}:cr={2 ** (depth - 1)}" + (f":a={2 ** depth - 1}" if "a4" in pix else ""),
                        "-c:v", "ffv1", "-color_range", "pc", "-colorspace", "bt709", src], check=True)
        for codec, name in (("prores4444", "_prores4444.mov"), ("prores422", "_prores422hq.mov")):
            subprocess.run([TOOL, codec, work, src], check=True, stdout=subprocess.DEVNULL)
            raw = subprocess.run(["ffmpeg", "-v", "error", "-i", os.path.join(work, pix + name), "-frames:v", "1", "-f", "rawvideo", "-pix_fmt", "yuv444p12le", "-"],
                                 stdout=subprocess.PIPE, check=True).stdout
            got = sum(array.array("H", raw[:320 * 240 * 2])) / (320 * 240)
            want = 256 + code / (2 ** depth - 1) * 3504
            ok = abs(got - want) < 6
            failed += not ok
            print(f"{'ok  ' if ok else 'FAIL'} full range {pix} -> {codec}: {got:.1f}, expected {want:.1f}")
sys.exit(1 if failed else 0)
