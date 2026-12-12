#!/bin/sh
# Build the simulator, run the scripted walk, write shots/*.png and the clickable prototype.html. Usage: sim/run.sh [build dir]
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$HERE/..
BUILD=${1:-$HERE/build}
cmake -S "$HERE" -B "$BUILD" -G Ninja >/dev/null
ninja -C "$BUILD" >/dev/null
rm -rf "$BUILD/card" "$BUILD/shots"
mkdir -p "$BUILD/card" "$BUILD/shots"
python3 -I "$HERE/make_card.py" "$BUILD/card"
"$BUILD/sim" "$ROOT/components/platform/fonts" "$BUILD/card" "$BUILD/shots"
python3 - "$BUILD/shots" <<'PY'
import pathlib, sys
from PIL import Image
for f in pathlib.Path(sys.argv[1]).glob("*.pgm"):
    Image.open(f).save(f.with_suffix(".png"))
    f.unlink()
PY
python3 -I "$HERE/make_flow.py" "$BUILD/shots" "$BUILD/prototype.html"
