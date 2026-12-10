#!/usr/bin/env python3
"""Compare the audible transfers against the vendor mixes without guessing from file names."""

import argparse
import json
import math
import subprocess
from pathlib import Path

import numpy as np

FFMPEG = "ffmpeg"
RATE = 8000


def audio(file):
    cmd = [
        FFMPEG,
        "-hide_banner",
        "-loglevel",
        "error",
        "-i",
        str(file),
        "-map",
        "0:a:0",
        "-ac",
        "1",
        "-ar",
        str(RATE),
        "-f",
        "f32le",
        "-",
    ]
    p = subprocess.run(cmd, capture_output=True, check=True, timeout=55)
    return np.frombuffer(p.stdout, dtype="<f4").astype(np.float64)


def compare(reference, candidate):
    a = audio(reference)
    b = audio(candidate)
    if min(len(a), len(b)) < 2:
        raise ValueError("Both inputs need at least two decoded samples")
    n = 1 << (len(a) + len(b) - 1).bit_length()
    x = np.fft.irfft(np.fft.rfft(a, n) * np.fft.rfft(b, n).conj(), n)
    limit = min(RATE * 4, len(a) - 2, len(b) - 2)
    candidate_lags = np.concatenate((x[n - limit :], x[: limit + 1]))
    shift = int(np.argmax(candidate_lags)) - limit
    skip_a = max(0, shift)
    skip_b = max(0, -shift)
    count = min(len(a) - skip_a, len(b) - skip_b)
    aa = a[skip_a : skip_a + count]
    bb = b[skip_b : skip_b + count]
    aa = aa - aa.mean()
    bb = bb - bb.mean()
    ref = aa @ aa
    playback = bb @ bb
    if min(ref, playback) <= 0:
        raise ValueError("Cannot align a silent or constant signal")
    dot = aa @ bb
    gain = dot / max(playback, 1e-12)
    diff = aa - bb * gain
    return {
        "reference_duration_seconds": round(len(a) / RATE, 3),
        "candidate_duration_seconds": round(len(b) / RATE, 3),
        "offset_seconds": round(shift / RATE, 4),
        "aligned_waveform_correlation": round(
            dot / max(math.sqrt(ref * playback), 1e-12), 5
        ),
        "gain_matched_relative_difference_db": round(
            10 * math.log10(max(diff @ diff, 1e-12) / max(ref, 1e-12)), 2
        ),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("preview", type=Path)
    parser.add_argument("live_master", type=Path)
    args = parser.parse_args()
    print(
        json.dumps(compare(args.preview, args.live_master), indent=2, allow_nan=False)
    )


if __name__ == "__main__":
    main()
