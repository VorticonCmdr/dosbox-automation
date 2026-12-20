// SPDX-FileCopyrightText:  2021-2026 The DOSBox Staging Team
// SPDX-FileCopyrightText:  2002-2021 The DOSBox Team
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef DOSBOX_PROGRAM_MOUNT_H
#define DOSBOX_PROGRAM_MOUNT_H

#include "dos/dos.h"
#include "dos/programs.h"
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

struct HddGeometry {
	int bytes_per_sector  = 0;
	int sectors_per_track = 0;
	int heads             = 0;
	int64_t cylinders     = 0;
};

// Works out the CHS geometry of a hard disk image from its size in 512-byte
// sectors and its first sector. Only images with a boot signature and a
// whole number of 16-head, 63-sector cylinders have one; anything else
// needs the geometry spelled out by the user.
std::optional<HddGeometry> DetectHddGeometry(int64_t num_sectors,
                                             std::span<const uint8_t> first_sector);

enum class HddGeometryStatus {
	Detected,
	// The image could not be opened or its first sector not read.
	UnreadableImage,
	// The image was read but DetectHddGeometry() found no geometry.
	UnknownGeometry,
};

struct HddGeometryProbe {
	HddGeometryStatus status = HddGeometryStatus::UnreadableImage;
	HddGeometry geometry     = {};
};

// Reads what DetectHddGeometry() needs from an image file. The image is
// opened like a mount would open it, so is_readonly flips to true when the
// host only grants read access.
HddGeometryProbe ProbeHddImageGeometry(const std::string& image_path,
                                       bool& is_readonly);

// Struct to hold all parameters required for a mount operation
struct MountParameters {
	char drive                     = '\0';
	std::vector<std::string> paths = {};
	std::string type               = "dir";
	std::string fstype             = "fat";
	std::string label              = "";

	// Geometry: [0]=BytesPerSector, [1]=Sectors, [2]=Heads, [3]=Cylinders
	std::array<uint16_t, 4> sizes = {0, 0, 0, 0};

	bool roflag               = false;
	bool is_ide               = false;
	int8_t ide_index          = -1;
	bool is_second_cable_slot = false;
	// Defaulting to Hard Disk prevents obscure issues in games like Hyperspace 
	uint8_t mediaid           = MediaId::HardDisk;
	// 0-3 vs A-Z
	bool is_drive_number = false;
};

class MOUNT final : public Program {
public:
	MOUNT()
	{
		AddMessages();
		help_detail = {HELP_Filter::Common,
		               HELP_Category::Dosbox,
		               HELP_CmdType::Program,
		               "MOUNT"};
	}
	void ListMounts();
	void Run() override;
	bool AddWildcardPaths(const std::string& path_arg,
	                      std::vector<std::string>& paths);

	bool MountImage(MountParameters& params);

private:
	static void AddMessages();
	void ShowUsage();

	bool HandleUnmount();
	bool ParseArguments(MountParameters& params, bool& explicit_fs,
	                    bool& path_relative_to_last_config);
	bool ParseGeometry(MountParameters& params);
	bool ParseDrive(MountParameters& params, bool explicit_fs);

	std::string ApplyRelativePath(const std::string& path,
	                              bool is_relative_to_last_config) const;
	std::string GetDosMappedHostPath(const std::string& dos_path) const;

	bool ProcessPaths(MountParameters& params, bool path_relative_to_last_config);
	void MountLocal(MountParameters& params, const std::string& local_path);

	bool MountImageFat(MountParameters& params);
	bool MountImageIso(MountParameters& params);
	bool MountImageRaw(MountParameters& params);

	void WriteMountStatus(const std::string& image_type,
	                      const std::vector<std::string>& images,
	                      char drive_letter, bool readonly);
};

#endif // DOSBOX_PROGRAM_MOUNT_H