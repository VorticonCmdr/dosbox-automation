// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "private/instance_files.h"

#include "private/auth.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <random>
#include <string_view>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#if defined(WIN32)
#include <io.h>
#include <process.h>
#include <share.h>
#else
#include <unistd.h>
#endif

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

// The descriptor calls differ only in spelling between the two
// platforms, so the rest of the file goes through these.
#if defined(WIN32)
int OpenNewOwnerOnlyFile(const std::filesystem::path& path)
{
	// No ACL is set here. The file gets the one it inherits from its
	// directory, and the config directory sits in the user's profile,
	// which other regular accounts cannot read. Building an explicit
	// owner-only DACL would only matter for a config directory that
	// was moved somewhere shared. _O_EXCL refuses an existing name,
	// a reparse point included.
	int fd = -1;
	if (_wsopen_s(&fd,
	              path.c_str(),
	              _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
	              _SH_DENYRW,
	              _S_IREAD | _S_IWRITE) != 0) {
		return -1;
	}
	return fd;
}

int64_t WriteSome(const int fd, const char* data, const size_t len)
{
	constexpr size_t MaxChunkBytes = 1 << 20;
	return _write(fd,
	              data,
	              static_cast<unsigned int>(std::min(len, MaxChunkBytes)));
}

void CloseDescriptor(const int fd)
{
	_close(fd);
}

int64_t ProcessId()
{
	return _getpid();
}
#else
int OpenNewOwnerOnlyFile(const std::filesystem::path& path)
{
	// O_EXCL fails on any existing name and never follows a symlink in
	// the last component; O_NOFOLLOW says the same thing for systems
	// that are lax about the former. The mode applies from creation
	// on, so there is no moment at which the umask default is visible.
	return ::open(path.c_str(),
	              O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
	              S_IRUSR | S_IWUSR);
}

int64_t WriteSome(const int fd, const char* data, const size_t len)
{
	return ::write(fd, data, len);
}

void CloseDescriptor(const int fd)
{
	::close(fd);
}

int64_t ProcessId()
{
	return getpid();
}
#endif

class Descriptor {
public:
	explicit Descriptor(const int fd) : fd(fd) {}
	~Descriptor()
	{
		if (fd >= 0) {
			CloseDescriptor(fd);
		}
	}
	Descriptor(const Descriptor&)            = delete;
	Descriptor& operator=(const Descriptor&) = delete;

	bool IsOpen() const
	{
		return fd >= 0;
	}

	bool WriteAll(const std::string& contents) const
	{
		size_t done = 0;
		while (done < contents.size()) {
			const auto written = WriteSome(fd,
			                               contents.data() + done,
			                               contents.size() - done);
			if (written < 0 && errno == EINTR) {
				continue;
			}
			if (written <= 0) {
				return false;
			}
			done += static_cast<size_t>(written);
		}
		return true;
	}

private:
	int fd = -1;
};

// Unpredictable so nobody can occupy the name ahead of us, and with the
// pid in it so two instances that start together cannot pick the same
// one even where std::random_device is weak (it has been deterministic
// on some MinGW toolchains).
std::filesystem::path TempTokenPath(const std::filesystem::path& dir)
{
	std::random_device rd;
	const auto nonce = (static_cast<uint64_t>(rd()) << 32) | rd();
	return dir / (std::string(TokenFileName) + "." + std::to_string(ProcessId()) +
	              "." + std::to_string(nonce) + ".tmp");
}

#if defined(WIN32)
// No owner check: the file takes its directory's ACL (see
// OpenNewOwnerOnlyFile), there is no cheap owner id to compare.
bool IsOwnRegularFile(const std::filesystem::path& path)
{
	std::error_code ec;
	return std::filesystem::is_regular_file(
	               std::filesystem::symlink_status(path, ec)) &&
	       !ec;
}
#else
bool IsOwnRegularFile(const std::filesystem::path& path)
{
	struct stat info = {};
	return ::lstat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
	       info.st_uid == ::geteuid();
}
#endif

bool IsDecimalNumber(const std::string_view text)
{
	// A pid or a 64 bit nonce, see TempTokenPath
	constexpr size_t MaxDigits = 20;
	return !text.empty() && text.size() <= MaxDigits &&
	       std::all_of(text.begin(), text.end(), [](const char c) {
		       return c >= '0' && c <= '9';
	       });
}

} // namespace

bool IsTokenTempFileName(const std::string_view name)
{
	const auto prefix                 = std::string(TokenFileName) + ".";
	constexpr std::string_view Suffix = ".tmp";
	if (name.size() <= prefix.size() + Suffix.size() ||
	    !name.starts_with(prefix) || !name.ends_with(Suffix)) {
		return false;
	}
	const auto middle = name.substr(prefix.size(),
	                                name.size() - prefix.size() - Suffix.size());
	const auto dot = middle.find('.');
	return dot != std::string_view::npos &&
	       IsDecimalNumber(middle.substr(0, dot)) &&
	       IsDecimalNumber(middle.substr(dot + 1));
}

int RemoveStaleTokenTempFiles(const std::filesystem::path& dir,
                              const std::chrono::seconds min_age)
{
	namespace fs = std::filesystem;

	// Collected first, removing entries while iterating over the
	// directory is not portable.
	std::vector<fs::path> stale = {};
	std::error_code ec;
	for (fs::directory_iterator it(dir, ec), end; !ec && it != end;
	     it.increment(ec)) {
		const auto& path = it->path();
		if (!IsTokenTempFileName(path.filename().string()) ||
		    !IsOwnRegularFile(path)) {
			continue;
		}
		std::error_code time_ec;
		const auto modified = fs::last_write_time(path, time_ec);
		if (time_ec || fs::file_time_type::clock::now() - modified < min_age) {
			continue;
		}
		stale.push_back(path);
	}

	int num_removed = 0;
	for (const auto& path : stale) {
		std::error_code remove_ec;
		if (fs::remove(path, remove_ec) && !remove_ec) {
			++num_removed;
		}
	}
	return num_removed;
}

bool WriteNewOwnerOnlyFile(const std::filesystem::path& path,
                           const std::string& contents)
{
	bool is_written = false;
	{
		const Descriptor file(OpenNewOwnerOnlyFile(path));
		if (!file.IsOpen()) {
			return false;
		}
		is_written = file.WriteAll(contents);
	}
	if (!is_written) {
		// Ours to remove: the exclusive create succeeded
		std::error_code ec;
		std::filesystem::remove(path, ec);
	}
	return is_written;
}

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

	const auto path = dir / TokenFileName;

	// A taken name means someone else's file; move on to another
	// rather than touch it.
	constexpr int MaxAttempts = 4;
	fs::path tmp              = {};
	bool is_written           = false;
	for (int attempt = 0; attempt < MaxAttempts && !is_written; ++attempt) {
		tmp        = TempTokenPath(dir);
		is_written = WriteNewOwnerOnlyFile(tmp, token);
	}
	if (!is_written) {
		LOG_WARNING("WEBSERVER: Cannot write token file in '%s'",
		            dir.string().c_str());
		return std::nullopt;
	}

	// Replaces whatever is at path, a symlink included, without
	// following it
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

bool IsBundledDocFile(const std::filesystem::path& bundled_dir,
                      const std::string& url_path)
{
	if (bundled_dir.empty() || url_path.empty() || url_path.front() != '/') {
		return false;
	}
	// httplib serves index.html for a path that ends in a slash
	const auto name = url_path == "/" ? std::string("index.html")
	                                  : url_path.substr(1);
	if (name.find_first_of("/\\") != std::string::npos ||
	    name.find('\0') != std::string::npos || name == "." || name == "..") {
		return false;
	}
	std::error_code ec;
	return std::filesystem::is_regular_file(bundled_dir / name, ec) && !ec;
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
