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

#pragma once

#include <memory>
#include <string>
#include <vector>

namespace Gtk { class SelectionData; }
namespace ARDOUR { class Route; }
class XMLTree;

/* Resolve sample-browser drop URLs (http://127.0.0.1:8791/drop/<id>[/<cid>])
 * to the files listed by the item's manifest. Only the configured loopback
 * base URL ($ARDOUR_SAMPLE_BROWSER_URL) is ever fetched.
 */
namespace SampleBrowser {

struct Item {
	std::string              id;
	std::string              name;
	std::vector<std::string> audio;   /* audio[0] is the item's main file */
	std::vector<std::string> midi;
	std::vector<std::string> presets; /* carried through, not imported yet */

	bool empty () const { return audio.empty () && midi.empty () && presets.empty (); }
	void append (Item const&);
};

/* Configured base URL without trailing slash, or empty (with @a error) when it
 * is not a plain http:// loopback origin.
 */
std::string base_url (std::string* error = 0);

/* The manifest URL for an exact /drop/<id> or /drop/<id>/<cid> URL below the
 * base URL, or empty if @a url is not a sample-browser drop.
 */
std::string manifest_url_for_drop (std::string const& url);

/* Sample-browser drop URLs contained in dropped uri-list/text data. */
std::vector<std::string> drop_urls (Gtk::SelectionData const&);

/* Parse a manifest document and validate its files (absolute, regular). */
bool parse_manifest (std::string const& json, Item&, std::string& error);

/* Fetch (short timeout, no proxy) and parse the manifest for a drop URL. */
bool resolve_drop_url (std::string const& url, Item&, std::string& error);

std::string json_quote (std::string const&);

/* Track templates (".ardourtrack"): route-template XML of one MIDI track.
 * Plugin side files (LV2 state) live in the sibling folder "<file>.d/".
 */
extern char const* const track_template_suffix; /* ".ardourtrack" */
bool is_track_template (std::string const& path);
/* Read a template and point its plugin state at "<path>.d"; caller owns the tree. */
XMLTree* load_track_template (std::string const& path, std::string& error);
bool save_track_template (std::shared_ptr<ARDOUR::Route>, std::string const& path, std::string const& name, std::string& error);

/* Capture support */
std::string capture_dir (std::string& source); /* GET <base>/api/info, else ~/Music/Sample Browser/Captures */
bool register_item (std::string const& wav, std::string const& name, std::vector<std::string> const& components, std::string& error);
bool write_wav (std::string const& path, std::vector<std::vector<float> > const& channels, unsigned rate, std::string& error);

}
