# SPDX-License-Identifier: GPL-2.0-or-later
# Audio Transition Fix - OBS Studio plugin
# Copyright (C) 2026 Gabriele C.
"""Looks for gaps and clicks in recordings of a steady 440 Hz tone that was
hidden and shown: check_flac.py <file>...   (needs ffmpeg)

A gap is a silence shorter than an audio block (the pauses between a hide and
a show are longer). A click is a sample that a sine wave cannot have there:
x[n+1] - 2 cos(w) x[n] + x[n-1] is 0 for a tone, and it is as large as the
step where the level changes at once. It is given relative to the level."""

import array
import math
import subprocess
import sys

RATE = 48000
K = 2 * math.cos(2 * math.pi * 440 / RATE)


def check(path):
    raw = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-map", "0:a:0", "-ac", "1", "-ar", str(RATE),
                          "-f", "f32le", "-"], capture_output=True, check=True).stdout
    x = array.array("f", raw)
    level = max(abs(v) for v in x[:RATE // 2])
    gaps, silences, run, longest = 0, 0, 0, 0
    for v in x:
        if abs(v) < 1e-5:
            run += 1
            continue
        if 24 <= run <= 1100:
            gaps += 1
            longest = max(longest, run)
        elif run > 1100:
            silences += 1
        run = 0
    clicks = [abs(x[n + 1] - K * x[n] + x[n - 1]) / level for n in range(1, len(x) - 1)]
    print(f"{path.replace(chr(92), '/').rsplit('/', 1)[-1]:20} {len(x) / RATE:6.1f} s, pauses {silences:3}, gaps {gaps:3} "
          f"(longest {longest * 1000 / RATE:4.1f} ms), peak {max(abs(v) for v in x) / level:.3f}, "
          f"largest click {max(clicks):.3f}, clicks over 0.25: {sum(c > 0.25 for c in clicks)}")


for name in sys.argv[1:]:
    check(name)
