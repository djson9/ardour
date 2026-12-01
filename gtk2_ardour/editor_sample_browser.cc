/*
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

/* Sample-browser drops and the MCP sample_browser_import tool share this
 * code path. Files are brought in with the normal import/embed code (as
 * regions only), then placed in a single undo transaction so that every
 * file of one drop starts at the same position.
 */

#include <algorithm>
#include <cmath>
#include <ctime>
#include <sstream>

#include <glib/gstdio.h>
#include <glibmm/fileutils.h>
#include <glibmm/miscutils.h>

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>

#include "pbd/basename.h"
#include "pbd/compose.h"
#include "pbd/error.h"
#include "pbd/xml++.h"

#include "ardour/audio_track.h"
#include "ardour/audiofilesource.h"
#include "ardour/audioregion.h"
#include "ardour/interthread_info.h"
#include "ardour/location.h"
#include "ardour/midi_model.h"
#include "ardour/midi_region.h"
#include "ardour/region_factory.h"
#include "ardour/utils.h"
#include "ardour/midi_track.h"
#include "ardour/playlist.h"
#include "ardour/rc_configuration.h"
#include "ardour/region.h"
#include "ardour/session.h"
#include "ardour/source.h"

#include "canvas/canvas.h"

#include "audio_time_axis.h"
#include "editor.h"
#include "instrument_selector.h"
#include "midi_time_axis.h"
#include "region_view.h"
#include "sample_browser.h"
#include "selection.h"
#include "ui_config.h"

#include "pbd/i18n.h"

using namespace ARDOUR;
using namespace Editing;
using namespace PBD;
using namespace Temporal;
using std::string;
using std::vector;
using SampleBrowser::json_quote;

namespace {

string
error_json (string const& msg)
{
	return "{\"error\":" + json_quote (msg) + "}";
}

}

void
Editor::setup_sample_browser_hook ()
{
	/* The MCP surface finds this on the editor canvas and calls it on the
	 * GUI thread (see libs/surfaces/mcp_http/mcp_http_ui.cc).
	 */
	_sample_browser_hook = [this] (string const& tool, string const& args) {
		return tool == "sample_browser_capture" ? sample_browser_capture_request (args) : sample_browser_request (args);
	};
	_track_canvas->set_data ("ardour-sample-browser-import", &_sample_browser_hook);
}

bool
Editor::idle_sample_browser_drop (vector<string> urls, timepos_t pos, double ypos, bool copy)
{
	if (!_session) {
		return false;
	}

	SampleBrowser::Item item;
	for (auto const& url : urls) {
		SampleBrowser::Item one;
		string             err;
		if (!SampleBrowser::resolve_drop_url (url, one, err)) {
			PBD::error << string_compose (_("Sample browser drop: %1"), err) << endmsg;
			continue;
		}
		item.append (one);
	}
	if (item.empty ()) {
		return false;
	}

	RouteTimeAxisView*                  dest = nullptr;
	std::pair<TimeAxisView*, int> const tvp  = trackview_by_y_position (ypos, false);
	if (tvp.first) {
		dest = dynamic_cast<RouteTimeAxisView*> (tvp.first);
		if (!dest || !dest->track ()) {
			/* busses (and automation lanes) do not accept drops, as for files */
			PBD::info << _("Sample browser drop: not over a track; ignored") << endmsg;
			return false;
		}
	}

	string const result = sample_browser_import (item, pos, dest, copy);
	PBD::info << string_compose (_("Sample browser drop result: %1"), result) << endmsg;
	return false;
}

std::shared_ptr<Region>
Editor::sample_browser_reuse_audio (string const& path)
{
	/* An earlier import/embed of this file: its whole-file region lists the
	 * session's sources for it in channel order. */
	std::shared_ptr<Region> whole;
	RegionFactory::foreach_region ([&] (std::shared_ptr<Region> r) {
		if (whole || !r->whole_file () || r->data_type () != DataType::AUDIO || r->sources ().empty ()) {
			return;
		}
		for (auto const& s : r->sources ()) {
			std::shared_ptr<FileSource> fs = std::dynamic_pointer_cast<FileSource> (s);
			if (!fs || s->empty () || (fs->origin () != path && fs->path () != path)) {
				return;
			}
		}
		whole = r;
	});
	if (!whole) {
		return std::shared_ptr<Region> ();
	}

	string name = region_name_from_path (path, whole->sources ().size () > 1, false);
	while (RegionFactory::region_by_name (name)) {
		name = bump_name_once (name, '.');
	}
	PropertyList plist;
	plist.add (ARDOUR::Properties::name, name);
	plist.add (ARDOUR::Properties::layer, 0);
	return RegionFactory::create (whole, plist, true);
}

std::shared_ptr<MidiTrack>
Editor::sample_browser_track_from_template (string const& path, string const& name, string& err)
{
	std::unique_ptr<XMLTree> tree (SampleBrowser::load_track_template (path, err));
	if (!tree) {
		return std::shared_ptr<MidiTrack> ();
	}
	RouteList rl = _session->new_route_from_template (1, PresentationInfo::max_order, *tree->root (), name, NewPlaylist);
	std::shared_ptr<MidiTrack> mt = rl.empty () ? std::shared_ptr<MidiTrack> () : std::dynamic_pointer_cast<MidiTrack> (rl.front ());
	if (!mt) {
		err = string_compose ("could not create a MIDI track from %1", path);
	}
	return mt;
}

string
Editor::sample_browser_import (SampleBrowser::Item const& item, timepos_t const& pos, RouteTimeAxisView* destination, bool copy, bool force_new_tracks)
{
	if (!_session) {
		return error_json ("no session");
	}
	if (_sample_browser_busy) {
		return error_json ("a sample-browser import is already in progress");
	}
	_sample_browser_busy = true;

	vector<string> templates;
	vector<string> skipped;
	for (auto const& p : item.presets) {
		if (SampleBrowser::is_track_template (p)) {
			templates.push_back (p);
		} else {
			skipped.push_back (p);
			PBD::warning << string_compose (_("Sample browser: skipped preset %1 (only %2 track templates can be loaded)"), p, SampleBrowser::track_template_suffix) << endmsg;
		}
	}

	/* 1. bring files in through the existing import/embed code, as regions
	 * only. Sending a file again never asks about existing sources: audio
	 * reuses the session's sources, MIDI gets a new independent copy.
	 */

	vector<std::shared_ptr<Region> > captured;
	unsigned                         n_reused = 0;
	_import_capture       = &captured;
	_import_without_asking = true;
	{
		timepos_t ipos (pos);
		if (!item.midi.empty ()) {
			do_import (item.midi, ImportDistinctFiles, ImportAsRegion, SrcBest, SMFFileAndTrackName, SMFTempoIgnore, ipos);
		}
		for (auto const& path : item.audio) {
			if (std::shared_ptr<Region> r = sample_browser_reuse_audio (path)) {
				captured.push_back (r);
				++n_reused;
				continue;
			}
			vector<string> one (1, path);
			size_t const   before = captured.size ();
			ipos = pos;
			if (UIConfiguration::instance ().get_only_copy_imported_files () || copy) {
				do_import (one, ImportDistinctFiles, ImportAsRegion, SrcBest, SMFFileAndTrackName, SMFTempoIgnore, ipos);
			} else {
				do_embed (one, ImportDistinctFiles, ImportAsRegion, false, ipos);
			}
			/* Audio import does not record where a copy came from; note it
			 * (saved with the session) so the next send can reuse it. */
			for (size_t i = before; i < captured.size (); ++i) {
				for (auto const& src : captured[i]->sources ()) {
					std::shared_ptr<FileSource> fs = std::dynamic_pointer_cast<FileSource> (src);
					if (fs && fs->origin ().empty ()) {
						fs->set_origin (path);
					}
				}
			}
		}
	}
	_import_without_asking = false;
	_import_capture        = nullptr;

	vector<std::shared_ptr<Region> > audio_regions;
	vector<std::shared_ptr<Region> > midi_regions;
	for (auto const& r : captured) {
		(r->data_type () == DataType::MIDI ? midi_regions : audio_regions).push_back (r);
	}

	/* 2. choose destinations */

	std::shared_ptr<Track> audio_dest;
	std::shared_ptr<Track> midi_dest;

	if (destination && destination->track ()) {
		if (dynamic_cast<AudioTimeAxisView*> (destination)) {
			audio_dest = destination->track ();
		} else if (dynamic_cast<MidiTimeAxisView*> (destination)) {
			midi_dest = destination->track ();
		}
	}

	if (!midi_dest && !midi_regions.empty () && !force_new_tracks) {
		/* prefer a selected MIDI track, else the first visible one */
		for (auto const& tv : selection->tracks) {
			MidiTimeAxisView* mtv = dynamic_cast<MidiTimeAxisView*> (tv);
			if (mtv && mtv->is_midi_track ()) {
				midi_dest = mtv->midi_track ();
				break;
			}
		}
		if (!midi_dest) {
			for (auto const& tv : track_views) {
				MidiTimeAxisView* mtv = dynamic_cast<MidiTimeAxisView*> (tv);
				if (!mtv || !mtv->is_midi_track () || mtv->hidden ()) {
					continue;
				}
				if (!midi_dest || mtv->midi_track ()->presentation_info ().order () < midi_dest->presentation_info ().order ()) {
					midi_dest = mtv->midi_track ();
				}
			}
		}
	}

	/* 3. place everything at the same position in one undo step. Track
	 * templates each create a MIDI track, paired in order with the MIDI
	 * regions. Otherwise the first region of each type goes to its
	 * destination track (if any); every other region gets a new track.
	 * Track creation itself is not undoable.
	 */

	PluginInfoPtr instrument;
	if (!midi_regions.empty ()) {
		InstrumentSelector is (InstrumentSelector::ForTrackDefault);
		instrument = is.selected_instrument ();
	}

	string const       pgroup_id = Playlist::generate_pgroup_id ();
	std::ostringstream placed;
	bool               first_out = true;
	unsigned           n_placed  = 0;

	auto report = [&] (string const& type, string const& region, std::shared_ptr<Track> t, bool new_track) {
		placed << (first_out ? "" : ",") << "{\"type\":" << json_quote (type)
		       << ",\"region\":" << json_quote (region) << ",\"track\":" << json_quote (t->name ())
		       << ",\"trackId\":" << json_quote (t->id ().to_s ()) << ",\"newTrack\":" << (new_track ? "true" : "false") << "}";
		first_out = false;
	};

	begin_reversible_command (_("sample browser import"));

	string const track_name = item.name.empty () ? string () : item.name;
	vector<std::shared_ptr<Track> > template_tracks;
	for (auto const& path : templates) {
		string                     err;
		std::shared_ptr<MidiTrack> mt = sample_browser_track_from_template (path, track_name.empty () ? string (PBD::basename_nosuffix (path)) : track_name, err);
		if (!mt) {
			PBD::error << string_compose (_("Sample browser: %1"), err) << endmsg;
			skipped.push_back (path);
			continue;
		}
		template_tracks.push_back (mt);
	}

	auto place_one = [&] (std::shared_ptr<Region> r, std::shared_ptr<Track> t, PluginInfoPtr instr) {
		bool const     new_track = !t;
		bool const     from_template = t && std::find (template_tracks.begin (), template_tracks.end (), t) != template_tracks.end ();
		uint32_t const in_chans  = r->sources ().size ();
		uint32_t       out_chans = in_chans;
		if ((Config->get_output_auto_connect () & AutoConnectMaster) && _session->master_out ()) {
			out_chans = _session->master_out ()->n_inputs ().n_audio ();
		}
		timepos_t p (pos);
		if (finish_bringing_in_material (r, in_chans, out_chans, p, new_track ? ImportAsTrack : ImportToTrack,
		                                 false, t, string (), pgroup_id, new_track ? instr : PluginInfoPtr ()) != 0 || !t) {
			PBD::error << string_compose (_("Sample browser: could not place region %1"), r->name ()) << endmsg;
			return;
		}
		++n_placed;
		report (r->data_type ().to_string (), r->name (), t, new_track || from_template);
	};

	for (size_t i = 0; i < audio_regions.size (); ++i) {
		place_one (audio_regions[i], i == 0 ? audio_dest : std::shared_ptr<Track> (), PluginInfoPtr ());
	}
	size_t const paired = std::min (template_tracks.size (), midi_regions.size ());
	for (size_t i = 0; i < midi_regions.size (); ++i) {
		std::shared_ptr<Track> t;
		if (i < paired) {
			t = template_tracks[i];
		} else if (i == paired) {
			t = midi_dest;
		}
		place_one (midi_regions[i], t, instrument);
	}
	for (size_t i = paired; i < template_tracks.size (); ++i) {
		/* a template sent without MIDI: just the track */
		report ("template", "", template_tracks[i], true);
	}

	commit_reversible_command ();

	_sample_browser_busy = false;

	std::ostringstream out;
	out << "{\"position\":" << pos.samples () << ",\"placed\":" << n_placed << ",\"reusedAudioSources\":" << n_reused
	    << ",\"templateTracks\":" << template_tracks.size ()
	    << ",\"requested\":{\"audio\":" << item.audio.size () << ",\"midi\":" << item.midi.size ()
	    << ",\"presets\":" << item.presets.size () << "},\"placements\":[" << placed.str () << "],\"skipped\":[";
	for (size_t i = 0; i < skipped.size (); ++i) {
		out << (i ? "," : "") << json_quote (skipped[i]);
	}
	out << "]}";
	return out.str ();
}

string
Editor::sample_browser_request (string const& arguments_json)
{
	namespace pt = boost::property_tree;

	if (!_session) {
		return error_json ("no session");
	}

	pt::ptree args;
	try {
		std::istringstream in (arguments_json);
		pt::read_json (in, args);
	} catch (std::exception const& e) {
		return error_json (string ("invalid arguments: ") + e.what ());
	}

	SampleBrowser::Item item;
	string             err;
	string const       url = args.get<string> ("url", "");

	if (!url.empty ()) {
		if (!SampleBrowser::resolve_drop_url (url, item, err)) {
			return error_json (err);
		}
	} else {
		/* explicit lists, validated like a manifest */
		pt::ptree manifest;
		for (char const* key : { "audio", "midi", "presets" }) {
			if (boost::optional<pt::ptree&> child = args.get_child_optional (key)) {
				manifest.add_child (key, *child);
			}
		}
		std::ostringstream doc;
		pt::write_json (doc, manifest, false);
		if (!SampleBrowser::parse_manifest (doc.str (), item, err)) {
			return error_json (err);
		}
	}

	timepos_t pos (_session->transport_sample ());
	if (boost::optional<string> p = args.get_optional<string> ("position_samples")) {
		char*           end = nullptr;
		long long const s   = strtoll (p->c_str (), &end, 10);
		if (p->empty () || *end || s < 0) {
			return error_json ("position_samples must be a non-negative integer");
		}
		pos = timepos_t (samplepos_t (s));
	}

	/* track: absent → first selected track (else as if dropped on empty
	 * canvas); "" → new tracks for everything (the sample browser's
	 * "send to a new track"); otherwise a route id or exact name.
	 */
	RouteTimeAxisView* dest      = nullptr;
	bool               new_track = false;
	if (boost::optional<string> t = args.get_optional<string> ("track")) {
		new_track = t->empty ();
		if (!t->empty ()) {
			std::shared_ptr<Route> route;
			if (t->find_first_not_of ("0123456789") == string::npos) {
				route = _session->route_by_id (PBD::ID (*t));
			}
			if (!route) {
				route = _session->route_by_name (*t);
			}
			dest = route ? dynamic_cast<RouteTimeAxisView*> (time_axis_view_from_stripable (route)) : nullptr;
			if (!dest || !dest->track ()) {
				return error_json ("track not found, or not a track: " + *t);
			}
		}
	} else {
		for (auto const& tv : selection->tracks) {
			RouteTimeAxisView* rtv = dynamic_cast<RouteTimeAxisView*> (tv);
			if (rtv && rtv->track ()) {
				dest = rtv;
				break;
			}
		}
	}

	return sample_browser_import (item, pos, dest, false, new_track);
}

/* ---- Add to Sample Browser (capture) ---- */

string
Editor::sample_browser_capture (std::shared_ptr<Track> track, std::shared_ptr<Region> region, samplepos_t start, samplepos_t end, string name)
{
	if (!_session || !track) {
		return error_json ("no session or track");
	}
	if (_session->actively_recording () || !_session->transport_stopped ()) {
		return error_json ("stop the transport before adding to the sample browser");
	}
	if (_sample_browser_busy) {
		return error_json ("a sample-browser operation is already in progress");
	}

	bool const is_midi = std::dynamic_pointer_cast<MidiTrack> (track) != 0;
	string     range_source;

	/* range: region extent; else explicit; else time selection, loop range, track extent */
	if (region) {
		start        = region->position ().samples ();
		end          = (region->position () + region->length ()).samples ();
		range_source = "region";
	} else if (start >= 0 && end > start) {
		range_source = "explicit";
	} else if (!selection->time.empty ()) {
		start        = selection->time.start_time ().samples ();
		end          = selection->time.end_time ().samples ();
		range_source = "time-selection";
	} else if (Location* loop = _session->locations ()->auto_loop_location ()) {
		start        = loop->start ().samples ();
		end          = loop->end ().samples ();
		range_source = "loop";
	} else {
		std::pair<timepos_t, timepos_t> const ext = track->playlist ()->get_extent ();
		start        = ext.first.samples ();
		end          = ext.second.samples ();
		range_source = "track-extent";
	}
	if (end <= start) {
		return error_json ("nothing to capture: empty range");
	}

	if (name.empty ()) {
		name = region ? region->name () : track->name ();
	}
	name = legalize_for_path (name);

	string       dir_source;
	string const capture_root = SampleBrowser::capture_dir (dir_source);
	char         stamp[32];
	time_t       now = time (0);
	strftime (stamp, sizeof (stamp), "%Y%m%d-%H%M%S", localtime (&now));
	string const folder = Glib::build_filename (capture_root, name + "-" + stamp);
	if (g_mkdir_with_parents (folder.c_str (), 0755) != 0) {
		return error_json ("cannot create " + folder);
	}

	_sample_browser_busy = true;
	samplepos_t const transport_before = _session->transport_sample ();

	/* 1. audio as heard from the track (instrument and effects up to the
	 * main outs), via the normal bounce. Instruments get a short tail. The
	 * temporary bounce source is removed again afterwards.
	 */
	samplecnt_t const tail = is_midi ? _session->sample_rate () / 2 : 0;
	string            err;
	string const      wav  = Glib::build_filename (folder, name + ".wav");
	float             peak = 0;
	{
		InterThreadInfo         itt;
		std::shared_ptr<Region> bounced = track->bounce_range (start, end + tail, itt, track->main_outs (), false, "sample-browser-capture");
		std::shared_ptr<AudioRegion> ar = std::dynamic_pointer_cast<AudioRegion> (bounced);
		if (!ar) {
			err = "bounce failed";
		} else {
			samplecnt_t const              len = ar->length_samples ();
			vector<vector<float> >         chans (ar->n_channels (), vector<float> (len, 0.f));
			for (uint32_t c = 0; c < ar->n_channels (); ++c) {
				ar->audio_source (c)->read (&chans[c][0], 0, len);
			}
			/* A bounce stops before the main outs, so a multi-out instrument
			 * (e.g. Surge XT's three stereo pairs) yields more channels than
			 * are heard. Fold them onto the master bus channels (as the
			 * default auto-connection does), or the track's outputs. */
			uint32_t n_out = track->n_outputs ().n_audio ();
			if (_session->master_out () && _session->master_out ()->n_inputs ().n_audio () > 0) {
				n_out = _session->master_out ()->n_inputs ().n_audio ();
			}
			n_out = std::max (1u, n_out);
			if (chans.size () > n_out) {
				for (uint32_t c = n_out; c < chans.size (); ++c) {
					for (samplecnt_t f = 0; f < len; ++f) {
						chans[c % n_out][f] += chans[c][f];
					}
				}
				chans.resize (n_out);
			}
			for (auto const& ch : chans) {
				for (float v : ch) {
					peak = std::max (peak, std::fabs (v));
				}
			}
			SampleBrowser::write_wav (wav, chans, _session->sample_rate (), err);
		}
		if (bounced) {
			SourceList const srcs = bounced->sources ();
			bounced.reset ();
			ar.reset ();
			for (auto const& src : srcs) {
				src->mark_for_remove ();
				src->drop_references ();
			}
		}
	}
	if (!err.empty ()) {
		_sample_browser_busy = false;
		return error_json (err);
	}

	/* 2. MIDI: the region, or each MIDI region of the track in range */
	vector<string> components;
	bool           has_notes = false;
	if (is_midi) {
		vector<std::shared_ptr<MidiRegion> > mregions;
		if (std::shared_ptr<MidiRegion> mr = std::dynamic_pointer_cast<MidiRegion> (region)) {
			mregions.push_back (mr);
		} else if (!region) {
			std::shared_ptr<RegionList> rl = track->playlist ()->regions_touched (timepos_t (start), timepos_t (end));
			for (auto const& r : *rl) {
				if (std::shared_ptr<MidiRegion> mr = std::dynamic_pointer_cast<MidiRegion> (r)) {
					mregions.push_back (mr);
				}
			}
			std::sort (mregions.begin (), mregions.end (), [] (std::shared_ptr<MidiRegion> a, std::shared_ptr<MidiRegion> b) { return a->position () < b->position (); });
		}
		for (auto const& mr : mregions) {
			has_notes = has_notes || (mr->model () && !mr->model ()->notes ().empty ());
		}
		for (size_t i = 0; i < mregions.size (); ++i) {
			string const mid = Glib::build_filename (folder, mregions.size () == 1 ? name + ".mid" : string_compose ("%1-%2.mid", name, i + 1));
			if (mregions[i]->do_export (mid)) {
				components.push_back (mid);
			} else {
				PBD::error << string_compose (_("Add to Sample Browser: could not export %1"), mid) << endmsg;
			}
		}

		/* 3. the track itself, as a template */
		string const tpl = Glib::build_filename (folder, name + SampleBrowser::track_template_suffix);
		if (SampleBrowser::save_track_template (track, tpl, name, err)) {
			components.push_back (tpl);
		} else {
			PBD::error << string_compose (_("Add to Sample Browser: %1"), err) << endmsg;
			err.clear ();
		}
	}

	_sample_browser_busy = false;

	bool const transport_restored = _session->transport_sample () == transport_before;
	if (!transport_restored) {
		_session->request_locate (transport_before);
	}

	/* 4. register with the browser, unless an instrument rendered notes as
	 * digital silence (below -90 dBFS): keep the files, but say so. */
	bool const silent = has_notes && peak < 3.1623e-5f;
	string     reg_err;
	bool const registered = !silent && SampleBrowser::register_item (wav, name, components, reg_err);
	if (silent) {
		reg_err = "the render is silent although the MIDI has notes";
		PBD::warning << string_compose (_("Add to Sample Browser: \"%1\" rendered silent although its MIDI has notes; not added to the sample browser. Files kept in %2"), name, folder) << endmsg;
	} else if (registered) {
		PBD::info << string_compose (_("Added \"%1\" to the sample browser (%2)"), name, folder) << endmsg;
	} else {
		PBD::warning << string_compose (_("Add to Sample Browser: saved \"%1\" in %2 but could not register it: %3"), name, folder, reg_err) << endmsg;
	}

	std::ostringstream out;
	out << "{\"name\":" << json_quote (name) << ",\"folder\":" << json_quote (folder) << ",\"captureDirSource\":" << json_quote (dir_source)
	    << ",\"rangeSource\":" << json_quote (range_source) << ",\"start\":" << start << ",\"end\":" << end << ",\"tail\":" << tail
	    << ",\"wav\":" << json_quote (wav) << ",\"components\":[";
	for (size_t i = 0; i < components.size (); ++i) {
		out << (i ? "," : "") << json_quote (components[i]);
	}
	out << "],\"silent\":" << (silent ? "true" : "false") << ",\"peakDb\":" << (peak > 0 ? 20.f * log10f (peak) : -200.f)
	    << ",\"registered\":" << (registered ? "true" : "false");
	if (!registered) {
		out << ",\"registerError\":" << json_quote (reg_err);
	}
	out << "}";
	return out.str ();
}

void
Editor::add_regions_to_sample_browser ()
{
	RegionSelection rs = get_regions_from_selection_and_entered ();
	for (auto const& rv : rs) {
		RouteTimeAxisView* rtv = dynamic_cast<RouteTimeAxisView*> (&rv->get_time_axis_view ());
		if (!rtv || !rtv->track ()) {
			continue;
		}
		string const result = sample_browser_capture (rtv->track (), rv->region (), -1, -1, string ());
		if (result.compare (0, 9, "{\"error\":") == 0) {
			PBD::error << string_compose (_("Add to Sample Browser: %1"), result) << endmsg;
		}
	}
}

void
Editor::add_tracks_to_sample_browser ()
{
	for (auto const& tv : selection->tracks) {
		RouteTimeAxisView* rtv = dynamic_cast<RouteTimeAxisView*> (tv);
		if (rtv && rtv->track ()) {
			add_track_to_sample_browser (rtv->track ());
		}
	}
}

void
Editor::add_track_to_sample_browser (std::shared_ptr<Route> route)
{
	std::shared_ptr<Track> track = std::dynamic_pointer_cast<Track> (route);
	if (!track) {
		return;
	}
	string const result = sample_browser_capture (track, std::shared_ptr<Region> (), -1, -1, string ());
	if (result.compare (0, 9, "{\"error\":") == 0) {
		PBD::error << string_compose (_("Add to Sample Browser: %1"), result) << endmsg;
	}
}

string
Editor::sample_browser_capture_request (string const& arguments_json)
{
	namespace pt = boost::property_tree;
	if (!_session) {
		return error_json ("no session");
	}
	pt::ptree args;
	try {
		std::istringstream in (arguments_json);
		pt::read_json (in, args);
	} catch (std::exception const& e) {
		return error_json (string ("invalid arguments: ") + e.what ());
	}

	auto sample_arg = [&] (char const* key, samplepos_t& v) {
		boost::optional<string> p = args.get_optional<string> (key);
		if (!p) {
			return true;
		}
		char*           e = nullptr;
		long long const x = strtoll (p->c_str (), &e, 10);
		if (p->empty () || *e || x < 0) {
			return false;
		}
		v = x;
		return true;
	};
	samplepos_t start = -1, end = -1;
	if (!sample_arg ("start_samples", start) || !sample_arg ("end_samples", end)) {
		return error_json ("start_samples/end_samples must be non-negative integers");
	}

	std::shared_ptr<Region> region;
	std::shared_ptr<Track>  track;
	if (boost::optional<string> rid = args.get_optional<string> ("region_id")) {
		if (rid->empty () || rid->find_first_not_of ("0123456789") != string::npos || !(region = RegionFactory::region_by_id (PBD::ID (*rid)))) {
			return error_json ("region not found: " + *rid);
		}
		std::shared_ptr<RouteList const> routes = _session->get_routes ();
		for (auto const& r : *routes) {
			std::shared_ptr<Track> t = std::dynamic_pointer_cast<Track> (r);
			if (t && t->playlist () && t->playlist () == region->playlist ()) {
				track = t;
				break;
			}
		}
		if (!track) {
			return error_json ("region is not on a track");
		}
	}
	if (boost::optional<string> t = args.get_optional<string> ("track")) {
		std::shared_ptr<Route> route;
		if (!t->empty () && t->find_first_not_of ("0123456789") == string::npos) {
			route = _session->route_by_id (PBD::ID (*t));
		}
		if (!route) {
			route = _session->route_by_name (*t);
		}
		std::shared_ptr<Track> named = std::dynamic_pointer_cast<Track> (route);
		if (!named || (track && named != track)) {
			return error_json ("track not found, not a track, or not the region's track: " + *t);
		}
		track = named;
	}
	if (!track) {
		for (auto const& tv : selection->tracks) {
			RouteTimeAxisView* rtv = dynamic_cast<RouteTimeAxisView*> (tv);
			if (rtv && rtv->track ()) {
				track = rtv->track ();
				break;
			}
		}
	}
	if (!track) {
		return error_json ("no track given or selected");
	}
	if (!region && ((start >= 0) != (end >= 0) || (start >= 0 && end <= start))) {
		return error_json ("give both start_samples and end_samples, with end > start");
	}
	return sample_browser_capture (track, region, start, end, args.get<string> ("name", ""));
}
