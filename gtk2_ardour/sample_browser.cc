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

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

#include <glib/gstdio.h>

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>

#include <glibmm/fileutils.h>
#include <glibmm/miscutils.h>
#include <ytkmm/selectiondata.h>

#include "pbd/compose.h"
#include "pbd/xml++.h"

#include "ardour/route.h"

#include "ardour/smf_source.h"

#include "ardour_http.h"
#include "sample_browser.h"

using std::string;
using std::vector;

namespace {

/* One path segment of an item or component id: unreserved URL characters. */
bool
valid_id (string const& s)
{
	if (s.empty () || s == "." || s == "..") {
		return false;
	}
	for (char c : s) {
		if (!g_ascii_isalnum (c) && c != '-' && c != '_' && c != '.' && c != '~') {
			return false;
		}
	}
	return true;
}

bool
loopback_origin (string const& url)
{
	static char const* const hosts[] = { "127.0.0.1", "localhost", "[::1]" };
	if (url.compare (0, 7, "http://") != 0) {
		return false;
	}
	string const authority = url.substr (7);
	for (char const* h : hosts) {
		string const host (h);
		if (authority == host) {
			return true;
		}
		if (authority.compare (0, host.size () + 1, host + ":") == 0) {
			string const port = authority.substr (host.size () + 1);
			if (port.empty () || port.size () > 5 || port.find_first_not_of ("0123456789") != string::npos) {
				return false;
			}
			return atoi (port.c_str ()) > 0 && atoi (port.c_str ()) < 65536;
		}
	}
	return false;
}

bool
string_array (boost::property_tree::ptree const& root, char const* key, vector<string>& out, string& error)
{
	boost::optional<boost::property_tree::ptree const&> child = root.get_child_optional (key);
	if (!child) {
		return true;
	}
	for (auto const& v : *child) {
		if (!v.first.empty () || !v.second.empty ()) {
			error = string_compose ("manifest \"%1\" is not an array of strings", key);
			return false;
		}
		out.push_back (v.second.data ());
	}
	return true;
}

/* GET (empty body) or POST JSON to a URL below the loopback base URL. */
bool
http_request (string const& url, string const& post_json, string& response, string& error)
{
	ArdourCurl::HttpGet http;
	CURL* curl = http.curl ();
	if (!curl) {
		error = "curl unavailable";
		return false;
	}
	/* loopback only: never use a proxy, fail fast, cap the response */
	curl_easy_setopt (curl, CURLOPT_URL, url.c_str ());
	curl_easy_setopt (curl, CURLOPT_NOPROXY, "*");
	curl_easy_setopt (curl, CURLOPT_CONNECTTIMEOUT_MS, 1000L);
	curl_easy_setopt (curl, CURLOPT_TIMEOUT_MS, 2000L);
	curl_easy_setopt (curl, CURLOPT_FOLLOWLOCATION, 0L);
	curl_easy_setopt (curl, CURLOPT_MAXFILESIZE, 1048576L);

	struct curl_slist* headers = 0;
	if (!post_json.empty ()) {
		headers = curl_slist_append (headers, "Content-Type: application/json");
		curl_easy_setopt (curl, CURLOPT_HTTPHEADER, headers);
		curl_easy_setopt (curl, CURLOPT_POSTFIELDS, post_json.c_str ());
		curl_easy_setopt (curl, CURLOPT_POSTFIELDSIZE, (long) post_json.size ());
	}

	CURLcode const rv     = curl_easy_perform (curl);
	long           status = 0;
	curl_easy_getinfo (curl, CURLINFO_RESPONSE_CODE, &status);
	if (headers) {
		curl_easy_setopt (curl, CURLOPT_HTTPHEADER, (void*) 0);
		curl_slist_free_all (headers);
	}

	if (rv != CURLE_OK) {
		error = string_compose ("%1: %2", url, curl_easy_strerror (rv));
		return false;
	}
	if (status < 200 || status > 299) {
		error = string_compose ("%1: HTTP status %2", url, status);
		return false;
	}
	response = http.data () ? string (http.data (), http.data_size ()) : string ();
	return true;
}

/* Point LV2 plugin state at @a dir and check that every state file the
 * template refers to exists: lilv crashes restoring a missing one.
 */
bool
rewrite_template_dirs (XMLNode& node, string const& dir, string const& processor_id, string& missing)
{
	string pid = processor_id;
	if (node.name () == "Processor") {
		node.get_property ("id", pid);
	}
	if (node.property ("template-dir")) {
		node.set_property ("template-dir", dir);
		string state_dir;
		if (node.get_property ("state-dir", state_dir)) {
			string const ttl = Glib::build_filename (dir, pid, state_dir, "state.ttl");
			if (!Glib::file_test (ttl, Glib::FILE_TEST_IS_REGULAR)) {
				missing = ttl;
				return false;
			}
		}
	}
	for (XMLNode* child : node.children ()) {
		if (!rewrite_template_dirs (*child, dir, pid, missing)) {
			return false;
		}
	}
	return true;
}

void
put_le (std::ofstream& out, uint32_t v, int bytes)
{
	for (int i = 0; i < bytes; ++i) {
		out.put (char ((v >> (8 * i)) & 0xff));
	}
}

} // namespace

char const* const SampleBrowser::track_template_suffix = ".ardourtrack";

bool
SampleBrowser::is_track_template (string const& path)
{
	string const sfx (track_template_suffix);
	return path.size () > sfx.size () && g_ascii_strcasecmp (path.c_str () + path.size () - sfx.size (), sfx.c_str ()) == 0;
}

XMLTree*
SampleBrowser::load_track_template (string const& path, string& error)
{
	XMLTree* tree = new XMLTree;
	if (!tree->read (path) || !tree->root () || tree->root ()->name () != "Route") {
		delete tree;
		error = string_compose ("not a route template: %1", path);
		return 0;
	}
	string type;
	if (!tree->root ()->get_property ("default-type", type) || type != "midi") {
		delete tree;
		error = string_compose ("not a MIDI track template: %1", path);
		return 0;
	}
	/* LV2 state was saved relative to wherever the file was written; use
	 * the sibling folder next to the file as it is now. */
	string missing;
	if (!rewrite_template_dirs (*tree->root (), path + ".d", string (), missing)) {
		delete tree;
		error = string_compose ("track template plugin state is missing: %1 (keep the \"%2.d\" folder next to the file)", missing, Glib::path_get_basename (path));
		return 0;
	}
	return tree;
}

bool
SampleBrowser::save_track_template (std::shared_ptr<ARDOUR::Route> route, string const& path, string const& name, string& error)
{
	/* Route::save_as_template() puts plugin side files in a folder named
	 * after the path minus its extension: write "<path>.d.xml" so that the
	 * folder is "<path>.d", then move the XML into place. */
	string const tmp = path + ".d.xml";
	if (route->save_as_template (tmp, name, "Saved by Add to Sample Browser")) {
		error = string_compose ("could not write track template %1", tmp);
		return false;
	}
	if (g_rename (tmp.c_str (), path.c_str ()) != 0) {
		error = string_compose ("could not rename %1", tmp);
		return false;
	}
	string const side = path + ".d";
	if (Glib::file_test (side, Glib::FILE_TEST_IS_DIR)) {
		g_rmdir (side.c_str ()); /* only succeeds when empty */
	}
	return true;
}

string
SampleBrowser::capture_dir (string& source)
{
	string const base = base_url ();
	string       body, err;
	if (!base.empty () && http_request (base + "/api/info", "", body, err)) {
		try {
			boost::property_tree::ptree root;
			std::istringstream in (body);
			boost::property_tree::read_json (in, root);
			string const dir = root.get<string> ("captureDir", "");
			if (Glib::path_is_absolute (dir)) {
				source = base + "/api/info";
				return dir;
			}
		} catch (...) { }
	}
	source = "fallback";
	return Glib::build_filename (Glib::get_home_dir (), "Music", "Sample Browser", "Captures");
}

bool
SampleBrowser::register_item (string const& wav, string const& name, vector<string> const& components, string& error)
{
	string const base = base_url (&error);
	if (base.empty ()) {
		return false;
	}
	std::ostringstream body;
	body << "{\"path\":" << json_quote (wav) << ",\"name\":" << json_quote (name) << ",\"components\":[";
	for (size_t i = 0; i < components.size (); ++i) {
		body << (i ? "," : "") << "{\"path\":" << json_quote (components[i]) << "}";
	}
	body << "]}";
	string response;
	return http_request (base + "/api/items", body.str (), response, error);
}

bool
SampleBrowser::write_wav (string const& path, vector<vector<float> > const& channels, unsigned rate, string& error)
{
	/* 32-bit float WAV (WAVE_FORMAT_IEEE_FLOAT): instrument renders can exceed
	 * 0 dBFS and must not be clipped. */
	if (channels.empty ()) {
		error = "no audio";
		return false;
	}
	uint32_t const n_ch   = channels.size ();
	uint32_t const frames = channels[0].size ();
	uint32_t const bytes  = frames * n_ch * 4;
	std::ofstream  out (path.c_str (), std::ios::binary);
	if (!out) {
		error = string_compose ("cannot write %1", path);
		return false;
	}
	out.write ("RIFF", 4); put_le (out, 4 + 26 + 12 + 8 + bytes, 4); out.write ("WAVE", 4);
	out.write ("fmt ", 4); put_le (out, 18, 4); put_le (out, 3, 2); put_le (out, n_ch, 2);
	put_le (out, rate, 4); put_le (out, rate * n_ch * 4, 4); put_le (out, n_ch * 4, 2); put_le (out, 32, 2); put_le (out, 0, 2);
	out.write ("fact", 4); put_le (out, 4, 4); put_le (out, frames, 4);
	out.write ("data", 4); put_le (out, bytes, 4);
	for (uint32_t f = 0; f < frames; ++f) {
		for (uint32_t c = 0; c < n_ch; ++c) {
			float    v = channels[c][f];
			uint32_t u;
			memcpy (&u, &v, 4);
			put_le (out, u, 4);
		}
	}
	out.close ();
	if (!out) {
		error = string_compose ("error writing %1", path);
		return false;
	}
	return true;
}

void
SampleBrowser::Item::append (Item const& other)
{
	if (id.empty ()) {
		id   = other.id;
		name = other.name;
	}
	audio.insert (audio.end (), other.audio.begin (), other.audio.end ());
	midi.insert (midi.end (), other.midi.begin (), other.midi.end ());
	presets.insert (presets.end (), other.presets.begin (), other.presets.end ());
}

string
SampleBrowser::base_url (string* error)
{
	char const* env = getenv ("ARDOUR_SAMPLE_BROWSER_URL");
	string base     = (env && *env) ? env : "http://127.0.0.1:8791";
	while (!base.empty () && base[base.size () - 1] == '/') {
		base.erase (base.size () - 1);
	}
	if (!loopback_origin (base)) {
		if (error) {
			*error = string_compose ("ARDOUR_SAMPLE_BROWSER_URL '%1' is not an http:// loopback origin", base);
		}
		return string ();
	}
	return base;
}

string
SampleBrowser::manifest_url_for_drop (string const& url)
{
	string const base = base_url ();
	if (base.empty ()) {
		return string ();
	}
	string const prefix = base + "/drop/";
	if (url.compare (0, prefix.size (), prefix) != 0) {
		return string ();
	}
	string const rest = url.substr (prefix.size ());
	string::size_type const slash = rest.find ('/');
	if (slash == string::npos) {
		return valid_id (rest) ? base + "/api/item/" + rest + "/manifest" : string ();
	}
	string const id  = rest.substr (0, slash);
	string const cid = rest.substr (slash + 1);
	if (!valid_id (id) || !valid_id (cid)) {
		return string ();
	}
	return base + "/api/item/" + id + "/component/" + cid + "/manifest";
}

vector<string>
SampleBrowser::drop_urls (Gtk::SelectionData const& data)
{
	vector<string> candidates = data.get_uris ();
	if (candidates.empty ()) {
		/* Browser text drags (text/plain, or UTF8_STRING on macOS) */
		std::istringstream lines (data.get_data_as_string ());
		string line;
		while (std::getline (lines, line)) {
			string::size_type const b = line.find_first_not_of (" \t\r\n");
			string::size_type const e = line.find_last_not_of (" \t\r\n");
			if (b != string::npos && line[b] != '#') {
				candidates.push_back (line.substr (b, e - b + 1));
			}
		}
	}
	vector<string> urls;
	for (auto const& c : candidates) {
		if (!manifest_url_for_drop (c).empty ()) {
			urls.push_back (c);
		}
	}
	return urls;
}

bool
SampleBrowser::parse_manifest (string const& json, Item& item, string& error)
{
	namespace pt = boost::property_tree;
	pt::ptree root;
	try {
		std::istringstream in (json);
		pt::read_json (in, root);
	} catch (std::exception const& e) {
		error = string_compose ("invalid manifest JSON: %1", e.what ());
		return false;
	}

	Item parsed;
	parsed.id   = root.get<string> ("id", "");
	parsed.name = root.get<string> ("name", "");
	if (!string_array (root, "audio", parsed.audio, error) ||
	    !string_array (root, "midi", parsed.midi, error) ||
	    !string_array (root, "presets", parsed.presets, error)) {
		return false;
	}

	vector<string>* const lists[] = { &parsed.audio, &parsed.midi, &parsed.presets };
	for (vector<string>* list : lists) {
		for (auto const& path : *list) {
			if (!Glib::path_is_absolute (path) || !Glib::file_test (path, Glib::FILE_TEST_IS_REGULAR)) {
				error = string_compose ("manifest file is not an absolute path to a regular file: %1", path);
				return false;
			}
		}
	}
	for (auto const& path : parsed.audio) {
		if (ARDOUR::SMFSource::safe_midi_file_extension (path)) {
			error = string_compose ("manifest lists a MIDI file as audio: %1", path);
			return false;
		}
	}
	for (auto const& path : parsed.midi) {
		if (!ARDOUR::SMFSource::safe_midi_file_extension (path)) {
			error = string_compose ("manifest lists a non-MIDI file as MIDI: %1", path);
			return false;
		}
	}
	if (parsed.empty ()) {
		error = "manifest lists no files";
		return false;
	}
	item = parsed;
	return true;
}

bool
SampleBrowser::resolve_drop_url (string const& url, Item& item, string& error)
{
	string const manifest = manifest_url_for_drop (url);
	if (manifest.empty ()) {
		base_url (&error);
		if (error.empty ()) {
			error = string_compose ("not a sample-browser drop URL: %1", url);
		}
		return false;
	}

	string body;
	if (!http_request (manifest, "", body, error)) {
		return false;
	}
	if (!parse_manifest (body, item, error)) {
		error = string_compose ("%1: %2", manifest, error);
		return false;
	}
	return true;
}

string
SampleBrowser::json_quote (string const& s)
{
	std::ostringstream out;
	out << '"';
	for (unsigned char c : s) {
		switch (c) {
		case '"': out << "\\\""; break;
		case '\\': out << "\\\\"; break;
		case '\n': out << "\\n"; break;
		case '\r': out << "\\r"; break;
		case '\t': out << "\\t"; break;
		default:
			if (c < 32) {
				char const* hex = "0123456789abcdef";
				out << "\\u00" << hex[c >> 4] << hex[c & 15];
			} else {
				out << c;
			}
		}
	}
	out << '"';
	return out.str ();
}
