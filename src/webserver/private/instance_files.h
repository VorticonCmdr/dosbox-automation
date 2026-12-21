// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_WEBSERVER_INSTANCE_FILES_H
#define DOSBOX_WEBSERVER_INSTANCE_FILES_H

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "http/http.h"

namespace Webserver {

// Creates path and writes contents to it. The file is readable by its
// owner only from the moment it exists (POSIX mode 0600; on Windows it
// takes the directory's ACL). Fails if anything is already at path, a
// dangling symlink included, and never writes through a symlink.
// Exposed for testing.
bool WriteNewOwnerOnlyFile(const std::filesystem::path& path,
                           const std::string& contents);

// Writes token to dir/api_token, readable by the owner only. Goes
// through a uniquely named temp file and a rename so a reader never
// sees a partial token and two instances starting together do not
// write the same temp file. Returns the file's path, or nullopt if any
// step failed (the reason is logged).
std::optional<std::filesystem::path> WriteTokenFile(const std::filesystem::path& dir,
                                                    const std::string& token);

// True for the name WriteTokenFile gives its temp file:
// api_token.<pid>.<nonce>.tmp, both parts decimal. Exposed for testing.
bool IsTokenTempFileName(std::string_view name);

// A temp file exists for the instant between its creation and the
// rename. One that is still around was left by an instance that died in
// between, and it holds a whole token.
inline constexpr auto StaleTokenTempAge = std::chrono::seconds(60);

// Removes the temp files earlier instances left in dir: entries directly
// in it that have a temp file name, are regular files (a symlink of
// that name is left alone, as is its target), belong to this user and
// were last written at least min_age ago, so that another instance's
// write in progress is not touched. Returns how many it removed.
int RemoveStaleTokenTempFiles(const std::filesystem::path& dir,
                              std::chrono::seconds min_age = StaleTokenTempAge);

// Every instance that shares a config dir writes the same api_token
// path, so by the time this one exits the file may hold a later
// instance's token. Removing it then would strand that instance with
// no token on disk. Removes the file only while it still holds token;
// returns whether it did.
bool RemoveTokenFileIfOwned(const std::filesystem::path& path,
                            const std::string& token);

// True when serving static_dir over HTTP would also serve token_dir: they
// are the same directory, or token_dir sits somewhere below static_dir.
// The resource lookup falls back to the config directory when no bundled
// webserver folder is found, and that is where the token file lives.
// Paths that cannot be resolved count as overlapping.
bool StaticDirExposesTokenDir(const std::filesystem::path& static_dir,
                              const std::filesystem::path& token_dir);

// True when url_path names a file that sits directly in bundled_dir,
// with "/" standing for index.html the way httplib maps it. The
// pre-routing handler only waives the token for a documentation path
// when this holds, so a page of the same name in the config directory
// can never be what an unauthenticated request gets.
bool IsBundledDocFile(const std::filesystem::path& bundled_dir,
                      const std::string& url_path);

// Socket options for the API listener. httplib's default sets
// SO_REUSEPORT, which lets a second process bind a port another one is
// already listening on; connections then go to either process, each
// with its own token. This keeps SO_REUSEADDR on POSIX (a restart can
// rebind while old connections sit in TIME_WAIT, but a live listener
// still blocks the bind) and sets SO_EXCLUSIVEADDRUSE on Windows, where
// SO_REUSEADDR would allow taking over a live port.
void ExclusiveListenSocketOptions(socket_t sock);

} // namespace Webserver

#endif // DOSBOX_WEBSERVER_INSTANCE_FILES_H
