#!/usr/bin/env python3
"""Kontrollerar att ljudet loopar utan skarv: varje varv ska vara identiskt med originalet, sampel för sampel.

  python3 tests/test_loop_audio.py <byggmapp>
"""
import array, os, subprocess, sys, tempfile

BUILD = os.path.abspath(sys.argv[1])
LAPS, RATE, LENGTH = 20, 48000, 31 * 1001 / 30000  # ett varv är inte ett helt antal samplingar


def render(path, seconds, lap=None):
    args = [os.path.join(BUILD, "player-audio-test"), path, "0", repr(seconds), "255"] + ([repr(lap)] if lap else [])
    return array.array("f", subprocess.run(args, stdout=subprocess.PIPE, check=True).stdout)


failed = 0
with tempfile.TemporaryDirectory() as work:
    src = os.path.join(work, "src.mov")
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=s=320x180:r=30000/1001", "-f", "lavfi", "-i", f"sine=440:r={RATE}:d=2",
                    "-frames:v", "31", "-c:v", "prores_ks", "-c:a", "pcm_s24le", src], check=True)
    files = {"prores422": src}
    for codec, name in (("wlc1", "src_wlc1.mov"), ("wlc2", "src_wlc2.wlc"), ("hap", "src_hap.mov"), ("h264", "src_h264.mp4")):
        subprocess.run([os.path.join(BUILD, "wlc-transcode"), codec, work, src], check=True, stdout=subprocess.DEVNULL)
        files[codec] = os.path.join(work, name)
    ref = render(src, LENGTH + 0.01)
    for codec, path in files.items():
        out, worst = render(path, LENGTH * LAPS, LENGTH), 0.0
        for k in range(LAPS):
            a, b = round(k * LENGTH * RATE), min(round((k + 1) * LENGTH * RATE), len(out) // 2)
            worst = max(worst, max(abs(out[i * 2] - ref[(i - a) * 2]) for i in range(a, b)))
        ok = worst <= (0.01 if codec == "h264" else 0.0)  # AAC är inte förlustfritt
        failed += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {codec}: {LAPS} varv, största avvikelse {worst:.6f}")
sys.exit(1 if failed else 0)
