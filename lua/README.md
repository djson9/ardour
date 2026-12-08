# Lua scripts

Our own Ardour scripts: features built in Lua so they can be changed without
recompiling. Stock Ardour scripts stay in `share/scripts`.

## Layout

- `scripts/` - the scripts Ardour loads. Only put real scripts here: Ardour
  scans this folder.
- `tests/` - headless tests, run with a built tree's Lua runner.

## Scripts

| File | Kind | What it does |
| --- | --- | --- |
| `instrument_stack.lua` | action | Layers several instruments under one notes track, inside a group track. In the Add Track dialog as "Instrument Stack"; "Convert to Instrument Stack" in an instrument's right-click menu. |
| `key_range.lua` | plugin (MIDI filter) | "Key Range": lets through only the notes between a lowest and a highest key. |
| `set_key_range.lua` | action | "Key Range..." in an instrument's right-click menu: set the lowest and highest note with two knobs (or type them) and it puts `key_range.lua` before the instrument. |

## How Ardour finds them

Ardour loads user scripts from `~/Library/Preferences/Ardour9/scripts`. Link
that folder to `scripts/` in the checkout you want to use:

    ln -s /path/to/checkout/lua/scripts ~/Library/Preferences/Ardour9/scripts

Every build then sees the same scripts. Scripts check for the features they
need, so an older build shows fewer menu items rather than failing.

When edits take effect:

- An action used from the Add Track dialog or from a right-click menu is read
  from disk every time, so edits apply at once.
- An action assigned to an action slot or a key is compiled when assigned;
  assign it again after editing.
- A plugin script is read when Ardour starts. Instances already in a session
  keep the code they were created with.

## Writing a script

- Ardour stores an action's `factory` as bytecode, so define every helper
  inside it.
- `route_setup ()` puts an action in the Add Track dialog.
- `processor_menu (route, processor)` puts an action in a plugin's right-click
  menu. Return `nil` to stay out, or `{ label = "..." }`. The action then runs
  as `factory { route = ..., processor = ... }`.
- Group tracks are available as `ARDOUR.GroupTracks`.
- Routes and processors have no `:id ()`; use `:to_stateful ():id ()`.
- `LuaDialog` dropdowns sort their keys, and nested tables become submenus.
- `LuaDialog` has a `knob` widget on builds where `LuaDialog.Knob` is set:
  `{ type = "knob", key = ..., title = ..., min = ..., max = ..., default = ..., step = ..., digits = ..., unit = "Midi Note" }`.
  It is a knob with a text field: drag it (Shift drags slowly), scroll one step
  at a time, or type a value. With the "Midi Note" unit the field shows and
  takes note names as well as numbers.

## Tests

    lua/tests/run_headless.sh lua/tests/stack_test.lua

Each test prints PASS or FAIL lines and ends with ALL PASS; the runner's exit
status is 0 only then. Scratch sessions go in `build/lua-tests`. The tests use
the scripts in `lua/scripts`, but a plugin script (`key_range.lua`) is found by
name through the link above.
