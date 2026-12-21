// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_WEBSERVER_DRIVE_H
#define DOSBOX_WEBSERVER_DRIVE_H

#include "bridge.h"
#include "libs/http/http.h"

#include "dos/dos_system.h"
#include "dos/programs/mount_policy.h"
#include "misc/cross.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class DOS_Drive;

namespace Webserver {

// Stable, wire-format identifier for a MountPolicy::DenyReason - never
// the raw enum, never a localized MSG_Get() string. DenyReason::None
// means "allowed" and never reaches a caller as an error; mapped to
// "none" anyway so the switch stays exhaustive.
std::string_view DriveDenyReasonCode(DenyReason reason);

enum class DriveInstallResult {
	Ok,
	// The letter holds the internal drive with the built-in commands.
	VirtualDrive,
	// The drive already on the letter would not unmount, e.g. MSCDEX
	// only gives up the first or last of several CD-ROM letters.
	UnmountRefused,
	// The image file did not yield a usable FAT drive.
	ImageRejected,
	// A hard disk image whose CHS geometry cannot be worked out, the
	// same images IMGMOUNT refuses without an explicit geometry.
	UnknownGeometry,
	// The guest has paging on and part of its first megabyte is not
	// mapped. Mounting updates DOS tables there, which would raise a
	// page fault in the guest.
	LowMemoryUnmapped,
};

// The drive letter in a request's "drive" field: exactly one letter, in
// either case, optionally followed by a single colon. Returned in upper
// case. Anything else is nullopt, so "CDROM" is not taken for C.
//
// Exposed for testing.
std::optional<char> ParseDriveLetter(std::string_view text);

// Whether a path from a request lies under one of `roots`, which are
// canonical. It has to pass twice: as written (made absolute and with
// "." and ".." folded, nothing looked up on disk), and again with every
// symlink in its existing part resolved. A path that fails the first
// test is never looked up, and one that does not exist is judged by
// where it would be, so the answer for anything outside the roots is
// the same whether or not it exists. Callers report that answer before
// any other detail about the path.
//
// Exposed for testing.
bool IsInsideAllowedRoots(const std::string& raw_path,
                          const std::vector<std::filesystem::path>& roots);

// Longest base directory, trailing separator included, a directory mount
// takes. localDrive keeps the base in a CROSS_LEN buffer and builds each
// host file name in another one, base plus the DOS path, with
// safe_strcat, which cuts off what does not fit without a word. A base
// that fills the buffer would mount, and then every file under it would
// resolve to the base or to a shortened name: some other file than the
// one the guest asked for. The headroom is a full DOS path
// (DOS_PATHLENGTH), so every 8.3 path below the base fits. Host names
// longer than their 8.3 form can still run past it in a deep tree; that
// limit is localDrive's own and applies to MOUNT as well.
inline constexpr size_t MaxLocalDrivePathBytes = CROSS_LEN - 1 - DOS_PATHLENGTH;

// Whether a directory mount can take this base directory, see
// MaxLocalDrivePathBytes.
//
// Exposed for testing.
bool FitsLocalDrivePath(std::string_view host_path);

// True for CD-ROM images: .iso, .cue, .mds and .ccd files, and any file with
// an ISO 9660 volume descriptor but no FAT boot signature. A .bin file is one
// unless it has a FAT boot signature. The mount policy lets these through as
// disk images, but only a FAT drive can be swapped in.
//
// Exposed for testing.
bool IsCdRomImage(const std::filesystem::path& image_path);

// Puts new_drive on a drive letter (0 = A:). Emulation thread only. An
// occupied letter is released first, the way MOUNT -u does it: MSCDEX and
// IDE registration, DriveManager's disk list and the BIOS disk slot all go
// with the old drive. On any result other than Ok nothing has changed.
//
// As with MOUNT -u, guest file handles still open on the old drive are not
// closed, and the default drive is left alone since the letter stays valid.
// The new drive starts in its root directory.
//
// Exposed for testing.
DriveInstallResult InstallDrive(int drive_index,
                                const std::shared_ptr<DOS_Drive>& new_drive);

// Opens image_path as a read-only FAT drive and installs it with
// InstallDrive(), then does IMGMOUNT's BIOS bookkeeping (INT 13h disk slot,
// disk parameter table). The drive is built before the old one is released,
// so a bad image leaves the letter untouched. Hard disk images get the CHS
// geometry IMGMOUNT would detect for them.
//
// Exposed for testing.
DriveInstallResult InstallFatImage(int drive_index,
                                   const std::string& image_path, bool is_floppy);

class DriveSwapCommand : public Command {
public:
	DriveSwapCommand(char drive_letter, std::string image_path);
	void Execute() override;
	static void Post(const httplib::Request& req, httplib::Response& res);

private:
	char drive_letter      = 'A';
	std::string image_path = {};

	// Set by Execute() on failure, alongside Command::error's
	// human-readable message, so Post() can report a stable
	// error_code and the right HTTP status instead of the single
	// generic 400 every failure used to collapse into.
	bool locked                       = false;
	DenyReason deny_reason            = DenyReason::None;
	bool file_not_found               = false;
	bool invalid_drive                = false;
	bool unsupported_image            = false;
	DriveInstallResult install_result = DriveInstallResult::Ok;
};

// POST /api/v1/drive/mount - mount a host directory as a drive letter, the
// REST equivalent of the guest's own MOUNT command (directory form only;
// image files stay on DriveSwapCommand/IMGMOUNT). Unlike MOUNT, which
// refuses an occupied letter, this unmounts whatever is there and mounts
// over it. See InstallDrive().
class DriveMountCommand : public Command {
public:
	DriveMountCommand(char drive_letter, std::string host_path,
	                  bool readonly, std::string label);
	void Execute() override;
	static void Post(const httplib::Request& req, httplib::Response& res);

private:
	char drive_letter     = 'A';
	std::string host_path = {};
	bool readonly         = false;
	std::string label     = {};

	// Set by Execute() on failure, alongside Command::error's
	// human-readable message, mirroring DriveSwapCommand's split between
	// a stable error_code and the message meant for a human.
	bool locked                       = false;
	DenyReason deny_reason            = DenyReason::None;
	bool invalid_drive                = false;
	bool not_a_directory              = false;
	bool path_too_long                = false;
	DriveInstallResult install_result = DriveInstallResult::Ok;
};

// Non-recursive per-root cap for GET /mount/images - a backstop
// against a misconfigured root pointing at a directory with tens of
// thousands of files, not a realistic expectation for a game/image
// collection. Surfaced to callers via capabilities.cpp's
// drive.limits.max_images_per_root, the same number this enforces.
constexpr size_t MaxImagesPerRoot = 500;

// ScanImageRoot's default multiplier from `cap` to the raw
// directory-entry scan bound (see its own doc comment): only entries
// that already qualify as a countable image count against `cap`
// itself, so this second, larger bound exists to stop a root full of
// non-qualifying entries (subdirectories, broken symlinks) from being
// walked without limit just to discover most of them don't count.
constexpr size_t DefaultMaxScannedEntriesMultiplier = 20;

struct DriveEntry {
	char letter      = 'A';
	bool mounted     = false;
	std::string type = {};
	std::string info = {};
	bool read_only   = false;
	bool removable   = false;
};

// GET /api/v1/drive - walks the live Drives[] array, which is
// emulation-thread-owned state, so this needs the Bridge like
// everything else that reads it.
class DriveListCommand : public Command {
public:
	void Execute() override;
	static void Get(const httplib::Request& req, httplib::Response& res);

	std::vector<DriveEntry> drives = {};
};

struct ImageEntry {
	std::string path   = {};
	int64_t size_bytes = 0;
};

struct ImageRootScan {
	std::vector<ImageEntry> images = {};
	bool truncated                 = false;
};

// One already-canonical root's worth of GET /mount/images: real
// filesystem I/O, so only ever called from the web thread (GetImages),
// never from a Bridge Command. `cap` bounds accepted images, same as
// before; `max_entries_scanned` (0 means cap *
// DefaultMaxScannedEntriesMultiplier) separately bounds the raw
// directory entries examined regardless of whether they qualify, so a
// root stuffed with subdirectories or broken symlinks can't be walked
// without limit before `cap` itself would ever engage. Exposed
// (including the second parameter) for testing.
ImageRootScan ScanImageRoot(const std::filesystem::path& root, size_t cap,
                            size_t max_entries_scanned = 0);

// Non-recursive cap for GET /mount/directories - a backstop against a
// directory with an unreasonable number of subdirectories, mirroring
// MaxImagesPerRoot's role for /mount/images. Surfaced to callers via
// capabilities.cpp's drive.limits.max_directory_entries.
constexpr size_t MaxDirEntriesPerListing = 500;

struct DirEntryInfo {
	std::string name = {};
	std::string path = {};
};

struct DirListing {
	std::vector<DirEntryInfo> entries = {};
	bool truncated                    = false;
};

// Lists the immediate, non-symlink subdirectories of `path` - the
// caller (MountHandlers::GetDirectories) has already confirmed `path`
// itself lies under one of the configured allowed_bases
// (IsInsideAllowedRoots), so nothing
// here needs to re-derive that; a directory entry yielded by iterating
// `path` is inherently a physical child of it once symlinks are
// excluded. Mirrors ScanImageRoot's walk otherwise: the same
// error_code-based iteration (an unreadable directory mid-scan
// degrades to "here's what was found" rather than an uncaught
// exception) and the same two-tier cap (entries actually returned vs.
// raw entries examined, so a directory full of files - which never
// qualify - can't be walked without limit). Exposed (including the
// second parameter) for testing.
DirListing ScanDirectory(const std::filesystem::path& path, size_t cap,
                         size_t max_entries_scanned = 0);

// GET/POST /mount/lock, GET /mount/policy, GET /mount/images. None of
// these touch emulation-thread state - MountPolicy's own config is
// read-only after startup and Lock()/IsLocked() are a plain atomic -
// so none of them cross the Bridge; GetImages does real filesystem
// I/O, which must never sit inside a Bridge Command regardless of
// whether the state it reads happens to be Bridge-free too.
struct MountHandlers {
	static void GetLock(const httplib::Request& req, httplib::Response& res);
	static void PostLock(const httplib::Request& req, httplib::Response& res);
	static void GetPolicy(const httplib::Request& req, httplib::Response& res);
	static void GetImages(const httplib::Request& req, httplib::Response& res);

	// GET /api/v1/mount/directories - directory browser backing the web
	// control panel's mount-path picker. Same real-filesystem-I/O
	// posture as GetImages: web thread only, never a Bridge Command.
	static void GetDirectories(const httplib::Request& req, httplib::Response& res);
};

} // namespace Webserver

#endif // DOSBOX_WEBSERVER_DRIVE_H
