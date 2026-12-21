// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "drive.h"
#include "bridge.h"
#include "guest_memory.h"
#include "webserver.h"

#include "config/setup.h"
#include "dos/dos.h"
#include "dos/drives.h"
#include "dos/programs/mount.h"
#include "dos/programs/mount_policy.h"
#include "hardware/memory.h"
#include "ints/bios.h"
#include "ints/bios_disk.h"
#include "misc/cross.h"
#include "misc/support.h"

#include "libs/json/json.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <span>
#include <sys/stat.h>
#include <system_error>

using json = nlohmann::json;
using httplib::Request, httplib::Response;

// Defined in ints/bios.cpp, which has no header entry for it; bios_disk.cpp
// declares it the same way.
void BIOS_SetEquipment(uint16_t equipment);

namespace Webserver {

std::string_view DriveDenyReasonCode(DenyReason reason)
{
	switch (reason) {
	case DenyReason::None: return "none";
	case DenyReason::DoesNotResolve: return "does_not_resolve";
	case DenyReason::NotRegularFile: return "not_regular_file";
	case DenyReason::NotADirectory: return "not_a_directory";
	case DenyReason::SymlinkComponent: return "symlink_component";
	case DenyReason::SystemPath: return "system_path";
	case DenyReason::OutsideWhitelist: return "outside_whitelist";
	case DenyReason::NotADiskImage: return "not_a_disk_image";
	}
	return "unknown";
}

namespace {

struct InstallFailure {
	httplib::StatusCode status  = httplib::StatusCode::Conflict_409;
	std::string_view error_code = {};
	std::string_view message    = {};
};

InstallFailure DescribeInstallFailure(const DriveInstallResult result)
{
	switch (result) {
	case DriveInstallResult::Ok: break;
	case DriveInstallResult::VirtualDrive:
		return {httplib::StatusCode::Conflict_409,
		        "virtual_drive",
		        "The internal virtual drive cannot be replaced"};
	case DriveInstallResult::UnmountRefused:
		return {httplib::StatusCode::Conflict_409,
		        "unmount_refused",
		        "The drive mounted on this letter could not be unmounted"};
	case DriveInstallResult::ImageRejected:
		return {httplib::StatusCode::InternalServerError_500,
		        "mount_failed",
		        "Failed to mount image"};
	case DriveInstallResult::UnknownGeometry:
		return {httplib::StatusCode::BadRequest_400,
		        "unknown_geometry",
		        "Cannot determine the disk geometry of this hard disk image"};
	case DriveInstallResult::LowMemoryUnmapped:
		return {httplib::StatusCode::Conflict_409,
		        GuestMemory::PageNotPresentCode,
		        "The guest has paging on and part of its first megabyte "
		        "is not mapped (page not present), so the DOS drive "
		        "tables cannot be updated right now"};
	}
	return {httplib::StatusCode::InternalServerError_500, "unknown", "Unknown error"};
}

// Decided by drive type rather than by letter, as MOUNT -u does through
// Virtual_Drive::UnMount(). Z: is only where the internal drive starts out.
bool IsVirtualDrive(const int drive_index)
{
	const auto& drive = Drives.at(drive_index);
	return drive && drive->GetType() == DosDriveType::Virtual;
}

// Reads `buffer.size()` bytes at `offset`; false on a short file or any
// I/O error.
bool ReadAt(FILE* file, const int64_t offset, const std::span<uint8_t> buffer)
{
	return cross_fseeko(file, offset, SEEK_SET) == 0 &&
	       fread(buffer.data(), sizeof(uint8_t), buffer.size(), file) ==
	               buffer.size();
}

bool HasIso9660Descriptor(FILE* file)
{
	// ECMA-119 section 8.1: the volume descriptors start at sector 16 and
	// carry the standard identifier "CD001" after a one-byte type.
	constexpr int64_t IdentifierOffset          = 16 * 2048 + 1;
	constexpr std::array<uint8_t, 5> Identifier = {'C', 'D', '0', '0', '1'};

	std::array<uint8_t, 5> buffer = {};
	return ReadAt(file, IdentifierOffset, buffer) && buffer == Identifier;
}

bool HasFatBootSignature(FILE* file)
{
	constexpr int64_t SignatureOffset = 510;

	std::array<uint8_t, 2> buffer = {};
	return ReadAt(file, SignatureOffset, buffer) && buffer[0] == 0x55 &&
	       buffer[1] == 0xaa;
}

struct FatGeometry {
	DriveInstallResult result  = DriveInstallResult::Ok;
	uint32_t sectors_per_track = 0;
	uint32_t heads             = 0;
	uint32_t cylinders         = 0;
};

// Zero geometry for floppies, which fatDrive sizes itself from the image
// size. Hard disk images get what IMGMOUNT would detect; the result is
// ImageRejected or UnknownGeometry when that fails.
FatGeometry FindFatGeometry(const std::string& image_path)
{
	// The size above which fatDrive takes an image for a hard disk and
	// uses the geometry it is given.
	constexpr auto LargestFloppyKb = 2880;

	std::error_code ec    = {};
	const auto size_bytes = std::filesystem::file_size(image_path, ec);
	if (ec) {
		return {DriveInstallResult::ImageRejected, 0, 0, 0};
	}
	if (size_bytes / 1024 <= LargestFloppyKb) {
		return {};
	}

	auto is_readonly = true;
	const auto probe = ProbeHddImageGeometry(image_path, is_readonly);
	switch (probe.status) {
	case HddGeometryStatus::Detected: break;
	case HddGeometryStatus::UnreadableImage:
		return {DriveInstallResult::ImageRejected, 0, 0, 0};
	case HddGeometryStatus::UnknownGeometry:
		return {DriveInstallResult::UnknownGeometry, 0, 0, 0};
	}
	if (probe.geometry.cylinders > std::numeric_limits<uint32_t>::max()) {
		return {DriveInstallResult::UnknownGeometry, 0, 0, 0};
	}
	return {DriveInstallResult::Ok,
	        static_cast<uint32_t>(probe.geometry.sectors_per_track),
	        static_cast<uint32_t>(probe.geometry.heads),
	        static_cast<uint32_t>(probe.geometry.cylinders)};
}

void SendInvalidDriveLetter(Response& res)
{
	res.status = httplib::StatusCode::BadRequest_400;
	json err;
	err["error"] =
	        "Invalid drive letter: 'drive' must be a single "
	        "letter A-Z";
	err["error_code"] = "invalid_drive_letter";
	err["retryable"]  = false;
	send_json(res, err);
}

// True when a symlink on the path leads nowhere, or part of the path
// cannot be examined. weakly_canonical() takes a dangling symlink for a
// name that does not exist yet and leaves it in place, so a link to a
// missing target outside the roots would pass for a missing entry inside
// them, and the answer would tell whether the target exists.
bool HasUnresolvableSymlink(const std::filesystem::path& absolute)
{
	using std::filesystem::file_type;

	std::filesystem::path prefix = {};
	for (const auto& component : absolute) {
		prefix /= component;

		std::error_code ec = {};
		const auto entry = std::filesystem::symlink_status(prefix, ec);
		if (entry.type() == file_type::not_found) {
			// Nothing past here exists, so nothing past here is a link
			return false;
		}
		if (entry.type() == file_type::none) {
			return true;
		}
		if (entry.type() == file_type::symlink &&
		    !std::filesystem::exists(std::filesystem::status(prefix, ec))) {
			return true;
		}
	}
	return false;
}

// The roots an API image mount may come from, as ValidateImagePath
// assembles them.
std::vector<std::filesystem::path> ImageRoots()
{
	auto roots = MountPolicy::AllowedImageRoots();
	if (const auto anchor = MountPolicy::ConfAnchor(); !anchor.empty()) {
		roots.push_back(anchor);
	}
	return roots;
}

} // namespace

std::optional<char> ParseDriveLetter(std::string_view text)
{
	if (text.size() == 2 && text[1] == ':') {
		text.remove_suffix(1);
	}
	if (text.size() != 1) {
		return std::nullopt;
	}
	const auto c = text[0];
	if (c >= 'a' && c <= 'z') {
		return static_cast<char>(c - 'a' + 'A');
	}
	if (c >= 'A' && c <= 'Z') {
		return c;
	}
	return std::nullopt;
}

bool IsInsideAllowedRoots(const std::string& raw_path,
                          const std::vector<std::filesystem::path>& roots)
{
	// The OS would stop reading at a NUL and look up a different path
	// than the one compared here.
	if (raw_path.empty() || raw_path.contains('\0')) {
		return false;
	}

	try {
		std::error_code ec  = {};
		const auto absolute = std::filesystem::absolute(
		        std::filesystem::path(raw_path), ec);
		if (ec) {
			return false;
		}
		if (!MountPolicy::IsUnderAnyRoot(absolute.lexically_normal(), roots)) {
			return false;
		}

		if (HasUnresolvableSymlink(absolute)) {
			return false;
		}
		// Catches a symlink below a root that leads out of it. Resolves
		// as much of the path as exists and folds the rest, so a
		// missing leaf behind such a link is still seen to be outside.
		const auto resolved = std::filesystem::weakly_canonical(absolute, ec);
		return !ec && MountPolicy::IsUnderAnyRoot(resolved, roots);
	} catch (const std::exception&) {
		// A path the platform cannot represent
		return false;
	}
}

bool FitsLocalDrivePath(const std::string_view host_path)
{
	return host_path.size() <= MaxLocalDrivePathBytes;
}

bool IsCdRomImage(const std::filesystem::path& image_path)
{
	auto extension = image_path.extension().string();
	std::ranges::transform(extension, extension.begin(), [](const unsigned char c) {
		return static_cast<char>(std::tolower(c));
	});
	constexpr std::array<std::string_view, 4> CdRomExtensions = {".iso",
	                                                             ".cue",
	                                                             ".mds",
	                                                             ".ccd"};
	if (std::ranges::find(CdRomExtensions, extension) != CdRomExtensions.end()) {
		return true;
	}

	// Raw CD dumps and plain FAT images both go by .bin. A raw dump keeps
	// its volume descriptor at an offset that depends on the sector
	// format, so for .bin the lack of a FAT boot signature decides.
	const auto is_bin = (extension == ".bin");

	const auto file = make_fopen(image_path.string().c_str(), "rb");
	if (!file) {
		return is_bin;
	}
	// Hybrid images carry both; those still mount as FAT.
	if (HasFatBootSignature(file.get())) {
		return false;
	}
	return is_bin || HasIso9660Descriptor(file.get());
}

DriveInstallResult InstallDrive(const int drive_index,
                                const std::shared_ptr<DOS_Drive>& new_drive)
{
	assert(drive_index >= 0 && drive_index < DOS_DRIVES);
	assert(new_drive);

	if (IsVirtualDrive(drive_index)) {
		return DriveInstallResult::VirtualDrive;
	}

	// Unmounting (MSCDEX) and the media ID table below reach into the
	// guest's first megabyte with the plain accessors.
	if (!GuestMemory::RealModeAreaMapped()) {
		return DriveInstallResult::LowMemoryUnmapped;
	}
	const GuestMemory::AccessScope low_memory(0, GuestMemory::RealModeAreaBytes);

	if (Drives.at(drive_index)) {
		// Return codes are those of DOS_Drive::UnMount(): 1 from the
		// virtual drive, 2 when MSCDEX keeps the drive.
		switch (DriveManager::UnmountDrive(drive_index)) {
		case 0: break;
		case 1: return DriveInstallResult::VirtualDrive;
		default: return DriveInstallResult::UnmountRefused;
		}

		// Otherwise INT 13h keeps serving the old image.
		if (drive_index < MAX_DISK_IMAGES) {
			imageDiskList.at(drive_index) = nullptr;
		}
	}

	DriveManager::RegisterFilesystemImage(drive_index, new_drive);
	Drives.at(drive_index) = new_drive;

	// Cannot fail: the table is in the area checked above.
	constexpr PhysPt MediaIdEntrySize       = 9;
	const std::array<uint8_t, 1> media_byte = {new_drive->GetMediaByte()};
	GuestMemory::Write(RealToPhysical(dos.tables.mediaid) +
	                           static_cast<PhysPt>(drive_index) * MediaIdEntrySize,
	                   media_byte);

	return DriveInstallResult::Ok;
}

DriveInstallResult InstallFatImage(const int drive_index,
                                   const std::string& image_path, const bool is_floppy)
{
	assert(drive_index >= 0 && drive_index < DOS_DRIVES);

	// Checked up front so a refused letter never gets as far as opening
	// the image.
	if (IsVirtualDrive(drive_index)) {
		return DriveInstallResult::VirtualDrive;
	}
	if (!GuestMemory::RealModeAreaMapped()) {
		return DriveInstallResult::LowMemoryUnmapped;
	}

	const auto geometry = FindFatGeometry(image_path);
	if (geometry.result != DriveInstallResult::Ok) {
		return geometry.result;
	}

	// Opening the image already touches the guest: imageDisk counts a
	// floppy image into the BIOS equipment word (incrementFDD), and the
	// first fatDrive ever made allocates its DTA from DOS memory, all
	// with the plain accessors. InstallDrive opens the same scope
	// again further down, they nest.
	const GuestMemory::AccessScope low_memory(0, GuestMemory::RealModeAreaBytes);

	// A drive that does not get installed must not stay counted. The
	// BIOS has no call to take a floppy out again, so the word is put
	// back as it was.
	const auto equipment_before = mem_readw(BIOS_CONFIGURATION);

	const auto new_drive = std::make_shared<fatDrive>(
	        image_path.c_str(),
	        512,
	        geometry.sectors_per_track,
	        geometry.heads,
	        geometry.cylinders,
	        is_floppy ? MediaId::Floppy1_44MB : MediaId::HardDisk,
	        true);

	const auto result = new_drive->created_successfully
	                          ? InstallDrive(drive_index, new_drive)
	                          : DriveInstallResult::ImageRejected;
	if (result != DriveInstallResult::Ok) {
		if (mem_readw(BIOS_CONFIGURATION) != equipment_before) {
			BIOS_SetEquipment(equipment_before);
		}
		return result;
	}

	// Same rule as IMGMOUNT: only floppies on A:/B: and hard disks on
	// C:/D: are reachable through INT 13h.
	const auto& disk          = new_drive->loadedDisk;
	const auto is_hard_disk   = disk && disk->hardDrive;
	const auto is_bios_floppy = (drive_index == 0 || drive_index == 1) &&
	                            !is_hard_disk;
	const auto is_bios_hdd    = (drive_index == 2 || drive_index == 3) &&
	                            is_hard_disk;
	if (is_bios_floppy || is_bios_hdd) {
		imageDiskList.at(drive_index) = disk;
		updateDPT();
	}

	return DriveInstallResult::Ok;
}

DriveSwapCommand::DriveSwapCommand(char drive_letter, std::string image_path)
        : drive_letter(drive_letter),
          image_path(std::move(image_path))
{}

void DriveSwapCommand::Execute()
{
	// Once mounts are locked, the configuration is frozen for everyone,
	// the guest commands (BOOT, IMGMOUNT, MOUNT) and the API alike. This
	// is the authoritative check, on the emulation thread where the swap
	// actually happens. The Post handler also checks early for a clean
	// error, but the latch can flip between that check and this one.
	if (MountPolicy::IsLocked()) {
		locked = true;
		error  = "mount is locked";
		LOG_WARNING("DRIVE-SWAP: Blocked - locked");
		return;
	}

	// Decided before the policy looks the path up, which reports what it
	// finds: whether a path exists, and what it is, is only told for
	// paths inside the roots.
	if (!IsInsideAllowedRoots(image_path, ImageRoots())) {
		deny_reason = DenyReason::OutsideWhitelist;
		error       = "Blocked by mount policy";
		LOG_WARNING("DRIVE-SWAP: Blocked - policy violation (%s)",
		            std::string(DriveDenyReasonCode(deny_reason)).c_str());
		return;
	}

	const auto verdict =
	        MountPolicy::ValidateImagePath(std::filesystem::path(image_path),
	                                       MountOrigin::Api,
	                                       MountPolicy::AllowedImageRoots(),
	                                       MountPolicy::ConfAnchor());
	if (!verdict.allowed) {
		deny_reason = verdict.reason;
		error       = "Blocked by mount policy";
		LOG_WARNING("DRIVE-SWAP: Blocked - policy violation (%s)",
		            std::string(DriveDenyReasonCode(deny_reason)).c_str());
		return;
	}

	// Use the canonical path from validation, not the raw request string.
	// Mounting the validated object, not re-resolving an untrusted path.
	const auto& resolved = verdict.resolved.string();

	struct stat st = {};
	if (stat(resolved.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
		file_not_found = true;
		error          = "File not found";
		return;
	}

	if (IsCdRomImage(verdict.resolved)) {
		unsupported_image = true;
		error = "CD-ROM images cannot be swapped in, only FAT floppy and hard disk images";
		LOG_WARNING("DRIVE-SWAP: Blocked - CD-ROM image");
		return;
	}

	const auto file_size_kb = static_cast<uint32_t>(st.st_size / 1024);
	bool is_floppy          = false;
	for (const auto& geom : BIOS_GetDiskGeometryList()) {
		if (geom.ksize == file_size_kb) {
			is_floppy = true;
			break;
		}
	}

	const auto drv_idx = static_cast<uint8_t>(
	        std::toupper(static_cast<unsigned char>(drive_letter)) - 'A');

	if (drv_idx >= DOS_DRIVES) {
		invalid_drive = true;
		error         = "Invalid drive letter";
		return;
	}

	install_result = InstallFatImage(drv_idx, resolved, is_floppy);
	if (install_result != DriveInstallResult::Ok) {
		error = DescribeInstallFailure(install_result).message;
		LOG_WARNING("DRIVE-SWAP: %s", error.c_str());
	}
}

void DriveSwapCommand::Post(const Request& req, Response& res)
{
	auto body = json::parse(req.body);

	if (!body.contains("drive") || !body.contains("image")) {
		res.status = httplib::StatusCode::BadRequest_400;
		json err;
		err["error"]      = "Missing 'drive' or 'image' field";
		err["error_code"] = "missing_field";
		err["retryable"]  = false;
		send_json(res, err);
		return;
	}

	const auto drive = ParseDriveLetter(body["drive"].get<std::string>());
	if (!drive) {
		SendInvalidDriveLetter(res);
		return;
	}

	if (MountPolicy::IsLocked()) {
		res.status = httplib::StatusCode::Forbidden_403;
		json err;
		err["error"]      = "mount is locked";
		err["error_code"] = "mount_locked";
		err["retryable"]  = false;
		send_json(res, err);
		return;
	}

	DriveSwapCommand cmd(*drive, body["image"].get<std::string>());
	cmd.WaitForCompletion(5000);

	if (!cmd.error.empty()) {
		json err;
		err["error"]     = cmd.error;
		err["retryable"] = false;
		// Structured error_code/retryable alongside the message,
		// matching the shape the centralized exception handler gives
		// every other route (webserver.cpp's send_error) - this path
		// can't reuse that helper directly (it's file-local there).
		if (cmd.locked) {
			res.status        = httplib::StatusCode::Forbidden_403;
			err["error_code"] = "mount_locked";
		} else if (cmd.deny_reason != DenyReason::None) {
			res.status        = httplib::StatusCode::BadRequest_400;
			err["error_code"] = std::string(
			        DriveDenyReasonCode(cmd.deny_reason));
		} else if (cmd.file_not_found) {
			res.status        = httplib::StatusCode::NotFound_404;
			err["error_code"] = "file_not_found";
		} else if (cmd.unsupported_image) {
			res.status        = httplib::StatusCode::BadRequest_400;
			err["error_code"] = "unsupported_image_type";
		} else if (cmd.invalid_drive) {
			res.status        = httplib::StatusCode::BadRequest_400;
			err["error_code"] = "invalid_drive_letter";
		} else if (cmd.install_result != DriveInstallResult::Ok) {
			const auto failure = DescribeInstallFailure(cmd.install_result);
			res.status        = failure.status;
			err["error_code"] = std::string(failure.error_code);
		} else {
			res.status        = httplib::StatusCode::BadRequest_400;
			err["error_code"] = "unknown";
		}
		send_json(res, err);
		return;
	}

	json result;
	result["status"] = "ok";
	result["drive"]  = std::string(1, *drive);
	send_json(res, result);
}

DriveMountCommand::DriveMountCommand(char drive_letter, std::string host_path,
                                     bool readonly, std::string label)
        : drive_letter(drive_letter),
          host_path(std::move(host_path)),
          readonly(readonly),
          label(std::move(label))
{}

void DriveMountCommand::Execute()
{
	// Same authoritative, emulation-thread check as DriveSwapCommand.
	if (MountPolicy::IsLocked()) {
		locked = true;
		error  = "mount is locked";
		LOG_WARNING("DRIVE-MOUNT: Blocked - locked");
		return;
	}

	// WhitelistEnforced unconditionally: this code path is only reachable
	// with the webserver running, so GetCurrentDirPolicy()'s own check for
	// that would always resolve the same way. No conf file is behind an
	// API-driven mount, so conf_anchor is empty - ValidateDirectoryMount
	// already treats that as "no conf-relative root", not as "allow
	// everything".
	// As in DriveSwapCommand: nothing is told about a path outside the
	// allowed bases beyond that it is outside.
	if (!IsInsideAllowedRoots(host_path, MountPolicy::AllowedBases())) {
		deny_reason = DenyReason::OutsideWhitelist;
		error       = "Blocked by mount policy";
		LOG_WARNING("DRIVE-MOUNT: Blocked - policy violation (%s)",
		            std::string(DriveDenyReasonCode(deny_reason)).c_str());
		return;
	}

	const auto verdict = MountPolicy::ValidateDirectoryMount(
	        std::filesystem::path(host_path),
	        /*conf_anchor=*/{},
	        MountPolicy::AllowedBases(),
	        DirMountPolicy::WhitelistEnforced);
	if (!verdict.allowed) {
		deny_reason = verdict.reason;
		error       = "Blocked by mount policy";
		LOG_WARNING("DRIVE-MOUNT: Blocked - policy violation (%s)",
		            std::string(DriveDenyReasonCode(deny_reason)).c_str());
		return;
	}

	// Use the canonical path from validation, not the raw request string.
	const auto& resolved = verdict.resolved;

	// ValidateDirectoryMount validates the path against policy but never
	// checks it is actually a directory - MOUNT.COM does that itself
	// before ever calling it. This is that check.
	std::error_code ec = {};
	if (!std::filesystem::is_directory(resolved, ec) || ec) {
		not_a_directory = true;
		error           = "Not a directory";
		return;
	}

	const auto drv_idx = static_cast<uint8_t>(
	        std::toupper(static_cast<unsigned char>(drive_letter)) - 'A');
	if (drv_idx >= DOS_DRIVES) {
		invalid_drive = true;
		error         = "Invalid drive letter";
		return;
	}

	auto final_path = resolved.string();
	if (!final_path.empty() && final_path.back() != CROSS_FILESPLIT) {
		final_path += CROSS_FILESPLIT;
	}
	if (!FitsLocalDrivePath(final_path)) {
		path_too_long = true;
		error = "Path is too long to mount: the resolved directory "
		        "can be at most " +
		        std::to_string(MaxLocalDrivePathBytes) + " bytes";
		return;
	}

	// The disk size and free space a bare `MOUNT <drive> <path>` reports,
	// and its media byte. localDrive hands these to the guest as they
	// are (INT 21h AH=36h), it does not look at the host filesystem:
	// zeros here would be a disk with no room on it. Read-only files
	// under `allow_write_protected_files` mirror MOUNT.COM's own
	// handling of that setting.
	const auto& geometry = DefaultLocalDriveGeometry;
	const auto section   = get_section("dosbox");
	auto new_drive       = std::make_shared<localDrive>(
	        final_path.c_str(),
	        geometry.bytes_sector,
	        geometry.sectors_cluster,
	        geometry.total_clusters,
	        geometry.free_clusters,
	        DefaultLocalDriveMediaId(drive_letter),
	        readonly,
	        section->GetBool("allow_write_protected_files"));

	// MOUNT.COM refuses an occupied letter (PROGRAM_MOUNT_ALREADY_MOUNTED).
	// API clients remount in one call instead, so InstallDrive unmounts
	// the old drive the way MOUNT -u would before putting this one in.
	// Like MOUNT -u it does not look at open files: a handle the guest
	// still has on the old drive keeps working on its host file (see
	// localFile in drive_local.cpp).
	install_result = InstallDrive(drv_idx, new_drive);
	if (install_result != DriveInstallResult::Ok) {
		error = DescribeInstallFailure(install_result).message;
		LOG_WARNING("DRIVE-MOUNT: %s", error.c_str());
		return;
	}

	// Matches MountLocal's own default when no label is given, and its
	// choice to lock the label at mount time (allowupdate=false) rather
	// than let a later on-disk label file silently override it.
	const auto effective_label =
	        label.empty() ? std::string(1,
	                                    static_cast<char>(std::toupper(
	                                            static_cast<unsigned char>(
	                                                    drive_letter)))) +
	                                "_DRIVE"
	                      : label;
	new_drive->dirCache.SetLabel(effective_label.c_str(), false, false);
}

void DriveMountCommand::Post(const Request& req, Response& res)
{
	auto body = json::parse(req.body);

	if (!body.contains("drive") || !body.contains("path")) {
		res.status = httplib::StatusCode::BadRequest_400;
		json err;
		err["error"]      = "Missing 'drive' or 'path' field";
		err["error_code"] = "missing_field";
		err["retryable"]  = false;
		send_json(res, err);
		return;
	}

	const auto drive = ParseDriveLetter(body["drive"].get<std::string>());
	if (!drive) {
		SendInvalidDriveLetter(res);
		return;
	}

	// Early, clean check before touching the Bridge, same as
	// DriveSwapCommand::Post. The authoritative check still happens in
	// Execute() on the emulation thread, since the latch can flip
	// between this check and that one.
	if (MountPolicy::IsLocked()) {
		res.status = httplib::StatusCode::Forbidden_403;
		json err;
		err["error"]      = "mount is locked";
		err["error_code"] = "mount_locked";
		err["retryable"]  = false;
		send_json(res, err);
		return;
	}

	const auto readonly = body.value("readonly", false);
	const auto label    = body.value("label", std::string{});

	DriveMountCommand cmd(*drive, body["path"].get<std::string>(), readonly, label);
	cmd.WaitForCompletion(5000);

	if (!cmd.error.empty()) {
		json err;
		err["error"]     = cmd.error;
		err["retryable"] = false;
		// Structured error_code/retryable alongside the message, same
		// shape as every other route (webserver.cpp's send_error).
		if (cmd.locked) {
			res.status        = httplib::StatusCode::Forbidden_403;
			err["error_code"] = "mount_locked";
		} else if (cmd.deny_reason != DenyReason::None) {
			res.status        = httplib::StatusCode::BadRequest_400;
			err["error_code"] = std::string(
			        DriveDenyReasonCode(cmd.deny_reason));
		} else if (cmd.not_a_directory) {
			res.status        = httplib::StatusCode::BadRequest_400;
			err["error_code"] = "not_a_directory";
		} else if (cmd.path_too_long) {
			res.status        = httplib::StatusCode::BadRequest_400;
			err["error_code"] = "path_too_long";
		} else if (cmd.invalid_drive) {
			res.status        = httplib::StatusCode::BadRequest_400;
			err["error_code"] = "invalid_drive_letter";
		} else if (cmd.install_result != DriveInstallResult::Ok) {
			const auto failure = DescribeInstallFailure(cmd.install_result);
			res.status        = failure.status;
			err["error_code"] = std::string(failure.error_code);
		} else {
			res.status        = httplib::StatusCode::BadRequest_400;
			err["error_code"] = "unknown";
		}
		send_json(res, err);
		return;
	}

	json result;
	result["status"] = "ok";
	result["drive"]  = std::string(1, *drive);
	send_json(res, result);
}

namespace {

std::string_view DriveTypeCode(DosDriveType type)
{
	switch (type) {
	case DosDriveType::Local: return "local";
	case DosDriveType::Cdrom: return "cdrom";
	case DosDriveType::Fat: return "fat";
	case DosDriveType::Iso: return "iso";
	case DosDriveType::Virtual: return "virtual";
	case DosDriveType::Unknown: return "unknown";
	}
	return "unknown";
}

} // namespace

void DriveListCommand::Execute()
{
	drives.clear();
	drives.reserve(DOS_DRIVES);
	for (uint8_t i = 0; i < DOS_DRIVES; ++i) {
		DriveEntry entry;
		entry.letter = static_cast<char>('A' + i);

		const auto& drive = Drives[i];
		if (!drive) {
			drives.push_back(entry);
			continue;
		}

		entry.mounted = true;
		entry.type    = std::string(DriveTypeCode(drive->GetType()));
		// GetInfo() on a local/FAT/ISO/CD-ROM drive is the mounted
		// host path - deliberate disclosure, not an accidental leak:
		// the operator configured this mount themselves, and this
		// whole surface already sits behind the bearer token on
		// loopback (same call the plan text for this route makes).
		entry.info      = drive->GetInfo();
		entry.read_only = drive->IsReadOnly();
		entry.removable = drive->IsRemovable();
		drives.push_back(entry);
	}
}

void DriveListCommand::Get(const Request&, Response& res)
{
	DriveListCommand cmd;
	cmd.WaitForCompletion();

	json list = json::array();
	for (const auto& d : cmd.drives) {
		json j;
		j["letter"]  = std::string(1, d.letter);
		j["mounted"] = d.mounted;
		if (d.mounted) {
			j["type"]      = d.type;
			j["info"]      = d.info;
			j["read_only"] = d.read_only;
			j["removable"] = d.removable;
		}
		list.push_back(j);
	}

	json j;
	j["drives"] = list;
	send_json(res, j);
}

ImageRootScan ScanImageRoot(const std::filesystem::path& root, size_t cap,
                            size_t max_entries_scanned)
{
	ImageRootScan result;

	std::error_code ec;
	auto it = std::filesystem::directory_iterator(root, ec);
	if (ec) {
		return result;
	}

	if (max_entries_scanned == 0) {
		max_entries_scanned = cap * DefaultMaxScannedEntriesMultiplier;
	}

	// Per-entry qualification only - never advances the iterator, never
	// touches max_entries_scanned. Kept separate from the walk below so
	// each of its early-outs reads as a plain "this entry doesn't
	// count" rather than needing to double as loop control.
	const auto consider = [&](const std::filesystem::directory_entry& entry) {
		// Skip symlinks outright rather than let is_regular_file()
		// follow them - same "any symlink component is hostile"
		// posture MountPolicy applies at mount time, just checked
		// here against the listing instead of the mount attempt.
		std::error_code symlink_ec;
		if (entry.is_symlink(symlink_ec) || symlink_ec) {
			return;
		}

		std::error_code regular_ec;
		if (!entry.is_regular_file(regular_ec) || regular_ec) {
			return;
		}

		// Re-validate independently of the directory walk itself,
		// with the same primitives ValidateImagePath uses at mount
		// time - this listing must never claim "available" for
		// something a subsequent drive/swap would then refuse.
		const auto canonical = MountPolicy::CanonicalizeExisting(
		        entry.path());
		if (!canonical || !MountPolicy::IsUnderAnyRoot(*canonical, {root})) {
			return;
		}

		std::error_code size_ec;
		const auto size = std::filesystem::file_size(*canonical, size_ec);
		if (size_ec) {
			return;
		}

		// Checked only once an entry is a confirmed, countable image,
		// not before - otherwise a root with exactly `cap` real
		// images and nothing else would be reported truncated when
		// nothing was actually left out.
		if (result.images.size() >= cap) {
			result.truncated = true;
			return;
		}

		ImageEntry image;
		image.path       = canonical->string();
		image.size_bytes = static_cast<int64_t>(size);
		result.images.push_back(std::move(image));
	};

	// A manual walk, not a range-based for: this needs the
	// error_code-returning increment() overload, not the throwing
	// operator++() a range-for desugars to - every other filesystem
	// call in this function already takes an error_code out-param for
	// exactly this reason (a root that goes unreadable mid-scan,
	// unmounted removable/network media, the directory deleted, a
	// permission change, degrades to "here's what was found before
	// that happened" rather than an uncaught exception surfacing as an
	// opaque 500). entries_scanned bounds raw entries examined
	// regardless of whether they qualify - a root full of
	// subdirectories or broken symlinks would otherwise be walked
	// without limit, since none of those ever reach `consider`'s own
	// `cap` check.
	const auto end         = std::filesystem::directory_iterator();
	size_t entries_scanned = 0;
	while (it != end) {
		if (entries_scanned >= max_entries_scanned) {
			result.truncated = true;
			break;
		}
		++entries_scanned;

		consider(*it);

		std::error_code inc_ec;
		it.increment(inc_ec);
		if (inc_ec) {
			result.truncated = true;
			break;
		}
	}

	return result;
}

void MountHandlers::GetLock(const Request&, Response& res)
{
	json j;
	j["locked"] = MountPolicy::IsLocked();
	send_json(res, j);
}

void MountHandlers::PostLock(const Request&, Response& res)
{
	MountPolicy::Lock();
	json j;
	j["status"] = "locked";
	send_json(res, j);
}

void MountHandlers::GetPolicy(const Request&, Response& res)
{
	json j;
	j["locked"] = MountPolicy::IsLocked();

	json bases = json::array();
	for (const auto& p : MountPolicy::AllowedBases()) {
		bases.push_back(p.string());
	}
	j["allowed_bases"] = bases;

	json image_roots = json::array();
	for (const auto& p : MountPolicy::AllowedImageRoots()) {
		image_roots.push_back(p.string());
	}
	j["allowed_image_roots"] = image_roots;

	send_json(res, j);
}

void MountHandlers::GetImages(const Request&, Response& res)
{
	json roots = json::array();
	for (const auto& root : MountPolicy::AllowedImageRoots()) {
		const auto scan = ScanImageRoot(root, MaxImagesPerRoot);

		json images = json::array();
		for (const auto& img : scan.images) {
			json j;
			j["path"]       = img.path;
			j["size_bytes"] = img.size_bytes;
			images.push_back(j);
		}

		json r;
		r["root"]      = root.string();
		r["images"]    = images;
		r["truncated"] = scan.truncated;
		roots.push_back(r);
	}

	json j;
	j["roots"] = roots;
	send_json(res, j);
}

DirListing ScanDirectory(const std::filesystem::path& path, size_t cap,
                         size_t max_entries_scanned)
{
	DirListing result;

	std::error_code ec;
	auto it = std::filesystem::directory_iterator(path, ec);
	if (ec) {
		return result;
	}

	if (max_entries_scanned == 0) {
		max_entries_scanned = cap * DefaultMaxScannedEntriesMultiplier;
	}

	// A directory entry's own leaf name can never be ".", "..", or
	// contain a path separator (the OS hands directory_iterator plain
	// filenames), so path/name staying under path needs no re-
	// canonicalization the way ScanImageRoot's cross-root scan does -
	// the only thing left to rule out per entry is a symlink.
	const auto consider = [&](const std::filesystem::directory_entry& entry) {
		std::error_code symlink_ec;
		if (entry.is_symlink(symlink_ec) || symlink_ec) {
			return;
		}

		std::error_code dir_ec;
		if (!entry.is_directory(dir_ec) || dir_ec) {
			return;
		}

		// Checked only once an entry is a confirmed subdirectory, not
		// before - otherwise a directory with exactly `cap` real
		// subdirectories and nothing else would be reported truncated
		// when nothing was actually left out.
		if (result.entries.size() >= cap) {
			result.truncated = true;
			return;
		}

		DirEntryInfo info;
		info.name = entry.path().filename().string();
		info.path = entry.path().string();
		result.entries.push_back(std::move(info));
	};

	// Manual walk with the error_code-returning increment(), not a
	// range-based for - same reasoning as ScanImageRoot: a directory
	// that goes unreadable mid-scan degrades to "here's what was found
	// before that happened" rather than an uncaught exception.
	// entries_scanned bounds raw entries examined regardless of
	// whether they qualify, so a directory full of files (which never
	// pass is_directory) can't be walked without limit.
	const auto end         = std::filesystem::directory_iterator();
	size_t entries_scanned = 0;
	while (it != end) {
		if (entries_scanned >= max_entries_scanned) {
			result.truncated = true;
			break;
		}
		++entries_scanned;

		consider(*it);

		std::error_code inc_ec;
		it.increment(inc_ec);
		if (inc_ec) {
			result.truncated = true;
			break;
		}
	}

	return result;
}

void MountHandlers::GetDirectories(const Request& req, Response& res)
{
	if (!req.has_param("path")) {
		// No path: the top-level view is the configured allowed_bases
		// themselves, not an arbitrary filesystem root - there is
		// nothing to canonicalize or validate here, they are already
		// trusted, read-only-after-startup config. Only a missing
		// parameter means this. An empty value is a path like any
		// other and, being under no base, gets the 403 below.
		json entries = json::array();
		for (const auto& base : MountPolicy::AllowedBases()) {
			json e;
			auto name = base.filename().string();
			e["name"] = name.empty() ? base.string() : name;
			e["path"] = base.string();
			entries.push_back(e);
		}

		json j;
		j["path"]      = nullptr;
		j["parent"]    = nullptr;
		j["entries"]   = entries;
		j["truncated"] = false;
		send_json(res, j);
		return;
	}

	const auto send_outside_whitelist = [&res] {
		res.status = httplib::StatusCode::Forbidden_403;
		json err;
		err["error"]      = "path is outside every allowed mount base";
		err["error_code"] = "outside_whitelist";
		err["retryable"]  = false;
		send_json(res, err);
	};

	// First, and with one answer for everything outside: the checks
	// below say whether a path exists and what it is, which is only to
	// be told about paths inside the allowed bases.
	const auto path_param = req.get_param_value("path");
	if (!IsInsideAllowedRoots(path_param, MountPolicy::AllowedBases())) {
		send_outside_whitelist();
		return;
	}

	const auto canonical = MountPolicy::CanonicalizeExisting(path_param);
	if (!canonical) {
		res.status = httplib::StatusCode::BadRequest_400;
		json err;
		err["error"] = "path does not resolve to an existing directory";
		err["error_code"] = "does_not_resolve";
		err["retryable"]  = false;
		send_json(res, err);
		return;
	}

	// Again on what was actually resolved: a symlink can have been
	// swapped in since the check above.
	if (!MountPolicy::IsUnderAnyRoot(*canonical, MountPolicy::AllowedBases())) {
		send_outside_whitelist();
		return;
	}

	std::error_code dir_ec;
	if (!std::filesystem::is_directory(*canonical, dir_ec) || dir_ec) {
		res.status = httplib::StatusCode::BadRequest_400;
		json err;
		err["error"]      = "path is not a directory";
		err["error_code"] = "not_a_directory";
		err["retryable"]  = false;
		send_json(res, err);
		return;
	}

	// "" (as opposed to null) tells the caller there's a level above
	// this one, but it's the synthetic top-level roots view rather
	// than a real filesystem path - reached once `parent_path()` walks
	// out of every allowed base (including when `canonical` already
	// *is* one of them).
	std::string parent;
	const auto parent_path = canonical->parent_path();
	if (MountPolicy::IsUnderAnyRoot(parent_path, MountPolicy::AllowedBases())) {
		parent = parent_path.string();
	}

	const auto listing = ScanDirectory(*canonical, MaxDirEntriesPerListing);

	json entries = json::array();
	for (const auto& entry : listing.entries) {
		json e;
		e["name"] = entry.name;
		e["path"] = entry.path;
		entries.push_back(e);
	}

	json j;
	j["path"]      = canonical->string();
	j["parent"]    = parent;
	j["entries"]   = entries;
	j["truncated"] = listing.truncated;
	send_json(res, j);
}

} // namespace Webserver
