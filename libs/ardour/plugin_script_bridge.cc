/*
 * Copyright (C) 2026 Ardour Anticipation contributors
 *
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

#include <cstdio>

#include "ardour/plugin_script_bridge.h"

using namespace ARDOUR;

PBD::Signal<void(uint32_t, std::string, std::string, std::string, std::string)> PluginScriptBridge::Request;

std::mutex                                    PluginScriptBridge::_lock;
std::map<uint32_t, PluginScriptBridge::Entry> PluginScriptBridge::_requests;
uint32_t                                      PluginScriptBridge::_next_id = 1;

/* Replies nobody collects (e.g. the plug-in was removed while a dialog was
 * open) must not accumulate forever.
 */
static const size_t max_requests = 256;

bool
PluginScriptBridge::valid_script_name (std::string const& name)
{
	if (name.empty () || name.size () > 64) {
		return false;
	}
	for (char c : name) {
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
			return false;
		}
	}
	return true;
}

std::string
PluginScriptBridge::json_quote (std::string const& s)
{
	std::string rv ("\"");
	for (unsigned char c : s) {
		switch (c) {
			case '"':  rv += "\\\""; break;
			case '\\': rv += "\\\\"; break;
			case '\n': rv += "\\n"; break;
			case '\r': rv += "\\r"; break;
			case '\t': rv += "\\t"; break;
			default:
				if (c < 0x20) {
					char buf[8];
					snprintf (buf, sizeof (buf), "\\u%04x", c);
					rv += buf;
				} else {
					rv += (char) c;
				}
		}
	}
	return rv + "\"";
}

uint32_t
PluginScriptBridge::request (std::string const& route_id, std::string const& processor_id, std::string const& script, std::string const& json_args)
{
	uint32_t id;
	{
		std::lock_guard<std::mutex> lm (_lock);
		id = _next_id++;
		if (_next_id == 0) {
			_next_id = 1;
		}
		while (_requests.size () >= max_requests) {
			_requests.erase (_requests.begin ());
		}
		_requests[id] = Entry { false, std::string () };
	}

	if (!valid_script_name (script)) {
		reply_error (id, "Invalid script name");
	} else if (Request.empty ()) {
		reply_error (id, "No Lua script host is running (the GUI handles plug-in script requests)");
	} else {
		Request (id, route_id, processor_id, script, json_args); /* EMIT SIGNAL */
	}
	return id;
}

void
PluginScriptBridge::reply (uint32_t id, std::string const& json)
{
	std::lock_guard<std::mutex> lm (_lock);
	std::map<uint32_t, Entry>::iterator i = _requests.find (id);
	if (i == _requests.end ()) {
		return;
	}
	i->second.done  = true;
	i->second.reply = json;
}

void
PluginScriptBridge::reply_error (uint32_t id, std::string const& message)
{
	reply (id, "{\"ok\":false,\"error\":" + json_quote (message) + "}");
}

int64_t
PluginScriptBridge::poll (uint32_t id, std::string& json, size_t max_len)
{
	std::lock_guard<std::mutex> lm (_lock);
	std::map<uint32_t, Entry>::iterator i = _requests.find (id);
	if (i == _requests.end ()) {
		return -1;
	}
	if (!i->second.done) {
		return 0;
	}
	int64_t len = i->second.reply.size ();
	if ((size_t) len < max_len) {
		json = i->second.reply;
		_requests.erase (i);
	}
	return len > 0 ? len : 1;
}
