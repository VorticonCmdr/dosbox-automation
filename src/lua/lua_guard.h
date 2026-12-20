// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_LUA_GUARD_H
#define DOSBOX_LUA_GUARD_H

#include <array>
#include <cstddef>
#include <exception>
#include <new>
#include <string_view>
#include <utility>

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

// The boundary between C++ exceptions and Lua errors.
//
// Lua is built as C. A C++ exception that leaves a lua_CFunction would
// have to unwind through Lua's C frames, which is undefined and skips
// Lua's own error handling. The other way round, luaL_error leaves by
// longjmp and runs no destructors. So a function called by Lua puts
// everything that can throw (anything building a std::string or a
// container, calls into the emulator) into a guarded section, and
// raises Lua errors only outside of one.

namespace Lua {

// What a guarded section ended with. Plain data on purpose: it is still
// in scope when the Lua error is raised.
struct HostFailure {
	static constexpr size_t MaxMessageBytes = 160;

	bool failed                               = false;
	std::array<char, MaxMessageBytes> message = {};
};

namespace detail {

inline HostFailure MakeHostFailure(const std::string_view text) noexcept
{
	HostFailure failure = {};
	failure.failed      = true;
	// The array is zero-filled and the last byte is never written.
	text.copy(failure.message.data(), failure.message.size() - 1);
	return failure;
}

} // namespace detail

// Runs body and turns any exception into a HostFailure. Everything body
// created is destroyed by the time this returns.
//
// body must not call anything that can raise a Lua error or yield: that
// would jump out of the try block and over body's own objects.
template <typename Body>
[[nodiscard]] HostFailure Guarded(Body&& body) noexcept
{
	try {
		std::forward<Body>(body)();
	} catch (const std::bad_alloc&) {
		return detail::MakeHostFailure("out of memory in the host");
	} catch (const std::exception& e) {
		return detail::MakeHostFailure(e.what());
	} catch (...) {
		return detail::MakeHostFailure("unknown error in the host");
	}
	return {};
}

// Raises failure as a Lua error. Does not return.
inline int RaiseHostFailure(lua_State* L, const char* function_name,
                            const HostFailure& failure)
{
	return luaL_error(L, "%s: %s", function_name, failure.message.data());
}

// Guarded() for the usual case: a failure becomes a Lua error named
// after the dosbox function, raised after the try block has been left.
// Keep nothing with a destructor in the calling scope, as with any other
// call that can raise.
template <typename Body>
void RunGuarded(lua_State* L, const char* function_name, Body&& body)
{
	const auto failure = Guarded(std::forward<Body>(body));
	if (failure.failed) {
		RaiseHostFailure(L, function_name, failure);
	}
}

} // namespace Lua

#endif
