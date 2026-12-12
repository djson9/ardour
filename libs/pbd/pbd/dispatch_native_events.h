/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#ifdef __APPLE__
#include <CoreFoundation/CFRunLoop.h>
#endif

namespace PBD {

/* Call on the main thread of a command-line host after restoring plug-ins.
 * macOS plug-ins can defer host notifications to the native event loop.
 */
inline void
dispatch_pending_native_events ()
{
#ifdef __APPLE__
	CFRunLoopRunInMode (kCFRunLoopDefaultMode, 0, false);
#endif
}

} // namespace PBD
