-- Runs the real wizard file headless: new stack, then convert an instrument track.
local dir = os.getenv ("LUA_TEST_TMP") .. "/stack-session"
os.execute ("rm -rf '" .. dir .. "'")
assert (create_session (dir, "stack", 48000))
local fails = 0
local function check (name, cond) print ((cond and "PASS " or "FAIL ") .. name); if not cond then fails = fails + 1 end end
function ardour () end
assert (loadfile (os.getenv ("LUA_SCRIPTS_DIR") .. "/instrument_stack.lua")) ()
local SYNTH  = { type = ARDOUR.PluginType.LV2, id = "https://community.ardour.org/node/7596" }
local SPIKE  = { type = ARDOUR.PluginType.Lua, id = "382eda1e40b24338cd7027647fb157588a2829be" }
local SIMPLE = { type = ARDOUR.PluginType.Lua, id = "3fb54f1e813815ca13fff2b93db36a7e2b77f7f9" }
local G = ARDOUR.GroupTracks
local function same (a, b) return a:to_stateful ():id ():to_s () == b:to_stateful ():id ():to_s () end
local function names (list) local t = {} for r in list:iter () do t[#t + 1] = r:name () end return table.concat (t, " | ") end
local function kids (group) local t = {} for r in G.children (Session, group, false):iter () do t[#t + 1] = r end return t end
local function colour (r) return r:presentation_info_ptr ():color () end
local function dump ()
  local rows = {}
  for r in Session:get_routes ():iter () do rows[#rows + 1] = { r:presentation_info_ptr ():order (), r:name () } end
  table.sort (rows, function (a, b) return a[1] < b[1] end)
  for _, r in ipairs (rows) do print ("   order " .. r[1] .. "  " .. r[2]) end
end

print ("== new stack")
factory ({ name = "Pad", layers = { SYNTH, SIMPLE, SPIKE } }) ()
local pad   = Session:route_by_name ("Pad")
local l1    = Session:route_by_name ("ACE Reasonable Synth")
local l2    = Session:route_by_name ("Simple Synth")
local group = Session:route_by_name ("Pad Stack")
check ("routes exist", not pad:isnil () and not l1:isnil () and not l2:isnil () and not group:isnil ())
check ("group is a group track", G.is_group (group))
check ("children in order: notes, then three layers", names (G.children (Session, group, false)) == "Pad | ACE Reasonable Synth | Simple Synth | Spike Synth")
local l3 = Session:route_by_name ("Spike Synth")
check ("mono instrument layer is stereo into the group", l3:n_outputs ():n_audio () == 2 and l3:output ():audio (0):connected_to (group:input ():audio (0):name ()) and l3:output ():audio (1):connected_to (group:input ():audio (1):name ()))
check ("notes feed both layers", pad:output ():midi (0):connected_to (l1:input ():midi (0):name ()) and pad:output ():midi (0):connected_to (l2:input ():midi (0):name ()))
check ("layers feed the group", l1:output ():audio (0):connected_to (group:input ():audio (0):name ()) and l2:output ():audio (1):connected_to (group:input ():audio (1):name ()))
check ("group feeds master", group:output ():audio (0):connected_to (Session:master_out ():input ():audio (0):name ()))
check ("setup prompt setting restored", ARDOUR.config ():get_ask_setup_instrument () == true)
dump ()

print ("== stack name")
factory ({ name = "Bass Stack", layers = { SIMPLE } }) ()
check ("\"Bass Stack\" gives a track Bass in a group Bass Stack", not Session:route_by_name ("Bass"):to_track ():isnil () and G.is_group (Session:route_by_name ("Bass Stack")) and Session:route_by_name ("Bass Stack Stack"):isnil ())
factory ({ layers = { SIMPLE } }) ()
check ("no name gives Instrument in Instrument Stack", not Session:route_by_name ("Instrument"):to_track ():isnil () and G.is_group (Session:route_by_name ("Instrument Stack")))

print ("== convert")
local midi1 = ARDOUR.ChanCount (ARDOUR.DataType ("midi"), 1)
local keys = Session:new_midi_track (midi1, ARDOUR.ChanCount (ARDOUR.DataType ("audio"), 2), true,
  ARDOUR.LuaAPI.new_plugin_info (SYNTH.id, SYNTH.type), nil, ARDOUR.RouteGroup (), 1, "Keys", 0, ARDOUR.TrackMode.Normal, true):front ()
local eq = ARDOUR.LuaAPI.new_plugin (Session, "urn:ardour:a-eq", ARDOUR.PluginType.LV2, "")
check ("test setup: eq added after the instrument", keys:add_processor_by_index (eq, 1, nil, true) == 0 and keys:nth_plugin (1):display_name () == eq:display_name ())
ARDOUR.LuaAPI.set_processor_param (eq, 1, -7.5)
local eq_before = ARDOUR.LuaAPI.get_processor_param (eq, 1, false)
keys:gain_control ():set_value (0.5, PBD.GroupControlDisposition.NoGroup)
keys:presentation_info_ptr ():set_color (0x2a8576ff)
print ("   before: outputs audio " .. keys:n_outputs ():n_audio () .. " midi " .. keys:n_outputs ():n_midi () .. ", order " .. keys:presentation_info_ptr ():order () .. ", eq param " .. eq_before)
factory ({ route = keys, processor = keys:the_instrument (), layers = { SIMPLE, SPIKE } }) ()
local kg = Session:route_by_name ("Keys Stack")
check ("group exists", not kg:isnil ())
local kk = kids (kg)
local k1, k2, k3 = kk[2], kk[3], kk[4]
check ("four children: the track, then three layers", #kk == 4 and same (kk[1], keys))
-- The first stack already uses these instrument names, so Ardour numbers the second set.
print ("   layer names: " .. names (G.children (Session, kg, false)))
check ("layers are named after their instruments", k1:name ():find ("^ACE Reasonable Synth") ~= nil and k2:name ():find ("^Simple Synth") ~= nil and k3:name ():find ("^Spike Synth") ~= nil)
check ("one colour for the stack: group and track match, layers are a darker shade", colour (kg) == 0x2a8576ff and colour (keys) == 0x2a8576ff and colour (k1) == 0x1d5d53ff and colour (k2) == colour (k1) and colour (k3) == colour (k1))
check ("track kept its name and has no plugins left", not Session:route_by_name ("Keys"):to_track ():isnil () and keys:nth_plugin (0):isnil ())
check ("track outputs are MIDI only", keys:n_outputs ():n_audio () == 0 and keys:n_outputs ():n_midi () == 1)
check ("layer 1 has instrument then eq", not k1:nth_plugin (1):isnil () and k1:nth_plugin (0):display_name () == "ACE Reasonable Synth" and k1:nth_plugin (1):display_name () == eq:display_name ())
check ("layer 1 has stereo audio out", k1:n_outputs ():n_audio () == 2)
check ("eq setting survived the move", not k1:nth_plugin (1):isnil () and math.abs (ARDOUR.LuaAPI.get_processor_param (k1:nth_plugin (1), 1, false) - eq_before) < 1e-4)
check ("notes feed both layers", keys:output ():midi (0):connected_to (k1:input ():midi (0):name ()) and keys:output ():midi (0):connected_to (k2:input ():midi (0):name ()))
check ("layers feed the group", k1:output ():audio (0):connected_to (kg:input ():audio (0):name ()) and k2:output ():audio (0):connected_to (kg:input ():audio (0):name ()))
check ("group took the track's level", math.abs (kg:gain_control ():get_value () - 0.5) < 1e-6 and math.abs (keys:gain_control ():get_value () - 1.0) < 1e-6)
check ("stack sits where the track was (first)", kg:presentation_info_ptr ():order () == 0 and keys:presentation_info_ptr ():order () == 1)
dump ()

Session:save_state ("", false, false, false, false, false)
print (fails == 0 and "ALL PASS" or ("FAILURES: " .. fails))
print ("DONE")
