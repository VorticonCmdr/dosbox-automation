// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/drive.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <memory>
#include <random>

#include <gtest/gtest.h>

#include "dos/dos.h"
#include "dos/drives.h"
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
		DOSBoxTestFixture::TearDown();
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

} // namespace
