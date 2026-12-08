-- Runs the real "Set Key Range" script headless against an instrument track.
local dir = os.getenv ("LUA_TEST_TMP") .. "/key-range-session"
os.execute ("rm -rf '" .. dir .. "'")
assert (create_session (dir, "keyrange", 48000))
local fails = 0
local function check (name, cond) print ((cond and "PASS " or "FAIL ") .. name); if not cond then fails = fails + 1 end end
function ardour () end
assert (loadfile (os.getenv ("LUA_SCRIPTS_DIR") .. "/set_key_range.lua")) ()
local SYNTH = { type = ARDOUR.PluginType.LV2, id = "https://community.ardour.org/node/7596" }
local function name (n) return ARDOUR.ParameterDescriptor.midi_note_name (n, true, true, false) end
local function plugins (route)
  local t, i = {}, 0
  while not route:nth_plugin (i):isnil () do t[#t + 1] = route:nth_plugin (i):display_name (); i = i + 1 end
  return table.concat (t, " | ")
end
local function value (proc, which) return ARDOUR.LuaAPI.get_processor_param (proc, which, false) end

local midi1 = ARDOUR.ChanCount (ARDOUR.DataType ("midi"), 1)
local keys = Session:new_midi_track (midi1, ARDOUR.ChanCount (ARDOUR.DataType ("audio"), 2), true,
  ARDOUR.LuaAPI.new_plugin_info (SYNTH.id, SYNTH.type), nil, ARDOUR.RouteGroup (), 1, "Keys", 0, ARDOUR.TrackMode.Normal, true):front ()
local synth = keys:the_instrument ()
check ("test setup: the track has only its instrument", plugins (keys) == "ACE Reasonable Synth")

check ("menu item on an instrument with no range", processor_menu (keys, synth).label == "Key Range...")
factory ({ route = keys, processor = synth, low = 36, high = 59 }) ()
check ("the filter was added directly before the instrument", plugins (keys) == "Key Range | ACE Reasonable Synth")
local filter = keys:nth_plugin (0)
check ("its range is the one asked for", value (filter, 0) == 36 and value (filter, 1) == 59)
print ("   menu label: " .. processor_menu (keys, synth).label)
check ("menu item shows the range", processor_menu (keys, synth).label == "Key Range: " .. name (36) .. " to " .. name (59) .. " ...")
check ("no menu item on the filter itself", processor_menu (keys, filter) == nil)

factory ({ route = keys, processor = synth, low = 72, high = 60 }) ()
check ("setting it again changes the same filter (and sorts the ends)", plugins (keys) == "Key Range | ACE Reasonable Synth" and value (keys:nth_plugin (0), 0) == 60 and value (keys:nth_plugin (0), 1) == 72)

factory ({ route = keys, processor = synth, low = 0, high = 127 }) ()
check ("the whole keyboard removes the filter", plugins (keys) == "ACE Reasonable Synth")

local eq = ARDOUR.LuaAPI.new_plugin (Session, "urn:ardour:a-eq", ARDOUR.PluginType.LV2, "")
check ("test setup: eq added after the instrument", keys:add_processor_by_index (eq, 1, nil, true) == 0)
check ("no menu item on an effect", processor_menu (keys, eq) == nil)
factory ({ route = keys, processor = synth, low = 48, high = 71 }) ()
check ("with other plugins on the track the filter still lands before the instrument", plugins (keys) == "Key Range | ACE Reasonable Synth | " .. eq:display_name ())

Session:save_state ("", false, false, false, false, false)
print (fails == 0 and "ALL PASS" or ("FAILURES: " .. fails))
print ("DONE")
