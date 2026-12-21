// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver.h"
#include "bridge.h"
#include "capabilities.h"
#include "capture.h"
#include "control.h"
#include "drive.h"
#include "input.h"
#include "private/auth.h"
#include "private/backtrace.h"
#include "private/batch.h"
#include "private/cpu.h"
#include "private/debug.h"
#include "private/debug_call.h"
#include "private/disassemble.h"
#include "private/dos.h"
#include "private/dos_io_trace.h"
#include "private/frame_tap.h"
#include "private/freeze.h"
#include "private/instance_files.h"
#include "private/io_port.h"
#include "private/memory.h"
#include "private/memory_snapshot.h"
#include "private/shutdown.h"
#include "video.h"
#include "wait.h"

#include "lua/lua_bridge_commands.h"

#include "dos/programs/mount_policy.h"
#include "gui/osd/osd.h"
#include "gui/osd/osd_port.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

#if defined(WIN32)
#include <bcrypt.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "http/http.h"
#include "json/json.h"

#include "config/config.h"
#include "dosbox.h"
#include "misc/cross.h"
#include "misc/logging.h"
#include "misc/support.h"

using json = nlohmann::json;

namespace Webserver {

void send_json(httplib::Response& res, const nlohmann::json& j)
{
	res.set_content(j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace),
	                "application/json");
}

void send_error(httplib::Response& res, const httplib::StatusCode status,
                const std::string& message, const std::string& code,
                const bool retryable)
{
	res.status = status;
	json j;
	j["error"]      = message;
	j["error_code"] = code;
	j["retryable"]  = retryable;
	send_json(res, j);
}

ErrorInfo ClassifyException(std::exception_ptr ep)
{
	ErrorInfo info;

	try {
		if (ep) {
			std::rethrow_exception(ep);
		}
	} catch (const BridgeTimeout& e) {
		// The routine failure, not a crash: a paused or minimized
		// emulator times out every bridge-backed route until the
		// window regains focus, or the queue drains. Retryable - the
		// same request can succeed once the emulation thread ticks.
		info.status    = httplib::StatusCode::ServiceUnavailable_503;
		info.message   = e.what();
		info.code      = "bridge_timeout";
		info.retryable = true;
	} catch (const BridgeNotPumping& e) {
		// Distinguished from bridge_timeout: the pump is already
		// known stale before this command was even queued, so the
		// caller learns that immediately instead of burning the full
		// request deadline finding out.
		info.status    = httplib::StatusCode::ServiceUnavailable_503;
		info.message   = e.what();
		info.code      = "not_pumping";
		info.retryable = true;
	} catch (const BridgeQueueFull& e) {
		// Too many callers are already blocked waiting on the
		// emulation thread; refusing outright beats queuing behind
		// an unbounded backlog.
		info.status    = httplib::StatusCode::TooManyRequests_429;
		info.message   = e.what();
		info.code      = "queue_full";
		info.retryable = true;
	} catch (const TooManyWaiters& e) {
		// Same shape as queue_full but a distinct resource: the wait
		// registry's own 4-waiter cap, unrelated to the Bridge queue.
		info.status    = httplib::StatusCode::TooManyRequests_429;
		info.message   = e.what();
		info.code      = "too_many_waiters";
		info.retryable = true;
	} catch (const TooManyFrameRequests& e) {
		// The rendered-frame tap's own cap, see MaxFrameTapCallers
		info.status    = httplib::StatusCode::TooManyRequests_429;
		info.message   = e.what();
		info.code      = "too_many_waiters";
		info.retryable = true;
	} catch (const InsufficientScope& e) {
		info.status  = httplib::StatusCode::Forbidden_403;
		info.message = e.what();
		info.code    = "insufficient_scope";
	} catch (const std::invalid_argument& e) {
		// Safe to echo: num_param()/handler messages here are
		// parameter names and the caller's own values, never
		// anything from deeper in the emulator.
		info.status  = httplib::StatusCode::BadRequest_400;
		info.message = e.what();
		info.code    = "invalid_argument";
	} catch (const RequestOutOfRange& e) {
		// Only the project's own type. A bare std::out_of_range comes
		// from .at() or a string call gone wrong, which is a bug to
		// report as a 500, not a message to hand to the caller.
		info.status  = httplib::StatusCode::BadRequest_400;
		info.message = e.what();
		info.code    = "out_of_range";
	} catch (const nlohmann::json::exception& e) {
		// Also safe to echo: the message describes the caller's own
		// malformed body, not server state.
		info.status  = httplib::StatusCode::BadRequest_400;
		info.message = e.what();
		info.code    = "malformed_body";
	} catch (const std::exception&) {
		// Deliberately generic (the ErrorInfo default): an exception
		// from deeper in the emulator may carry a filesystem path or
		// other detail that should not reach an HTTP caller.
	} catch (...) {
	}

	return info;
}

static void error_handler(const httplib::Request&, httplib::Response& res,
                          std::exception_ptr ep)
{
	const auto info = ClassifyException(ep);
	if (info.retryable) {
		res.set_header("Retry-After", "1");
	}
	send_error(res, info.status, info.message, info.code, info.retryable);
}

bool IsPublicDocPath(const std::string& method, const std::string& path)
{
	if (method != "GET" && method != "HEAD") {
		return false;
	}

	// Exact match only. A prefix or normalized match would let
	// "/openapi.json/../api_token" or an encoded traversal reach the config
	// mount, which holds the API token file.
	static const std::set<std::string> public_paths = {
	        "/",
	        "/index.html",
	        "/style-index.css",
	        "/api.html",
	        "/openapi.json",
	        "/swagger-ui.css",
	        "/swagger-ui-bundle.js",
	        "/debugger.html",
	        "/control.html",
	};
	return public_paths.count(path) > 0;
}

bool IsPublicApiPath(const std::string& method, const std::string& path)
{
	if (method != "GET" && method != "HEAD") {
		return false;
	}
	return path == "/api/v1/hello";
}

bool IsLoopbackBindAddress(const std::string& addr)
{
	return addr == "127.0.0.1" || addr == "::1" || addr == "localhost";
}

// How long a client may keep one request coming in, and how long it may
// take to accept one response, counted as time spent waiting on the
// socket. httplib only times a single read or write (5 s each): a client
// that sends a byte every few seconds never trips that and holds a
// worker for as long as it likes. Generous for a real client, a request
// body is at most MaxRequestBodyBytes and the largest responses are a
// few megabytes.
constexpr auto MaxRequestReadTime   = std::chrono::seconds(30);
constexpr auto MaxResponseWriteTime = std::chrono::seconds(60);

// How long WEBSERVER_Destroy lets requests in flight finish before it
// cuts their connections.
constexpr auto ShutdownGraceTime = std::chrono::milliseconds(500);

// Set at the start of WEBSERVER_Destroy and never cleared
static std::atomic<bool> is_shutting_down = false;

// The socket stream httplib reads a request from and writes its
// response to, with the limits above on top of httplib's own per-call
// timeouts. Reads fail at once during shutdown, writes do not: a
// response that is already on its way out (the one to POST
// /dosbox/shutdown, say) should still arrive.
class BoundedStream final : public httplib::Stream {
public:
	explicit BoundedStream(httplib::detail::SocketStream& inner)
	        : inner(inner)
	{}

	bool is_readable() const override
	{
		return inner.is_readable();
	}
	bool wait_readable() const override
	{
		return inner.wait_readable();
	}
	bool wait_writable() const override
	{
		return inner.wait_writable();
	}
	bool is_peer_alive() const override
	{
		return inner.is_peer_alive();
	}

	ssize_t read(char* ptr, const size_t size) override
	{
		if (is_shutting_down || read_time >= MaxRequestReadTime) {
			error_ = httplib::Error::Timeout;
			return -1;
		}
		const auto start = std::chrono::steady_clock::now();
		const auto n     = inner.read(ptr, size);
		read_time += std::chrono::steady_clock::now() - start;
		if (n <= 0) {
			error_ = inner.get_error();
		}
		return n;
	}

	ssize_t write(const char* ptr, const size_t size) override
	{
		if (write_time >= MaxResponseWriteTime) {
			error_ = httplib::Error::Timeout;
			return -1;
		}
		const auto start = std::chrono::steady_clock::now();
		const auto n     = inner.write(ptr, size);
		write_time += std::chrono::steady_clock::now() - start;
		if (n < 0) {
			error_ = httplib::Error::Write;
		}
		return n;
	}

	void get_remote_ip_and_port(std::string& ip, int& port) const override
	{
		inner.get_remote_ip_and_port(ip, port);
	}
	void get_local_ip_and_port(std::string& ip, int& port) const override
	{
		inner.get_local_ip_and_port(ip, port);
	}
	socket_t socket() const override
	{
		return inner.socket();
	}
	time_t duration() const override
	{
		return inner.duration();
	}
	void set_read_timeout(const time_t sec, const time_t usec = 0) override
	{
		inner.set_read_timeout(sec, usec);
	}

private:
	httplib::detail::SocketStream& inner;
	std::chrono::steady_clock::duration read_time  = {};
	std::chrono::steady_clock::duration write_time = {};
};

// The client connections the workers are busy with. httplib keeps no
// list of them and its stop() only closes the listen socket, so this is
// what lets shutdown get a worker out of a read or write it is blocked
// in.
class ClientSockets {
public:
	// False once ShutdownAll has run: the connection is not to be
	// served any more.
	bool Add(const socket_t sock)
	{
		const std::lock_guard lock(mutex);
		if (is_closed) {
			return false;
		}
		sockets.push_back(sock);
		return true;
	}

	// Has to come before the socket is closed. A closed descriptor
	// can be handed out again, and ShutdownAll must not hit whatever
	// got it next.
	void Remove(const socket_t sock)
	{
		const std::lock_guard lock(mutex);
		std::erase(sockets, sock);
	}

	// A blocked read or write on these sockets returns at once. They
	// stay open, closing is the worker's job.
	void ShutdownAll()
	{
		const std::lock_guard lock(mutex);
		is_closed = true;
		for (const auto sock : sockets) {
			httplib::detail::shutdown_socket(sock);
		}
	}

private:
	std::mutex mutex              = {};
	std::vector<socket_t> sockets = {};
	bool is_closed                = false;
};

static ClientSockets client_sockets;

// httplib::Server with the connection handling replaced, to get at the
// client sockets and the stream. process_and_close_socket() is the hook
// httplib has for that (its own SSLServer uses it the same way).
class TrackingServer final : public httplib::Server {
private:
	// Same steps as httplib::Server::process_and_close_socket(), which
	// is private and cannot be called from here.
	bool process_and_close_socket(const socket_t sock) override
	{
		const auto close_socket = [sock] {
			httplib::detail::shutdown_socket(sock);
			httplib::detail::close_socket(sock);
		};
		if (!client_sockets.Add(sock)) {
			close_socket();
			return false;
		}

		std::string remote_addr = {};
		int remote_port         = 0;
		httplib::detail::get_remote_ip_and_port(sock, remote_addr, remote_port);

		std::string local_addr = {};
		int local_port         = 0;
		httplib::detail::get_local_ip_and_port(sock, local_addr, local_port);

		bool ret = false;
		try {
			ret = httplib::detail::process_server_socket_core(
			        svr_sock_,
			        sock,
			        keep_alive_max_count_,
			        keep_alive_timeout_sec_,
			        [&](const bool close_connection,
				    bool& connection_closed) {
				        httplib::detail::SocketStream socket_stream(
				                sock,
				                read_timeout_sec_,
				                read_timeout_usec_,
				                write_timeout_sec_,
				                write_timeout_usec_);
				        BoundedStream strm(socket_stream);
				        return process_request(strm,
					                       remote_addr,
					                       remote_port,
					                       local_addr,
					                       local_port,
					                       close_connection,
					                       connection_closed,
					                       nullptr);
			        });
		} catch (...) {
			// httplib turns what a handler throws into a response
			// itself. Should anything get past that, the socket
			// still has to be given up in the right order.
			client_sockets.Remove(sock);
			close_socket();
			throw;
		}

		client_sockets.Remove(sock);
		close_socket();
		return ret;
	}
};

static TrackingServer server;

// Joined by WEBSERVER_Destroy. httplib's stop() only closes the listen
// socket; it is the return of listen_after_bind() on this thread that
// says every worker has finished.
//
// An exit path that skips WEBSERVER_Destroy must not reach the
// destructor of a joinable std::thread, which terminates the process.
// Detaching there is the best that is left.
struct ServerThread {
	std::thread thread = {};

	ServerThread() = default;
	~ServerThread()
	{
		if (thread.joinable()) {
			thread.detach();
		}
	}
	ServerThread(const ServerThread&)            = delete;
	ServerThread& operator=(const ServerThread&) = delete;
};
static ServerThread server_thread;

// Set when run() has returned, whether or not it ever listened
static std::atomic<bool> has_server_thread_exited = false;

enum class HttpMethod { Get, Post, Put, Delete };

struct ApiRoute {
	HttpMethod method;
	std::string path;
	httplib::Server::Handler handler;
	TokenScope required_scope;
};

// Single source of truth for the API surface: setup_api_handlers() below
// registers every route from this table, RegisteredApiRoutes()
// (webserver.h) exposes the same (method, path) pairs so a test can walk
// them against resources/webserver/openapi.json and catch drift instead
// of it silently accumulating (4.1), and RequiredScopeFor (4.7) reads
// each route's required_scope straight from the same entry - there is
// no separate scope table that could fall out of sync with either. GET
// /api/v1/dosbox/info is the one route not in this table - its handler
// captures per-instance runtime state (instance_id, pid, start time)
// generated fresh in run(), so it's registered separately below;
// RegisteredApiRoutes() and RequiredScopeFor() both special-case it back
// in.
static const std::vector<ApiRoute>& get_api_route_table()
{
	using enum TokenScope;
	static const std::vector<ApiRoute> routes = {
	        {   HttpMethod::Get,"/api/v1/cpu/state",                 CpuStateCommand::Get,Read	                                                                                                   },

	        {   HttpMethod::Get,         "/api/v1/dos/internals",             DosInternalsCommand::Get,    Read},
	        {   HttpMethod::Get,               "/api/v1/dos/ems",             EmsInternalsCommand::Get,    Read},
	        {   HttpMethod::Get,               "/api/v1/dos/xms",             XmsInternalsCommand::Get,    Read},
	        {  HttpMethod::Post,          "/api/v1/dos/io_trace",             DosIoTraceHandlers::Post,    Read},
	        {   HttpMethod::Get,          "/api/v1/dos/io_trace",              DosIoTraceHandlers::Get,    Read},
	        {HttpMethod::Delete,          "/api/v1/dos/io_trace",           DosIoTraceHandlers::Delete,    Read},

	        {  HttpMethod::Post,       "/api/v1/dosbox/shutdown",                ShutdownCommand::Post, Control},

	        {  HttpMethod::Post,       "/api/v1/memory/allocate",             AllocMemoryCommand::Post,   Write},
	        {  HttpMethod::Post,           "/api/v1/memory/free",              FreeMemoryCommand::Post,   Write},
	        {   HttpMethod::Get,
	         "/api/v1/memory/allocations",        MemoryAllocationsCommand::Get,
	         Read	                                                                                      },
	        {  HttpMethod::Post,         "/api/v1/memory/search",            SearchMemoryCommand::Post,    Read},
	        {  HttpMethod::Post,           "/api/v1/memory/scan",              ScanMemoryCommand::Post,    Read},
	        {  HttpMethod::Post,
	         "/api/v1/memory/snapshot",         MemorySnapshotHandlers::Post,
	         Read	                                                                                      },
	        {  HttpMethod::Post,           "/api/v1/memory/diff",             MemoryDiffHandlers::Post,    Read},
	        {  HttpMethod::Post,         "/api/v1/memory/freeze",                 FreezeHandlers::Post,   Write},
	        {   HttpMethod::Get,         "/api/v1/memory/freeze",                  FreezeHandlers::Get,    Read},
	        {HttpMethod::Delete,         "/api/v1/memory/freeze",               FreezeHandlers::Delete,   Write},
	        {   HttpMethod::Get,   "/api/v1/memory/:offset/:len",               ReadMemoryCommand::Get,    Read},
	        {   HttpMethod::Get,
	         "/api/v1/memory/:segment/:offset/:len",               ReadMemoryCommand::Get,
	         Read	                                                                                      },
	        {   HttpMethod::Put,        "/api/v1/memory/:offset",              WriteMemoryCommand::Put,   Write},
	        {   HttpMethod::Put,
	         "/api/v1/memory/:segment/:offset",              WriteMemoryCommand::Put,
	         Write	                                                                                     },

	        {   HttpMethod::Get,               "/api/v1/io/port",                 PortReadCommand::Get,    Read},
	        {   HttpMethod::Put,               "/api/v1/io/port",                PortWriteCommand::Put,   Write},
	        {   HttpMethod::Put,          "/api/v1/cpu/register",            WriteRegisterCommand::Put,   Write},

	        {  HttpMethod::Post,                 "/api/v1/batch",                   BatchCommand::Post,   Write},

	        {   HttpMethod::Get,          "/api/v1/debug/status",              DebugStatusCommand::Get,   Debug},
	        {  HttpMethod::Post,           "/api/v1/debug/pause",              DebugPauseCommand::Post,   Debug},
	        {  HttpMethod::Post,        "/api/v1/debug/continue",           DebugContinueCommand::Post,   Debug},
	        {  HttpMethod::Post,            "/api/v1/debug/step",               DebugStepCommand::Post,   Debug},
	        {  HttpMethod::Post,
	         "/api/v1/debug/step_over",           DebugStepOverCommand::Post,
	         Debug	                                                                                     },
	        {  HttpMethod::Post,          "/api/v1/debug/run_to",              DebugRunToCommand::Post,   Debug},
	        {  HttpMethod::Post,        "/api/v1/debug/step_out",            DebugStepOutCommand::Post,   Debug},
	        {  HttpMethod::Post,            "/api/v1/debug/call",               DebugCallCommand::Post,   Debug},
	        {   HttpMethod::Get,            "/api/v1/debug/wait",               DebugWaitHandlers::Get,   Debug},

	        {   HttpMethod::Get,
	         "/api/v1/debug/disassemble/:segment/:offset/:count",              DisassembleCommand::Get,
	         Debug	                                                                                     },
	        {   HttpMethod::Get,       "/api/v1/debug/backtrace",                BacktraceCommand::Get,   Debug},

	        {   HttpMethod::Get,
	         "/api/v1/debug/breakpoints",     DebugListBreakpointsCommand::Get,
	         Debug	                                                                                     },
	        {  HttpMethod::Post,
	         "/api/v1/debug/breakpoints",      DebugAddBreakpointCommand::Post,
	         Debug	                                                                                     },
	        {HttpMethod::Delete,
	         "/api/v1/debug/breakpoints", DebugDeleteBreakpointCommand::Delete,
	         Debug	                                                                                     },

	        {   HttpMethod::Get,         "/api/v1/debug/watches",         DebugListWatchesCommand::Get,   Debug},
	        {  HttpMethod::Post,         "/api/v1/debug/watches",           DebugAddWatchCommand::Post,   Debug},
	        {HttpMethod::Delete,
	         "/api/v1/debug/watches",      DebugDeleteWatchCommand::Delete,
	         Debug	                                                                                     },

	        {  HttpMethod::Post,        "/api/v1/input/sequence",           InputSequenceCommand::Post,   Input},
	        {  HttpMethod::Post,            "/api/v1/input/type",               InputTypeCommand::Post,   Input},
	        {   HttpMethod::Get,
	         "/api/v1/input/replay/status",            ReplayHandlers::GetStatus,
	         Input	                                                                                     },
	        {HttpMethod::Delete,
	         "/api/v1/input/replay",          ReplayCancelCommand::Delete,
	         Input	                                                                                     },
	        {   HttpMethod::Get,           "/api/v1/input/mouse",         MouseGetPositionCommand::Get,   Input},
	        {  HttpMethod::Post,           "/api/v1/input/mouse",        MouseSetPositionCommand::Post,   Input},

	        {   HttpMethod::Get,           "/api/v1/video/frame",              VideoHandlers::GetFrame,   Media},
	        {   HttpMethod::Get,
	         "/api/v1/video/frame/info",          VideoHandlers::GetFrameInfo,
	         Media	                                                                                     },
	        {   HttpMethod::Get,            "/api/v1/video/text",               ScreenTextCommand::Get,   Media},

	        {   HttpMethod::Get,
	         "/api/v1/program/state",     ControlHandlers::GetProgramState,
	         Read	                                                                                      },
	        {   HttpMethod::Get,                "/api/v1/status",           ControlHandlers::GetStatus,    Read},
	        {  HttpMethod::Post,      "/api/v1/control/shutdown",                ShutdownCommand::Post, Control},
	        {   HttpMethod::Get,                 "/api/v1/hello",            ControlHandlers::GetHello,    Read},

	        {  HttpMethod::Post,                  "/api/v1/wait",                   WaitHandlers::Post,    Read},

	        {   HttpMethod::Get,                 "/api/v1/drive",                DriveListCommand::Get,    Read},
	        {  HttpMethod::Post,            "/api/v1/drive/swap",               DriveSwapCommand::Post, Control},
	        {  HttpMethod::Post,           "/api/v1/drive/mount",              DriveMountCommand::Post, Control},

	        {  HttpMethod::Post,            "/api/v1/mount/lock",              MountHandlers::PostLock, Control},
	        {   HttpMethod::Get,            "/api/v1/mount/lock",               MountHandlers::GetLock,    Read},
	        {   HttpMethod::Get,          "/api/v1/mount/policy",             MountHandlers::GetPolicy,    Read},
	        {   HttpMethod::Get,          "/api/v1/mount/images",             MountHandlers::GetImages,    Read},
	        {   HttpMethod::Get,
	         "/api/v1/mount/directories",        MountHandlers::GetDirectories,
	         Read	                                                                                      },

	        {  HttpMethod::Post,
	         "/api/v1/input/record/start",         RecordingHandlers::PostStart,
	         Input	                                                                                     },
	        {  HttpMethod::Post,
	         "/api/v1/input/record/pause",         RecordingHandlers::PostPause,
	         Input	                                                                                     },
	        {  HttpMethod::Post,
	         "/api/v1/input/record/stop",          RecordingHandlers::PostStop,
	         Input	                                                                                     },
	        {   HttpMethod::Get,
	         "/api/v1/input/record/status",         RecordingHandlers::GetStatus,
	         Input	                                                                                     },
	        {   HttpMethod::Get,
	         "/api/v1/input/recordings",      RecordingStoreHandlers::GetList,
	         Input	                                                                                     },
	        {HttpMethod::Delete,
	         "/api/v1/input/recordings/:name",       RecordingStoreHandlers::Delete,
	         Input	                                                                                     },

	        {  HttpMethod::Post,           "/api/v1/script/load",            Lua::LuaLoadCommand::Post,  Script},
	        {  HttpMethod::Post,          "/api/v1/script/start",           Lua::LuaStartCommand::Post,  Script},
	        {  HttpMethod::Post,           "/api/v1/script/stop",            Lua::LuaStopCommand::Post,  Script},
	        {   HttpMethod::Get,         "/api/v1/script/status",           Lua::LuaStatusCommand::Get,  Script},
	        {   HttpMethod::Get,            "/api/v1/script/log",              Lua::LuaLogCommand::Get,  Script},

	        {  HttpMethod::Post,
	         "/api/v1/capture/video/start",            CaptureStartCommand::Post,
	         Media	                                                                                     },
	        {  HttpMethod::Post,
	         "/api/v1/capture/video/stop",             CaptureStopCommand::Post,
	         Media	                                                                                     },
	        {   HttpMethod::Get,
	         "/api/v1/capture/video/status",            CaptureStatusCommand::Get,
	         Media	                                                                                     },
	        {   HttpMethod::Get,
	         "/api/v1/capture/video/compression",    CaptureCompressionGetCommand::Get,
	         Media	                                                                                     },
	        {   HttpMethod::Put,
	         "/api/v1/capture/video/compression",    CaptureCompressionSetCommand::Put,
	         Media	                                                                                     },
	};
	return routes;
}

static void setup_api_handlers()
{
	for (const auto& route : get_api_route_table()) {
		switch (route.method) {
		case HttpMethod::Get:
			server.Get(route.path, route.handler);
			break;
		case HttpMethod::Post:
			server.Post(route.path, route.handler);
			break;
		case HttpMethod::Put:
			server.Put(route.path, route.handler);
			break;
		case HttpMethod::Delete:
			server.Delete(route.path, route.handler);
			break;
		}
	}
}

std::vector<std::pair<std::string, std::string>> RegisteredApiRoutes()
{
	std::vector<std::pair<std::string, std::string>> routes;
	for (const auto& route : get_api_route_table()) {
		const char* method = "GET";
		switch (route.method) {
		case HttpMethod::Get: method = "GET"; break;
		case HttpMethod::Post: method = "POST"; break;
		case HttpMethod::Put: method = "PUT"; break;
		case HttpMethod::Delete: method = "DELETE"; break;
		}
		routes.emplace_back(method, route.path);
	}
	// See get_api_route_table()'s comment: the one route registered outside
	// that table, because its handler closes over per-instance runtime
	// state rather than being a plain static function.
	routes.emplace_back("GET", "/api/v1/dosbox/info");
	return routes;
}

std::string TokenScopeName(const TokenScope scope)
{
	switch (scope) {
	case TokenScope::Read: return "read";
	case TokenScope::Write: return "write";
	case TokenScope::Input: return "input";
	case TokenScope::Script: return "script";
	case TokenScope::Media: return "media";
	case TokenScope::Debug: return "debug";
	case TokenScope::Control: return "control";
	}
	return "";
}

static const std::vector<std::pair<std::string, TokenScope>>& scope_names_table()
{
	static const std::vector<std::pair<std::string, TokenScope>> names = {
	        {   TokenScopeName(TokenScope::Read),    TokenScope::Read},
	        {  TokenScopeName(TokenScope::Write),   TokenScope::Write},
	        {  TokenScopeName(TokenScope::Input),   TokenScope::Input},
	        { TokenScopeName(TokenScope::Script),  TokenScope::Script},
	        {  TokenScopeName(TokenScope::Media),   TokenScope::Media},
	        {  TokenScopeName(TokenScope::Debug),   TokenScope::Debug},
	        {TokenScopeName(TokenScope::Control), TokenScope::Control},
	};
	return names;
}

std::optional<std::set<TokenScope>> ParseTokenScopes(const std::string& value)
{
	if (value.empty()) {
		return std::nullopt;
	}
	std::set<TokenScope> granted = {};
	std::stringstream stream(value);
	std::string entry;
	while (std::getline(stream, entry, ',')) {
		// Trim surrounding whitespace so "read, input" parses the same
		// as "read,input".
		const auto first = entry.find_first_not_of(" \t");
		const auto last  = entry.find_last_not_of(" \t");
		if (first == std::string::npos) {
			continue;
		}
		entry = entry.substr(first, last - first + 1);

		const auto it = std::find_if(scope_names_table().begin(),
		                             scope_names_table().end(),
		                             [&](const auto& pair) {
			                             return pair.first == entry;
		                             });
		if (it == scope_names_table().end()) {
			LOG_WARNING(
			        "WEBSERVER: Unknown webserver_token_scopes entry "
			        "'%s', ignoring",
			        entry.c_str());
			continue;
		}
		granted.insert(it->second);
	}
	return granted;
}

namespace {
std::mutex granted_scopes_mutex;
std::optional<std::set<TokenScope>> granted_scopes_storage;
} // namespace

void SetGrantedTokenScopes(std::optional<std::set<TokenScope>> scopes)
{
	const std::lock_guard<std::mutex> lock(granted_scopes_mutex);
	granted_scopes_storage = std::move(scopes);
}

bool ScopeAllowed(const TokenScope scope)
{
	const std::lock_guard<std::mutex> lock(granted_scopes_mutex);
	return !granted_scopes_storage.has_value() ||
	       granted_scopes_storage->count(scope) > 0;
}

static std::string missing_scope_message(const TokenScope scope)
{
	return "Token is missing the '" + TokenScopeName(scope) + "' scope";
}

InsufficientScope::InsufficientScope(const TokenScope scope)
        : std::runtime_error(missing_scope_message(scope)),
          scope(scope)
{}

void RequireScope(const TokenScope scope)
{
	if (!ScopeAllowed(scope)) {
		throw InsufficientScope(scope);
	}
}

// httplib's own path pattern matches segment-by-segment, with a ':name'
// segment accepting any single non-empty path segment - this reimplements
// just that subset so scope lookup can classify a route before httplib's
// real router runs (the pre-routing handler fires first, on the request's
// concrete path, not the matched pattern).
static bool path_matches_pattern(const std::string& path, const std::string& pattern)
{
	const auto split = [](const std::string& s) {
		std::vector<std::string> parts;
		std::stringstream stream(s);
		std::string part;
		while (std::getline(stream, part, '/')) {
			parts.push_back(part);
		}
		return parts;
	};
	const auto path_parts    = split(path);
	const auto pattern_parts = split(pattern);
	if (path_parts.size() != pattern_parts.size()) {
		return false;
	}
	for (size_t i = 0; i < pattern_parts.size(); ++i) {
		const auto& p = pattern_parts[i];
		if (!p.empty() && p[0] == ':') {
			if (path_parts[i].empty()) {
				return false;
			}
			continue;
		}
		if (path_parts[i] != p) {
			return false;
		}
	}
	return true;
}

std::optional<TokenScope> RequiredScopeFor(const std::string& method_in,
                                           const std::string& path)
{
	// httplib answers HEAD from a registered GET handler without a
	// separate registration (same reason IsPublicDocPath/IsPublicApiPath
	// both explicitly accept HEAD alongside GET) - classify it the same
	// as GET, or every HEAD request would 403 as soon as scoping is
	// turned on even though the identical GET keeps working.
	const std::string& method = (method_in == "HEAD") ? "GET" : method_in;

	// See get_api_route_table()'s comment: registered outside that table
	// because its handler closes over per-instance runtime state.
	if (method == "GET" && path == "/api/v1/dosbox/info") {
		return TokenScope::Read;
	}
	for (const auto& route : get_api_route_table()) {
		const char* route_method = "GET";
		switch (route.method) {
		case HttpMethod::Get: route_method = "GET"; break;
		case HttpMethod::Post: route_method = "POST"; break;
		case HttpMethod::Put: route_method = "PUT"; break;
		case HttpMethod::Delete: route_method = "DELETE"; break;
		}
		if (method == route_method && path_matches_pattern(path, route.path)) {
			return route.required_scope;
		}
	}
	return std::nullopt;
}

// False when the system CSPRNG is unavailable. There is no fallback: a
// token from a weaker source would be worse than no server.
static bool fill_random_bytes(uint8_t* buf, const size_t len)
{
#if defined(WIN32)
	// BCryptGenRandom is the Windows CSPRNG. std::random_device on
	// MinGW has been deterministic on some toolchains.
	const auto status = BCryptGenRandom(nullptr,
	                                    buf,
	                                    static_cast<ULONG>(len),
	                                    BCRYPT_USE_SYSTEM_PREFERRED_RNG);
	if (!BCRYPT_SUCCESS(status)) {
		LOG_ERR("WEBSERVER: BCryptGenRandom failed (0x%08lx)", status);
		return false;
	}
	return true;
#else
	// On Linux/macOS, /dev/urandom is the standard CSPRNG source.
	struct FileCloser {
		void operator()(std::FILE* f) const
		{
			std::fclose(f);
		}
	};
	const std::unique_ptr<std::FILE, FileCloser> f(
	        std::fopen("/dev/urandom", "rb"));
	if (!f || std::fread(buf, 1, len, f.get()) != len) {
		LOG_ERR("WEBSERVER: Failed to read /dev/urandom");
		return false;
	}
	return true;
#endif
}

static std::string to_hex(const uint8_t* buf, const size_t len)
{
	constexpr char hex[] = "0123456789abcdef";
	std::string s;
	s.reserve(len * 2);
	for (size_t i = 0; i < len; ++i) {
		s += hex[(buf[i] >> 4) & 0xF];
		s += hex[buf[i] & 0xF];
	}
	return s;
}

static std::optional<std::string> generate_api_token()
{
	uint8_t buf[32] = {};
	if (!fill_random_bytes(buf, sizeof(buf))) {
		return std::nullopt;
	}
	return to_hex(buf, sizeof(buf));
}

// 128 bits: enough to make a collision between two instances started in
// the same second astronomically unlikely, without the token's larger
// size (this identifies a process, it does not authenticate anything).
static std::optional<std::string> generate_instance_id()
{
	uint8_t buf[16] = {};
	if (!fill_random_bytes(buf, sizeof(buf))) {
		return std::nullopt;
	}
	return to_hex(buf, sizeof(buf));
}

// Written on the server thread once the port is bound, read on the
// main thread at shutdown.
static std::mutex token_file_mutex;
static std::filesystem::path token_file_path = {};
static std::string token_file_token          = {};

static std::filesystem::path get_token_file_dir()
{
	return get_config_dir() / DefaultWebserverDir;
}

static bool write_token_file(const std::string& token)
{
	const auto num_stale = RemoveStaleTokenTempFiles(get_token_file_dir());
	if (num_stale > 0) {
		LOG_MSG("WEBSERVER: Removed %d leftover token temp file(s)",
		        num_stale);
	}

	const auto path = WriteTokenFile(get_token_file_dir(), token);
	if (!path) {
		return false;
	}
	const std::lock_guard lock(token_file_mutex);
	token_file_path  = *path;
	token_file_token = token;
	return true;
}

static void remove_token_file()
{
	const std::lock_guard lock(token_file_mutex);
	if (token_file_path.empty()) {
		return;
	}
	if (!RemoveTokenFileIfOwned(token_file_path, token_file_token)) {
		LOG_MSG("WEBSERVER: Leaving %s in place, it no longer holds this instance's token",
		        token_file_path.string().c_str());
	}
	token_file_path.clear();
	token_file_token.clear();
}

static bool is_valid_hex_token(const std::string& s)
{
	if (s.size() != 64) {
		return false;
	}
	for (const char c : s) {
		if (!std::isxdigit(static_cast<unsigned char>(c))) {
			return false;
		}
	}
	return true;
}

static std::string extract_bearer_token(const std::string& auth_header)
{
	constexpr auto prefix = std::string_view("Bearer ");
	if (auth_header.size() > prefix.size() &&
	    auth_header.compare(0, prefix.size(), prefix) == 0) {
		return auth_header.substr(prefix.size());
	}
	return {};
}

// A header sent more than once is ambiguous, and which copy a browser
// or proxy would honor is not ours to guess. Report it as present with
// an empty value, which neither the Host nor the origin check accepts.
static std::optional<std::string> single_header(const httplib::Request& req,
                                                const std::string& name)
{
	const auto count = req.get_header_value_count(name);
	if (count == 0) {
		return std::nullopt;
	}
	if (count > 1) {
		return std::string();
	}
	return req.get_header_value(name);
}

// Every caller passes text that came off the wire through
// SanitizeForLog first. One budget for all rejection kinds: whoever is
// hammering the port gets a handful of lines a second in total, however
// they vary the requests.
static void log_rejection(const std::string& message)
{
	constexpr int MaxRejectionLogsPerSecond = 5;
	static LogThrottle throttle(MaxRejectionLogsPerSecond,
	                            std::chrono::seconds(1));

	const auto num_dropped = throttle.Admit();
	if (!num_dropped) {
		return;
	}
	if (*num_dropped > 0) {
		LOG_WARNING("WEBSERVER: Suppressed %s rejected-request warnings",
		            std::to_string(*num_dropped).c_str());
	}
	LOG_WARNING("WEBSERVER: %s", message.c_str());
}

static std::string request_line_for_log(const httplib::Request& req)
{
	return SanitizeForLog(req.method) + " " + SanitizeForLog(req.path);
}

static void setup_security(const std::string& addr, const int port,
                           const std::string& api_token,
                           const std::optional<std::set<TokenScope>>& granted_scopes,
                           bool require_auth, const std::string& bundled_dir)
{
	server.set_pre_routing_handler([host_policy = BuildHostPolicy(addr),
	                                port,
	                                api_token,
	                                granted_scopes,
	                                require_auth,
	                                bundled_dir](const httplib::Request& req,
	                                             httplib::Response& res) {
		// Checked first so that a request arriving during shutdown
		// never reaches a handler that could block the join in
		// WEBSERVER_Destroy.
		if (is_shutting_down) {
			send_error(res,
			           httplib::StatusCode::ServiceUnavailable_503,
			           "The emulator is shutting down",
			           "shutting_down");
			return httplib::Server::HandlerResponse::Handled;
		}

		const auto host = AcceptedHost(single_header(req, "Host"),
		                               host_policy);

		if (!host) {
			log_rejection("Rejected request with Host header '" +
			              SanitizeForLog(req.get_header_value("Host")) +
			              "'");
			send_error(res,
			           httplib::StatusCode::Forbidden_403,
			           "Forbidden",
			           "forbidden_host");
			return httplib::Server::HandlerResponse::Handled;
		}

		// A documentation path only counts as public while the bundled
		// directory is what answers it. If the file is missing there,
		// httplib falls through to the config directory, and that one
		// stays behind the token.
		const bool is_public_doc = IsPublicDocPath(req.method, req.path) &&
		                           IsBundledDocFile(bundled_dir, req.path);

		// Runs whether or not a token is required: with auth off it is
		// the only thing between a foreign web page and the API, with
		// auth on it is a second layer. See CheckRequestOrigin.
		const auto verdict =
		        CheckRequestOrigin(single_header(req, "Origin"),
			                   single_header(req, "Sec-Fetch-Site"),
			                   SameOriginsFor(*host, port),
			                   is_public_doc);

		if (verdict != OriginVerdict::Allowed) {
			log_rejection("Rejected cross-origin " +
			              request_line_for_log(req));
			send_error(res,
			           httplib::StatusCode::Forbidden_403,
			           "Forbidden",
			           verdict == OriginVerdict::ForbiddenOrigin
			                   ? "forbidden_origin"
			                   : "forbidden_fetch_site");
			return httplib::Server::HandlerResponse::Handled;
		}

		// Documentation assets and the GET /api/v1/hello handshake are
		// browsable/callable without a token (Host and origin checks
		// still apply). Every other /api/v1 endpoint is not, unless
		// webserver_require_auth turned the token check off entirely.
		if (is_public_doc || IsPublicApiPath(req.method, req.path)) {
			return httplib::Server::HandlerResponse::Unhandled;
		}

		if (require_auth) {
			const auto token = extract_bearer_token(
			        req.get_header_value("Authorization"));

			if (!ConstantTimeEquals(token, api_token)) {
				log_rejection("Rejected request with invalid token");
				// RFC 6750 section 3: a 401 names the scheme
				// the client is expected to use
				res.set_header("WWW-Authenticate",
				               "Bearer realm=\"dosbox-automation\"");
				send_error(res,
				           httplib::StatusCode::Unauthorized_401,
				           "Unauthorized",
				           "unauthorized");
				return httplib::Server::HandlerResponse::Handled;
			}
		}

		// webserver_token_scopes (4.7): unset (nullopt) means no
		// restriction was configured - one all-powerful token, today's
		// default behavior. When set, a route this server doesn't
		// recognize (RequiredScopeFor returning nullopt) denies rather
		// than allows, so a route someone forgot to classify fails
		// closed instead of silently bypassing the check.
		if (granted_scopes.has_value()) {
			const auto required = RequiredScopeFor(req.method, req.path);
			const bool ok = required.has_value() &&
			                granted_scopes->count(*required) > 0;
			if (!ok) {
				log_rejection("Rejected " + request_line_for_log(req) +
				              " - token lacks required scope");
				send_error(res,
				           httplib::StatusCode::Forbidden_403,
				           required.has_value()
				                   ? missing_scope_message(*required)
				                   : "Token scope not configured for this route",
				           "insufficient_scope");
				return httplib::Server::HandlerResponse::Handled;
			}
		}

		return httplib::Server::HandlerResponse::Unhandled;
	});

	// The bundled pages use inline scripts and styles, and the vendored
	// Swagger UI has needs of its own, so script-src/style-src/connect-src
	// are left alone rather than risk breaking a page. These directives
	// cost nothing: no page is meant to be framed (clickjacking), uses
	// <base> or plugins, or submits a form elsewhere. X-Frame-Options
	// repeats frame-ancestors for browsers that predate it.
	server.set_default_headers({
	        {"X-Content-Type-Options", "nosniff"},
	        {"X-Frame-Options", "DENY"},
	        {"Content-Security-Policy",
	         "frame-ancestors 'none'; base-uri 'none'; object-src 'none'; "
	         "form-action 'self'"},
	});

	server.Options(".*", [](const httplib::Request&, httplib::Response& res) {
		res.status = httplib::StatusCode::Forbidden_403;
	});

	server.set_payload_max_length(MaxRequestBodyBytes);
}

static void run(const std::string addr, const int port,
                const std::string resource_home, const bool use_token_file,
                const std::string token_scopes_setting, const bool require_auth)
{
	const auto config_home = (get_config_dir() / DefaultWebserverDir).string();
	const auto granted_scopes = ParseTokenScopes(token_scopes_setting);
	// Also published for the Lua API (lua_api.cpp), which never passes
	// through the pre-routing handler below - see ScopeAllowed's comment.
	SetGrantedTokenScopes(granted_scopes);

	// Channel A: a launcher can supply the token via env var so it
	// never needs to scrape stderr or read a file.
	std::string api_token;
	bool token_from_env = false;

	const char* env_token = std::getenv("DOSBOX_API_TOKEN");
	if (env_token) {
		std::string candidate(env_token);
		if (is_valid_hex_token(candidate)) {
			api_token      = std::move(candidate);
			token_from_env = true;
		} else {
			LOG_WARNING(
			        "WEBSERVER: DOSBOX_API_TOKEN set but invalid "
			        "(need 64 hex chars), generating token");
		}
	}

	// Without random bytes there is no token and no instance id, so no
	// server. This runs on the server thread: returning leaves the
	// emulator running with the API off, where E_Exit from here would
	// tear the process down under the main thread.
	constexpr auto NoRandomnessMessage =
	        "WEBSERVER: No secure random source, the HTTP API stays off";

	if (api_token.empty()) {
		auto generated = generate_api_token();
		if (!generated) {
			LOG_ERR("%s", NoRandomnessMessage);
			return;
		}
		api_token = std::move(*generated);
	}

	// Identity for restart detection (3.6): a bridge that re-attaches
	// after a 401 can tell "same process, stale token" apart from
	// "this is a different process" by comparing instance_id, instead
	// of blindly replaying a possibly-mutating request into a fresh
	// guest session.
	const auto maybe_instance_id = generate_instance_id();
	if (!maybe_instance_id) {
		LOG_ERR("%s", NoRandomnessMessage);
		return;
	}
	const auto instance_id = *maybe_instance_id;
	const auto pid =
#if defined(WIN32)
	        static_cast<int64_t>(GetCurrentProcessId());
#else
	        static_cast<int64_t>(getpid());
#endif
	const auto started_at_unix =
	        std::chrono::duration_cast<std::chrono::seconds>(
	                std::chrono::system_clock::now().time_since_epoch())
	                .count();
	const auto start_steady = std::chrono::steady_clock::now();

	// The bundled pages go first so that, where both directories hold a
	// file of the same name, httplib serves the bundled one. A resource
	// directory that is (or contains) the config directory is no bundle:
	// the resource lookup falls back to the config directory when it
	// finds nothing else, and what the user or anything else dropped
	// there must not pass for our own pages.
	std::string bundled_dir = {};
	if (resource_home.empty()) {
		LOG_WARNING(
		        "WEBSERVER: No bundled webserver resources found, "
		        "serving the API only");
	} else if (StaticDirExposesTokenDir(resource_home, config_home)) {
		LOG_WARNING(
		        "WEBSERVER: Not serving '%s' as the bundled pages, "
		        "it holds the token file",
		        resource_home.c_str());
	} else if (server.set_mount_point("/", resource_home)) {
		bundled_dir = resource_home;
	}

	// The config directory (and therefore the token file) is only safe
	// to serve statically when the token check it's protected by is
	// still in effect - see IsPublicDocPath's comment on why that
	// exact-match allowlist deliberately never covers this path.
	if (require_auth) {
		server.set_mount_point("/", config_home);
	}

	setup_api_handlers();
	setup_security(addr, port, api_token, granted_scopes, require_auth, bundled_dir);

	server.set_exception_handler(error_handler);

	server.Get("/api/v1/dosbox/info",
	           [instance_id, pid, started_at_unix, start_steady](
	                   const httplib::Request&, httplib::Response& res) {
		           const auto capabilities = BuildCapabilitiesBlock();
		           const auto uptime_ms =
		                   std::chrono::duration_cast<std::chrono::milliseconds>(
		                           std::chrono::steady_clock::now() - start_steady)
		                           .count();

		           json j;
		           j["name"]         = EngineName;
		           j["mcp_protocol"] = McpProtocol;
		           j["version"]      = DOSBOX_GetDetailedVersion();
		           j["features"]     = FeaturesProjection(capabilities);
		           j["capabilities"] = capabilities;
		           j["limits"]       = BuildServerLimits();
		           j["instance_id"]  = instance_id;
		           j["pid"]          = pid;
		           j["started_at_unix"] = started_at_unix;
		           j["uptime_ms"]       = uptime_ms;
		           send_json(res, j);
	           });

	// Bind before publishing the token: an instance that loses the port
	// to another one must not overwrite that one's token file.
	server.set_socket_options(ExclusiveListenSocketOptions);
	if (!server.bind_to_port(addr, port)) {
		LOG_WARNING("WEBSERVER: Failed to bind to %s:%d, is another instance using that port?",
		            addr.c_str(),
		            port);
		return;
	}

	// Shutdown began while we were still setting up. Nothing will be
	// served, so don't publish a token for it either.
	if (is_shutting_down) {
		return;
	}

	// Channel B: write the auto-generated token to a file so launchers
	// can read it without scraping stderr.
	if (use_token_file && !token_from_env) {
		if (write_token_file(api_token)) {
			LOG_MSG("WEBSERVER: Token written to %s",
			        (get_token_file_dir() / "api_token").string().c_str());
		} else {
			LOG_MSG("WEBSERVER: API token: %.8s...", api_token.c_str());
		}
	} else if (token_from_env) {
		LOG_MSG("WEBSERVER: Using API token from DOSBOX_API_TOKEN");
	} else {
		LOG_MSG("WEBSERVER: API token: %.8s...", api_token.c_str());
	}

	LOG_INFO("WEBSERVER: Starting HTTP REST API on http://%s:%d",
	         addr.c_str(),
	         port);

	if (!server.listen_after_bind()) {
		LOG_WARNING("WEBSERVER: Stopped listening on %s:%d", addr.c_str(), port);
	}
}

static void init_config_settings(SectionProp& section)
{
	using enum Property::Changeable::Value;

	auto enabled = section.AddBool("webserver_enabled", OnlyAtStart, false);
	enabled->SetHelp(
	        "Enable the HTTP REST API that exposes internal state and memory (disabled by\n"
	        "default). Open http://localhost:8386 in a browser (or use the configured port)\n"
	        "to view the API documentation.\n"
	        "\n"
	        "An API token is generated at startup and written to a token file\n"
	        "by default (see webserver_token_file); only a short preview is\n"
	        "printed to the log output. All API requests require\n"
	        "Authorization: Bearer <token> unless webserver_require_auth is\n"
	        "set to false.");

	auto bind_ip = section.AddString("webserver_bind_address",
	                                 OnlyAtStart,
	                                 "127.0.0.1");
	bind_ip->SetHelp(
	        "Bind to the given IP address. By default only local connections are\n"
	        "allowed. Binding to anything other than 127.0.0.1, ::1, or localhost\n"
	        "requires webserver_allow_remote=true.");

	auto bind_port = section.AddInt("webserver_port", OnlyAtStart, 8386);
	bind_port->SetMinMax(1, 0xFFFF);
	bind_port->SetHelp("TCP port to bind to.");

	auto allow_remote = section.AddBool("webserver_allow_remote", OnlyAtStart, false);
	allow_remote->SetHelp(
	        "Allow binding to non-localhost addresses (0.0.0.0 or ::). This exposes\n"
	        "the full API to the network. Do not enable unless you understand the\n"
	        "security implications.");

	auto require_auth = section.AddBool("webserver_require_auth", OnlyAtStart, true);
	require_auth->SetHelp(
	        "Require a bearer token on every API request (enabled by default).\n"
	        "Set to false to disable authentication entirely, for local\n"
	        "development only: the server refuses to start with this off unless\n"
	        "bound to a loopback address (127.0.0.1, ::1, or localhost) with\n"
	        "webserver_allow_remote=false. The token is still generated and\n"
	        "written to the token file as usual, so existing tools keep working\n"
	        "unmodified - the server just stops checking it, and the token file\n"
	        "is no longer served over HTTP while this is off.");

	auto token_file = section.AddBool("webserver_token_file", OnlyAtStart, true);
	token_file->SetHelp(
	        "Write the full API token to a file (enabled by default); the log\n"
	        "only ever gets a short preview. The file is written to the webserver\n"
	        "config directory with restricted permissions (0600) once the port is\n"
	        "bound, and removed on clean shutdown unless a later instance using the\n"
	        "same config directory has replaced it. Launchers and tools can read\n"
	        "the token from this file instead of scraping log output. Instances\n"
	        "sharing a config directory share this one file, so give each its own\n"
	        "directory or use DOSBOX_API_TOKEN. Set to false to suppress the\n"
	        "file and rely on DOSBOX_API_TOKEN instead - with both off, the full\n"
	        "token is not obtainable. Has no effect when DOSBOX_API_TOKEN is set\n"
	        "via environment variable.");

	auto token_scopes = section.AddString("webserver_token_scopes", OnlyAtStart, "");
	token_scopes->SetHelp(
	        "Restrict what the API token can do, as a comma-separated list of\n"
	        "scopes (unset by default, meaning no restriction - the token can do\n"
	        "everything). Available scopes: read, write, input, script, media,\n"
	        "debug, control. A route this build does not recognize is refused\n"
	        "once any scope is configured, even if the list would otherwise seem\n"
	        "to cover it. Example: \"read,input,media\" for an agent that should\n"
	        "only observe the screen and send input, never write memory, load\n"
	        "scripts, use the debugger, or shut the machine down.\n"
	        "\n"
	        "Two routes need more than their own scope, depending on the\n"
	        "request: POST /api/v1/wait (read) also needs the scope of what it\n"
	        "waits on - media for text and screen_change, input for\n"
	        "replay_done, debug for stopped, script for script_done - and\n"
	        "POST /api/v1/batch (write) also needs read when it contains an op\n"
	        "that returns data.\n"
	        "\n"
	        "A running Lua script (script/load, script/start) is held to the\n"
	        "same grant: dosbox.mem_write needs write, dosbox.key/type/\n"
	        "mouse_* need input, dosbox.screen_text/capture_start/stop need\n"
	        "media, dosbox.mount_lock needs control. Granting 'script' alone\n"
	        "only lets a script load and run - not what it does once running.\n"
	        "dosbox.osd/log/debugmsg/abort are never gated: host-side only,\n"
	        "they never reach guest memory, input, or captured output.");

	auto osd = section.AddBool("webserver_osd", OnlyAtStart, true);
	osd->SetHelp(
	        "Show on-screen indicators while automation is driving the machine\n"
	        "(script running, recording, replay, injected input). Enabled by\n"
	        "default so it is always clear when the machine is under remote\n"
	        "control. Set to false to hide the overlay.");

	// The mount policy reads these two settings straight from the primary
	// config file (mount_policy.cpp) so that -conf files and command line
	// overrides cannot widen the mount roots. They are registered here so
	// the config system knows them: otherwise every config parse logs an
	// unknown-setting warning, and they would be missing from the
	// generated config and the setting documentation.
	auto mount_bases = section.AddString("mount_allowed_bases", OnlyAtStart, "");
	mount_bases->SetHelp(
	        "Additional base directories that MOUNT may expose to the guest, as\n"
	        "a semicolon-separated list (unset by default). Paths with symlink\n"
	        "components are rejected. For security, this setting is only honored\n"
	        "in the primary config file; -conf files and command line overrides\n"
	        "are ignored.");

	auto mount_image_roots = section.AddString("mount_allowed_image_roots",
	                                           OnlyAtStart,
	                                           "");
	mount_image_roots->SetHelp(
	        "Directories that floppy and CD images may be mounted or swapped\n"
	        "from, as a semicolon-separated list (unset by default). Follows the\n"
	        "same rules as mount_allowed_bases: only the primary config file is\n"
	        "honored.");
}

} // namespace Webserver

static bool is_webserver_enabled = false;

void WEBSERVER_Init()
{
	MountPolicy::InitPolicyConfig(get_primary_config_path());

	auto section = get_section("webserver");
	// Set before AUTOEXEC runs, including when a requested server cannot
	// bind: commands supplied by that configuration must stay restricted.
	MountPolicy::SetInjectionPossible(section->GetBool("webserver_enabled"));

	if (section->GetBool("webserver_enabled")) {
		const auto addr = section->GetString("webserver_bind_address");
		const auto allow_remote = section->GetBool("webserver_allow_remote");

		if (!Webserver::IsLoopbackBindAddress(addr) && !allow_remote) {
			LOG_WARNING(
			        "WEBSERVER: Refusing to bind to %s without "
			        "webserver_allow_remote=true",
			        addr.c_str());
			return;
		}

		if (!Webserver::IsLoopbackBindAddress(addr)) {
			LOG_WARNING(
			        "WEBSERVER: Binding to %s - API is exposed "
			        "to the network",
			        addr.c_str());
		}

		const auto require_auth = section->GetBool("webserver_require_auth");

		if (!require_auth &&
		    (!Webserver::IsLoopbackBindAddress(addr) || allow_remote)) {
			LOG_WARNING(
			        "WEBSERVER: Refusing to disable authentication "
			        "(webserver_require_auth=false) unless bound to a "
			        "loopback address with webserver_allow_remote=false");
			return;
		}

		if (!require_auth) {
			LOG_WARNING(
			        "WEBSERVER: Authentication is DISABLED "
			        "(webserver_require_auth=false) - every request is "
			        "trusted");
		}

		is_webserver_enabled = true;

		OSD::OsdManager::Instance().SetEnabled(
		        section->GetBool("webserver_osd"));

		// Guest-side OSD access (osd.com) is part of the
		// automation surface, so it comes and goes with it
		OSDPORT_Init();

		const auto port = section->GetInt("webserver_port");
		// Not from the working directory: a game folder the user starts
		// from must not be able to supply the pages served on this origin.
		const auto resource_home =
		        get_installed_resource_path("webserver").string();
		const auto use_token_file = section->GetBool("webserver_token_file");
		const auto token_scopes = section->GetString("webserver_token_scopes");

		Webserver::InputRecording::InstallHooks();

		Webserver::Bridge::Instance().Open();

		Webserver::server_thread.thread = std::thread([=] {
			try {
				Webserver::run(addr,
				               port,
				               resource_home,
				               use_token_file,
				               token_scopes,
				               require_auth);
			} catch (const std::exception& e) {
				LOG_ERR("WEBSERVER: Server thread failed: %s",
				        e.what());
			}
			Webserver::has_server_thread_exited = true;
		});
	}
}

namespace Webserver {

// Closes the listen socket. stop() does nothing unless the server
// thread is inside listen_after_bind(), so a shutdown that comes right
// after startup first has to wait for the thread to either get there
// or give up (bind failure, or it saw is_shutting_down). Once the
// socket is closed listen_after_bind() cannot be entered again.
static void stop_listening()
{
	while (!server.is_running() && !has_server_thread_exited) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	server.stop();
}

// Wakes every request that is parked waiting for the emulation thread:
// POST /api/v1/wait, GET /api/v1/debug/wait and a mode=rendered frame
// request block an httplib worker on a condvar that only the frame
// hook, the present path, DEBUG_Loop or an SDL pause loop would
// otherwise notify, and none of those run once shutdown starts.
static void wake_blocked_requests()
{
	WaitRegistry::Instance().DrainAll();
	DebugEvents::Instance().DrainAll();
	GetRenderedFrameTap().Shutdown();
}

} // namespace Webserver

void WEBSERVER_Destroy()
{
	if (Webserver::server_thread.thread.joinable()) {
		// From here on new requests are refused and Bridge commands
		// fail instead of waiting for a pump that will not come.
		Webserver::is_shutting_down = true;
		Webserver::Bridge::Instance().Close();

		Webserver::stop_listening();

		// httplib joins its workers before listen_after_bind()
		// returns, so once the server thread is gone no handler is
		// left running that could touch the modules torn down after
		// us. A request that got past the shutdown check just before
		// it was set can still park itself after a drain, hence the
		// loop.
		//
		// Workers normally finish within milliseconds. One that is
		// still busy after the grace period is waiting on its
		// client, to send the rest of a request or to take a
		// response, and a client can drag that out for as long as it
		// likes. Shutting the sockets down makes those reads and
		// writes return. The grace period is there so that a
		// response on its way out, the one to POST /dosbox/shutdown
		// above all, is not cut off.
		const auto grace_ends = std::chrono::steady_clock::now() +
		                        Webserver::ShutdownGraceTime;
		while (!Webserver::has_server_thread_exited) {
			Webserver::wake_blocked_requests();
			if (std::chrono::steady_clock::now() >= grace_ends) {
				Webserver::client_sockets.ShutdownAll();
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		Webserver::server_thread.thread.join();
	}

	Webserver::SnapshotRegistry::Instance().Clear();
	OSDPORT_Destroy();

	// Only now: the server thread writes the token file, and removing
	// it earlier could let the thread put it back.
	Webserver::remove_token_file();
}

void WEBSERVER_AddConfigSection(const ConfigPtr& conf)
{
	assert(conf);

	auto section = conf->AddSection("webserver");

	Webserver::init_config_settings(*section);
}

bool WEBSERVER_IsEnabled()
{
	return is_webserver_enabled;
}
