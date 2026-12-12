/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#ifdef __APPLE__
#include <CoreFoundation/CFRunLoop.h>
#include <glib.h>

#include "ardour/lua_api.h"

namespace ARDOUR {

/* A headless host has no application event loop. Restored macOS plug-ins
 * may post latency changes after the audio threads start. Service native
 * messages during warmup, then let queued plug-in reactivations finish.
 */
inline void
settle_headless_plugin_notifications ()
{
	const gint64 deadline = g_get_monotonic_time () + G_TIME_SPAN_SECOND;
	while (g_get_monotonic_time () < deadline) {
		if (CFRunLoopRunInMode (kCFRunLoopDefaultMode, 0.01, false) == kCFRunLoopRunFinished) {
			g_usleep (1000);
		}
	}

	/* Reactivations run on the butler and their new latencies propagate
	 * through the audio graph on subsequent process cycles.
	 */
	LuaAPI::wait_for_process_callback (8, 1000);
}

} // namespace ARDOUR
#endif
