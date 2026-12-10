/*
 * Copyright (C) 2026 Ardour Anticipation contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this header, to deal in it without restriction, including without
 * limitation the rights to use, copy, modify, merge, publish, distribute,
 * sublicense, and/or sell copies of it. This header is provided "as is",
 * without warranty of any kind. (Plug-ins include a copy of this header.)
 */

#pragma once

#if __has_include("vst3/vst3.h")
#include "vst3/vst3.h" /* Ardour's bundled SDK */
#else
#include "pluginterfaces/base/funknown.h"
#endif

namespace ArdourVST3 {

/** Ardour host extension: run a host Lua script on behalf of a plug-in.
 *
 * Query it from the IComponentHandler the host passes to the plug-in's edit
 * controller (JUCE: VST3ClientExtensions::setIComponentHandler). The handler
 * is per plug-in instance, so the host knows which track and which plug-in
 * slot made the request.
 *
 * The host runs `plugin_requests/<script>.lua` from its Lua script search
 * path on its GUI thread. The script defines
 *
 *     function plugin_request (route, requester, args_json) ... end
 *
 * and returns a JSON string, which becomes the reply. Scripts may open
 * dialogs, so replies can take a long time: poll, never wait in a loop on
 * the UI thread.
 *
 * Both methods must be called from the plug-in's UI (main) thread.
 */
class IHostScriptRequest : public Steinberg::FUnknown
{
public:
	/** Queue a request. @p script matches [a-z0-9_]+, @p json_args is UTF-8
	 * JSON (or empty).
	 * @return request id > 0, or 0 if the request could not be queued.
	 */
	virtual Steinberg::uint32 PLUGIN_API request (Steinberg::FIDString script, const char* json_args) = 0;

	/** Collect a reply.
	 * @return -1 for an unknown or already collected id, 0 while the script
	 * is still running, otherwise the reply length in bytes. When that length
	 * is < @p buf_size, the NUL-terminated reply is copied to @p buf and the
	 * request is retired; otherwise call again with a larger buffer.
	 */
	virtual Steinberg::int32 PLUGIN_API poll (Steinberg::uint32 id, char* buf, Steinberg::int32 buf_size) = 0;

	static const Steinberg::FUID iid;
};

DECLARE_CLASS_IID (IHostScriptRequest, 0x6A7D3C91, 0x2E4B4F08, 0x9C5A1D37, 0xB4E80F62)

} // namespace ArdourVST3
