"""Regression checks for full-length, stereo Ableton-to-Ardour comparisons."""

import gzip
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import numpy as np
import stems

SCRIPT = Path(__file__).with_name("stems.py")
SET_XML = b"""<Ableton><LiveSet>
<MainTrack><DeviceChain><Mixer><Tempo><Manual Value="128"/></Tempo></Mixer></DeviceChain></MainTrack>
<Tracks><AudioTrack><Name><EffectiveName Value="Pulse"/></Name><DeviceChain>
<AudioOutputRouting><Target Value="AudioOut/Master"/></AudioOutputRouting>
</DeviceChain></AudioTrack></Tracks></LiveSet></Ableton>"""


class StemTransferTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.folder = Path(temporary.name)
        ramp = np.arange(44100) / 44100
        self.signal = np.column_stack((np.sin(880 * ramp), np.cos(440 * ramp))) * 0.25
        self.master = self.folder / "Ableton Main.wav"
        stems.wave_write(self.master, self.signal)

    def command(self, *args):
        return subprocess.run(
            [sys.executable, str(SCRIPT), *map(str, args)],
            check=False,
            capture_output=True,
            text=True,
        )

    def test_exact_match_and_stereo_swap(self):
        exact = self.command("compare", self.master, self.master)
        self.assertEqual(exact.returncode, 0, exact.stderr)
        self.assertTrue(json.loads(exact.stdout)["sample_identical"])
        swapped = self.folder / "swapped.wav"
        stems.wave_write(swapped, self.signal[:, ::-1])
        different = self.command("compare", self.master, swapped)
        self.assertEqual(different.returncode, 1)
        self.assertFalse(json.loads(different.stdout)["passed"])

    def test_unmatched_tail_in_either_direction(self):
        longer = self.folder / "tail.wav"
        stems.wave_write(longer, np.vstack((self.signal, [[0.75, 0.75]])))
        for ref, other, delta in [(self.master, longer, 1), (longer, self.master, -1)]:
            with self.subTest(delta=delta):
                metrics = stems.compare(ref, other)
                self.assertEqual(metrics["length_delta_frames"], delta)
                self.assertEqual(metrics["peak_difference_fs"], 0.75)
        silence = self.folder / "silence-tail.wav"
        stems.wave_write(silence, np.vstack((self.signal, np.zeros((5, 2)))))
        result = self.command("compare", self.master, silence)
        self.assertFalse(json.loads(result.stdout)["passed"])
        self.assertEqual(result.returncode, 1)

    def test_invalid_audio(self):
        for name, data in [
            ("silent", np.zeros((8, 2))),
            ("invalid", np.full((8, 2), float("nan"))),
        ]:
            with self.subTest(name=name):
                path = self.folder / (name + ".wav")
                stems.wave_write(path, data)
                with self.assertRaises(ValueError):
                    stems.compare(path, path)

    @unittest.skipUnless(
        shutil.which(os.environ.get("ARDOUR_LUA", "ardour9-lua"))
        and shutil.which(os.environ.get("ARDOUR_EXPORT", "ardour9-export")),
        "requires Ardour 9 command-line tools",
    )
    def test_native_round_trip(self):
        source = self.folder / "Stereo test.als"
        source.write_bytes(gzip.compress(SET_XML))
        stems.wave_write(self.folder / "Track Pulse.wav", self.signal * 0.7)
        output = self.folder / "sessions"
        built = self.command("import", source, self.folder, output)
        self.assertEqual(built.returncode, 0, built.stderr + built.stdout)
        session = output / "Stereo test"
        report = json.loads((session / "Render verification.json").read_text())
        self.assertTrue(report["passed"])
        self.assertEqual(report["unmatched_main_tracks"], [])
        self.assertEqual(report["stem_tracks"], 1)
        self.assertAlmostEqual(report["adjustment_relative_db"], -10.46, places=2)
        repeated = self.command("verify", session / "Stereo test.ardour", self.master)
        self.assertEqual(repeated.returncode, 0, repeated.stderr + repeated.stdout)
        self.assertTrue(json.loads(repeated.stdout)["passed"])
