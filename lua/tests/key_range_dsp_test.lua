-- Runs the Key Range plugin's dsp_run on hand-made MIDI and checks what comes out.
local fails = 0
local function check (name, cond) print ((cond and "PASS " or "FAIL ") .. name); if not cond then fails = fails + 1 end end
function ardour () end
assert (loadfile (os.getenv ("LUA_SCRIPTS_DIR") .. "/key_range.lua")) ()

local low, high = 48, 59
CtrlPorts = { array = function () return { low, high } end }
-- Feed events (lists of bytes) through one process cycle; returns what came out as text.
local function run (events)
  midiin, midiout = {}, {}
  for i, d in ipairs (events) do midiin[i] = { time = i, data = d } end
  dsp_run (nil, nil, 64)
  local out = {}
  for i, ev in ipairs (midiout) do out[i] = ev.time .. ":" .. table.concat (ev.data, ",") end
  return table.concat (out, " ")
end
local ON, OFF = 0x90, 0x80

check ("ioconfig is MIDI in, MIDI out, no audio", dsp_ioconfig ()[1].midi_in == 1 and dsp_ioconfig ()[1].midi_out == 1 and dsp_ioconfig ()[1].audio_in == 0 and dsp_ioconfig ()[1].audio_out == 0)
check ("two note parameters, defaulting to the whole keyboard", #dsp_params () == 2 and dsp_params ()[1].default == 0 and dsp_params ()[2].default == 127 and dsp_params ()[1].unit == "Midi Note")
check ("note inside passes, note above is dropped", run ({ { ON, 50, 100 }, { ON, 60, 100 } }) == "1:144,50,100")
check ("their releases: inside passes, the dropped note's release is dropped", run ({ { OFF, 50, 0 }, { OFF, 60, 0 } }) == "1:128,50,0")
check ("both ends of the range are included, their neighbours are not", run ({ { ON, 47, 1 }, { ON, 48, 1 }, { ON, 59, 1 }, { ON, 60, 1 } }) == "2:144,48,1 3:144,59,1")
run ({ { OFF, 48, 0 }, { OFF, 59, 0 } })
check ("controllers, pitch bend and program change pass", run ({ { 0xB0, 1, 64 }, { 0xE0, 0, 64 }, { 0xC0, 5 } }) == "1:176,1,64 2:224,0,64 3:192,5")
check ("order and times are kept", run ({ { 0xB0, 7, 1 }, { ON, 30, 9 }, { ON, 55, 9 }, { 0xB0, 7, 2 } }) == "1:176,7,1 3:144,55,9 4:176,7,2")
run ({ { OFF, 55, 0 } })

run ({ { ON, 50, 100 } })
low, high = 60, 72 -- the range moves away while the key is held
check ("a held note is still released after the range changes", run ({ { OFF, 50, 0 } }) == "1:128,50,0")
check ("a second release of the same note is dropped", run ({ { OFF, 50, 0 } }) == "")
check ("the new range applies to new notes", run ({ { ON, 50, 100 }, { ON, 64, 100 } }) == "2:144,64,100")
check ("a note-on at velocity 0 counts as the release", run ({ { ON, 64, 0 } }) == "1:144,64,0" and run ({ { ON, 64, 0 } }) == "")

low, high = 0, 127
run ({ { ON, 40, 100 } })
check ("channels are kept apart", run ({ { OFF + 1, 40, 0 } }) == "" and run ({ { OFF, 40, 0 } }) == "1:128,40,0")
run ({ { ON, 40, 100 } })
check ("key pressure follows a sounding note only", run ({ { 0xA0, 40, 50 }, { 0xA0, 41, 50 } }) == "1:160,40,50")
low, high = 70, 60
check ("an upside-down range lets no new note through", run ({ { ON, 65, 100 } }) == "")

print (fails == 0 and "ALL PASS" or ("FAILURES: " .. fails))
print ("DONE")
