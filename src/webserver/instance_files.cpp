// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "private/instance_files.h"

#include "private/auth.h"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <system_error>

#include "misc/logging.h"
#include "utils/checks.h"

CHECK_NARROWING();

namespace Webserver {

namespace {

constexpr auto TokenFileName = "api_token";

// Far above the 64 hex chars a token has; a bigger file can't hold this
// instance's token, so there's no reason to read more of it.
constexpr size_t MaxTokenFileBytes = 256;

struct FileCloser {
	void operator()(std::FILE* f) const
	{
		std::fclose(f);
	}
};

using FilePtr = std::unique_ptr<std::FILE, FileCloser>;

std::optional<std::string> ReadSmallFile(const std::filesystem::path& path)
{
	const FilePtr f(std::fopen(path.string().c_str(), "rb"));
	if (!f) {
		return std::nullopt;
	}
	std::string contents(MaxTokenFileBytes + 1, '\0');
	const auto bytes_read = std::fread(contents.data(), 1, contents.size(), f.get());
	if (std::ferror(f.get())) {
		return std::nullopt;
	}
	contents.resize(bytes_read);
	return contents;
}

bool WriteWholeFile(const std::filesystem::path& path, const std::string& contents)
{
	const FilePtr f(std::fopen(path.string().c_str(), "wb"));
	if (!f) {
		return false;
	}
	const auto written = std::fwrite(contents.data(), 1, contents.size(), f.get());
	return written == contents.size() && std::fflush(f.get()) == 0;
}

} // namespace

std::optional<std::filesystem::path> WriteTokenFile(const std::filesystem::path& dir,
                                                    const std::string& token)
{
	namespace fs = std::filesystem;

	std::error_code ec;
	fs::create_directories(dir, ec);
	if (ec) {
		LOG_WARNING("WEBSERVER: Cannot create token dir '%s': %s",
		            dir.string().c_str(),
		            ec.message().c_str());
		return std::nullopt;
	}

	const auto tmp  = dir / "api_token.tmp";
	const auto path = dir / TokenFileName;

	if (!WriteWholeFile(tmp, token)) {
		LOG_WARNING("WEBSERVER: Cannot write token file '%s'",
		            tmp.string().c_str());
		fs::remove(tmp, ec);
		return std::nullopt;
	}

#if !defined(WIN32)
	fs::permissions(tmp, fs::perms::owner_read | fs::perms::owner_write, ec);
	if (ec) {
		LOG_WARNING("WEBSERVER: Cannot set permissions on '%s'",
		            tmp.string().c_str());
		fs::remove(tmp, ec);
		return std::nullopt;
	}
#endif

	fs::rename(tmp, path, ec);
	if (ec) {
		LOG_WARNING("WEBSERVER: Cannot rename token file: %s",
		            ec.message().c_str());
		fs::remove(tmp, ec);
		return std::nullopt;
	}
	return path;
}

bool RemoveTokenFileIfOwned(const std::filesystem::path& path, const std::string& token)
{
	if (path.empty() || token.empty()) {
		return false;
	}
	const auto contents = ReadSmallFile(path);
	if (!contents || !ConstantTimeEquals(*contents, token)) {
		return false;
	}
	std::error_code ec;
	return std::filesystem::remove(path, ec) && !ec;
}

bool StaticDirExposesTokenDir(const std::filesystem::path& static_dir,
                              const std::filesystem::path& token_dir)
{
	std::error_code ec;
	auto served = std::filesystem::weakly_canonical(static_dir, ec);
	if (ec) {
		return true;
	}
	// "dir/" normalizes with an empty last element that no component of
	// the other path would match.
	if (!served.has_filename()) {
		served = served.parent_path();
	}
	const auto guarded = std::filesystem::weakly_canonical(token_dir, ec);
	if (ec) {
		return true;
	}
	return std::mismatch(served.begin(), served.end(), guarded.begin(), guarded.end())
	               .first == served.end();
}

void ExclusiveListenSocketOptions(socket_t sock)
{
#if defined(WIN32)
	httplib::set_socket_opt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
	httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
}

} // namespace Webserver
