#!/usr/bin/env python3
"""Build Ardour sessions from synchronized Live master and track renders."""

import argparse
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from collections import Counter
from pathlib import Path

import arrangement as arr
import numpy as np


def map_wave(path):
    """Read a 32-bit float, 44.1 kHz stereo render without copying its samples."""
    with path.open("rb") as read:
        magic, _, form = struct.unpack("<4sI4s", read.read(12))
        if magic != b"RIFF" or form != b"WAVE":
            raise ValueError(f"{path.name} is not a RIFF WAV")
        fmt = None
        data = None
        while header := read.read(8):
            tag, length = struct.unpack("<4sI", header)
            start = read.tell()
            if tag == b"fmt ":
                fmt = read.read(length)
            elif tag == b"data":
                data = (start, length)
            if fmt is not None and data is not None:
                break
            read.seek(start + length + (length & 1))
    if fmt is None or data is None:
        raise ValueError(f"{path.name} lacks WAV format or data")
    tag, channels, rate, _, _, bits = struct.unpack_from("<HHIIHH", fmt)
    if tag == 0xFFFE and len(fmt) >= 40:
        tag = struct.unpack_from("<H", fmt, 24)[0]
    if tag != 3 or bits != 32 or rate != arr.SR or channels != 2:
        raise ValueError(f"{path.name} must be a stereo float WAV at {arr.SR} Hz")
    if data[1] % 8 or not data[1] or data[0] + data[1] > path.stat().st_size:
        raise ValueError(f"{path.name} contains empty, partial or truncated frames")
    return np.memmap(
        path, dtype="<f4", mode="r", offset=data[0], shape=(data[1] // 8, 2)
    )


def wave_write(path, data):
    frames = data.shape[0]
    length = frames * 8
    with path.open("xb") as out:
        out.write(
            struct.pack(
                "<4sI4s4sIHHIIHH4sI",
                b"RIFF",
                36 + length,
                b"WAVE",
                b"fmt ",
                16,
                3,
                2,
                arr.SR,
                arr.SR * 8,
                8,
                32,
                b"data",
                length,
            )
        )
        for start in range(0, frames, 262144):
            out.write(np.asarray(data[start : start + 262144], dtype="<f4").tobytes())


def stem_title(filename):
    stem = filename.stem
    stem = re.sub(r"^Track(?:\s*[-_]\s*|\s+|$)", "", stem, flags=re.IGNORECASE)
    return stem


def normalized(name):
    return " ".join(re.findall(r"[\w]+", name.casefold(), flags=re.UNICODE))


def root_outputs(live):
    top = []
    for t in live.findall("Tracks/*"):
        if t.tag == "ReturnTrack":
            continue
        label = arr.get(t, "Name/EffectiveName")
        output = arr.get(t, "DeviceChain/AudioOutputRouting/Target")
        parent = arr.get(t, "TrackGroupId", "-1")
        enabled = arr.get(t, "DeviceChain/Mixer/Speaker/Manual", "true") != "false"
        if (
            label
            and parent == "-1"
            and output in ("AudioOut/Master", "AudioOut/Main")
            and enabled
        ):
            top.append(label)
    return top


def compare(reference, rendered):
    ref = map_wave(reference)
    check = map_wave(rendered)
    n = min(len(ref), len(check))
    energy = error = 0.0
    max_error = peak = 0.0
    for start in range(0, max(len(ref), len(check)), 262144):
        stop = start + 262144
        a = np.asarray(ref[start:stop], dtype=np.float64)
        b = np.asarray(check[start:stop], dtype=np.float64)
        # A missing tail is silence at the matching positions in the shorter file.
        if len(a) < len(b):
            a = np.pad(a, ((0, len(b) - len(a)), (0, 0)))
        elif len(b) < len(a):
            b = np.pad(b, ((0, len(a) - len(b)), (0, 0)))
        difference = a - b
        energy += np.square(a).sum()
        error += np.square(difference).sum()
        max_error = max(max_error, float(np.max(np.abs(difference))))
        peak = max(peak, float(np.max(np.abs(a))))
    if not math.isfinite(energy) or not math.isfinite(error) or energy == 0:
        raise ValueError(
            "Cannot measure fidelity with a silent reference or non-finite samples"
        )
    relative = 10 * math.log10(error / energy) if error else None
    return {
        "overlap_frames": n,
        "length_delta_frames": len(check) - len(ref),
        "peak_difference_fs": max_error,
        "relative_difference_db": relative,
        "reference_peak_fs": peak,
    }


def collect(session_folder, live, master, stem_paths):
    reference = map_wave(master)
    frames = len(reference)
    if frames == 0 or not np.any(reference):
        raise RuntimeError("The Ableton reference is empty or silent")
    wanted = Counter(normalized(label) for label in root_outputs(live))
    candidates = {}
    for p in stem_paths:
        key = normalized(stem_title(p))
        candidates.setdefault(key, []).append(p)
    matched = {
        candidates[key][0]
        for key in wanted
        if wanted[key] == 1 and len(candidates.get(key, [])) == 1
    }
    missing = [
        label
        for label in root_outputs(live)
        if wanted[normalized(label)] != 1
        or len(candidates.get(normalized(label), [])) != 1
    ]
    if not matched:
        raise RuntimeError("No published track filenames matched Live track names")
    intermediates = []
    names = {"Master", "Ableton main reference", "Master and returns adjustment"}
    sum_file = session_folder / ".stem-sum.bin"
    summed = np.memmap(sum_file, dtype="<f8", mode="w+", shape=(frames, 2))
    for n, source in enumerate(stem_paths, 1):
        contents = map_wave(source)
        if len(contents) != frames:
            raise RuntimeError(f"{source.name}: Live exported a different sample count")
        active = source in matched
        if active:
            for start in range(0, frames, 262144):
                summed[start : start + 262144] += contents[start : start + 262144]
        newname = arr.file_slug(stem_title(source), n) + ".wav"
        label = stem_title(source)
        region = arr.AudioRegion(label, Path(newname), frames, 2, 0, 0, frames)
        suffix_note = "" if active else " (individual stem)"
        intermediates.append(
            (
                source,
                newname,
                arr.Track(
                    arr.unique(label + suffix_note, names),
                    "a",
                    [region],
                    2,
                    1.0,
                    not active,
                ),
            )
        )
    reference_name = "Ableton main reference.wav"
    crosscheck = arr.AudioRegion(
        "Ableton main reference", Path(reference_name), frames, 2, 0, 0, frames
    )
    intermediates.append(
        (
            master,
            reference_name,
            arr.Track(
                "Ableton main reference",
                "a",
                [crosscheck],
                2,
                1.0,
                True,
            ),
        )
    )
    energy = adjustment = 0.0
    tmp = session_folder / ".compensation.bin"
    comp = np.memmap(tmp, dtype="<f4", mode="w+", shape=(frames, 2))
    for start in range(0, frames, 262144):
        end = start + 262144
        ref = reference[start:end].astype(np.float64)
        diff = ref - summed[start:end]
        comp[start:end] = diff.astype(np.float32)
        energy += np.square(ref).sum()
        adjustment += np.square(diff).sum()
    path = session_folder / "Master and returns adjustment.wav"
    wave_write(path, comp)
    del comp
    tmp.unlink()
    region = arr.AudioRegion(
        "Master and returns adjustment", path, frames, 2, 0, 0, frames
    )
    intermediates.append((path, path.name, arr.Track(path.stem, "a", [region])))
    del summed
    sum_file.unlink()
    return (
        intermediates,
        missing,
        10 * math.log10(adjustment / energy) if adjustment else None,
    )


def carry_midi(source, names):
    tracks = []
    for track in source.findall("Tracks/MidiTrack"):
        name = arr.get(track, "Name/EffectiveName", "MIDI")
        notes = [
            c
            for e in arr.arrange(track, "MidiClip")
            if (c := arr.notes_for_clip(e, name))
        ]
        if notes:
            tracks.append(
                arr.Track(arr.unique(name + " (MIDI)", names), "m", notes, 1, 1, True)
            )
    return tracks


def import_set(set_path, render_dir, destination, args):
    title = set_path.stem
    final = destination / title
    if final.exists():
        raise FileExistsError(final)
    live = arr.read_set(set_path)
    original = render_dir / "Ableton Main.wav"
    stems = sorted(render_dir.glob("Track*.wav"))
    if not original.is_file():
        raise FileNotFoundError(original)
    if not stems:
        raise RuntimeError("No Track*.wav stems found")
    with tempfile.TemporaryDirectory(dir=destination, prefix=".stem-import-") as tmp:
        scratch = Path(tmp)
        files, missing, residual_db = collect(scratch, live, original, stems)
        tracks = [t for _, _, t in files]
        tracks += carry_midi(live, {"Master", *(t.name for t in tracks)})
        target = scratch / "session" / title
        target.parent.mkdir()
        arr.make_layout(target, title, tracks, scratch)
        audio = next((target / "interchange").iterdir()) / "audiofiles"
        audio.mkdir(exist_ok=True)
        for source, name, _ in files:
            shutil.copyfile(source, audio / name)
        session = target / (title + ".ardour")
        tree = ET.parse(session)
        session_root = tree.getroot()
        arr.session_nodes(
            session_root, target, tracks, live, arr.Tempo(arr.tempo_steps(live))
        )
        # The muted source MIDI can extend beyond the exact Live export range.
        source_frames = len(map_wave(original))
        session_range = session_root.find("Locations/Location[@flags='IsSessionRange']")
        session_range.set("end", f"a{source_frames * arr.CLOCK // arr.SR}")
        session_root.set("session-range-is-free", "0")
        tree.write(session, encoding="utf-8", xml_declaration=True)
        (target / (title + ".ardour.bak")).unlink(missing_ok=True)
        metrics = verify_session(session, original, scratch)
        report = {
            "source": set_path.name,
            "stem_tracks": len(stems),
            "unmatched_main_tracks": missing,
            "adjustment_relative_db": residual_db,
            **assessment(metrics, args),
        }
        (target / "Render verification.json").write_text(
            json.dumps(report, indent=2) + "\n"
        )
        target.rename(final)
    return report


def verify_session(session, reference, scratch):
    result = scratch / "verification.wav"
    binary = os.environ.get("ARDOUR_EXPORT", "ardour9-export")
    subprocess.run(
        [binary, "-b", "float", "-o", str(result), str(session.parent), session.stem],
        check=True,
        stdout=sys.stderr,
        timeout=1800,
        env={**os.environ, "TMPDIR": str(scratch)},
    )
    return compare(reference, result)


def assessment(metrics, args):
    delta = metrics["length_delta_frames"]
    residual = metrics["relative_difference_db"]
    return {
        "native_ardour_vs_ableton": metrics,
        "sample_identical": delta == 0 and metrics["peak_difference_fs"] == 0,
        "max_residual_db": args.max_residual_db,
        "max_length_delta_frames": args.max_frames,
        "passed": (residual is None or residual <= args.max_residual_db)
        and abs(delta) <= args.max_frames,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    build = commands.add_parser(
        "import", help="create a self-contained stem session and verify its export"
    )
    build.add_argument("set", type=Path, help="original .als file")
    build.add_argument(
        "renders", type=Path, help="folder with Ableton Main.wav and Track*.wav"
    )
    build.add_argument(
        "output", type=Path, help="parent folder for the new Ardour session"
    )
    verify = commands.add_parser(
        "verify", help="export an existing .ardour session and null-test it"
    )
    verify.add_argument("session", type=Path)
    verify.add_argument("reference", type=Path, help="original Live master WAV")
    compare_wavs = commands.add_parser(
        "compare", help="null-test two already exported float WAVs"
    )
    compare_wavs.add_argument("reference", type=Path)
    compare_wavs.add_argument("candidate", type=Path)
    for cmd in (build, verify, compare_wavs):
        cmd.add_argument("--max-residual-db", type=float, default=-100.0)
        cmd.add_argument("--max-frames", type=int, default=4)
    args = parser.parse_args()
    if args.max_frames < 0 or not math.isfinite(args.max_residual_db):
        parser.error(
            "limits must be finite and the frame tolerance must be nonnegative"
        )
    if args.command == "import":
        args.output.mkdir(exist_ok=True, parents=True)
        report = import_set(
            args.set.resolve(), args.renders.resolve(), args.output.resolve(), args
        )
    elif args.command == "verify":
        session = args.session.resolve(strict=True)
        with tempfile.TemporaryDirectory() as temp:
            report = assessment(
                verify_session(session, args.reference, Path(temp)), args
            )
    else:
        report = assessment(compare(args.reference, args.candidate), args)
    print(json.dumps(report, indent=2, allow_nan=False))
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
