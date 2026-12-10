#!/usr/bin/env python3
"""Create standalone editable Ardour arrangements from the bundled Live media and MIDI."""

import argparse
import gzip
import itertools
import json
import math
import os
import re
import struct
import subprocess
import tempfile
import xml.etree.ElementTree as ET
from bisect import bisect_right
from collections import Counter, defaultdict
from dataclasses import dataclass, field
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
SR = 44100
CLOCK = 282240000
PPQN = 1920
NATIVE = os.environ.get("ARDOUR_LUA", "ardour9-lua")
FFMPEG = "ffmpeg"
FFPROBE = "ffprobe"
RUBBERBAND = "rubberband"
AUDIO_EXTENSIONS = {".wav", ".aif", ".aiff", ".mp3", ".flac", ".ogg", ".m4a"}


def get(node, query, default=None):
    part = node.find(query)
    return part.get("Value", default) if part is not None else default


def number(node, query, default=0.0):
    return float(get(node, query, default))


def file_slug(name, n):
    name = re.sub(r"[/\x00-\x1f:]+", "-", name).strip() or "Clip"
    return f"{n:04d} {name}"[:100]


def tempo_track(live):
    result = live.find("MainTrack")
    return live.find("MasterTrack") if result is None else result


def tempo_steps(live):
    main = tempo_track(live)
    start = number(main, "DeviceChain/Mixer/Tempo/Manual", 120)
    target = main.find("DeviceChain/Mixer/Tempo/AutomationTarget")
    envelope = None
    if target is not None:
        for candidate in main.findall(
            "AutomationEnvelopes/Envelopes/AutomationEnvelope"
        ):
            if get(candidate, "EnvelopeTarget/PointeeId") == target.get("Id"):
                envelope = candidate
                break
    events = (
        {}
        if envelope is None
        else {
            max(float(e.get("Time", "0")), 0): (float(e.get("Value", str(start))), e)
            for e in envelope.findall("Automation/Events/FloatEvent")
        }
    )
    points = sorted({0: (start, None), **events}.items())
    steps = [(0.0, points[0][1][0])]
    for (beat, (bpm, event)), (next_beat, (next_bpm, _)) in itertools.pairwise(points):
        steps.append((beat, bpm))
        if abs(bpm - next_bpm) < 1e-6:
            continue
        controls = [0.0, 0.0, 1.0, 1.0]
        for idx, key in enumerate(
            ("CurveControl1X", "CurveControl1Y", "CurveControl2X", "CurveControl2Y")
        ):
            if event is not None and key in event.attrib:
                controls[idx] = float(event.get(key))
        count = max(1, math.ceil((next_beat - beat) * 4))
        for i in range(1, count):
            x = i / count
            low, high = 0.0, 1.0

            def bezier(t, a, b):
                u = 1.0 - t
                return 3 * u * u * t * a + 3 * u * t * t * b + t * t * t

            for _ in range(18):
                mid = (low + high) * 0.5
                if bezier(mid, controls[0], controls[2]) < x:
                    low = mid
                else:
                    high = mid
            y = bezier((low + high) * 0.5, controls[1], controls[3])
            steps.append((beat + x * (next_beat - beat), bpm + y * (next_bpm - bpm)))
    steps.append((points[-1][0], points[-1][1][0]))
    return list(dict(steps).items())


class Tempo:
    def __init__(self, steps):
        self.beats = [x[0] for x in steps]
        self.bpms = [x[1] for x in steps]
        self.secs = [0.0]
        for at, before, bpm in zip(self.beats[1:], self.beats, self.bpms):
            self.secs.append(self.secs[-1] + (at - before) * 60 / bpm)

    def seconds(self, beat):
        i = max(bisect_right(self.beats, beat) - 1, 0)
        return self.secs[i] + (beat - self.beats[i]) * 60 / self.bpms[i]

    def frame(self, beat):
        return round(self.seconds(beat) * SR)

    def apply(self, root):
        tempos = root.find("TempoMap/Tempos")
        example = tempos.find("Tempo").attrib.copy()
        tempos.clear()
        for b, bpm, sec in zip(self.beats, self.bpms, self.secs):
            q, tick = divmod(round(b * PPQN), PPQN)
            attrs = {
                **example,
                "npm": str(bpm),
                "enpm": str(bpm),
                "sclock": str(round(sec * CLOCK)),
                "quarters": f"{q}:{tick}",
                "bbt": f"{q // 4 + 1}|{q % 4 + 1}|{tick}",
            }
            ET.SubElement(tempos, "Tempo", attrs)


@dataclass
class Track:
    name: str
    kind: str
    media: list = field(default_factory=list)
    channels: int = 2
    gain: float = 1.0
    muted: bool = False
    pan: float = 0.5


@dataclass
class AudioRegion:
    name: str
    file: Path
    source_length: int
    channels: int
    at: int
    start: int
    frames: int
    gain: float = 1.0
    opaque: bool = True


@dataclass
class MidiRegion:
    name: str
    at: int
    length: int
    notes: list


class Media:
    def __init__(self, project, target, scratch):
        self.project = project
        self.audio = target
        self.scratch = scratch
        self.files = defaultdict(list)
        for path in project.rglob("*"):
            if path.is_file() and path.suffix.lower() in AUDIO_EXTENSIONS:
                self.files[path.name.casefold()].append(path)
        self.decoded = {}
        self.rendered = {}

    def locate(self, sample):
        if sample is None:
            return None, "(no sample reference)"
        rel = get(sample, "RelativePath", "")
        absolute = get(sample, "Path", "")
        name = (
            get(sample, "Name")
            or rel.replace("\\", "/").rsplit("/", 1)[-1]
            or absolute.replace("\\", "/").rsplit("/", 1)[-1]
        )
        if rel:
            candidate = (self.project / rel.replace("\\", "/")).resolve()
            if candidate.is_relative_to(self.project) and candidate.is_file():
                return candidate, name
        matches = self.files[name.casefold()]
        if len(matches) == 1:
            return matches[0], name
        return None, name or "(unnamed sample)"

    def inspect(self, file):
        info = subprocess.run(
            [
                FFPROBE,
                "-v",
                "error",
                "-select_streams",
                "a:0",
                "-show_entries",
                "stream=channels,duration_ts,time_base,sample_rate",
                "-of",
                "json",
                str(file),
            ],
            text=True,
            capture_output=True,
            check=True,
        )
        stream = json.loads(info.stdout)["streams"][0]
        n, d = map(int, stream["time_base"].split("/"))
        return min(2, stream["channels"]), round(
            stream["duration_ts"] * n / d * int(stream["sample_rate"])
        )

    def transcode(self, source, out, extra=()):
        subprocess.run(
            [
                FFMPEG,
                "-v",
                "error",
                "-i",
                str(source),
                *extra,
                "-map",
                "0:a:0",
                "-ar",
                str(SR),
                "-c:a",
                "pcm_f32le",
                "-threads",
                "1",
                str(out),
            ],
            capture_output=True,
            check=True,
        )

    def decode(self, source):
        if source not in self.decoded:
            index = len(self.decoded) + 1
            out = self.audio / (file_slug(source.stem, index) + ".wav")
            self.transcode(source, out)
            channels, frames = self.inspect(out)
            self.decoded[source] = (out, channels, frames)
        return self.decoded[source]

    def stretch(self, file, start, source_frames, target_frames, semitones, media_name):
        key = (file, start, source_frames, target_frames, round(semitones, 5))
        if key not in self.rendered:
            n = len(self.rendered) + 1
            scratch = self.scratch / f"warp-{n}.wav"
            end = start + source_frames
            self.transcode(
                file, scratch, ("-af", f"atrim=start_sample={start}:end_sample={end}")
            )
            out = self.audio / (file_slug(media_name, n) + " - warp.wav")
            subprocess.run(
                [
                    RUBBERBAND,
                    "-q",
                    "-3",
                    "-D",
                    str(target_frames / SR),
                    "-p",
                    str(semitones),
                    str(scratch),
                    str(out),
                ],
                capture_output=True,
                check=True,
            )
            channels, frames = self.inspect(out)
            self.rendered[key] = (out, channels, frames)
        return self.rendered[key]


def arrange(track, tag):
    sequencer = track.find("DeviceChain/MainSequencer")
    return (
        []
        if sequencer is None
        else sequencer.findall("*/ArrangerAutomation/Events/" + tag)
    )


def trim_loop(start, end, loop_start, loop_end, source_start):
    timeline = start
    piece = source_start
    while timeline < end - 1e-7:
        size = min(end - timeline, loop_end - piece)
        if size <= 1e-7:
            return
        yield timeline, piece, size
        timeline += size
        piece = loop_start


def beat_to_seconds(markers, beat, bpm):
    if not markers:
        return beat * 60 / bpm
    if len(markers) == 1:
        b, s = markers[0]
        return s + (beat - b) * 60 / bpm
    i = max(0, min(len(markers) - 2, bisect_right(markers, (beat, math.inf)) - 1))
    a, lo = markers[i]
    b, hi = markers[i + 1]
    return lo + (beat - a) * (hi - lo) / (b - a)


def audio_regions(clip, label, tempo, media, issues):
    start = number(clip, "CurrentStart")
    end = number(clip, "CurrentEnd", start)
    if get(clip, "Disabled") == "true" or end <= start:
        return []
    ref = clip.find("SampleRef/FileRef")
    source, name = media.locate(ref)
    if source is None:
        issues["unresolved audio"][name] += 1
        return []
    print_name = get(clip, "Name") or source.stem or label
    file, channels, total = media.decode(source)
    warp = get(clip, "IsWarped") == "true"
    pitch = number(clip, "PitchCoarse") + number(clip, "PitchFine") / 100
    gain = number(clip, "SampleVolume", 1)
    lo = number(clip, "Loop/LoopStart")
    offset = lo + number(clip, "Loop/StartRelative")
    markers = sorted(
        {
            float(w.get("BeatTime")): float(w.get("SecTime"))
            for w in clip.findall("WarpMarkers/WarpMarker")
        }.items()
    )
    start_time = tempo.seconds(start)
    span = end - start if warp else tempo.seconds(end) - start_time
    loop = get(clip, "Loop/LoopOn") == "true"
    hi = number(clip, "Loop/LoopEnd", lo + span)
    spans = trim_loop(0, span, lo, hi, offset) if loop else [(0, offset, span)]
    results = []
    for t, offset, size in spans:
        at = tempo.frame(start + t) if warp else round((start_time + t) * SR)
        finish = (
            tempo.frame(start + t + size)
            if warp
            else round((start_time + t + size) * SR)
        )
        desired = finish - at
        if desired <= 0:
            continue
        a = beat_to_seconds(markers, offset, tempo.bpms[0]) if warp else offset
        b = (
            beat_to_seconds(markers, offset + size, tempo.bpms[0])
            if warp
            else offset + size
        )
        offset_frames = max(0, round(a * SR))
        source_frames = max(0, min(total - offset_frames, round((b - a) * SR)))
        if source_frames <= 0:
            issues["unreadable clip lengths"][name] += 1
            continue
        if warp and (abs(desired - source_frames) > 24 or pitch):
            out, n, f = media.stretch(
                file, offset_frames, source_frames, desired, pitch, source.stem
            )
            results.append(
                AudioRegion(print_name, out, f, n, at, 0, min(desired, f), gain)
            )
            if len(markers) > 2:
                issues["warp approximations"][name] += 1
        else:
            if pitch:
                issues["unapplied pitch"][name] += 1
            results.append(
                AudioRegion(
                    print_name,
                    file,
                    total,
                    channels,
                    at,
                    offset_frames,
                    min(source_frames, desired),
                    gain,
                )
            )
    return results


def notes_for_clip(clip, fallback):
    start = number(clip, "CurrentStart")
    end = number(clip, "CurrentEnd", start)
    if get(clip, "Disabled") == "true" or end <= start:
        return None
    notes = []
    lo = number(clip, "Loop/LoopStart")
    hi = number(clip, "Loop/LoopEnd", lo + (end - start))
    offset = lo + number(clip, "Loop/StartRelative")
    loop = get(clip, "Loop/LoopOn") == "true"
    allowed = (
        trim_loop(0, end - start, lo, hi, offset)
        if loop
        else [(0, offset, end - start)]
    )
    original = []
    for lane in clip.findall("Notes/KeyTracks/KeyTrack"):
        key = round(number(lane, "MidiKey", 60))
        for event in lane.findall("Notes/MidiNoteEvent"):
            if event.get("IsEnabled", "true") != "true":
                continue
            original.append(
                (
                    float(event.get("Time", "0")),
                    max(1 / PPQN, float(event.get("Duration", "0"))),
                    key,
                    min(127, max(1, round(float(event.get("Velocity", "100"))))),
                )
            )
    for t, offset, length in allowed:
        for note, duration, key, vel in original:
            if offset <= note < offset + length:
                now = round((t + note - offset) * PPQN)
                off = min(
                    round(t * PPQN + length * PPQN),
                    now + max(1, round(duration * PPQN)),
                )
                if off > now:
                    notes.append((now, off, key, vel))
    if not notes:
        return None
    return MidiRegion(
        get(clip, "Name") or fallback,
        round(start * PPQN),
        round((end - start) * PPQN),
        notes,
    )


def varint(n):
    parts = [n & 127]
    while n >= 128:
        n >>= 7
        parts.append(128 | (n & 127))
    return bytes(reversed(parts))


def smf(target, notes, length):
    events = [(start, 0x90, pitch, v) for start, _, pitch, v in notes]
    events += [(end, 0x80, pitch, 64) for _, end, pitch, _ in notes]
    prev = 0
    track = bytearray()
    for tick, status, pitch, vel in sorted(events):
        track.extend(varint(tick - prev) + bytes((status, pitch, vel)))
        prev = tick
    track.extend(varint(max(0, length - prev)) + bytes((0xFF, 0x2F, 0)))
    target.write_bytes(
        b"MThd"
        + struct.pack(">IHHH", 6, 0, 1, PPQN)
        + b"MTrk"
        + struct.pack(">I", len(track))
        + track
    )


def unique(label, names):
    label = re.sub(r"[\t\r\n]+", " ", label).strip() or "Untitled"
    value = label
    j = 1
    while value in names:
        j += 1
        value = f"{label} ({j})"
    names.add(value)
    return value


def source_track(live, tempo, media, issues):
    result = []
    names = {"Master"}
    for tr in live.findall("Tracks/*"):
        label = get(tr, "Name/EffectiveName") or get(tr, "Name/UserName") or tr.tag
        mixer = "DeviceChain/Mixer/"
        gain = number(tr, mixer + "Volume/Manual", 1)
        pan = (number(tr, mixer + "Pan/Manual") + 1) * 0.5
        disabled = get(tr, mixer + "Speaker/Manual") == "false"
        if tr.tag == "AudioTrack":
            slices = [
                r
                for clip in arrange(tr, "AudioClip")
                for r in audio_regions(clip, label, tempo, media, issues)
            ]
            if slices:
                track = Track(
                    unique(label, names),
                    "a",
                    slices,
                    max(r.channels for r in slices),
                    gain,
                    disabled,
                    pan,
                )
                result.append(track)
        elif tr.tag == "MidiTrack":
            clips = [
                c for a in arrange(tr, "MidiClip") if (c := notes_for_clip(a, label))
            ]
            if not clips:
                continue
            if (
                simple := tr.find("DeviceChain/DeviceChain/Devices/OriginalSimpler")
            ) is not None:
                sf = simple.find(".//SampleRef/FileRef")
                file, n = media.locate(sf)
                if file is not None:
                    wav, channels, frames = media.decode(file)
                    zone = simple.find(".//MultiSamplePart")
                    root_key = (
                        round(number(zone, "RootKey", 60)) if zone is not None else 60
                    )
                    one_shots = []
                    for clip in clips:
                        for note, off, key, velocity in clip.notes:
                            # Simpler's single-sample playback. Complex sampler routing stays editable in MIDI.
                            if root_key != key:
                                issues["sampler pitches approximated"][label] += 1
                            pos = tempo.frame((clip.at + note) / PPQN)
                            one_shots.append(
                                AudioRegion(
                                    n,
                                    wav,
                                    frames,
                                    channels,
                                    pos,
                                    0,
                                    frames,
                                    velocity / 127,
                                    False,
                                )
                            )
                    if one_shots:
                        result.append(
                            Track(
                                unique(label + " (sample)", names),
                                "a",
                                one_shots,
                                channels,
                                gain,
                                disabled,
                                pan,
                            )
                        )
                else:
                    issues["unresolved sampler"][n] += 1
            else:
                issues["instrument tracks carried as MIDI"][label] += 1
            result.append(
                Track(unique(label + " (MIDI)", names), "m", clips, 1, 1, True)
            )
    return result


def add_position(parent, name, time, seq):
    ET.SubElement(
        parent,
        "Location",
        {
            "id": seq(),
            "name": name,
            "start": time,
            "end": time,
            "flags": "IsMark",
            "locked": "0",
            "cue": "0",
            "timestamp": "0",
        },
    )


def session_nodes(root, target, tracks, live, tempo):
    def ap(n):
        return "a" + str(n * CLOCK // SR)

    def bp(n):
        return "b" + str(n)

    uid = iter(range(int(root.get("id-counter")), 2**32))

    def fresh():
        return str(next(uid))

    root.set("session-range-is-free", "1")
    routes = {r.get("name"): r for r in root.findall("Routes/Route")}
    playlists = {r.get("id"): r for r in root.findall("Playlists/Playlist")}
    locs = root.find("Locations")
    audio_ids = {}
    sources = root.find("Sources")
    midi_dir = next((target / "interchange").iterdir()) / "midifiles"
    midi_dir.mkdir(exist_ok=True)
    tempo.apply(root)
    maximum = max(
        [r.at + r.frames for t in tracks if t.kind == "a" for r in t.media]
        + [
            tempo.frame((r.at + r.length) / PPQN)
            for t in tracks
            if t.kind == "m"
            for r in t.media
        ]
    )
    ET.SubElement(
        locs,
        "Location",
        {
            "id": fresh(),
            "name": "session",
            "start": "a0",
            "end": ap(maximum),
            "flags": "IsSessionRange",
            "locked": "0",
            "cue": "0",
            "timestamp": "0",
        },
    )
    for marker in live.findall("Locators/Locators/Locator"):
        name = get(marker, "Name")
        if name:
            add_position(locs, name, bp(round(number(marker, "Time") * PPQN)), fresh)
    midi_count = 0
    for track in tracks:
        route = routes[track.name]
        mute = "1" if track.muted else "0"
        route.find("Controllable[@name='mute']").set("value", mute)
        route.find("MuteMaster").set("muted", mute)
        if track.kind == "a":
            for gain in route.findall("Processor[@type='amp']/Controllable"):
                if gain.get("name") == "gain":
                    gain.set("value", str(track.gain))
            for pan in route.findall("Pannable/Controllable"):
                if pan.get("name") == "pan-azimuth":
                    pan.set("value", str(track.pan))
        lane = playlists[
            route.get("audio-playlist" if track.kind == "a" else "midi-playlist")
        ]
        for region in track.media:
            opts = {
                "name": region.name,
                "id": fresh(),
                "type": "audio" if track.kind == "a" else "midi",
                "first-edit": "nothing",
                "opaque": "1",
                "whole-file": "0",
                "scale-amplitude": "1",
            }
            if track.kind == "a":
                file = region.file.name
                for ch in range(region.channels):
                    key = (file, ch)
                    if key not in audio_ids:
                        audio_ids[key] = fresh()
                        ET.SubElement(
                            sources,
                            "Source",
                            {
                                "name": file,
                                "type": "audio",
                                "flags": "",
                                "id": audio_ids[key],
                                "natural-position": "a0",
                                "channel": str(ch),
                                "origin": "",
                                "gain": "1",
                            },
                        )
                    opts[f"source-{ch}"] = opts[f"master-source-{ch}"] = audio_ids[key]
                opts.update(
                    {
                        "length": ap(region.frames) + "@" + ap(region.at),
                        "start": ap(region.start),
                        "channels": str(region.channels),
                        "opaque": str(int(region.opaque)),
                        "scale-amplitude": str(region.gain),
                        "fade-in-active": "0",
                        "fade-out-active": "0",
                    }
                )
            else:
                midi_count += 1
                filename = file_slug(region.name, midi_count) + ".mid"
                smf(midi_dir / filename, region.notes, region.length)
                sid = fresh()
                ET.SubElement(
                    sources,
                    "Source",
                    {
                        "name": filename,
                        "type": "midi",
                        "flags": "Writable",
                        "id": sid,
                        "natural-position": "b0",
                        "channel": "0",
                    },
                )
                opts.update(
                    {
                        "length": bp(region.length) + "@" + bp(region.at),
                        "start": "b0",
                        "source-0": sid,
                        "master-source-0": sid,
                    }
                )
            ET.SubElement(lane, "Region", opts)
    root.set("id-counter", fresh())


def make_layout(target, name, tracks, scratch):
    tracklist = scratch / "tracks.tsv"
    tracklist.write_text(
        "\n".join(f"{tr.kind}\t{tr.channels}\t{tr.name}" for tr in tracks) + "\n"
    )
    env = {**os.environ, "TMPDIR": str(scratch)}
    subprocess.run(
        [
            str(NATIVE),
            str(TOOLS / "layout.lua"),
            str(target),
            name,
            str(SR),
            str(tracklist),
        ],
        env=env,
        check=True,
        timeout=180,
        stdout=subprocess.DEVNULL,
    )


def read_set(set_path):
    if set_path.suffix.lower() != ".als" or set_path.stem in ("", ".", ".."):
        raise ValueError("Expected an Ableton .als file")
    with gzip.open(set_path, "rb") as stream:
        live = ET.parse(stream).getroot().find("LiveSet")
    if live is None or tempo_track(live) is None or live.find("Tracks") is None:
        raise ValueError(f"Missing Live arrangement tracks in {set_path.name}")
    return live


def project_import(set_path, out):
    live = read_set(set_path)
    folder = out / set_path.stem
    if folder.exists():
        raise FileExistsError(folder)
    print("Importing:", set_path.stem, flush=True)
    with tempfile.TemporaryDirectory(dir=out, prefix=".import-") as temp:
        scratch = Path(temp)
        stage = scratch / "Workspace"
        stage.mkdir()
        media = Media(set_path.parent, stage, scratch)
        tempo = Tempo(tempo_steps(live))
        issues = defaultdict(Counter)
        tracks = source_track(live, tempo, media, issues)
        if not tracks:
            raise ValueError("No supported arrangement clips found in the set")
        native = scratch / "session" / set_path.stem
        native.parent.mkdir()
        make_layout(native, set_path.stem, tracks, scratch)
        interchange = next((native / "interchange").iterdir()) / "audiofiles"
        interchange.mkdir(exist_ok=True)
        for item in stage.iterdir():
            item.rename(interchange / item.name)
        session = native / (set_path.stem + ".ardour")
        tree = ET.parse(session)
        session_nodes(tree.getroot(), native, tracks, live, tempo)
        tree.write(session, encoding="utf-8", xml_declaration=True)
        (native / (set_path.stem + ".ardour.bak")).unlink(missing_ok=True)
        report = {
            "source": set_path.name,
            "audio_tracks": sum(t.kind == "a" for t in tracks),
            "midi_tracks": sum(t.kind == "m" for t in tracks),
            "midi_notes": sum(
                len(r.notes) for t in tracks if t.kind == "m" for r in t.media
            ),
            "audio_regions": sum(len(t.media) for t in tracks if t.kind == "a"),
            "tempo_markers": len(tempo.beats),
            "approximation": "Editable import using the source audio, locators and MIDI. Live instruments, routing, plugin effects and modulation are not reproduced in this arrangement.",
            "details": issues,
        }
        (native / "Import report.json").write_text(json.dumps(report, indent=2))
        native.rename(folder)
    print(
        "Created:",
        set_path.stem,
        report["audio_tracks"],
        "audio /",
        report["midi_tracks"],
        "MIDI tracks",
        flush=True,
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "set", type=Path, help="Ableton .als file alongside its collected media"
    )
    parser.add_argument(
        "output", type=Path, help="parent folder for the new Ardour session"
    )
    args = parser.parse_args()
    args.output.mkdir(exist_ok=True, parents=True)
    project_import(args.set.resolve(), args.output.resolve())


if __name__ == "__main__":
    main()
