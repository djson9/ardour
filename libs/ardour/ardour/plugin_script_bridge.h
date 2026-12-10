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

#pragma once

#include <cstdint>
#include <map>
#include <string>

#include <mutex>

#include "pbd/signals.h"

#include "ardour/libardour_visibility.h"

namespace ARDOUR {

/** Hands requests from plug-ins (or control surfaces) to host Lua scripts.
 *
 * A request names a script in a `plugin_requests` folder of the Lua script
 * search path (e.g. share/scripts/plugin_requests/<name>.lua) and carries a
 * JSON argument string, plus the route and processor it was made from.
 *
 * libardour only queues requests and stores replies: the GUI connects to
 * #Request, runs the script on its own thread (where dialogs are possible) and
 * calls #reply. Callers poll for the reply, so no thread ever blocks on Lua.
 */
class LIBARDOUR_API PluginScriptBridge
{
public:
	/** id, route-id, processor-id (may be empty), script name, JSON args */
	static PBD::Signal<void(uint32_t, std::string, std::string, std::string, std::string)> Request;

	/** Queue a request. @return request id (> 0). If no script host is
	 * connected, or @p script is not a valid name, the request is answered
	 * immediately with an error reply.
	 */
	static uint32_t request (std::string const& route_id, std::string const& processor_id, std::string const& script, std::string const& json_args);

	/** Store the reply (a JSON document) for request @p id. */
	static void reply (uint32_t id, std::string const& json);

	/** Store an error reply `{"ok":false,"error":...}` for request @p id. */
	static void reply_error (uint32_t id, std::string const& message);

	/** Fetch a reply.
	 * @return -1 for an unknown (or already retired) id, 0 while pending,
	 * otherwise the reply length in bytes. The reply is copied into @p json
	 * and retired only if its length is < @p max_len.
	 */
	static int64_t poll (uint32_t id, std::string& json, size_t max_len = SIZE_MAX);

	/** Script names are [a-z0-9_]+, at most 64 characters. */
	static bool valid_script_name (std::string const&);

	static std::string json_quote (std::string const&);

private:
	struct Entry {
		bool        done;
		std::string reply;
	};

	static std::mutex                    _lock;
	static std::map<uint32_t, Entry>     _requests;
	static uint32_t                      _next_id;
};

} // namespace ARDOUR
