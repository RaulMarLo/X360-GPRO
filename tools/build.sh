#!/bin/bash
# Builds wheelprobe.xex on Linux, the way hidforge360 is built.
# usage: tools/build.sh [output dir]
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
OUT=$(mkdir -p "${1:-$REPO/dist}" && cd "${1:-$REPO/dist}" && pwd)
XF=$REPO/.xenon-forge
XF_COMMIT=f369053666c0d56176c8fdefd7d87f3dcc168c63   # the commit hidforge360's console-tested builds used

echo "== simulated wheel test"
g++ -std=c++17 -g -fsanitize=undefined -DWP_HOST_TEST -I "$REPO/tests" -I "$REPO/plugin" \
	"$REPO/tests/probe_test.cpp" "$REPO/plugin/probe.cpp" "$REPO/plugin/motor.cpp" -o "$OUT/.probe_test"
"$OUT/.probe_test"
g++ -std=c++17 -g -fsanitize=undefined -DWP_HOST_TEST -I "$REPO/tests" -I "$REPO/plugin" \
	"$REPO/tests/motor_test.cpp" "$REPO/plugin/probe.cpp" "$REPO/plugin/motor.cpp" -o "$OUT/.probe_test"
"$OUT/.probe_test"
rm -f "$OUT/.probe_test"

if [ ! -d "$XF/.git" ]; then
	mkdir -p "$XF"
	git -C "$XF" init --quiet
	git -C "$XF" remote add origin https://github.com/landaire/xenon-forge.git
fi
git -C "$XF" fetch --quiet --depth 1 origin "$XF_COMMIT"
git -C "$XF" checkout --quiet --force FETCH_HEAD

TARGET=$XF/src/examples/wheelprobe
rm -rf "$TARGET"
cp -r "$REPO/plugin" "$TARGET"
echo "== build"
(cd "$XF" && bin/buck2 build -m release -m ppc64-ilp32 //src/examples/wheelprobe:wheelprobe --show-output) | tee "$OUT/.build"
line=$(grep -E '^xbox360//src/examples/wheelprobe:wheelprobe ' "$OUT/.build" | tail -1)
rm -f "$OUT/.build"
xex=$XF/${line#* }
[ -n "$line" ] && [ -f "$xex" ] || { echo "no wheelprobe.xex in the build output"; exit 1; }

echo "== audit"
OBJ=$(ls "$XF"/buck-out/v2/art/toolchains/*/__ppc64-prebuilt-linux-x86_64__/*/bin/llvm-objdump | head -1)
"$OBJ" -d --no-show-raw-insn "$(dirname "$xex")/image" > "$OUT/motortest.dis"
bash "$REPO/tools/audit.sh" "$OUT/motortest.dis"

cp -L "$xex" "$OUT/motortest.xex"
(cd "$OUT" && sha1sum motortest.xex | tee SHA1SUMS)
