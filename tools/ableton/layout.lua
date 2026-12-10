-- Create tracks with Ardour's own session library before adding the imported regions.
local session = assert(create_session(assert(arg[1]), assert(arg[2]), assert(tonumber(arg[3]))))
local group = ARDOUR.RouteGroup()
for line in io.lines(assert(arg[4])) do
    local kind, channels, name = line:match("^([am])\t([12])\t(.+)$")
    assert(kind, "Invalid track table")
    local tracks
    if kind == "a" then
        tracks = session:new_audio_track(tonumber(channels), 2, group, 1, name,
            ARDOUR.PresentationInfo.max_order, ARDOUR.TrackMode.Normal, false)
    else
        tracks = session:new_midi_track(
            ARDOUR.ChanCount(ARDOUR.DataType("midi"), 1),
            ARDOUR.ChanCount(ARDOUR.DataType("audio"), 2), false,
            ARDOUR.PluginInfo(), nil, group, 1, name,
            ARDOUR.PresentationInfo.max_order, ARDOUR.TrackMode.Normal, false)
    end
    assert(not tracks:front():isnil(), "Could not add " .. name)
end
assert(session:save_state("") == 0, "Ardour could not save session")
close_session()
