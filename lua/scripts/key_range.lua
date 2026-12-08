ardour {
	["type"]    = "dsp",
	name        = "Key Range",
	category    = "Utility",
	license     = "MIT",
	author      = "Jay",
	description = [[
Lets through only the notes between a lowest and a highest key. Everything
that is not a note (controllers, pitch bend, program changes) passes untouched.

Put it before an instrument to give that instrument part of the keyboard, for
example one layer of an instrument stack. The "Key Range..." item in an
instrument's right-click menu adds and sets it for you.
]]
}

function dsp_ioconfig ()
	return { { midi_in = 1, midi_out = 1, audio_in = 0, audio_out = 0 } }
end

function dsp_params ()
	return {
		{ ["type"] = "input", name = "Lowest note",  min = 0, max = 127, default = 0,   integer = true, unit = "Midi Note" },
		{ ["type"] = "input", name = "Highest note", min = 0, max = 127, default = 127, integer = true, unit = "Midi Note" },
	}
end

-- Notes this plugin has let through and not yet seen released, counted per
-- channel and key. A release always follows its note out, even when the range
-- was changed while the key was down, so no note is left hanging.
local sounding = {}

function dsp_run (_, _, n_samples)
	local ctrl = CtrlPorts:array ()
	local low  = math.floor (ctrl[1] + 0.5)
	local high = math.floor (ctrl[2] + 0.5)
	local n = 0

	for _, ev in ipairs (midiin) do
		local d = ev["data"]
		local pass = true
		if #d == 3 then
			local kind = d[1] >> 4
			local key  = (d[1] & 15) * 128 + d[2]
			if kind == 9 and d[3] > 0 then            -- note on
				pass = d[2] >= low and d[2] <= high
				if pass then sounding[key] = (sounding[key] or 0) + 1 end
			elseif kind == 8 or kind == 9 then        -- note off (or note on at velocity 0)
				local count = sounding[key]
				pass = count ~= nil
				if count then sounding[key] = count > 1 and count - 1 or nil end
			elseif kind == 10 then                    -- pressure on one key
				pass = sounding[key] ~= nil
			end
		end
		if pass then
			n = n + 1
			midiout[n] = ev
		end
	end
end
