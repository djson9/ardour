# Import an Ableton Live set and verify the mix

For faithful playback, export your master and individual tracks from Live. The importer builds a self-contained Ardour 9 session, renders it using Ardour's own exporter, and measures the difference against the Live master. For clip-level editing, the separate arrangement importer can recover audio regions and MIDI from the original set.

## Prepare the Live exports

1. Open the source set in Live, resolve missing media and check for plug-ins that failed to load. Listen to the set before exporting. This playback becomes the reference. A missing instrument or effect will also be missing from the Ardour transfer.
2. In Arrangement View select the whole song, starting at **1.1.1**. Include the tail you want. The importer places the first frame at session zero. Tempo and locators come from the original set.
3. In **File → Export Audio/Video**, choose **Main** (Master in older versions). Export a stereo PCM WAV at **44.1 kHz, 32-bit float**. Disable normalization, mono conversion, render-as-loop and dithering. Save it as `Ableton Main.wav`.
4. With exactly the same start, length and format, choose **All Individual Tracks**. Turn off **Include Return and Main Effects**. Use `Track.wav` as the base filename. Keep the resulting `Track <track name>.wav` files beside the master in a dedicated folder. Each stem must span the entire export. Distinct track names help the importer match the exported files to their Live routes.

## Build the stem session

Use Python 3.10 or newer with NumPy installed in that interpreter. Install Ardour 9 with its Lua and export command-line utilities. The scripts use `ardour9-lua` and `ardour9-export` on your PATH. For a macOS app bundle, set the paths to its wrappers in your shell, adjusting the app location as needed.

```sh
export ARDOUR_LUA="/Applications/Ardour9.app/Contents/MacOS/ardour9-lua"
export ARDOUR_EXPORT="/Applications/Ardour9.app/Contents/MacOS/ardour9-export"
```

From the root of this repository, run the following with your own paths.

```sh
python3 tools/ableton/stems.py import "Song.als" "Live Exports" "Ardour Sessions"
```

Open `Ardour Sessions/Song/Song.ardour`. The folder also contains the copied media and `Render verification.json`. The importer requires a fresh session destination and stages its files inside the output folder. Allow disk space for the stem copies and several full-length temporary files.

The audible tracks are the uniquely matched, enabled top-level Live routes feeding Main. Child stems, returns and the reference master start muted to avoid doubling audio. **Master and returns adjustment** plays the difference between the Live master and the sum of the active stems. It can contain substantial signal from routing, processing or differences between Live's two export passes. It stays fixed when you move faders. For a remix, audition this track in isolation and decide how much of it to keep. Muted MIDI tracks carry arrangement notes for editing.

## Read the verification report

| Field | Meaning |
| --- | --- |
| `native_ardour_vs_ableton.relative_difference_db` | Energy of the stereo Ardour-minus-Live residual relative to the Live master over the entire song. More negative means closer. JSON `null` means the difference has zero energy. |
| `native_ardour_vs_ableton.length_delta_frames` | Ardour length minus Live length in stereo sample frames. The comparison includes any unmatched tail against silence. |
| `native_ardour_vs_ableton.peak_difference_fs` | Largest absolute sample difference, in full-scale units. Useful for spotting a brief transient or tail hidden in a low average. |
| `sample_identical` | True when both lengths match and every sample value matches. |
| `unmatched_main_tracks` | Expected top-level tracks with missing or ambiguous stem filenames. Check these even when the mix passes, since the adjustment can carry their audio. |
| `adjustment_relative_db` | Energy of the adjustment relative to the Live master. Values near or above 0 dB indicate substantial cancellation or reconstruction. JSON `null` means zero adjustment energy. |
| `passed` | Both the residual and length fell within the selected limits. |

The default acceptance limits are **−100 dB** and **four frames** (about 0.091 ms at 44.1 kHz). These are the workflow's configurable thresholds. There is no gain matching or time alignment in this stereo null test. Six full-song conversions with 304 stems measured approximately −119 to −146 dB with zero to four frames of length difference. Those results describe the saved mixes with the adjustment active. Live plug-in restoration and later mix edits require their own checks.

To repeat the test after saving edits, close the session in Ardour and run the native exporter again. To check a WAV exported from the GUI, select a matching session range and the same stereo float format.

```sh
python3 tools/ableton/stems.py verify "Ardour Sessions/Song/Song.ardour" "Live Exports/Ableton Main.wav"
python3 tools/ableton/stems.py compare "Live Exports/Ableton Main.wav" "Ardour export.wav" --max-residual-db -110 --max-frames 0
```

All three stem commands print JSON on a completed measurement and return exit code 0 for a pass or 1 for a failed tolerance. An import that misses tolerance retains its session and report for inspection. Input and tool errors also exit nonzero and print a diagnostic. Standalone verification uses the system temporary directory, configurable with `TMPDIR`.

## Check the creator's preview

When a published preview is available, use FFmpeg and NumPy to compare that audio to the **Live** master independently.

```sh
python3 tools/ableton/preview.py "Creator preview.mp3" "Live Exports/Ableton Main.wav"
```

This decodes both files to 8 kHz mono, searches for an offset up to four seconds, and measures correlation and a gain-matched residual across their overlap. A correlation near 1 means the aligned waveform shapes are similar. Compression, edits and different mastering can change this number. Use comparable versions of the same song and listen to any differences. A stereo null test against Live can pass even when Live opened the original set with missing plug-ins.

## Import editable audio clips and MIDI

For a separate editing session, install FFmpeg (including ffprobe) and Rubber Band on PATH, then run the following on a collected Live project.

```sh
python3 tools/ableton/arrangement.py "Live Project/Song.als" "Editable Sessions"
```

This recovers supported Arrangement View clips, MIDI notes, locators, tempo changes and basic mixer settings. Warping and single-sample instruments are approximations. The tempo map assumes 4/4. Instrument chains, send routing, automation other than tempo, and device modulation need rebuilding. See `Editable Sessions/Song/Import report.json` for unresolved media and recorded approximations. Use the stem session as the listening reference while rebuilding.

## Run the regression checks

```sh
python3 -m unittest discover -s tools/ableton -p 'test_*.py'
```

The checks synthesize their own audio. With Ardour's utilities available, they also build a small session and measure a fresh native export.
