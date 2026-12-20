// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/drive.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "dos/dos.h"
#include "dos/drives.h"
#include "dos/programs/mount.h"
#include "dosbox_test_fixture.h"
#include "hardware/memory.h"
#include "ints/bios_disk.h"
#include "libs/json/json.h"
#include "misc/cross.h"

namespace {

namespace fs = std::filesystem;
using namespace Webserver;

TEST(DriveDenyReasonCodeTest, MapsEveryReasonToAStableLowercaseCode)
{
	EXPECT_EQ(DriveDenyReasonCode(DenyReason::None), "none");
	EXPECT_EQ(DriveDenyReasonCode(DenyReason::DoesNotResolve), "does_not_resolve");
	EXPECT_EQ(DriveDenyReasonCode(DenyReason::NotRegularFile), "not_regular_file");
	EXPECT_EQ(DriveDenyReasonCode(DenyReason::SymlinkComponent),
	          "symlink_component");
	EXPECT_EQ(DriveDenyReasonCode(DenyReason::SystemPath), "system_path");
	EXPECT_EQ(DriveDenyReasonCode(DenyReason::OutsideWhitelist),
	          "outside_whitelist");
	EXPECT_EQ(DriveDenyReasonCode(DenyReason::NotADiskImage), "not_a_disk_image");
}

// -- ScanImageRoot --

class ScanImageRootTest : public testing::Test {
protected:
	fs::path tmp_dir = {};

	static fs::path MakeTempDir()
	{
		std::random_device rd = {};
		auto dist = std::uniform_int_distribution<uint64_t>();
		for (int attempt = 0; attempt < 16; ++attempt) {
			const auto name      = "scan_image_root_" +
			                       std::to_string(dist(rd));
			const auto candidate = fs::temp_directory_path() / name;
			std::error_code ec   = {};
			if (fs::create_directory(candidate, ec) && !ec) {
				fs::permissions(candidate, fs::perms::owner_all, ec);
				return candidate;
			}
		}
		return {};
	}

	void SetUp() override
	{
		// Canonicalized up front: ScanImageRoot's real caller
		// (MountHandlers::GetImages) only ever passes roots already
		// canonicalized once at config-parse time
		// (MountPolicy::ParsePathList) - a raw, uncanonicalized
		// temp_directory_path() can itself contain a symlink
		// component on some platforms (e.g. macOS's /tmp ->
		// /private/tmp), which would trip ScanImageRoot's own
		// symlink defenses for a reason having nothing to do with
		// the test.
		auto raw = MakeTempDir();
		ASSERT_FALSE(raw.empty());
		std::error_code ec;
		tmp_dir = fs::canonical(raw, ec);
		ASSERT_FALSE(ec);
	}

	void TearDown() override
	{
		if (!tmp_dir.empty() && fs::exists(tmp_dir)) {
			fs::remove_all(tmp_dir);
		}
	}

	void WriteFile(const std::string& name, size_t bytes)
	{
		std::ofstream f(tmp_dir / name, std::ios::binary);
		f << std::string(bytes, 'x');
	}
};

TEST_F(ScanImageRootTest, EmptyRootReturnsNoImages)
{
	const auto result = ScanImageRoot(tmp_dir, 100);
	EXPECT_TRUE(result.images.empty());
	EXPECT_FALSE(result.truncated);
}

TEST_F(ScanImageRootTest, NonexistentRootReturnsNoImagesNotAnError)
{
	const auto result = ScanImageRoot(tmp_dir / "does_not_exist", 100);
	EXPECT_TRUE(result.images.empty());
	EXPECT_FALSE(result.truncated);
}

TEST_F(ScanImageRootTest, ListsRegularFilesWithTheirSize)
{
	WriteFile("a.img", 1024);
	WriteFile("b.iso", 2048);

	const auto result = ScanImageRoot(tmp_dir, 100);

	ASSERT_EQ(result.images.size(), 2u);
	EXPECT_FALSE(result.truncated);

	auto sizes = std::vector<int64_t>();
	for (const auto& img : result.images) {
		sizes.push_back(img.size_bytes);
		EXPECT_EQ(fs::path(img.path).parent_path(), tmp_dir);
	}
	std::sort(sizes.begin(), sizes.end());
	EXPECT_EQ(sizes, (std::vector<int64_t>{1024, 2048}));
}

TEST_F(ScanImageRootTest, DoesNotRecurseIntoSubdirectories)
{
	std::error_code ec;
	fs::create_directory(tmp_dir / "subdir", ec);
	ASSERT_FALSE(ec);
	std::ofstream(tmp_dir / "subdir" / "nested.img") << "x";
	WriteFile("top.img", 4);

	const auto result = ScanImageRoot(tmp_dir, 100);

	ASSERT_EQ(result.images.size(), 1u);
	EXPECT_EQ(fs::path(result.images[0].path).filename(), "top.img");
}

TEST_F(ScanImageRootTest, SkipsSymlinksEvenWhenTheyResolveToARegularFile)
{
	WriteFile("real.img", 8);
	std::error_code ec;
	fs::create_symlink(tmp_dir / "real.img", tmp_dir / "link.img", ec);
	if (ec) {
		GTEST_SKIP() << "symlink creation not permitted in this environment";
	}

	const auto result = ScanImageRoot(tmp_dir, 100);

	ASSERT_EQ(result.images.size(), 1u);
	EXPECT_EQ(fs::path(result.images[0].path).filename(), "real.img");
}

TEST_F(ScanImageRootTest, ExactlyAtCapIsNotReportedTruncated)
{
	WriteFile("a.img", 1);
	WriteFile("b.img", 1);

	const auto result = ScanImageRoot(tmp_dir, 2);

	EXPECT_EQ(result.images.size(), 2u);
	EXPECT_FALSE(result.truncated);
}

TEST_F(ScanImageRootTest, OverCapStopsAtTheCapAndReportsTruncated)
{
	WriteFile("a.img", 1);
	WriteFile("b.img", 1);
	WriteFile("c.img", 1);

	const auto result = ScanImageRoot(tmp_dir, 2);

	EXPECT_EQ(result.images.size(), 2u);
	EXPECT_TRUE(result.truncated);
}

TEST_F(ScanImageRootTest, BoundsRawEntriesWalkedNotJustAcceptedImages)
{
	// Subdirectories never qualify as images (non-recursive, not a
	// regular file) - without a separate entries-walked bound, none
	// of them would ever touch the image cap, so a root full of them
	// would be scanned without limit.
	for (int i = 0; i < 5; ++i) {
		std::error_code ec;
		fs::create_directory(tmp_dir / ("subdir_" + std::to_string(i)), ec);
		ASSERT_FALSE(ec);
	}

	const auto result = ScanImageRoot(tmp_dir, 100, /*max_entries_scanned=*/3);

	EXPECT_TRUE(result.images.empty());
	EXPECT_TRUE(result.truncated);
}

TEST_F(ScanImageRootTest, ExactlyAtMaxEntriesScannedIsNotReportedTruncated)
{
	for (int i = 0; i < 3; ++i) {
		std::error_code ec;
		fs::create_directory(tmp_dir / ("subdir_" + std::to_string(i)), ec);
		ASSERT_FALSE(ec);
	}

	const auto result = ScanImageRoot(tmp_dir, 100, /*max_entries_scanned=*/3);

	EXPECT_TRUE(result.images.empty());
	EXPECT_FALSE(result.truncated);
}

TEST_F(ScanImageRootTest, DefaultEntriesScannedBoundDoesNotFalselyTruncateAnOrdinaryRoot)
{
	WriteFile("a.img", 1);

	// max_entries_scanned omitted - exercises the real default
	// (cap * DefaultMaxScannedEntriesMultiplier), confirming an
	// ordinary small root isn't truncated by it.
	const auto result = ScanImageRoot(tmp_dir, 1);

	EXPECT_EQ(result.images.size(), 1u);
	EXPECT_FALSE(result.truncated);
}

// -- ScanDirectory --

class ScanDirectoryTest : public testing::Test {
protected:
	fs::path tmp_dir = {};

	static fs::path MakeTempDir()
	{
		std::random_device rd = {};
		auto dist = std::uniform_int_distribution<uint64_t>();
		for (int attempt = 0; attempt < 16; ++attempt) {
			const auto name      = "scan_directory_" +
			                       std::to_string(dist(rd));
			const auto candidate = fs::temp_directory_path() / name;
			std::error_code ec   = {};
			if (fs::create_directory(candidate, ec) && !ec) {
				fs::permissions(candidate, fs::perms::owner_all, ec);
				return candidate;
			}
		}
		return {};
	}

	void SetUp() override
	{
		// Canonicalized up front for the same reason as
		// ScanImageRootTest: a raw temp_directory_path() can itself
		// contain a symlink component (e.g. macOS's /tmp ->
		// /private/tmp), which would trip nothing here directly, but
		// keeps returned entry paths' parent matching tmp_dir exactly
		// in assertions below.
		auto raw = MakeTempDir();
		ASSERT_FALSE(raw.empty());
		std::error_code ec;
		tmp_dir = fs::canonical(raw, ec);
		ASSERT_FALSE(ec);
	}

	void TearDown() override
	{
		if (!tmp_dir.empty() && fs::exists(tmp_dir)) {
			fs::remove_all(tmp_dir);
		}
	}

	void MakeSubdir(const std::string& name)
	{
		std::error_code ec;
		fs::create_directory(tmp_dir / name, ec);
		ASSERT_FALSE(ec);
	}

	void WriteFile(const std::string& name)
	{
		std::ofstream(tmp_dir / name) << "x";
	}
};

TEST_F(ScanDirectoryTest, EmptyDirectoryReturnsNoEntries)
{
	const auto result = ScanDirectory(tmp_dir, 100);
	EXPECT_TRUE(result.entries.empty());
	EXPECT_FALSE(result.truncated);
}

TEST_F(ScanDirectoryTest, NonexistentDirectoryReturnsNoEntriesNotAnError)
{
	const auto result = ScanDirectory(tmp_dir / "does_not_exist", 100);
	EXPECT_TRUE(result.entries.empty());
	EXPECT_FALSE(result.truncated);
}

TEST_F(ScanDirectoryTest, ListsSubdirectoriesWithNameAndPath)
{
	MakeSubdir("doom");
	MakeSubdir("quake");

	const auto result = ScanDirectory(tmp_dir, 100);

	ASSERT_EQ(result.entries.size(), 2u);
	EXPECT_FALSE(result.truncated);

	auto names = std::vector<std::string>();
	for (const auto& e : result.entries) {
		names.push_back(e.name);
		EXPECT_EQ(fs::path(e.path).parent_path(), tmp_dir);
		EXPECT_EQ(fs::path(e.path).filename(), e.name);
	}
	std::sort(names.begin(), names.end());
	EXPECT_EQ(names, (std::vector<std::string>{"doom", "quake"}));
}

TEST_F(ScanDirectoryTest, ExcludesRegularFiles)
{
	MakeSubdir("subdir");
	WriteFile("readme.txt");

	const auto result = ScanDirectory(tmp_dir, 100);

	ASSERT_EQ(result.entries.size(), 1u);
	EXPECT_EQ(result.entries[0].name, "subdir");
}

TEST_F(ScanDirectoryTest, SkipsSymlinksEvenWhenTheyResolveToADirectory)
{
	MakeSubdir("real");
	std::error_code ec;
	fs::create_directory_symlink(tmp_dir / "real", tmp_dir / "link", ec);
	if (ec) {
		GTEST_SKIP() << "symlink creation not permitted in this environment";
	}

	const auto result = ScanDirectory(tmp_dir, 100);

	ASSERT_EQ(result.entries.size(), 1u);
	EXPECT_EQ(result.entries[0].name, "real");
}

TEST_F(ScanDirectoryTest, ExactlyAtCapIsNotReportedTruncated)
{
	MakeSubdir("a");
	MakeSubdir("b");

	const auto result = ScanDirectory(tmp_dir, 2);

	EXPECT_EQ(result.entries.size(), 2u);
	EXPECT_FALSE(result.truncated);
}

TEST_F(ScanDirectoryTest, OverCapStopsAtTheCapAndReportsTruncated)
{
	MakeSubdir("a");
	MakeSubdir("b");
	MakeSubdir("c");

	const auto result = ScanDirectory(tmp_dir, 2);

	EXPECT_EQ(result.entries.size(), 2u);
	EXPECT_TRUE(result.truncated);
}

TEST_F(ScanDirectoryTest, BoundsRawEntriesWalkedNotJustAcceptedSubdirectories)
{
	// Files never qualify as entries (not a directory) - without a
	// separate entries-walked bound, none of them would ever touch the
	// cap, so a directory full of files would be scanned without limit.
	for (int i = 0; i < 5; ++i) {
		WriteFile("file_" + std::to_string(i) + ".txt");
	}

	const auto result = ScanDirectory(tmp_dir, 100, /*max_entries_scanned=*/3);

	EXPECT_TRUE(result.entries.empty());
	EXPECT_TRUE(result.truncated);
}

// -- MountHandlers::GetDirectories: HTTP-level request handling --
//
// MountPolicy::AllowedBases()/AllowedImageRoots() assert() that
// InitPolicyConfig() has already run - a one-way, process-wide init this
// test binary never performs (the same reason no test here calls
// GetPolicy or GetImages directly either). That rules out unit-testing
// the no-path listing branch and the whitelist check, both of which call
// AllowedBases(); only the branches that respond before reaching it are
// covered here, mirroring the split DriveMountPost above already
// documents. The excluded branches are live-verified instead.

TEST(MountHandlersGetDirectories, RejectsPathThatDoesNotResolve)
{
	httplib::Request req;
	req.params.emplace("path", "/does/not/exist/anywhere");
	httplib::Response res;
	MountHandlers::GetDirectories(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_EQ(j.at("error_code").get<std::string>(), "does_not_resolve");
}

TEST(MountHandlersGetDirectories, RejectsPathThatIsARegularFileNotADirectory)
{
	std::error_code ec;
	const auto tmp_file = fs::temp_directory_path() /
	                      "mount_directories_not_a_dir_test.txt";
	std::ofstream(tmp_file) << "x";

	httplib::Request req;
	req.params.emplace("path", tmp_file.string());
	httplib::Response res;
	MountHandlers::GetDirectories(req, res);

	fs::remove(tmp_file, ec);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_EQ(j.at("error_code").get<std::string>(), "not_a_directory");
}

constexpr int64_t SectorSize = 512;
using Sector                 = std::array<uint8_t, SectorSize>;

// Six cylinders of 16 heads and 63 sectors: past the 2880 KB above which
// fatDrive takes an image for a hard disk.
constexpr int64_t SmallHddSectors = 6 * 16 * 63;

void PutLe16(Sector& sector, const size_t offset, const uint16_t value)
{
	sector.at(offset)     = static_cast<uint8_t>(value & 0xff);
	sector.at(offset + 1) = static_cast<uint8_t>(value >> 8);
}

void PutLe32(Sector& sector, const size_t offset, const uint32_t value)
{
	PutLe16(sector, offset, static_cast<uint16_t>(value & 0xffff));
	PutLe16(sector, offset + 2, static_cast<uint16_t>(value >> 16));
}

Sector SignedSector()
{
	Sector sector  = {};
	sector.at(510) = 0x55;
	sector.at(511) = 0xaa;
	return sector;
}

constexpr uint32_t PartitionStart = 63;

// Master boot record with one FAT12 partition right after the first track.
Sector MakeMbr(const int64_t num_sectors)
{
	constexpr size_t FirstEntry = 446;
	auto mbr                    = SignedSector();
	mbr.at(FirstEntry + 4)      = 0x01;
	PutLe32(mbr, FirstEntry + 8, PartitionStart);
	PutLe32(mbr, FirstEntry + 12, static_cast<uint32_t>(num_sectors) - PartitionStart);
	return mbr;
}

// FAT12 boot sector with a BIOS parameter block for 16 heads and 63 sectors
// per track.
Sector MakeFatBootSector(const int64_t num_sectors)
{
	auto boot  = SignedSector();
	boot.at(0) = 0xeb;
	boot.at(1) = 0x3c;
	boot.at(2) = 0x90;
	PutLe16(boot, 11, 512);
	boot.at(13) = 4;
	PutLe16(boot, 14, 1);
	boot.at(16) = 2;
	PutLe16(boot, 17, 512);
	PutLe16(boot, 19, static_cast<uint16_t>(num_sectors - PartitionStart));
	boot.at(21) = 0xf8;
	PutLe16(boot, 22, 6);
	PutLe16(boot, 24, 63);
	PutLe16(boot, 26, 16);
	PutLe32(boot, 28, PartitionStart);
	return boot;
}

// -- DetectHddGeometry --

TEST(DetectHddGeometryTest, WholeCylindersWithBootSignatureGiveGeometry)
{
	const auto geometry = DetectHddGeometry(SmallHddSectors, SignedSector());

	ASSERT_TRUE(geometry.has_value());
	EXPECT_EQ(geometry->bytes_per_sector, 512);
	EXPECT_EQ(geometry->sectors_per_track, 63);
	EXPECT_EQ(geometry->heads, 16);
	EXPECT_EQ(geometry->cylinders, 6);
}

TEST(DetectHddGeometryTest, MissingBootSignatureGivesNone)
{
	EXPECT_FALSE(DetectHddGeometry(SmallHddSectors, Sector{}).has_value());

	auto half_signed    = SignedSector();
	half_signed.at(511) = 0;
	EXPECT_FALSE(DetectHddGeometry(SmallHddSectors, half_signed).has_value());
}

TEST(DetectHddGeometryTest, PartialCylinderGivesNone)
{
	EXPECT_FALSE(
	        DetectHddGeometry(SmallHddSectors + 1, SignedSector()).has_value());
	EXPECT_FALSE(
	        DetectHddGeometry(SmallHddSectors - 1, SignedSector()).has_value());
}

TEST(DetectHddGeometryTest, EmptyOrNegativeSizeGivesNone)
{
	EXPECT_FALSE(DetectHddGeometry(0, SignedSector()).has_value());
	EXPECT_FALSE(DetectHddGeometry(-1008, SignedSector()).has_value());
	EXPECT_FALSE(DetectHddGeometry(INT64_MIN, SignedSector()).has_value());
}

// The signature offsets must not be read from a buffer that does not
// reach them.
TEST(DetectHddGeometryTest, ShortFirstSectorGivesNone)
{
	const auto sector = SignedSector();
	const auto span   = std::span<const uint8_t>(sector);

	EXPECT_FALSE(DetectHddGeometry(SmallHddSectors, span.first(511)).has_value());
	EXPECT_FALSE(DetectHddGeometry(SmallHddSectors, span.first(0)).has_value());
}

TEST(DetectHddGeometryTest, HugeImageDoesNotOverflow)
{
	constexpr int64_t Cylinders = int64_t{1} << 40;

	const auto geometry = DetectHddGeometry(Cylinders * 16 * 63, SignedSector());

	ASSERT_TRUE(geometry.has_value());
	EXPECT_EQ(geometry->cylinders, Cylinders);
}

// -- DriveMountCommand::Post: HTTP-level request handling --
//
// Only the branches that respond before DriveMountCommand is constructed
// are covered here - everything past that point needs the Bridge and a
// booted emulator. mount_locked is deliberately not exercised: IsLocked()
// is a one-way process-wide latch (MountPolicy::Lock() cannot be undone),
// so a test that locked it would poison every other test in this binary.
// That branch is live-verified instead.

TEST(DriveMountPost, RejectsMissingDriveField)
{
	httplib::Request req;
	req.body = R"({"path": "/some/dir"})";
	httplib::Response res;
	DriveMountCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_EQ(j.at("error_code").get<std::string>(), "missing_field");
}

TEST(DriveMountPost, RejectsMissingPathField)
{
	httplib::Request req;
	req.body = R"({"drive": "W"})";
	httplib::Response res;
	DriveMountCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_EQ(j.at("error_code").get<std::string>(), "missing_field");
}

TEST(DriveMountPost, RejectsEmptyDriveString)
{
	httplib::Request req;
	req.body = R"({"drive": "", "path": "/some/dir"})";
	httplib::Response res;
	DriveMountCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_EQ(j.at("error_code").get<std::string>(), "invalid_drive_letter");
}

TEST(DriveMountPost, RejectsNonAlphabeticDriveLetter)
{
	httplib::Request req;
	req.body = R"({"drive": "1", "path": "/some/dir"})";
	httplib::Response res;
	DriveMountCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_EQ(j.at("error_code").get<std::string>(), "invalid_drive_letter");
}

// -- InstallDrive / InstallFatImage --
//
// The emulator-side half of drive/mount and drive/swap. The commands
// themselves need MountPolicy's one-way init (see above), so the policy
// checks in front of these calls are live-verified instead.

constexpr int VirtualDriveIndex = 'Z' - 'A';
constexpr int TestDriveIndex    = 'W' - 'A';
constexpr int BiosHddDriveIndex = 'C' - 'A';

// Stands in for a CD-ROM drive MSCDEX will not let go of.
class RefusingDrive : public localDrive {
public:
	explicit RefusingDrive(const std::string& dir)
	        : localDrive(dir.c_str(), 512, 32, 32765, 16000,
		             MediaId::HardDisk, false)
	{}

	Bits UnMount() override
	{
		return refuse ? 2 : 0;
	}

	bool refuse = true;
};

class DriveInstallTest : public DOSBoxTestFixture {
protected:
	std::string host_dir                    = {};
	std::shared_ptr<RefusingDrive> refusing = {};
	std::vector<fs::path> image_files       = {};

	void SetUp() override
	{
		DOSBoxTestFixture::SetUp();
		host_dir = fs::temp_directory_path().string() + CROSS_FILESPLIT;
	}

	// DriveManager's disk lists and the BIOS disk slots are process-wide
	// and outlive DOS_Destroy(), so they are put back by hand.
	void TearDown() override
	{
		if (refusing) {
			refusing->refuse = false;
		}
		for (const auto index : {TestDriveIndex, BiosHddDriveIndex}) {
			if (Drives.at(index) ||
			    !DriveManager::GetFilesystemImages(index).empty()) {
				DriveManager::UnmountDrive(index);
			}
		}
		imageDiskList.at(BiosHddDriveIndex) = nullptr;
		// Only now: an open image cannot be deleted on Windows.
		for (const auto& image_file : image_files) {
			std::error_code ec = {};
			fs::remove(image_file, ec);
		}
		DOSBoxTestFixture::TearDown();
	}

	// Writes an image of num_sectors sectors holding the given sectors
	// and zeros elsewhere. Empty path when the file cannot be written.
	std::string WriteImage(const std::string& name, const int64_t num_sectors,
	                       const std::vector<std::pair<int64_t, Sector>>& sectors)
	{
		const auto path = fs::path(host_dir) / name;
		image_files.push_back(path);

		std::ofstream file(path, std::ios::binary | std::ios::trunc);
		for (const auto& [index, sector] : sectors) {
			file.seekp(index * SectorSize);
			file.write(reinterpret_cast<const char*>(sector.data()),
			           SectorSize);
		}
		file.seekp(num_sectors * SectorSize - 1);
		file.put('\0');
		file.close();
		return file.good() ? path.string() : std::string();
	}

	std::shared_ptr<localDrive> MakeLocalDrive() const
	{
		return std::make_shared<localDrive>(
		        host_dir.c_str(), 512, 32, 32765, 16000, MediaId::HardDisk, false);
	}

	static uint8_t MediaByteInTable(const int drive_index)
	{
		return mem_readb(RealToPhysical(dos.tables.mediaid) +
		                 static_cast<PhysPt>(drive_index) * 9);
	}
};

TEST_F(DriveInstallTest, InstallsOnAFreeLetter)
{
	ASSERT_EQ(Drives.at(TestDriveIndex), nullptr);
	const auto drive = MakeLocalDrive();

	EXPECT_EQ(InstallDrive(TestDriveIndex, drive), DriveInstallResult::Ok);

	EXPECT_EQ(Drives.at(TestDriveIndex), drive);
	EXPECT_EQ(DriveManager::GetFilesystemImages(TestDriveIndex).size(), 1u);
	EXPECT_EQ(MediaByteInTable(TestDriveIndex), MediaId::HardDisk);
}

TEST_F(DriveInstallTest, RefusesTheVirtualDrive)
{
	const auto virtual_drive = Drives.at(VirtualDriveIndex);
	ASSERT_NE(virtual_drive, nullptr);
	ASSERT_EQ(virtual_drive->GetType(), DosDriveType::Virtual);

	EXPECT_EQ(InstallDrive(VirtualDriveIndex, MakeLocalDrive()),
	          DriveInstallResult::VirtualDrive);

	EXPECT_EQ(Drives.at(VirtualDriveIndex), virtual_drive);
	const auto& images = DriveManager::GetFilesystemImages(VirtualDriveIndex);
	ASSERT_EQ(images.size(), 1u);
	EXPECT_EQ(images.front(), virtual_drive);
}

// The image path does not exist, so getting VirtualDrive rather than
// ImageRejected shows the letter is refused before the image is opened.
TEST_F(DriveInstallTest, FatImageRefusesTheVirtualDriveBeforeOpeningTheImage)
{
	const auto virtual_drive = Drives.at(VirtualDriveIndex);
	const auto missing_image = host_dir + "drive_install_test_missing.img";

	EXPECT_EQ(InstallFatImage(VirtualDriveIndex, missing_image, true),
	          DriveInstallResult::VirtualDrive);

	EXPECT_EQ(Drives.at(VirtualDriveIndex), virtual_drive);
}

TEST_F(DriveInstallTest, RemountReleasesTheOldDrive)
{
	auto old_drive                                  = MakeLocalDrive();
	const std::weak_ptr<localDrive> old_drive_watch = old_drive;
	ASSERT_EQ(InstallDrive(TestDriveIndex, old_drive), DriveInstallResult::Ok);
	old_drive.reset();
	ASSERT_FALSE(old_drive_watch.expired());

	const auto new_drive = MakeLocalDrive();
	EXPECT_EQ(InstallDrive(TestDriveIndex, new_drive), DriveInstallResult::Ok);

	EXPECT_TRUE(old_drive_watch.expired());
	EXPECT_EQ(Drives.at(TestDriveIndex), new_drive);
	const auto& images = DriveManager::GetFilesystemImages(TestDriveIndex);
	ASSERT_EQ(images.size(), 1u);
	EXPECT_EQ(images.front(), new_drive);
}

// A multi-image mount cycled to its second disk, then remounted: the disk
// index must not survive into the new one-entry list, or the next unmount
// reads past its end.
TEST_F(DriveInstallTest, RemountResetsACycledDiskPosition)
{
	DriveManager::AppendFilesystemImages(TestDriveIndex,
	                                     {MakeLocalDrive(), MakeLocalDrive()});
	DriveManager::InitializeDrive(TestDriveIndex);
	DriveManager::CycleDisks(TestDriveIndex, false);
	ASSERT_STREQ(DriveManager::GetDrivePosition(TestDriveIndex), "2 / 2");

	EXPECT_EQ(InstallDrive(TestDriveIndex, MakeLocalDrive()),
	          DriveInstallResult::Ok);

	EXPECT_STREQ(DriveManager::GetDrivePosition(TestDriveIndex), "1 / 1");
	EXPECT_EQ(DriveManager::UnmountDrive(TestDriveIndex), 0);
	EXPECT_EQ(Drives.at(TestDriveIndex), nullptr);
}

TEST_F(DriveInstallTest, RegisterFilesystemImageResetsACycledDiskPosition)
{
	DriveManager::AppendFilesystemImages(TestDriveIndex,
	                                     {MakeLocalDrive(), MakeLocalDrive()});
	DriveManager::InitializeDrive(TestDriveIndex);
	DriveManager::CycleDisks(TestDriveIndex, false);
	ASSERT_STREQ(DriveManager::GetDrivePosition(TestDriveIndex), "2 / 2");

	const auto drive = MakeLocalDrive();
	DriveManager::RegisterFilesystemImage(TestDriveIndex, drive);
	Drives.at(TestDriveIndex) = drive;

	EXPECT_STREQ(DriveManager::GetDrivePosition(TestDriveIndex), "1 / 1");
}

// INT 13h goes through imageDiskList, not Drives. A disk left there would
// keep answering for an image that is no longer mounted.
TEST_F(DriveInstallTest, RemountClearsTheBiosDiskSlot)
{
	ASSERT_EQ(Drives.at(BiosHddDriveIndex), nullptr);
	ASSERT_EQ(InstallDrive(BiosHddDriveIndex, MakeLocalDrive()),
	          DriveInstallResult::Ok);

	const auto backing_file = std::tmpfile();
	if (!backing_file) {
		GTEST_SKIP() << "temporary file creation not permitted in this environment";
	}
	imageDiskList.at(BiosHddDriveIndex) =
	        std::make_shared<imageDisk>(backing_file, "stale.img", 0, true);

	EXPECT_EQ(InstallDrive(BiosHddDriveIndex, MakeLocalDrive()),
	          DriveInstallResult::Ok);

	EXPECT_EQ(imageDiskList.at(BiosHddDriveIndex), nullptr);
}

TEST_F(DriveInstallTest, UnmountRefusalLeavesTheOldDriveInPlace)
{
	refusing = std::make_shared<RefusingDrive>(host_dir);
	DriveManager::RegisterFilesystemImage(TestDriveIndex, refusing);
	Drives.at(TestDriveIndex) = refusing;

	EXPECT_EQ(InstallDrive(TestDriveIndex, MakeLocalDrive()),
	          DriveInstallResult::UnmountRefused);

	EXPECT_EQ(Drives.at(TestDriveIndex), refusing);
	const auto& images = DriveManager::GetFilesystemImages(TestDriveIndex);
	ASSERT_EQ(images.size(), 1u);
	EXPECT_EQ(images.front(), refusing);
}

TEST_F(DriveInstallTest, RejectedImageLeavesTheOldDriveInPlace)
{
	const auto old_drive = MakeLocalDrive();
	ASSERT_EQ(InstallDrive(TestDriveIndex, old_drive), DriveInstallResult::Ok);
	const auto missing_image = host_dir + "drive_install_test_missing.img";

	EXPECT_EQ(InstallFatImage(TestDriveIndex, missing_image, true),
	          DriveInstallResult::ImageRejected);

	EXPECT_EQ(Drives.at(TestDriveIndex), old_drive);
	const auto& images = DriveManager::GetFilesystemImages(TestDriveIndex);
	ASSERT_EQ(images.size(), 1u);
	EXPECT_EQ(images.front(), old_drive);
	EXPECT_EQ(MediaByteInTable(TestDriveIndex), MediaId::HardDisk);
}

TEST_F(DriveInstallTest, ProbeReportsAMissingImageAsUnreadable)
{
	auto is_readonly = true;
	const auto probe = ProbeHddImageGeometry(host_dir + "drive_install_test_missing.img",
	                                         is_readonly);

	EXPECT_EQ(probe.status, HddGeometryStatus::UnreadableImage);
}

TEST_F(DriveInstallTest, ProbeReportsATruncatedFirstSectorAsUnreadable)
{
	const auto path = fs::path(host_dir) / "drive_install_test_tiny.img";
	image_files.push_back(path);
	std::ofstream(path, std::ios::binary) << "tiny";

	auto is_readonly = true;
	const auto probe = ProbeHddImageGeometry(path.string(), is_readonly);

	EXPECT_EQ(probe.status, HddGeometryStatus::UnreadableImage);
}

TEST_F(DriveInstallTest, ProbeDetectsGeometryFromTheImageFile)
{
	const auto image = WriteImage("drive_install_test_probe.img",
	                              SmallHddSectors,
	                              {
	                                      {0, MakeMbr(SmallHddSectors)}
        });
	if (image.empty()) {
		GTEST_SKIP() << "temporary file creation not permitted in this environment";
	}

	auto is_readonly = true;
	const auto probe = ProbeHddImageGeometry(image, is_readonly);

	ASSERT_EQ(probe.status, HddGeometryStatus::Detected);
	EXPECT_EQ(probe.geometry.cylinders, 6);
	EXPECT_EQ(probe.geometry.heads, 16);
	EXPECT_EQ(probe.geometry.sectors_per_track, 63);
}

// Without geometry the BIOS disk would answer INT 13h with zero heads and
// sectors, so the image is refused and the letter left alone.
TEST_F(DriveInstallTest, HardDiskImageWithoutGeometryLeavesTheOldDriveInPlace)
{
	const auto old_drive = MakeLocalDrive();
	ASSERT_EQ(InstallDrive(BiosHddDriveIndex, old_drive), DriveInstallResult::Ok);

	const auto partial_cylinder = WriteImage("drive_install_test_partial.img",
	                                         SmallHddSectors + 1,
	                                         {
	                                                 {0, MakeMbr(SmallHddSectors)}
        });
	const auto unsigned_image = WriteImage("drive_install_test_unsigned.img",
	                                       SmallHddSectors,
	                                       {});
	if (partial_cylinder.empty() || unsigned_image.empty()) {
		GTEST_SKIP() << "temporary file creation not permitted in this environment";
	}

	EXPECT_EQ(InstallFatImage(BiosHddDriveIndex, partial_cylinder, false),
	          DriveInstallResult::UnknownGeometry);
	EXPECT_EQ(InstallFatImage(BiosHddDriveIndex, unsigned_image, false),
	          DriveInstallResult::UnknownGeometry);

	EXPECT_EQ(Drives.at(BiosHddDriveIndex), old_drive);
	EXPECT_EQ(imageDiskList.at(BiosHddDriveIndex), nullptr);
}

TEST_F(DriveInstallTest, HardDiskImageGetsDetectedGeometry)
{
	const auto image = WriteImage("drive_install_test_hdd.img",
	                              SmallHddSectors,
	                              {
	                                      {             0,MakeMbr(SmallHddSectors)                                                        },
	                                      {PartitionStart,
					       MakeFatBootSector(SmallHddSectors)}
        });
	if (image.empty()) {
		GTEST_SKIP() << "temporary file creation not permitted in this environment";
	}

	ASSERT_EQ(InstallFatImage(BiosHddDriveIndex, image, false),
	          DriveInstallResult::Ok);

	const auto disk = imageDiskList.at(BiosHddDriveIndex);
	ASSERT_NE(disk, nullptr);
	EXPECT_TRUE(disk->hardDrive);

	uint32_t heads       = 0;
	uint32_t cylinders   = 0;
	uint32_t sectors     = 0;
	uint32_t sector_size = 0;
	disk->Get_Geometry(&heads, &cylinders, &sectors, &sector_size);
	EXPECT_EQ(heads, 16u);
	EXPECT_EQ(cylinders, 6u);
	EXPECT_EQ(sectors, 63u);
	EXPECT_EQ(sector_size, 512u);
}

// -- IsCdRomImage --

// By extension alone, so the file need not exist or be opened.
TEST_F(DriveInstallTest, CdRomExtensionsAreRecognisedInAnyCase)
{
	for (const auto name :
	     {"game.iso", "GAME.ISO", "game.cue", "game.Bin", "game.mds", "game.ccd"}) {
		EXPECT_TRUE(IsCdRomImage(fs::path(host_dir) / name)) << name;
	}
	for (const auto name :
	     {"game.img", "game.ima", "game.vhd", "iso", "game.iso.img", "game"}) {
		EXPECT_FALSE(IsCdRomImage(fs::path(host_dir) / name)) << name;
	}
}

TEST_F(DriveInstallTest, Iso9660ContentIsRecognisedWhateverTheExtension)
{
	// ECMA-119 section 8.1: "CD001" one byte into sector 16 of 2048 bytes.
	Sector descriptor = {};
	std::ranges::copy(std::string_view("CD001"), descriptor.begin() + 1);
	constexpr int64_t DescriptorSector = 16 * 2048 / SectorSize;

	const auto iso    = WriteImage("drive_install_test_iso.img",
	                               SmallHddSectors,
	                               {
	                                       {DescriptorSector, descriptor}
        });
	const auto hybrid = WriteImage("drive_install_test_hybrid.img",
	                               SmallHddSectors,
	                               {
	                                       {               0, SignedSector()},
	                                       {DescriptorSector,     descriptor}
        });
	const auto fat    = WriteImage("drive_install_test_fat.img",
	                               SmallHddSectors,
	                               {
	                                       {0, SignedSector()}
        });
	const auto too_short = WriteImage("drive_install_test_short.img", 1, {});
	if (iso.empty() || hybrid.empty() || fat.empty() || too_short.empty()) {
		GTEST_SKIP() << "temporary file creation not permitted in this environment";
	}

	EXPECT_TRUE(IsCdRomImage(iso));
	EXPECT_FALSE(IsCdRomImage(hybrid));
	EXPECT_FALSE(IsCdRomImage(fat));
	EXPECT_FALSE(IsCdRomImage(too_short));
}

// .bin is used for raw CD dumps and for plain FAT images alike.
TEST_F(DriveInstallTest, BinFileIsCdRomUnlessItHasFatBootSignature)
{
	const auto raw_cd = WriteImage("drive_install_test_raw.bin",
	                               SmallHddSectors,
	                               {});
	const auto fat    = WriteImage("drive_install_test_fat.bin",
	                               SmallHddSectors,
	                               {
	                                       {0, SignedSector()}
        });
	if (raw_cd.empty() || fat.empty()) {
		GTEST_SKIP() << "temporary file creation not permitted in this environment";
	}

	EXPECT_TRUE(IsCdRomImage(raw_cd));
	EXPECT_FALSE(IsCdRomImage(fat));
}

} // namespace
