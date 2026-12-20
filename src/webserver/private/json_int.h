// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_WEBSERVER_JSON_INT_H
#define DOSBOX_WEBSERVER_JSON_INT_H

#include <concepts>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

#include "base64/base64.h"
#include "json/json.h"

// Strict readers for numbers in a request body.
//
// nlohmann's get<T>(), value(key, default) and implicit conversions
// static_cast whatever number they find: -1 read as uint32_t is
// 0xFFFFFFFF, 4294968320 is 0x400, 2.9 is 2, true is 1, and a float out
// of range of the target is undefined behaviour. Everything here takes
// JSON integers only and checks them against an explicit range, so a
// value either arrives as sent or the request fails.
//
// All failures throw std::invalid_argument naming the field, which
// ClassifyException (webserver.cpp) turns into a 400. Same behaviour and
// message style as require_int() in debug_call.cpp.
namespace Webserver {

inline void RequireJsonObject(const nlohmann::json& body)
{
	if (!body.is_object()) {
		throw std::invalid_argument("request body must be a JSON object");
	}
}

// `name` is only used for the error text.
inline int64_t JsonIntInRange(const nlohmann::json& value,
                              const std::string_view name,
                              const int64_t min_value, const int64_t max_value)
{
	// is_number_integer() is false for floats (also 2.0 and 1e3),
	// booleans, strings and null.
	if (!value.is_number_integer()) {
		throw std::invalid_argument(std::string(name) + " must be an integer");
	}

	const auto out_of_range = [&] {
		return std::invalid_argument(std::string(name) + " must be " +
		                             std::to_string(min_value) + ".." +
		                             std::to_string(max_value));
	};

	// Numbers above INT64_MAX are stored unsigned; get<int64_t>() would
	// wrap them to negative values and could land inside the range.
	if (value.is_number_unsigned() &&
	    value.get<uint64_t>() >
	            static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
		throw out_of_range();
	}

	const auto v = value.get<int64_t>();
	if (v < min_value || v > max_value) {
		throw out_of_range();
	}
	return v;
}

// Any integer type whose whole range fits in int64_t.
template <typename T>
concept JsonIntTarget = std::integral<T> && !std::same_as<T, bool> &&
                        (std::signed_integral<T> || sizeof(T) < sizeof(int64_t));

template <JsonIntTarget T>
T RequireJsonInt(const nlohmann::json& j, const std::string_view key,
                 const int64_t min_value = std::numeric_limits<T>::min(),
                 const int64_t max_value = std::numeric_limits<T>::max())
{
	const auto it = j.find(key);
	if (!j.is_object() || it == j.end()) {
		throw std::invalid_argument(std::string(key) + " must be an integer");
	}
	return static_cast<T>(JsonIntInRange(*it, key, min_value, max_value));
}

template <JsonIntTarget T>
T OptionalJsonInt(const nlohmann::json& j, const std::string_view key,
                  const T fallback,
                  const int64_t min_value = std::numeric_limits<T>::min(),
                  const int64_t max_value = std::numeric_limits<T>::max())
{
	return j.is_object() && j.contains(key)
	             ? RequireJsonInt<T>(j, key, min_value, max_value)
	             : fallback;
}

// Largest unsigned value a field of 1, 2 or 4 bytes can hold.
constexpr int64_t MaxValueForWidth(const int width_bytes)
{
	return (int64_t{1} << (8 * width_bytes)) - 1;
}

// A value destined for a memory cell, port or register of `width_bytes`.
// One that does not fit is rejected, not cut down to its low bytes: the
// caller would be told a value was written or searched for that never
// was.
inline uint32_t RequireJsonValueOfWidth(const nlohmann::json& j,
                                        const std::string_view key,
                                        const int width_bytes)
{
	return RequireJsonInt<uint32_t>(j, key, 0, MaxValueForWidth(width_bytes));
}

inline std::string RequireJsonString(const nlohmann::json& j,
                                     const std::string_view key)
{
	const auto it = j.find(key);
	if (!j.is_object() || it == j.end() || !it->is_string()) {
		throw std::invalid_argument(std::string(key) + " must be a string");
	}
	return it->get<std::string>();
}

// The base64 library reports bad input with std::runtime_error, which the
// route layer treats as an internal error (500). Bad input is the
// client's mistake.
inline std::string DecodeBase64Field(const std::string_view encoded,
                                     const std::string_view name)
{
	try {
		return base64::from_base64(encoded);
	} catch (const std::runtime_error&) {
		throw std::invalid_argument(std::string(name) + " is not valid base64");
	}
}

} // namespace Webserver

#endif // DOSBOX_WEBSERVER_JSON_INT_H
