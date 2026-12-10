-- Chord Grid <-> instrument settings.
--
-- Run by Ardour when a plug-in asks for it through the ArdourVST3::IHostScriptRequest
-- host extension (or via the MCP tool plugin_script_request). Ardour calls
--
--   plugin_request (route, requester, args_json)
--
-- on the GUI thread, with the track the plug-in is on, the plug-in's own processor
-- (may be nil) and the JSON arguments it sent. The returned JSON string is handed
-- back to the plug-in.
--
-- Actions (args.action):
--   "inspect"  describe the instrument after the requester (no side effects)
--   "learn"    save the instrument's complete state as a user preset named
--              args.label and reply with everything needed to restore it
--   "apply"    after the user confirms in a dialog, restore args.instrument (as
--              returned by "learn"): load the preset into the instrument, or swap
--              in the learned instrument plug-in first if a different one (or none)
--              is on the track.
--
-- Replies are {"ok":true,...} or {"ok":false,"error":"..."}; a declined dialog
-- replies {"ok":false,"cancelled":true}.

-------------------------------------------------------------------------------
-- Minimal JSON (objects, arrays, strings, numbers, booleans, null)

local json = {}
json.null = nil -- absent in the reply

local escapes = { ['"'] = '\\"', ['\\'] = '\\\\', ['\b'] = '\\b', ['\f'] = '\\f', ['\n'] = '\\n', ['\r'] = '\\r', ['\t'] = '\\t' }

local function encode_string (s)
	return '"' .. s:gsub ('[%c"\\]', function (c)
		return escapes[c] or string.format ("\\u%04x", c:byte ())
	end) .. '"'
end

function json.encode (v)
	local t = type (v)
	if t == "nil" then
		return "null"
	elseif t == "boolean" then
		return v and "true" or "false"
	elseif t == "number" then
		if v ~= v or v == math.huge or v == -math.huge then return "null" end
		if math.type and math.type (v) == "integer" then return tostring (v) end
		return string.format ("%.17g", v)
	elseif t == "string" then
		return encode_string (v)
	elseif t == "table" then
		if #v > 0 or next (v) == nil and getmetatable (v) == json.array_mt then
			local out = {}
			for i = 1, #v do out[i] = json.encode (v[i]) end
			return "[" .. table.concat (out, ",") .. "]"
		end
		local keys = {}
		for k in pairs (v) do keys[#keys + 1] = tostring (k) end
		table.sort (keys)
		local out = {}
		for _, k in ipairs (keys) do out[#out + 1] = encode_string (k) .. ":" .. json.encode (v[k]) end
		return "{" .. table.concat (out, ",") .. "}"
	end
	error ("cannot encode " .. t)
end

json.array_mt = {}

function json.decode (s)
	local pos = 1
	local function ws () pos = s:find ("[^ \t\r\n]", pos) or (#s + 1) end
	local function fail (what) error (string.format ("invalid JSON at %d: %s", pos, what)) end
	local value

	local function str ()
		local out, i = {}, pos + 1
		while true do
			local c = s:sub (i, i)
			if c == "" then fail ("unterminated string") end
			if c == '"' then pos = i + 1; return table.concat (out) end
			if c == "\\" then
				local e = s:sub (i + 1, i + 1)
				local map = { b = "\b", f = "\f", n = "\n", r = "\r", t = "\t", ['"'] = '"', ["\\"] = "\\", ["/"] = "/" }
				if map[e] then
					out[#out + 1] = map[e]; i = i + 2
				elseif e == "u" then
					local cp = tonumber (s:sub (i + 2, i + 5), 16) or fail ("bad \\u escape")
					i = i + 6
					if cp >= 0xD800 and cp <= 0xDBFF and s:sub (i, i + 1) == "\\u" then
						local lo = tonumber (s:sub (i + 2, i + 5), 16)
						if lo and lo >= 0xDC00 and lo <= 0xDFFF then
							cp = 0x10000 + (cp - 0xD800) * 0x400 + (lo - 0xDC00); i = i + 6
						end
					end
					out[#out + 1] = utf8.char (cp)
				else
					fail ("bad escape")
				end
			else
				out[#out + 1] = c; i = i + 1
			end
		end
	end

	function value ()
		ws ()
		local c = s:sub (pos, pos)
		if c == "{" then
			local obj = {}
			pos = pos + 1; ws ()
			if s:sub (pos, pos) == "}" then pos = pos + 1; return obj end
			while true do
				ws ()
				if s:sub (pos, pos) ~= '"' then fail ("expected key") end
				local k = str (); ws ()
				if s:sub (pos, pos) ~= ":" then fail ("expected ':'") end
				pos = pos + 1
				obj[k] = value (); ws ()
				local d = s:sub (pos, pos); pos = pos + 1
				if d == "}" then return obj end
				if d ~= "," then fail ("expected ',' or '}'") end
			end
		elseif c == "[" then
			local arr = setmetatable ({}, json.array_mt)
			pos = pos + 1; ws ()
			if s:sub (pos, pos) == "]" then pos = pos + 1; return arr end
			while true do
				arr[#arr + 1] = value (); ws ()
				local d = s:sub (pos, pos); pos = pos + 1
				if d == "]" then return arr end
				if d ~= "," then fail ("expected ',' or ']'") end
			end
		elseif c == '"' then
			return str ()
		elseif s:sub (pos, pos + 3) == "true" then pos = pos + 4; return true
		elseif s:sub (pos, pos + 4) == "false" then pos = pos + 5; return false
		elseif s:sub (pos, pos + 3) == "null" then pos = pos + 4; return nil
		else
			local num = s:match ("^-?%d+%.?%d*[eE]?[-+]?%d*", pos)
			if not num or num == "" then fail ("unexpected character") end
			pos = pos + #num
			return tonumber (num)
		end
	end

	local v = value (); ws ()
	if pos <= #s then fail ("trailing data") end
	return v
end

-------------------------------------------------------------------------------

local function reply (t) return json.encode (t) end
local function fail (msg) return json.encode ({ ok = false, error = msg }) end

local function processor_id (p)
	return p:to_stateful ():id ():to_s ()
end

-- The instrument this request is about: the first instrument plug-in after the
-- requesting plug-in, else the track's first instrument. Returns the
-- PluginInsert and its plug-in index (as used by Route:nth_plugin).
local function find_instrument (route, requester)
	local requester_id = (requester and not requester:isnil ()) and processor_id (requester) or nil
	local seen_requester = requester_id == nil
	local first
	local i = 0
	while true do
		local proc = route:nth_plugin (i)
		if proc:isnil () then break end
		local pi = proc:to_insert ()
		if requester_id and processor_id (proc) == requester_id then
			seen_requester = true
		elseif not pi:isnil () and pi:is_instrument () then
			if seen_requester then return pi, i end
			first = first or { pi, i }
		end
		i = i + 1
	end
	if first then return first[1], first[2] end
	return nil, nil
end

-- Route:add_processor_by_index counts the processors shown in the mixer strip;
-- return the index right after the requester (nil = append before the fader).
local function display_index_after (route, requester)
	if not requester or requester:isnil () then return nil end
	local want = processor_id (requester)
	local j, n = 0, 0
	while true do
		local proc = route:nth_processor (j)
		if proc:isnil () then return nil end
		if proc:display_to_user () then
			n = n + 1
			if processor_id (proc) == want then return n end
		end
		j = j + 1
	end
end

local function type_name (t)
	local ok, name = pcall (function () return ARDOUR.PluginType.name (t) end)
	return ok and name or tostring (t)
end

local function describe (route, pi, index)
	local plugin = pi:plugin (0)
	local info = plugin:get_info ()
	return {
		name = info.name,
		maker = info.creator,
		unique_id = info.unique_id,
		type = info.type,
		type_name = type_name (info.type),
		track = route:name (),
		slot = index,
	}
end

local function inspect (route, requester, args)
	local pi, index = find_instrument (route, requester)
	if not pi then
		return reply ({ ok = true, track = route:name (), instrument = json.null })
	end
	return reply ({ ok = true, track = route:name (), instrument = describe (route, pi, index) })
end

local function learn (route, requester, args)
	local pi, index = find_instrument (route, requester)
	if not pi then
		return fail ("No instrument plug-in on track \"" .. route:name () .. "\" to learn from.")
	end
	local label = args.label
	if type (label) ~= "string" or label == "" then
		label = "Chord Grid - " .. route:name ()
	end

	local plugin = pi:plugin (0)
	-- One preset per label: learning again replaces the earlier snapshot.
	if plugin:preset_by_label (label) then
		plugin:remove_preset (label)
	end
	local rec = plugin:save_preset (label)
	if not rec or not rec.valid or rec.uri == "" then
		return fail ("Could not save the settings of " .. plugin:name () .. " as a preset.")
	end

	local inst = describe (route, pi, index)
	inst.preset_uri = rec.uri
	inst.preset_label = rec.label
	inst.parameter_count = plugin:parameter_count ()
	return reply ({ ok = true, instrument = inst })
end

local function apply (route, requester, args)
	local inst = args.instrument
	if type (inst) ~= "table" or type (inst.unique_id) ~= "string" or type (inst.preset_uri) ~= "string" or type (inst.type) ~= "number" then
		return fail ("No learned instrument settings to apply.")
	end
	local name = inst.name or inst.unique_id
	local label = inst.preset_label or "learned settings"
	local track = route:name ()

	local pi = find_instrument (route, requester)
	local current = pi and pi:plugin (0)
	local same = current and current:unique_id () == inst.unique_id

	local msg
	if same then
		msg = string.format ("Load the learned settings \"%s\" into %s on track \"%s\"?\n\nThe instrument's current settings will be replaced.", label, name, track)
	elseif current then
		msg = string.format ("Replace %s with %s on track \"%s\" and load the learned settings \"%s\"?", current:name (), name, track, label)
	else
		msg = string.format ("Add %s to track \"%s\" with the learned settings \"%s\"?", name, track, label)
	end

	local md = LuaDialog.Message ("Chord Grid: Change Instrument", msg, LuaDialog.MessageType.Question, LuaDialog.ButtonType.Yes_No)
	local answer = md:run ()
	md = nil
	collectgarbage ()
	if answer ~= LuaDialog.Response.Yes then
		return reply ({ ok = false, cancelled = true })
	end

	-- The session may have changed while the dialog was open.
	pi = find_instrument (route, requester)
	current = pi and pi:plugin (0)
	same = current and current:unique_id () == inst.unique_id

	if same then
		local pr = current:preset_by_uri (inst.preset_uri)
		if not pr then
			return fail ("The learned preset \"" .. label .. "\" no longer exists. Learn the instrument again.")
		end
		if not current:load_preset (pr) then
			return fail ("Could not load \"" .. label .. "\" into " .. current:name () .. ".")
		end
		local _, index = find_instrument (route, requester)
		return reply ({ ok = true, applied = "preset", instrument = describe (route, pi, index) })
	end

	local np = ARDOUR.LuaAPI.new_plugin (Session, inst.unique_id, inst.type, "")
	if np:isnil () then
		return fail (name .. " is not installed (or not scanned) on this computer.")
	end
	local plugin = np:to_insert ():plugin (0)
	local pr = plugin:preset_by_uri (inst.preset_uri)
	if not pr then
		return fail ("The learned preset \"" .. label .. "\" no longer exists. Learn the instrument again.")
	end
	plugin:load_preset (pr)

	local rv
	if pi then
		rv = route:replace_processor (pi, np, nil)
	else
		rv = route:add_processor_by_index (np, display_index_after (route, requester) or -1, nil, true)
	end
	if rv ~= 0 then
		return fail ("Ardour could not insert " .. name .. " on track \"" .. track .. "\" (" .. tostring (rv) .. ").")
	end
	local npi, index = find_instrument (route, requester)
	return reply ({ ok = true, applied = pi and "replaced" or "added", instrument = npi and describe (route, npi, index) or json.null })
end

function plugin_request (route, requester, args_json)
	if not route or route:isnil () then
		return fail ("The requesting plug-in is not on a track.")
	end
	local ok, args = pcall (json.decode, (args_json and args_json ~= "") and args_json or "{}")
	if not ok or type (args) ~= "table" then
		return fail ("Bad request arguments: " .. tostring (args))
	end
	if args.action == "inspect" then return inspect (route, requester, args) end
	if args.action == "learn" then return learn (route, requester, args) end
	if args.action == "apply" then return apply (route, requester, args) end
	return fail ("Unknown action \"" .. tostring (args.action) .. "\" (expected inspect, learn or apply).")
end
