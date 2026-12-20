// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "private/io_port.h"
#include "private/json_int.h"
#include "webserver.h"

#include "hardware/port.h"

#include "json/json.h"

using json = nlohmann::json;
using httplib::Request, httplib::Response;

namespace Webserver {

void ValidatePortRequest(const uint32_t port, const int width)
{
	if (port > 0xFFFF) {
		throw std::invalid_argument("port must be 0x0000..0xFFFF");
	}
	if (width != 1 && width != 2) {
		throw std::invalid_argument("width must be 1 (byte) or 2 (word)");
	}
}

void PortReadCommand::Execute()
{
	if (width == 2) {
		value = IO_ReadWordUntrapped(static_cast<io_port_t>(port));
	} else {
		value = IO_ReadByteUntrapped(static_cast<io_port_t>(port));
	}
}

void PortReadCommand::Get(const Request& req, Response& res)
{
	// num_param requires full-string parses (no silently-ignored
	// trailing garbage like std::stoul's "123abc" -> 123) and matches
	// how every other route in this module parses query parameters.
	const uint32_t port = num_param<uint32_t>(req, Source::Param, "port");
	const int width = req.has_param("width")
	                        ? num_param<int>(req, Source::Param, "width")
	                        : 1;

	ValidatePortRequest(port, width);

	PortReadCommand cmd(port, width);
	cmd.WaitForCompletion();
	if (!cmd.error.empty()) {
		throw std::runtime_error(cmd.error);
	}

	json j;
	j["port"]  = port;
	j["width"] = width;
	j["value"] = cmd.Value();
	send_json(res, j);
}

void PortWriteCommand::Execute()
{
	if (width == 2) {
		IO_WriteWordUntrapped(static_cast<io_port_t>(port), static_cast<uint16_t>(value));
	} else {
		IO_WriteByteUntrapped(static_cast<io_port_t>(port), static_cast<uint8_t>(value));
	}
}

void PortWriteCommand::Put(const Request& req, Response& res)
{
	auto j = json::parse(req.body);

	RequireJsonObject(j);

	const auto port  = RequireJsonInt<uint32_t>(j, "port");
	const auto width = OptionalJsonInt<int>(j, "width", 1);

	ValidatePortRequest(port, width);

	const auto val = RequireJsonValueOfWidth(j, "value", width);

	PortWriteCommand cmd(port, width, val);
	cmd.WaitForCompletion();
	if (!cmd.error.empty()) {
		throw std::runtime_error(cmd.error);
	}

	json result;
	result["status"] = "ok";
	result["port"]   = port;
	result["width"]  = width;
	result["value"]  = val;
	send_json(res, result);
}

} // namespace Webserver
