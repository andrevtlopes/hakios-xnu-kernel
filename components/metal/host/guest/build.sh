#!/bin/bash
# Build hm-guest-clear for the visionOS guest (arm64e, ad-hoc signed), as darwin/tools/build-var-capture.sh builds its
# tool. Out: $1 (default build/visionos27/original-path/headless/hm-guest-clear in this tree).
set -euo pipefail
cd "$(dirname "$0")"
ROOT=$(cd ../../../.. && pwd)
OUT=${1:-$ROOT/build/visionos27/original-path/headless/hm-guest-clear}
mkdir -p "$(dirname "$OUT")"
xcrun --sdk xros clang -target arm64e-apple-xros2.0 -O1 -Wall -framework IOSurface -o "$OUT" hm-guest-clear.c
# ad hoc by codesign (flags 0x2): the kernel takes an ad hoc signature for a platform binary (kern_minimac.c), and
# launchd panics on a job of the platform run from a binary that is not one; ldid -S leaves the flags 0
codesign -f -s - "$OUT"
ls -l "$OUT"
