// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "control.h"
#include "bridge.h"
#include "webserver.h"

#include "dosbox.h"
#include "gui/private/common.h"
#include "gui/titlebar.h"
#include "shell/shell.h"

#include "libs/json/json.h"

using json = nlohmann::json;

namespace Webserver {

void ShutdownCommand::Execute()
{
	DOSBOX_RequestShutdown();
}

void ShutdownCommand::Post(const httplib::Request&, httplib::Response& res)
{
	ShutdownCommand cmd;
	cmd.WaitForCompletion();

	json j;
	j["status"] = "shutdown_requested";
	send_json(res, j);
}

void ControlHandlers::GetProgramState(const httplib::Request&, httplib::Response& res)
{
	json j;
	j["segment_name"]   = TITLEBAR_GetSegmentName();
	j["canonical_name"] = TITLEBAR_GetCanonicalName();
	j["is_shell"]       = SHELL_IsAtPrompt();
	j["is_booted"]      = TITLEBAR_IsBooted();
	send_json(res, j);
}

void ControlHandlers::GetStatus(const httplib::Request&, httplib::Response& res)
{
	json j;
	j["running"]            = true;
	j["shutdown_requested"] = DOSBOX_IsShutdownRequested();
	j["is_booted"]          = TITLEBAR_IsBooted();
	j["program"]            = TITLEBAR_GetSegmentName();
	j["canonical_name"]     = TITLEBAR_GetCanonicalName();
	j["is_shell"]           = SHELL_IsAtPrompt();

	// Reads the emulation thread's state without crossing the Bridge -
	// a Command here would block or time out in exactly the "stalled"
	// case this is meant to report.
	const uint64_t pump_age_ms = Bridge::Instance().PumpAgeMs();
	j["last_tick_ms_ago"]      = pump_age_ms;
	j["frame"]                 = GFX_GetRenderedFrameCount();
	j["emulation"] = pump_age_ms > StalePumpThresholdMs ? "stalled"
	               : GFX_IsPaused()                     ? "paused"
	                                                    : "running";
	// A long command (debug/call, a big memory search) also stops the
	// pump. This tells that apart from a pause or a hang.
	j["busy"] = Bridge::Instance().IsBusy();
	send_json(res, j);
}

void ControlHandlers::GetHello(const httplib::Request&, httplib::Response& res)
{
	json j;
	j["name"]         = EngineName;
	j["version"]      = DOSBOX_GetDetailedVersion();
	j["mcp_protocol"] = McpProtocol;
	send_json(res, j);
}

} // namespace Webserver
