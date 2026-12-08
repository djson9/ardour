-- Oracle for the new Lua bindings (ARDOUR.GroupTracks.*, ARDOUR.LuaAPI.clone_processor, RouteList:push_back).
local dir = os.getenv ("LUA_TEST_TMP") .. "/bindings-session"
os.execute ("rm -rf '" .. dir .. "'")
assert (create_session (dir, "bindings", 48000))
local fails = 0
local function check (name, cond) print ((cond and "PASS " or "FAIL ") .. name); if not cond then fails = fails + 1 end end
local SYNTH = "https://community.ardour.org/node/7596"
local midi1 = ARDOUR.ChanCount (ARDOUR.DataType ("midi"), 1)
local nogrp = ARDOUR.RouteGroup ()
local pi = ARDOUR.LuaAPI.new_plugin_info (SYNTH, ARDOUR.PluginType.LV2)
ARDOUR.config ():set_ask_setup_instrument (false)

local notes = Session:new_midi_track (midi1, midi1, true, ARDOUR.PluginInfo (), nil, nogrp, 1, "Notes", ARDOUR.PresentationInfo.max_order, ARDOUR.TrackMode.Normal, true):front ()
local a = Session:new_midi_route (nogrp, 1, "Layer A", true, pi, nil, ARDOUR.PresentationInfo.Flag.MidiBus, ARDOUR.PresentationInfo.max_order):front ()
local b = Session:new_midi_route (nogrp, 1, "Layer B", true, pi, nil, ARDOUR.PresentationInfo.Flag.MidiBus, ARDOUR.PresentationInfo.max_order):front ()
check ("notes track is MIDI-only", notes:n_outputs ():n_audio () == 0)

-- RouteList can be built from Lua
local layers = ARDOUR.RouteList ()
layers:push_back (a); layers:push_back (b)
check ("RouteList push_back", layers:size () == 2)

-- create
local G = ARDOUR.GroupTracks
local group, ref = G.create (Session, layers, "")
check ("create returns a group", group ~= nil and not group:isnil () and G.is_group (group))
check ("create error empty", ref[3] == "")
check ("parent of layer is the group", G.parent (Session, a):to_stateful ():id ():to_s () == group:to_stateful ():id ():to_s ())
check ("children == 2", G.children (Session, group, false):size () == 2)
check ("layer A output feeds the group", a:output ():audio (0):connected_to (group:input ():audio (0):name ()))
check ("not collapsed", G.collapsed (group) == false)
G.set_collapsed (Session, group, true)
check ("collapsed after set", G.collapsed (group) == true)
G.set_collapsed (Session, group, false)

-- create failure reports its reason
local empty = ARDOUR.RouteList ()
local none, ref2 = G.create (Session, empty, "")
check ("create on empty list returns nil", none == nil or none:isnil ())
check ("create on empty list gives a reason", type (ref2[3]) == "string" and #ref2[3] > 0)

-- a MIDI-only track can join a group (membership only)
local one = ARDOUR.RouteList (); one:push_back (notes)
local ok, ref3 = G.insert_before (Session, one, a, "")
check ("insert_before MIDI-only ok", ok == true and ref3[4] == "")
check ("notes parent is the group", not G.parent (Session, notes):isnil () and G.parent (Session, notes):to_stateful ():id ():to_s () == group:to_stateful ():id ():to_s ())
check ("children == 3", G.children (Session, group, false):size () == 3)
check ("notes is first child", G.children (Session, group, false):front ():name () == "Notes")
check ("notes order right after group", notes:presentation_info_ptr ():order () == group:presentation_info_ptr ():order () + 1)

-- add (append) and ungroup
local c = Session:new_midi_route (nogrp, 1, "Layer C", true, pi, nil, ARDOUR.PresentationInfo.Flag.MidiBus, ARDOUR.PresentationInfo.max_order):front ()
local cl = ARDOUR.RouteList (); cl:push_back (c)
local ok2, ref4 = G.add (Session, cl, group, "")
check ("add ok", ok2 == true and ref4[4] == "")
check ("children == 4, C last", G.children (Session, group, false):size () == 4 and G.children (Session, group, false):back ():name () == "Layer C")
check ("layer C output feeds the group", c:output ():audio (0):connected_to (group:input ():audio (0):name ()))

-- clone_processor keeps plugin state
local src = a:nth_plugin (0)
ARDOUR.LuaAPI.set_processor_param (src, 0, 0.123)
local copy = ARDOUR.LuaAPI.clone_processor (Session, src)
check ("clone returns a processor", copy ~= nil and not copy:isnil ())
check ("clone is a different object", copy:to_stateful ():id ():to_s () ~= src:to_stateful ():id ():to_s ())
check ("clone is a plugin insert with same plugin", copy:to_insert ():plugin (0):unique_id () == src:to_insert ():plugin (0):unique_id ())
check ("clone keeps parameter 0", math.abs (ARDOUR.LuaAPI.get_processor_param (copy, 0, false) - ARDOUR.LuaAPI.get_processor_param (src, 0, false)) < 1e-6)
local d = Session:new_midi_route (nogrp, 1, "Layer D", true, ARDOUR.PluginInfo (), nil, ARDOUR.PresentationInfo.Flag.MidiBus, ARDOUR.PresentationInfo.max_order):front ()
check ("clone can be added to another route", d:add_processor_by_index (copy, 0, nil, true) == 0 and not d:nth_plugin (0):isnil ())
check ("clone of a non-plugin is nil", (function () local x = ARDOUR.LuaAPI.clone_processor (Session, a:amp ()); return x == nil or x:isnil () end) ())

local ok3, ref5 = G.ungroup (Session, group, "")
check ("ungroup ok", ok3 == true and ref5[3] == "")
check ("no parent after ungroup", G.parent (Session, a):isnil () and G.parent (Session, notes):isnil ())

print (fails == 0 and "ALL PASS" or ("FAILURES: " .. fails))
print ("DONE")
