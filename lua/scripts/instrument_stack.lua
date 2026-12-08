ardour {
	["type"]    = "EditorAction",
	name        = "Instrument Stack",
	license     = "MIT",
	author      = "davidson",
	description = [[Layer several instruments under one MIDI track.

A stack is a group track holding a notes track (no instrument) and one
instrument bus per layer, each fed from the notes track. The group is the
stack's fader and moves, folds and nests like any other group.

Use it from Add Track to make a new stack, or right-click an instrument and
choose "Convert to Instrument Stack" to turn an existing instrument track into
one: its instrument and the plugins after it become the first layer.]]
}

-- Having route_setup makes this script appear in the Add Track dialog,
-- which re-reads this file from disk every time it is used.
function route_setup ()
	return {
		['name']      = 'Instrument Stack',
		['insert_at'] = ARDOUR.PresentationInfo.max_order,
	}
end

-- Having processor_menu puts this script in the right-click menu of a plugin.
-- Return nil to stay out of the menu for this plugin.
function processor_menu (route, processor)
	if ARDOUR.GroupTracks == nil or ARDOUR.LuaAPI.clone_processor == nil then return nil end
	if route == nil or processor == nil or route:isnil () or processor:isnil () then return nil end
	local insert = processor:to_insert ()
	if insert:isnil () or not insert:is_instrument () then return nil end
	local track = route:to_track ()
	if track:isnil () or track:to_midi_track ():isnil () then return nil end
	return { label = "Convert to Instrument Stack" }
end

-- Everything the action needs lives inside factory(): Ardour stores the
-- returned function as bytecode, so it cannot see file-level locals.
function factory (params) return function ()
	local MAX_LAYERS = 4
	local LAYER_SHADE = 0.7 -- layers are this much of the stack colour's brightness
	local NONE       = "(none)"
	local p          = type (params) == "table" and params or {}
	local grouping   = ARDOUR.GroupTracks ~= nil -- older builds have no Lua access to group tracks

	local function message (text)
		if LuaDialog then
			LuaDialog.Message ("Instrument Stack", text, LuaDialog.MessageType.Info, LuaDialog.ButtonType.Close):run ()
		else
			print ("Instrument Stack: " .. text)
		end
	end

	if Session == nil then
		message ("Open a session first.")
		return
	end

	local function present (obj) return obj ~= nil and not obj:isnil () end

	---------------------------------------------------------------------------
	-- Choosing instruments
	---------------------------------------------------------------------------

	-- Instruments Ardour knows about, without the duplicates list_plugins() returns.
	local function known_instruments ()
		local list, seen = {}, {}
		for pi in ARDOUR.LuaAPI.list_plugins ():iter () do
			if pi:is_instrument () then
				local id = tostring (pi.type) .. "|" .. pi.unique_id
				if not seen[id] then
					seen[id] = true
					list[#list + 1] = pi
				end
			end
		end
		return list
	end

	local function type_name (t)
		local ok, n = pcall (ARDOUR.PluginType.name, t, true)
		if ok and type (n) == "string" and n ~= "" then return n end
		return tostring (t)
	end

	-- Dropdown menu of instruments. A short list is flat; a long one gets a
	-- submenu per maker. Labels must be unique, so the plugin format is added
	-- when two instruments share a name.
	local function instrument_menu (instruments)
		local count = {}
		for _, pi in ipairs (instruments) do count[pi.name] = (count[pi.name] or 0) + 1 end
		local menu = { [NONE] = 0 }
		for i, pi in ipairs (instruments) do
			local label = pi.name
			if count[pi.name] > 1 then label = label .. " (" .. type_name (pi.type) .. ")" end
			if #instruments <= 16 then
				menu[label] = i
			else
				local maker = pi.creator ~= "" and pi.creator or "Unknown maker"
				menu[maker] = menu[maker] or {}
				menu[maker][label] = i
			end
		end
		return menu
	end

	-- Scripted use: layers = { {type = ARDOUR.PluginType.LV2, id = "uri"}, ... }
	local function layers_from_params ()
		local chosen = {}
		for _, want in ipairs (p["layers"]) do
			local pi = ARDOUR.LuaAPI.new_plugin_info (want.id, want.type)
			if pi:isnil () then
				message ("Plugin not found: " .. tostring (want.id))
				return nil
			end
			chosen[#chosen + 1] = pi
		end
		return chosen
	end

	-- Ask for up to `slots` instruments, labelling the rows from `first_number`.
	-- Returns a list of PluginInfo and the dialog's other answers, or nil on cancel.
	local function ask_layers (title, first_number, slots, extra_rows)
		local instruments = known_instruments ()
		if #instruments == 0 then
			message ("No instrument plugins were found.")
			return nil
		end
		local menu = instrument_menu (instruments)
		local form = {}
		for _, row in ipairs (extra_rows or {}) do form[#form + 1] = row end
		for i = 1, slots do
			form[#form + 1] = { type = "dropdown", key = "layer" .. i, title = "Layer " .. (first_number + i - 1), values = menu, default = NONE }
		end
		local rv = LuaDialog.Dialog (title, form):run ()
		if not rv then return nil end
		local chosen = {}
		for i = 1, slots do
			local idx = rv["layer" .. i]
			if type (idx) == "number" and idx > 0 then chosen[#chosen + 1] = instruments[idx] end
		end
		return chosen, rv
	end

	---------------------------------------------------------------------------
	-- Building blocks
	---------------------------------------------------------------------------

	local midi1    = ARDOUR.ChanCount (ARDOUR.DataType ("midi"), 1)
	local no_group = ARDOUR.RouteGroup ()
	local END      = ARDOUR.PresentationInfo.max_order

	-- Ardour normally asks how to set up each multi-output instrument. A stack
	-- wants plain stereo layers, so that prompt is off while `fn` runs.
	local function without_setup_prompt (fn)
		local config = ARDOUR.config ()
		local ask    = config:get_ask_setup_instrument ()
		config:set_ask_setup_instrument (false)
		local ok, err = pcall (fn)
		config:set_ask_setup_instrument (ask)
		if not ok then message ("Something went wrong: " .. tostring (err)) end
		return ok
	end

	-- Inside a group the stack's name is already on show, so a layer is named
	-- after its instrument alone.
	local function layer_name (stack, instrument)
		return grouping and instrument or (stack .. " - " .. instrument)
	end

	-- A MIDI bus holding one instrument (or none, when `pi` is nil).
	local function new_layer (name, pi, order)
		local ok, routes = pcall (Session.new_midi_route, Session, no_group, 1, name, true,
			pi or ARDOUR.PluginInfo (), nil, ARDOUR.PresentationInfo.Flag.MidiBus, order)
		local bus = ok and routes:front () or nil
		if present (bus) then return bus end
		return nil
	end

	-- Feed every layer from the notes track and from nothing else.
	local function feed (notes, layers)
		local out = notes:output ():midi (0)
		for _, bus in ipairs (layers) do
			bus:input ():disconnect_all ()
			out:connect (bus:input ():midi (0):name ())
		end
	end

	local function route_list (routes)
		local list = ARDOUR.RouteList ()
		for _, r in ipairs (routes) do list:push_back (r) end
		return list
	end

	-- Put the layers in a new group track, move the group to where the notes
	-- track is, then make the notes track the group's first child.
	-- Returns the group, or nil and a reason.
	local function group_stack (name, notes, layers)
		local G = ARDOUR.GroupTracks
		local group, ref = G.create (Session, route_list (layers), "")
		if not present (group) then return nil, ref[3] end
		group:set_name (name)
		local ok, r = G.insert_before (Session, route_list ({ group }), notes, "")
		if not ok and r[4] ~= "" then return group, r[4] end
		ok, r = G.insert_before (Session, route_list ({ notes }), layers[1], "")
		if not ok and r[4] ~= "" then return group, r[4] end
		return group, nil
	end

	-- For builds without group tracks: an ordinary audio bus that sums the layers.
	local function mix_bus (name, layers)
		local ok, routes = pcall (Session.new_audio_route, Session, 2, 2, no_group, 1, name,
			ARDOUR.PresentationInfo.Flag.AudioBus, END)
		local mix = ok and routes:front () or nil
		if not present (mix) then return nil end
		mix:input ():disconnect_all ()
		for _, bus in ipairs (layers) do
			local outs = bus:n_outputs ():n_audio ()
			if outs > 0 then
				bus:output ():disconnect_all ()
				bus:output ():audio (0):connect (mix:input ():audio (0):name ())
				-- a mono instrument goes to both sides
				bus:output ():audio (outs > 1 and 1 or 0):connect (mix:input ():audio (1):name ())
			end
		end
		return mix
	end

	-- Where a route's audio outputs go: one list of port names per side.
	-- A mono route counts as feeding both sides from its one output.
	local function output_targets (route)
		local out, n = route:output (), route:n_outputs ():n_audio ()
		if n == 0 then return nil end
		local sides = {}
		for side = 0, 1 do
			local port = out:audio (math.min (side, n - 1))
			local _, ref = Session:engine ():get_connections (port:name (), C.StringVector ())
			local names = {}
			for name in ref[2]:iter () do names[#names + 1] = name end
			sides[side + 1] = names
		end
		return sides
	end

	-- A group only accepts members whose outputs match. Give every layer the
	-- same stereo output to `targets`; a mono instrument gets a second output
	-- so it sits in the middle of a stereo layer.
	local function match_outputs (layers, targets)
		if targets == nil then
			local master = Session:master_out ()
			if present (master) and master:input ():n_ports ():n_audio () >= 2 then
				targets = { { master:input ():audio (0):name () }, { master:input ():audio (1):name () } }
			else
				targets = output_targets (layers[1]) or { {}, {} }
			end
		end
		for _, bus in ipairs (layers) do
			local out = bus:output ()
			if out:n_ports ():n_audio () == 1 then
				-- Strict I/O pins a mono instrument's bus to one output.
				if bus:strict_io () then bus:set_strict_io (false) end
				out:add_port ("", ARDOUR.DataType ("audio"))
			end
			if out:n_ports ():n_audio () == 2 then
				for side = 0, 1 do
					local port = out:audio (side)
					port:disconnect_all ()
					for _, name in ipairs (targets[side + 1]) do port:connect (name) end
				end
			end
		end
	end

	local function shade (rgba, factor)
		local function part (shift) return math.floor (((rgba >> shift) & 0xff) * factor + 0.5) end
		return (part (24) << 24) | (part (16) << 16) | (part (8) << 8) | 0xff
	end

	-- One colour for the whole stack, so it reads as a single thing: the notes
	-- track's colour on the group and the notes track, a darker shade of it on
	-- the layers.
	local function paint (top, notes, layers)
		local colour = notes:presentation_info_ptr ():color ()
		if colour == 0 then return end -- no colour yet (no editor window)
		notes:presentation_info_ptr ():set_color (colour)
		top:presentation_info_ptr ():set_color (colour)
		for _, bus in ipairs (layers) do
			bus:presentation_info_ptr ():set_color (shade (colour, LAYER_SHADE))
		end
	end

	-- Shared ending: wire the layers, gather them under one fader, refresh the view.
	-- Returns the group (or mix bus) and an optional warning.
	local function finish (name, notes, layers, targets)
		feed (notes, layers)
		local top, warning
		if grouping then
			match_outputs (layers, targets)
			top, warning = group_stack (name .. " Stack", notes, layers)
		else
			top = mix_bus (name .. " Mix", layers)
		end
		if present (top) then paint (top, notes, layers) end
		if Editor ~= nil and Editor.queue_redisplay_track_views then
			pcall (Editor.queue_redisplay_track_views, Editor)
		end
		return top, warning
	end

	---------------------------------------------------------------------------
	-- Convert an existing instrument track (right-click on its instrument)
	---------------------------------------------------------------------------

	local function convert (route, clicked)
		local track = route:to_track ()
		if track:isnil () or track:to_midi_track ():isnil () then
			message ("Only an instrument on a MIDI track can become a stack.")
			return
		end
		if ARDOUR.LuaAPI.clone_processor == nil or not grouping then
			message ("This build of Ardour cannot convert a track to a stack.")
			return
		end
		if not Session:transport_stopped_or_stopping () or Session:actively_recording () then
			message ("Stop playback and recording first.")
			return
		end

		-- The instrument and every plugin after it move to the first layer.
		-- Anything else after the instrument (a send, an insert, a rack) would
		-- be left processing silence, so refuse rather than break the track.
		local moving, seen_instrument = {}, false
		local i = 0
		while true do
			local proc = route:nth_processor (i)
			if proc:isnil () then break end
			if proc:to_stateful ():id ():to_s () == clicked:to_stateful ():id ():to_s () then seen_instrument = true end
			if seen_instrument then
				if not proc:to_insert ():isnil () then
					moving[#moving + 1] = proc
				elseif proc:display_to_user () and proc:to_amp ():isnil () then
					message ("\"" .. proc:display_name () .. "\" comes after the instrument and cannot be moved to a layer. Remove it or move it before the instrument, then try again.")
					return
				end
			end
			i = i + 1
		end
		if #moving == 0 then
			message ("That instrument is no longer on the track.")
			return
		end

		local name       = route:name ()
		local instrument = moving[1]:display_name ()

		local extra
		if type (p["layers"]) == "table" then
			extra = layers_from_params ()
		else
			extra = ask_layers ("Convert \"" .. name .. "\" to a stack", 2, MAX_LAYERS - 1, {
				{ type = "label", title = "Layer 1:  " .. instrument .. (#moving > 1 and ("  + " .. (#moving - 1) .. " more") or ""), align = "left" },
			})
		end
		if extra == nil then return end

		local layers, failed, top, warning = {}, {}, nil, nil
		local ok = without_setup_prompt (function ()
			-- First layer: copies of the track's plugins, state included. The
			-- originals stay in place until every copy has been added.
			local first = new_layer (layer_name (name, instrument), nil, END)
			if not first then error ("could not create the first layer") end
			for n, proc in ipairs (moving) do
				local copy = ARDOUR.LuaAPI.clone_processor (Session, proc)
				if not present (copy) or first:add_processor_by_index (copy, n - 1, nil, true) ~= 0 then
					Session:remove_route (first)
					error ("could not copy \"" .. proc:display_name () .. "\"; the track was left unchanged")
				end
			end
			layers[1] = first

			for _, pi in ipairs (extra) do
				local bus = new_layer (layer_name (name, pi.name), pi, END)
				if bus then layers[#layers + 1] = bus else failed[#failed + 1] = pi.name end
			end

			-- The copies are in place: take the originals off the track, last first.
			for n = #moving, 1, -1 do
				route:remove_processor (moving[n], nil, true)
			end

			-- The track now carries notes only: one MIDI output, no audio outputs.
			-- The stack will play to wherever the track's audio went.
			local targets = output_targets (route)
			local out = route:output ()
			if out:n_ports ():n_midi () == 0 then out:add_port ("", ARDOUR.DataType ("midi")) end
			while out:n_ports ():n_audio () > 0 do
				out:remove_port (out:audio (out:n_ports ():n_audio () - 1))
			end

			top, warning = finish (name, route, layers, targets)

			-- Keep the level the track had: its fader did the job the group's
			-- fader does now.
			if present (top) then
				local alone = PBD.GroupControlDisposition.NoGroup
				top:gain_control ():set_value (route:gain_control ():get_value (), alone)
				route:gain_control ():set_value (1.0, alone)
			end
		end)
		if not ok then return end

		if #failed > 0 then message ("Could not create: " .. table.concat (failed, ", ")) end
		if warning and warning ~= "" then message ("The stack was made, but not grouped: " .. warning) end
	end

	---------------------------------------------------------------------------
	-- Make a new stack (Add Track dialog, or an action slot)
	---------------------------------------------------------------------------

	local function create ()
		local name      = p["name"]
		local insert_at = p["insert_at"] or END
		local chosen

		if type (p["layers"]) == "table" then
			chosen = layers_from_params ()
			name = name or "Stack"
		else
			local rows = {}
			if name == nil then
				rows[1] = { type = "entry", key = "name", default = "Instrument Stack", title = "Stack name" }
			end
			local rv
			chosen, rv = ask_layers ("Instrument Stack", 1, MAX_LAYERS, rows)
			if chosen then name = name or rv["name"] end
		end
		if chosen == nil then return end
		-- "Pad" and "Pad Stack" both give a track "Pad" in a group "Pad Stack".
		name = (name or ""):gsub ("%s*[Ss]tack%s*$", "")
		if name == "" then name = "Instrument" end
		if #chosen == 0 then
			message ("Choose at least one instrument.")
			return
		end

		local failed, warning = {}, nil
		local ok = without_setup_prompt (function ()
			local tracks = Session:new_midi_track (midi1, midi1, true, ARDOUR.PluginInfo (), nil,
				no_group, 1, name, insert_at, ARDOUR.TrackMode.Normal, true)
			local notes = tracks:front ()
			if not present (notes) then error ("could not create the notes track") end

			local layers = {}
			for _, pi in ipairs (chosen) do
				local bus = new_layer (layer_name (name, pi.name), pi, END)
				if bus then layers[#layers + 1] = bus else failed[#failed + 1] = pi.name end
			end
			if #layers == 0 then error ("none of the instruments could be loaded") end

			local _
			_, warning = finish (name, notes, layers)
		end)
		if not ok then return end

		if #failed > 0 then message ("Could not create: " .. table.concat (failed, ", ")) end
		if warning and warning ~= "" then message ("The stack was made, but not grouped: " .. warning) end
	end

	if present (p["processor"]) and present (p["route"]) then
		convert (p["route"], p["processor"])
	else
		create ()
	end
end end
