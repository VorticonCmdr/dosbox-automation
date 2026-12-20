// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_WEBSERVER_INSTANCE_FILES_H
#define DOSBOX_WEBSERVER_INSTANCE_FILES_H

#include <filesystem>
#include <optional>
#include <string>

#include "http/http.h"

namespace Webserver {

// Writes token to dir/api_token, readable by the owner only. Goes
// through a temp file and a rename so a reader never sees a partial
// token. Returns the file's path, or nullopt if any step failed (the
// reason is logged).
std::optional<std::filesystem::path> WriteTokenFile(const std::filesystem::path& dir,
                                                    const std::string& token);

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
