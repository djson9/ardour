# Ardour MCP HTTP Surface (Experimental)

This control surface exposes Ardour actions through an MCP server over HTTP.

The goal is practical AI-assisted workflow control inside Ardour:
- session and transport actions
- track/bus creation and control
- routing and sends
- plugin discovery and manipulation
- marker/range management
- region and MIDI editing

This is an experimental surface intended for early real-world testing and feedback.

## Quick Start

1. Build Ardour with the `mcp_http` surface enabled.
2. Start Ardour and open:
   `Edit > Preferences > Control Surfaces`
3. Enable `MCPHttp`.
4. Open the MCPHttp settings dialog and confirm:
   - listen port (default is `4820`)
   - debug level (optional)
5. Use endpoint:
   `http://127.0.0.1:<port>/mcp`

The server applies port changes immediately after committing the setting.

## Transport and Naming

- Transport is HTTP (streamable MCP endpoint), not SSE.
- MCP tool names are canonical slash form, for example:
  - `tracks/list`
  - `transport/loop_toggle`
  - `midi_note/import_json`
- Compatibility aliases are accepted for many clients:
  - underscore form: `tracks_list`
  - dotted form: `tracks.list`

## Method Overview

## Session
- `session/get_info`
- `session/save`
- `session/undo`
- `session/redo`
- `session/rename`
- `session/quick_snapshot`
- `session/store_mixer_scene`
- `session/recall_mixer_scene`

## Transport
- `transport/get_state`
- `transport/locate`
- `transport/goto_start`
- `transport/goto_end`
- `transport/prev_marker`
- `transport/next_marker`
- `transport/loop_toggle`
- `transport/loop_location`
- `transport/set_record_enable`
- `transport/set_speed`
- `transport/play`
- `transport/stop`

## Tracks and Buses
- `tracks/list`
- `tracks/add`
- `buses/add`
- `track/select`
- `track/rename`
- `track/get_info`
- `track/get_fader`
- `track/set_fader`
- `track/set_pan`
- `track/set_mute`
- `track/set_solo`
- `track/set_rec_enable`
- `track/set_rec_safe`

## Sends and Routing
- `track/add_send`
- `track/set_send_level`
- `track/set_send_position`
- `track/remove_send`

## Plugins
- `plugin/list_available`
- `plugin/add`
- `plugin/remove`
- `plugin/reorder`
- `plugin/set_position`
- `plugin/get_description`
- `plugin/set_enabled`
- `plugin/set_parameter`

## Markers and Ranges
- `markers/list`
- `markers/add`
- `markers/add_range`
- `markers/delete`
- `markers/rename`
- `markers/set_auto_loop`
- `markers/hide_auto_loop`
- `markers/set_auto_punch`
- `markers/hide_auto_punch`

## Regions (Audio and MIDI)
- `track/get_regions`
- `region/get_info`
- `region/move`
- `region/copy`
- `region/resize`
- `region/split`
- `region/set_gain`
- `region/normalize`

## MIDI Regions and Notes
- `midi_region/add`
- `midi_note/add`
- `midi_note/list`
- `midi_note/edit`
- `midi_note/get_json`
- `midi_note/import_json`

## Running Lua

- `lua/run` (listed as `lua_run`) runs a chunk of Lua inside Ardour on the GUI thread.
- The chunk gets the bindings editor scripts get: `Session`, `Editor`, `ARDOUR`, `LuaDialog`, `ArdourUI`.
- Each call gets a fresh, sandboxed state. There is no `os`, `io`, `require` or file loading, and nothing is kept between calls.
- `code` is required. `timeoutSeconds` defaults to 10 and is kept between 0.1 and 120. A chunk that runs longer is stopped with an error.
- On success `structuredContent` is `{"ok":true,"output":"...","result":[...]}`. `output` is what the chunk printed. `result` holds the returned values as JSON.
- On failure it is `{"ok":false,"error":"...","output":"..."}` and `isError` is true.
- Tables become JSON arrays or objects. Ardour objects and functions come back as strings.
- The chunk can change the session. Avoid opening dialogs: the call only returns when the dialog is closed.

## Bulk MIDI JSON Notes

Use the JSON tools for fast note generation and round-trip editing:

- `midi_note/import_json`: bulk insert or layer many notes in one call.
- `midi_note/get_json`: export region notes in the same JSON shape for reuse or editing.
- Event timing is region-relative:
  - `bar: 1`, `b: 1` = first beat of the region.
  - `bar` is not absolute session bar; it is relative to region start.
- Beat and tick fields:
  - `b` is beat number in the bar and may be fractional. Example: `b: 1.5` is an off-beat 8th note in 4/4.
  - `t` is additional tick offset inside the beat, using `ticks_per_quarter`.
- Note length:
  - `l` is note length in Ardour beats and may be fractional. Example: `l: 0.5` is an 8th note in 4/4.
  - For melodic MIDI, omit `l` to use a default length of 1 beat.
- Repeat bars:
  - Use `{ "bar": 2, "repeat": 1 }` to copy all notes from relative bar 1 into relative bar 2.
  - A repeat item should only include `bar` and `repeat`; do not include note fields on the same item.
- Drum mode behavior:
  - `is_drum_mode` defaults to `false`; omit it for melodic parts, bass lines, chords, and other sustained MIDI.
  - When `is_drum_mode` is omitted, `channel` defaults to `1`.
  - Set `is_drum_mode: true` for drum grooves; note items do not need `l` unless you want a visible duration.
  - When `is_drum_mode: true`, omitted `channel` defaults to `10` with one-based channel numbering.
  - Imported drum hits default to zero-length notes (note-on and note-off at the same timestamp).
- Non-drum mode behavior:
  - Use `l` for sustained notes/chords instead of separate `note_on` and `note_off` events.

## Prompt Cookbook

Use these with your MCP-capable assistant to get started quickly.

## Session and Transport
- "Show transport state and current marker list."
- "Set loop from bar 32 for 8 bars and enable loop."
- "Go to marker Verse 2 and start playback."
- "Arm global record, then go to start."

## Track Setup
- "Create tracks for a live band: lead vocal, two backing vocals, two guitars, bass, stereo drums, stereo keys."
- "Pan backing vocals left/right and center the lead vocal."
- "Create a bus called Vocal verb and route sends from lead and backing vocals to it."

## Plugin Tasks
- "List available EQ plugins and add one to Rose."
- "Disable the compressor plugin on Rose."
- "Move EQ to post-fader on Rose."
- "Set send level from Frank to Vocal verb to -12 dB."

## Marker and Arrangement Tasks
- "Add marker Frank at bar 7 beat 3.5."
- "Rename marker Frank to Verse Lead-In."
- "Add arrangement section Solo 2 at bar 40."
- "Set punch range from bar 34 for 4 bars and hide it."

## Region and MIDI Tasks
- "Create a MIDI region on MCP MIDI Test from bar 3 for 2 bars."
- "Insert a C major up/down scale using 8th notes with velocity around 80."
- "Add 4 bars of steady drum groove in the existing drum MIDI region."
- "In bar 4, add solid quarter-note chords in the key of F on each beat."
- "Transpose dot-prefixed chord markers from G to A."
- "Move region Test Part A by 2.5 beats later on the same track."
- "Copy this region four times every two bars."

## Client Configuration

Client config formats change over time. Use these as quick examples and adjust to your CLI version.

## Codex CLI

Add from terminal:

```bash
codex mcp add ardour_http --url http://127.0.0.1:4820/mcp
```

File example (equivalent): `~/.codex/config.toml`

```toml
[mcp_servers.ardour_http]
url = "http://127.0.0.1:4820/mcp"
```

## Gemini CLI

Add from terminal:

```bash
gemini mcp add ardour-http http://127.0.0.1:4820/mcp --type http
```

Project file example (equivalent):

```json
{
  "mcpServers": {
    "ardour-http": {
      "url": "http://127.0.0.1:4820/mcp",
      "type": "http"
    }
  }
}
```

## Claude Desktop

In Claude Desktop, open `Settings > Developer` and add:

```json
{
  "mcpServers": {
    "ardour-http": {
      "command": "npx",
      "args": [
        "mcp-remote@latest",
        "http://127.0.0.1:4820/mcp"
      ]
    }
  }
}
```

## Ollama (local)

See https://docs.ollama.com/linux to install ollama

```bash
ollama serve

ollama pull qwen2.5:7b
python -m venv mcp-bridge
source  mcp-bridge/bin/activate
pip install --upgrade ollmcp
ollmcp -u http://localhost:4820/mcp
```

## Copilot CLI

Copilot CLI currently uses an interactive flow.

In Copilot CLI:

1. Run:

```text
/mcp add
```

2. Fill the form with:

- name: `ardour-http`
- URL: `http://127.0.0.1:4820/mcp`
- HTTP transport (not SSE)

## Notes for Client Compatibility

- Return payloads include both:
  - `structuredContent` for clients that consume structured MCP output
  - JSON-serialized `content[].text` fallback for text-only clients
- This is intentional for broader interoperability across CLI clients.

## Known Limitations

- Tooling is currently ID-based for most edit operations.
- Selected-region targeting is not implemented yet.
- This surface is experimental and will evolve based on user feedback.

## Safety

- A request to `/mcp` that carries an `Origin` header is refused with 403 unless the origin is `localhost`, `127.0.0.1` or `[::1]` (over http or https, any port). Native clients send no `Origin` and are not affected.

- For destructive edits (delete, move, normalize, overwrite), test first in duplicate sessions or snapshots.
- Use `session/save` and/or `session/quick_snapshot` before large automated edits.

## Hardware setup without UI automation

The following tools execute on Ardour's main event loop. They accept slash,
underscore and dotted aliases and expose their schemas through `tools/list`.

- `routing/list_ports`: live audio/MIDI ports, direction, physical status and connections.
- `routing/set_connection`: change one output/input connection without clearing other routing.
- `track/get_io`: route ports and monitoring choice (0 auto, 1 input, 2 disk, 3 cue).
- `track/set_monitoring`: choose `auto`, `input`, `disk` or `cue` for a track.
- `engine/set_buffer_size`: request 32–8192 frames with transport stopped. The backend may
  apply the request asynchronously; read `session/get_info` to confirm the final buffer size.
- `plugin/set_editor_visible`: show/hide a native plugin editor by route ID and plugin index.
- `control_surfaces/list`: inspect active surfaces and automatic activation.
- `control_surfaces/set_active`: activate/deactivate one surface. MCP cannot disable itself.
- `control_surfaces/set_auto_enable`: persist Ardour's global automatic surface activation
  preference. Existing active surfaces must be deactivated separately.

A plugin that opens Launchpad MIDI ports directly must own the device: disable
Ardour's native Novation Launchpad X surface and automatic surface activation before
connecting the plugin. This prevents the native surface from changing the layout or
lights. Explicitly enabled surfaces continue to work. Re-enable automatic activation
when returning to Ardour's native hardware control workflow.

For Chord Grid MIDI, use `plugin/get_description` to find **Launchpad enabled**, then
set it to 1 using `plugin/set_parameter`. The plugin connects on its message thread,
remembers its ports in saved state, and retries after unplug/replug. Route the plugin
track's MIDI output to a separate MIDI track containing an instrument; monitor input
on both and record-arm the destination to capture the generated chord notes.

Monitoring changes are also asynchronous; use `track/get_io` for readback. Save with
`session/save` after setup. State saving executes on the main event loop because
native plugin state may require that thread.

Validate a live test session with
`python3 tools/dev/verify-mcp-connections.py --track-id <MIDI-track-id>`.

`tools/dev/start-launchpad.py --session-root '/Volumes/um_ak/Chord Grid'`
opens the prepared `Launchpad Piano` session in `~/Applications/Ardour9.app` and
restores its live setup exclusively through MCP. It refuses to modify another open
session or a running transport. The launcher also reapplies the buffer size and
record arm, which Ardour does not necessarily restore on session open.

`plugin/get_description` reads output/meter values directly from the plugin when
there is no automation control; it must not report an invented zero. Output
parameters also include `displayValue` when the plugin provides formatted text.
Descriptor/formatting queries execute on the main thread for native VST3 controller
compatibility. Test a connected Chord Grid instance with
`verify-mcp-connections.py --track-id <id> --check-launchpad`.
