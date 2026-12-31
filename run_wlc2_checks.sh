#!/bin/sh
# Bygger allt och kör alla automatiska tester.
set -eu
cd "$(dirname "$0")"
cmake -S . -B build-fixed
cmake --build build-fixed -j 8
ctest --test-dir build-fixed/wlc2_core_work --output-on-failure
build-fixed/wlc1-test
build-fixed/watch-folder-test
build-fixed/wlc1-gpu-test
python3 tests/test_matrix.py build-fixed/wlc-transcode
python3 tests/test_loop_audio.py build-fixed
python3 tests/test_full_range.py build-fixed/wlc-transcode
python3 tests/check_notchlc.py build-fixed
python3 tests/check_dxv.py build-fixed
# Läsning av filer från Notchs egen kodare testas bara om det ligger en sådan fil i projektmappen (videor sparas inte i git).
for f in *.mov; do
    [ -f "$f" ] && ffprobe -v error -show_entries stream=codec_name "$f" | grep -q notchlc && build-fixed/notchlc-test "$f"
done
printf '\nKlart. Starta apparna med:\n  open "build-fixed/WLC Player.app"\n  open "build-fixed/WLC Batch Transcoder.app"\n'
