#!/bin/sh
# Host-side tests for the Spectra 6 waveform-table decode and safety gate
# (src/s6_lut.c). Pure C, no ESP-IDF sources needed.
set -eu

OUT="$(mktemp -t tesserae-s6lut.XXXXXX)"
cc -std=c11 -Wall -Wextra -Werror \
   -I src \
   test/test_s6_lut.c \
   src/s6_lut.c \
   -o "$OUT"
"$OUT"
rc=$?
rm -f "$OUT"
exit $rc
