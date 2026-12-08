ardour {
	["type"]    = "EditorAction",
	name        = "Set Key Range",
	license     = "MIT",
	author      = "davidson",
	description = [[Give an instrument part of the keyboard.

Right-click an instrument and choose "Key Range...", pick the lowest and the
highest note, and the instrument only plays notes in between. It works by
putting the "Key Range" plugin directly before the instrument; choosing the
whole keyboard takes the plugin away again.

Assigned to an action or a key, it works on the selected track's instrument.]]
}

-- Having processor_menu puts this script in the right-click menu of a plugin.
-- The item is offered on instruments and shows the range already set, if any.
function processor_menu (route, processor)
	local ok, item = pcall (factory ({ route = route, processor = processor, menu = true }))
	return ok and item or nil
end

-- Parameters, all optional:
--   route, processor  the instrument to work on (given by the right-click menu)
--   low, high         MIDI note numbers; given both, no dialog is shown
--   menu              only report the right-click item for this instrument
function factory (params) return function ()
	local p      = type (params) == "table" and params or {}
	local PLUGIN = "Key Range" -- the name of the filter plugin (key_range.lua)

	local function message (text)
		if LuaDialog then
			LuaDialog.Message ("Key Range", text, LuaDialog.MessageType.Info, LuaDialog.ButtonType.Close):run ()
		else
			print ("Key Range: " .. text)
		end
	end

	local function present (obj) return obj ~= nil and not obj:isnil () end
	local function same (a, b) return a:to_stateful ():id ():to_s () == b:to_stateful ():id ():to_s () end
	local function note_name (n) return ARDOUR.ParameterDescriptor.midi_note_name (n, true, true, false) end
	local function param (proc, which) return math.floor (ARDOUR.LuaAPI.get_processor_param (proc, which, false) + 0.5) end

	-- Where the instrument sits among the processors shown on its route, and
	-- the Key Range plugin directly before it, if there is one.
	local function locate (route, instrument)
		local index, before, i = 0, nil, 0
		while true do
			local proc = route:nth_processor (i)
			if proc:isnil () then return nil end
			if same (proc, instrument) then break end
			if proc:display_to_user () then
				index, before = index + 1, proc
			end
			i = i + 1
		end
		if before then
			local insert = before:to_insert ()
			if not insert:isnil () and insert:plugin (0):name () == PLUGIN then return index, before end
		end
		return index, nil
	end

	-- Make the instrument play only `low` to `high`. Returns true, or false and a reason.
	local function apply (route, instrument, low, high)
		if low > high then low, high = high, low end
		local index, filter = locate (route, instrument)
		if index == nil then return false, "That instrument is no longer on the track." end
		if low <= 0 and high >= 127 then
			if filter then route:remove_processor (filter, nil, true) end
			return true
		end
		if not filter then
			filter = ARDOUR.LuaAPI.new_luaproc (Session, PLUGIN)
			if not present (filter) then
				return false, "The \"" .. PLUGIN .. "\" plugin was not found. It is the file key_range.lua, which belongs next to this script."
			end
			if route:add_processor_by_index (filter, index, nil, true) ~= 0 then
				return false, "Could not add the \"" .. PLUGIN .. "\" plugin before the instrument."
			end
		end
		ARDOUR.LuaAPI.set_processor_param (filter, 0, low)
		ARDOUR.LuaAPI.set_processor_param (filter, 1, high)
		return true
	end

	-- Ask for the two notes. Returns low, high or nil when cancelled.
	local function ask (instrument_name, low, high)
		local rows = { { type = "label", title = instrument_name .. " plays only:", align = "left" } }
		if LuaDialog.Knob then
			-- a knob each, with a field that takes a note name ("C4") or number (60)
			rows[2] = { type = "knob", key = "low",  title = "Lowest note",  min = 0, max = 127, default = low,  unit = "Midi Note" }
			rows[3] = { type = "knob", key = "high", title = "Highest note", min = 0, max = 127, default = high, unit = "Midi Note" }
		else
			-- builds without the knob widget: note pickers, one submenu per octave
			local function label (n) return string.format ("%03d (%s)", n, note_name (n)) end
			local notes = {}
			for base = 0, 127, 12 do
				local top, octave = math.min (base + 11, 127), {}
				for n = base, top do octave[label (n)] = n end
				notes[string.format ("%03d-%03d (%s to %s)", base, top, note_name (base), note_name (top))] = octave
			end
			rows[2] = { type = "dropdown", key = "low",  title = "Lowest note",  values = notes, default = label (low) }
			rows[3] = { type = "dropdown", key = "high", title = "Highest note", values = notes, default = label (high) }
		end
		local rv = LuaDialog.Dialog ("Key Range", rows):run ()
		if not rv then return nil end
		return rv["low"], rv["high"]
	end

	local route, instrument = p["route"], p["processor"]

	if p["menu"] then
		if not present (route) or not present (instrument) then return nil end
		local insert = instrument:to_insert ()
		if insert:isnil () or not insert:is_instrument () then return nil end
		local index, filter = locate (route, instrument)
		if index == nil then return nil end
		if not filter then return { label = "Key Range..." } end
		return { label = "Key Range: " .. note_name (param (filter, 0)) .. " to " .. note_name (param (filter, 1)) .. " ..." }
	end

	if Session == nil then
		message ("Open a session first.")
		return
	end

	-- Run from an action or a key: use the selected track's instrument.
	if not present (route) and Editor ~= nil then
		for r in Editor:get_selection ().tracks:routelist ():iter () do
			route = r
			break
		end
		if present (route) then instrument = route:the_instrument () end
	end
	if not present (route) or not present (instrument) then
		message ("Select a track that has an instrument, or right-click the instrument.")
		return
	end

	local index, filter = locate (route, instrument)
	if index == nil then
		message ("That instrument is no longer on the track.")
		return
	end

	local low, high = p["low"], p["high"]
	if type (low) ~= "number" or type (high) ~= "number" then
		low, high = ask (instrument:display_name (),
			filter and param (filter, 0) or 0, filter and param (filter, 1) or 127)
		if low == nil then return end
	end

	local ok, why = apply (route, instrument, low, high)
	if not ok then message (why) end
end end
