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

#include "cpu/cpu.h"
#include "cpu/paging.h"
#include "dos/dos.h"
#include "dos/drives.h"
#include "dos/programs/mount.h"
#include "dos/programs/mount_policy.h"
#include "dosbox_test_fixture.h"
#include "hardware/memory.h"
#include "ints/bios.h"
#include "ints/bios_disk.h"
#include "libs/json/json.h"
#include "misc/cross.h"

// As in webserver/drive.cpp: ints/bios.cpp has no header entry for it.
void BIOS_SetEquipment(uint16_t equipment);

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

// -- ParseDriveLetter --

TEST(ParseDriveLetterTest, AcceptsOneLetterInEitherCase)
{
	EXPECT_EQ(ParseDriveLetter("A"), 'A');
	EXPECT_EQ(ParseDriveLetter("Z"), 'Z');
	EXPECT_EQ(ParseDriveLetter("c"), 'C');
	EXPECT_EQ(ParseDriveLetter("z"), 'Z');
}

TEST(ParseDriveLetterTest, AcceptsASingleTrailingColon)
{
	EXPECT_EQ(ParseDriveLetter("C:"), 'C');
	EXPECT_EQ(ParseDriveLetter("w:"), 'W');
}

TEST(ParseDriveLetterTest, RejectsAnythingLongerThanALetter)
{
	// Used to mount on C: because only the first character was looked at.
	EXPECT_FALSE(ParseDriveLetter("CDROM").has_value());
	EXPECT_FALSE(ParseDriveLetter("AB").has_value());
	EXPECT_FALSE(ParseDriveLetter("C:\\").has_value());
	EXPECT_FALSE(ParseDriveLetter("C::").has_value());
	EXPECT_FALSE(ParseDriveLetter("C:/").has_value());
	EXPECT_FALSE(ParseDriveLetter("C ").has_value());
	EXPECT_FALSE(ParseDriveLetter(" C").has_value());
	EXPECT_FALSE(ParseDriveLetter(std::string_view("C\0", 2)).has_value());
	EXPECT_FALSE(ParseDriveLetter(std::string_view("C\0:", 3)).has_value());
}

TEST(ParseDriveLetterTest, RejectsNonLetters)
{
	EXPECT_FALSE(ParseDriveLetter("").has_value());
	EXPECT_FALSE(ParseDriveLetter(":").has_value());
	EXPECT_FALSE(ParseDriveLetter("::").has_value());
	EXPECT_FALSE(ParseDriveLetter("1").has_value());
	EXPECT_FALSE(ParseDriveLetter("1:").has_value());
	EXPECT_FALSE(ParseDriveLetter("@").has_value());
	EXPECT_FALSE(ParseDriveLetter("[").has_value());
	EXPECT_FALSE(ParseDriveLetter("`").has_value());
	EXPECT_FALSE(ParseDriveLetter("{").has_value());
	EXPECT_FALSE(ParseDriveLetter(std::string_view("\0", 1)).has_value());
	// Latin-1 and UTF-8 letters that std::isalpha may accept under some
	// locales, and that would index past the drive table.
	EXPECT_FALSE(ParseDriveLetter("\xe9").has_value());
	EXPECT_FALSE(ParseDriveLetter("\xc3\xa9").has_value());
}

// -- FitsLocalDrivePath --

TEST(FitsLocalDrivePathTest, LimitLeavesRoomForADosPathInTheDriveBuffer)
{
	static_assert(MaxLocalDrivePathBytes + DOS_PATHLENGTH + 1 == CROSS_LEN);

	EXPECT_TRUE(FitsLocalDrivePath(""));
	EXPECT_TRUE(FitsLocalDrivePath("/games/"));
	EXPECT_TRUE(FitsLocalDrivePath(std::string(MaxLocalDrivePathBytes, 'a')));
	EXPECT_FALSE(FitsLocalDrivePath(std::string(MaxLocalDrivePathBytes + 1, 'a')));
	EXPECT_FALSE(FitsLocalDrivePath(std::string(CROSS_LEN - 1, 'a')));
	EXPECT_FALSE(FitsLocalDrivePath(std::string(CROSS_LEN, 'a')));
	EXPECT_FALSE(FitsLocalDrivePath(std::string(CROSS_LEN * 4, 'a')));
}

// With a base that only just fit the buffer, localDrive cut the DOS name
// off and every file resolved to the base directory or to some shorter
// name.
TEST(FitsLocalDrivePathTest, ALongestDosPathUnderALongestBaseIsNotCutShort)
{
	const auto longest = "/" + std::string(MaxLocalDrivePathBytes - 2, 'a') + "/";
	ASSERT_EQ(longest.size(), MaxLocalDrivePathBytes);
	ASSERT_TRUE(FitsLocalDrivePath(longest));

	const auto drive = std::make_shared<localDrive>(
	        longest.c_str(), 512, 32, 32765, 16000, MediaId::HardDisk, false);
	EXPECT_EQ(drive->GetBasedir(), longest);

	// Eight levels of 8.3 names: as long as a DOS path gets
	std::string dos_path = {};
	while (dos_path.size() + 9 < DOS_PATHLENGTH - 12) {
		dos_path += "DIRNAME8";
		dos_path += CROSS_FILESPLIT;
	}
	dos_path += "FILENAME.EXT";
	ASSERT_LT(dos_path.size(), static_cast<size_t>(DOS_PATHLENGTH));

	const auto host_name = drive->MapDosToHostFilename(dos_path.c_str());
	EXPECT_EQ(host_name.size(), longest.size() + dos_path.size());
	EXPECT_TRUE(host_name.ends_with("FILENAME.EXT")) << host_name;
}

// -- What a directory mount reports to the guest --

TEST(LocalDriveDefaultsTest, DirectoryOnAOrBIsAFloppyEverythingElseAHardDisk)
{
	for (const auto letter : {'A', 'a', 'B', 'b'}) {
		EXPECT_EQ(DefaultLocalDriveMediaId(letter), MediaId::Floppy1_44MB)
		        << letter;
	}
	for (char letter = 'C'; letter <= 'Z'; ++letter) {
		EXPECT_EQ(DefaultLocalDriveMediaId(letter), MediaId::HardDisk)
		        << letter;
	}
	EXPECT_EQ(DefaultLocalDriveMediaId('c'), MediaId::HardDisk);
	EXPECT_EQ(DefaultLocalDriveMediaId('\0'), MediaId::HardDisk);
}

// The API used to mount with all zeros, which INT 21h AH=36h hands to the
// guest as a disk with no space on it.
TEST(LocalDriveDefaultsTest, DefaultGeometryReportsFreeSpace)
{
	const auto& geometry = DefaultLocalDriveGeometry;
	const auto drive = std::make_shared<localDrive>("/",
	                                                geometry.bytes_sector,
	                                                geometry.sectors_cluster,
	                                                geometry.total_clusters,
	                                                geometry.free_clusters,
	                                                DefaultLocalDriveMediaId('C'),
	                                                false);

	uint16_t bytes_sector   = 0;
	uint8_t sectors_cluster = 0;
	uint16_t total_clusters = 0;
	uint16_t free_clusters  = 0;
	ASSERT_TRUE(drive->AllocationInfo(
	        &bytes_sector, &sectors_cluster, &total_clusters, &free_clusters));
	EXPECT_EQ(bytes_sector, 512);
	EXPECT_EQ(sectors_cluster, 32);
	EXPECT_GT(free_clusters, 0);
	EXPECT_GE(total_clusters, free_clusters);
	EXPECT_EQ(drive->GetMediaByte(), MediaId::HardDisk);
}

// -- IsInsideAllowedRoots and the routes that rely on it --
//
// A caller with a token must not be able to learn from the answers
// whether some path outside the allowed roots exists, or what it is.

class AllowedRootsTest : public testing::Test {
protected:
	// allowed/                 the one allowed root
	//   sub/
	//   file.txt
	// outside/                 not allowed
	//   secret/
	//   secret.txt
	fs::path tmp_dir = {};
	fs::path allowed = {};
	fs::path outside = {};

	void SetUp() override
	{
		std::random_device rd = {};
		auto dist          = std::uniform_int_distribution<uint64_t>();
		std::error_code ec = {};
		const auto raw = fs::temp_directory_path() /
		                 ("allowed_roots_" + std::to_string(dist(rd)));
		ASSERT_TRUE(fs::create_directory(raw, ec));
		tmp_dir = fs::canonical(raw, ec);
		ASSERT_FALSE(ec);

		allowed = tmp_dir / "allowed";
		outside = tmp_dir / "outside";
		fs::create_directories(allowed / "sub");
		fs::create_directories(outside / "secret");
		std::ofstream(allowed / "file.txt") << "x";
		std::ofstream(outside / "secret.txt") << "x";
	}

	void TearDown() override
	{
		std::error_code ec = {};
		fs::remove_all(tmp_dir, ec);
	}

	// False when this environment does not allow symlinks.
	static bool Symlink(const fs::path& target, const fs::path& link)
	{
		std::error_code ec = {};
		fs::create_symlink(target, link, ec);
		return !ec;
	}

	bool Inside(const fs::path& path) const
	{
		return IsInsideAllowedRoots(path.string(), {allowed});
	}

	// Paths that are outside `allowed`, some real and some not, some
	// only once ".." or a symlink has been followed.
	std::vector<std::string> OutsidePaths() const
	{
		std::vector<std::string> paths = {
		        outside.string(),
		        (outside / "secret").string(),
		        (outside / "secret.txt").string(),
		        (outside / "no_such_entry").string(),
		        (outside / "no" / "such" / "tree").string(),
		        tmp_dir.string(),
		        (tmp_dir / "no_such_sibling").string(),
		        (allowed / ".." / "outside").string(),
		        (allowed / ".." / "outside" / "secret.txt").string(),
		        (allowed / ".." / "no_such_sibling").string(),
		        (allowed / "sub" / ".." / ".." / "outside" / "secret").string(),
		        (allowed / "no_such_dir" / ".." / ".." / "outside").string(),
		        // Shares the root's name as a prefix without being
		        // under it
		        allowed.string() + "_other",
		        allowed.string() + "x/sub",
		        "/",
		        "/etc",
		        "/etc/passwd",
		        "/no/such/path/anywhere",
		        "..",
		        "../../../../../../../../etc/passwd",
		        "no_such_relative_entry",
		        std::string(8192, 'a'),
		        "/" + std::string(8192, '/'),
		};
		if (Symlink(outside, allowed / "link_out")) {
			paths.push_back((allowed / "link_out").string());
			paths.push_back((allowed / "link_out" / "secret").string());
			paths.push_back(
			        (allowed / "link_out" / "secret.txt").string());
			paths.push_back(
			        (allowed / "link_out" / "no_such_entry").string());
			paths.push_back(
			        (allowed / "link_out" / ".." / "outside").string());
		}
		if (Symlink(outside / "secret.txt", allowed / "link_file")) {
			paths.push_back((allowed / "link_file").string());
		}
		if (Symlink(outside / "no_such_target", allowed / "link_dangling")) {
			paths.push_back((allowed / "link_dangling").string());
			paths.push_back(
			        (allowed / "link_dangling" / "below").string());
		}
		return paths;
	}
};

TEST_F(AllowedRootsTest, AcceptsTheRootAndWhatIsUnderIt)
{
	EXPECT_TRUE(Inside(allowed));
	EXPECT_TRUE(Inside(allowed / "sub"));
	EXPECT_TRUE(Inside(allowed / "file.txt"));
	EXPECT_TRUE(Inside(allowed.string() + "/"));
	EXPECT_TRUE(Inside(allowed / "." / "sub"));
	EXPECT_TRUE(Inside(allowed / "sub" / ".." / "file.txt"));
}

TEST_F(AllowedRootsTest, AcceptsAMissingPathUnderTheRoot)
{
	// Inside is inside whether or not it exists; saying it does not
	// exist gives nothing away about the rest of the disk.
	EXPECT_TRUE(Inside(allowed / "no_such_entry"));
	EXPECT_TRUE(Inside(allowed / "no" / "such" / "tree"));
}

TEST_F(AllowedRootsTest, RejectsEveryOutsidePathExistingOrNot)
{
	for (const auto& path : OutsidePaths()) {
		EXPECT_FALSE(Inside(path)) << path.substr(0, 200);
	}
}

TEST_F(AllowedRootsTest, RejectsAPathThatOnlyLooksInsideUpToANulByte)
{
	using namespace std::string_literals;
	// The OS would stop at the NUL and open the allowed directory.
	EXPECT_FALSE(Inside(allowed.string() + "\0/../../etc"s));
	EXPECT_FALSE(Inside(allowed.string() + "/sub\0"s));
	EXPECT_FALSE(Inside("\0"s));
	EXPECT_FALSE(Inside(""));
}

TEST_F(AllowedRootsTest, ASymlinkStayingInsideTheRootIsNotAnEscape)
{
	if (!Symlink(allowed / "sub", allowed / "link_in")) {
		GTEST_SKIP() << "symlink creation not permitted in this environment";
	}
	EXPECT_TRUE(Inside(allowed / "link_in"));
	EXPECT_TRUE(Inside(allowed / "link_in" / "no_such_entry"));
}

TEST_F(AllowedRootsTest, AnAliasOfTheRootThroughASymlinkIsOutside)
{
	// Reaching the root by another name is refused as written, before
	// anything is looked up, like every other path not under a root.
	if (!Symlink(allowed, tmp_dir / "alias")) {
		GTEST_SKIP() << "symlink creation not permitted in this environment";
	}
	EXPECT_FALSE(Inside(tmp_dir / "alias"));
	EXPECT_FALSE(Inside(tmp_dir / "alias" / "sub"));
}

TEST_F(AllowedRootsTest, NoRootsMeansNothingIsInside)
{
	EXPECT_FALSE(IsInsideAllowedRoots(allowed.string(), {}));
	EXPECT_FALSE(IsInsideAllowedRoots("/", {}));
}

// -- MountHandlers::GetDirectories: HTTP-level request handling --
//
// MountPolicy keeps its roots process-wide. They are pointed at this
// test's directory and emptied again afterwards.

class MountDirectoriesTest : public AllowedRootsTest {
protected:
	void SetUp() override
	{
		AllowedRootsTest::SetUp();
		// The policy looks up the bundled drives directory.
		init_config_dir();
		const auto conf = tmp_dir / "policy.conf";
		std::ofstream(conf) << "[webserver]\nmount_allowed_bases = "
		                    << allowed.string() << "\n";
		MountPolicy::InitPolicyConfig(conf);
	}

	void TearDown() override
	{
		MountPolicy::InitPolicyConfig(tmp_dir / "no_such.conf");
		AllowedRootsTest::TearDown();
	}

	static httplib::Response Get(const std::string& path)
	{
		httplib::Request req;
		req.params.emplace("path", path);
		httplib::Response res;
		MountHandlers::GetDirectories(req, res);
		return res;
	}
};

TEST_F(MountDirectoriesTest, ListsADirectoryInsideAnAllowedBase)
{
	const auto res = Get(allowed.string());

	EXPECT_EQ(res.status, -1) << res.body;
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_EQ(j.at("path").get<std::string>(), allowed.string());
	ASSERT_EQ(j.at("entries").size(), 1u);
	EXPECT_EQ(j.at("entries")[0].at("name").get<std::string>(), "sub");
}

TEST_F(MountDirectoriesTest, EveryOutsidePathGetsTheSameAnswer)
{
	const auto paths = OutsidePaths();
	ASSERT_GT(paths.size(), 20u);

	const auto reference = Get(paths.front());
	EXPECT_EQ(reference.status, 403);
	EXPECT_EQ(nlohmann::json::parse(reference.body).at("error_code").get<std::string>(),
	          "outside_whitelist");

	for (const auto& path : paths) {
		const auto res = Get(path);
		EXPECT_EQ(res.status, reference.status) << path.substr(0, 200);
		EXPECT_EQ(res.body, reference.body) << path.substr(0, 200);
	}
}

// Only a request without the parameter asks for the list of bases
TEST_F(MountDirectoriesTest, EmptyPathIsOutsideLikeAnyOtherPath)
{
	const auto res = Get("");
	EXPECT_EQ(res.status, 403);
	EXPECT_EQ(nlohmann::json::parse(res.body).at("error_code").get<std::string>(),
	          "outside_whitelist");
	EXPECT_EQ(res.body, Get(OutsidePaths().front()).body);
}

TEST_F(MountDirectoriesTest, NoPathParameterListsTheBases)
{
	httplib::Request req;
	httplib::Response res;
	MountHandlers::GetDirectories(req, res);

	EXPECT_EQ(res.status, -1) << res.body;
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_TRUE(j.at("path").is_null());
	// The bundled drives directory is a base too
	const auto& entries = j.at("entries");
	EXPECT_TRUE(std::ranges::any_of(entries, [&](const auto& entry) {
		return entry.at("path").template get<std::string>() ==
		       allowed.string();
	})) << res.body;
}

TEST_F(MountDirectoriesTest, AnswerDoesNotEchoThePath)
{
	const auto res = Get((outside / "secret.txt").string());
	EXPECT_EQ(res.body.find("secret"), std::string::npos);
	EXPECT_EQ(res.body.find(tmp_dir.string()), std::string::npos);
}

TEST_F(MountDirectoriesTest, InsideTheBasesTheAnswerSaysWhatIsWrong)
{
	const auto missing = Get((allowed / "no_such_entry").string());
	EXPECT_EQ(missing.status, 400);
	EXPECT_EQ(nlohmann::json::parse(missing.body).at("error_code").get<std::string>(),
	          "does_not_resolve");

	const auto file = Get((allowed / "file.txt").string());
	EXPECT_EQ(file.status, 400);
	EXPECT_EQ(nlohmann::json::parse(file.body).at("error_code").get<std::string>(),
	          "not_a_directory");
}

TEST_F(MountDirectoriesTest, ParentStopsAtTheAllowedBase)
{
	const auto sub = nlohmann::json::parse(Get((allowed / "sub").string()).body);
	EXPECT_EQ(sub.at("parent").get<std::string>(), allowed.string());

	const auto base = nlohmann::json::parse(Get(allowed.string()).body);
	EXPECT_EQ(base.at("parent").get<std::string>(), "");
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

// Both routes answer before a command is queued, so a bad letter never
// reaches the emulation thread.
TEST(DriveMountPost, RejectsADriveFieldThatIsMoreThanALetter)
{
	// Spelled as they go into the JSON body.
	for (const auto* drive :
	     {"CDROM", "AB", R"(C:\\)", "C::", " C", R"(\u0000)"}) {
		httplib::Request req;
		req.body = std::string(R"({"drive": ")") + drive +
		           R"(", "path": "/some/dir"})";
		httplib::Response res;
		DriveMountCommand::Post(req, res);

		EXPECT_EQ(res.status, 400) << drive;
		const auto j = nlohmann::json::parse(res.body);
		EXPECT_EQ(j.at("error_code").get<std::string>(), "invalid_drive_letter")
		        << drive;
	}
}

TEST(DriveSwapPost, RejectsADriveFieldThatIsMoreThanALetter)
{
	for (const auto* drive : {"CDROM", "AB", "", "1", R"(A:\\)", R"(\u00e9)"}) {
		httplib::Request req;
		req.body = std::string(R"({"drive": ")") + drive +
		           R"(", "image": "/some/disk.img"})";
		httplib::Response res;
		DriveSwapCommand::Post(req, res);

		EXPECT_EQ(res.status, 400) << drive;
		const auto j = nlohmann::json::parse(res.body);
		EXPECT_EQ(j.at("error_code").get<std::string>(), "invalid_drive_letter")
		        << drive;
	}
}

TEST(DriveMountPost, RejectsADriveFieldThatIsNotAString)
{
	httplib::Request req;
	req.body = R"({"drive": 2, "path": "/some/dir"})";
	httplib::Response res;
	EXPECT_THROW(DriveMountCommand::Post(req, res), nlohmann::json::exception);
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

// imageDisk counts every floppy image it opens into the BIOS equipment
// word. An image that is then not installed must not stay counted.
TEST_F(DriveInstallTest, RejectedFloppyImageLeavesTheBiosFloppyCountAlone)
{
	constexpr uint16_t FloppyBits = 0x00c1;
	BIOS_SetEquipment(mem_readw(BIOS_CONFIGURATION) &
	                  static_cast<uint16_t>(~FloppyBits));
	const auto equipment_before = mem_readw(BIOS_CONFIGURATION);

	// The size of a 1.44 MB floppy, and no file system on it
	const auto blank_floppy = WriteImage("drive_install_test_blank.img", 2880, {});
	ASSERT_FALSE(blank_floppy.empty());

	EXPECT_EQ(InstallFatImage(TestDriveIndex, blank_floppy, true),
	          DriveInstallResult::ImageRejected);

	EXPECT_EQ(mem_readw(BIOS_CONFIGURATION), equipment_before);
	EXPECT_EQ(Drives.at(TestDriveIndex), nullptr);
}

// -- Files that are still open when their drive goes away --
//
// MOUNT -u and a remount over the API drop the drive without looking at
// open handles. localFile used to ask the drive for its media byte on
// every read and write, through a pointer that was null by then.

class OpenFileRemountTest : public DriveInstallTest {
protected:
	fs::path scratch_dir = {};

	void SetUp() override
	{
		DriveInstallTest::SetUp();
		std::random_device rd = {};
		scratch_dir = fs::temp_directory_path() /
		              ("drive_open_file_" + std::to_string(rd()));
		ASSERT_TRUE(fs::create_directory(scratch_dir));
		std::ofstream(scratch_dir / "DATA.TXT", std::ios::binary)
		        << "0123456789";
	}

	void TearDown() override
	{
		DriveInstallTest::TearDown();
		std::error_code ec = {};
		fs::remove_all(scratch_dir, ec);
	}

	std::shared_ptr<localDrive> MakeScratchDrive() const
	{
		const auto base = scratch_dir.string() + CROSS_FILESPLIT;
		return std::make_shared<localDrive>(
		        base.c_str(), 512, 32, 32765, 16000, MediaId::HardDisk, false);
	}

	std::string ReadHostFile() const
	{
		std::ifstream file(scratch_dir / "DATA.TXT", std::ios::binary);
		return {std::istreambuf_iterator<char>(file), {}};
	}
};

TEST_F(OpenFileRemountTest, OpenFileKeepsWorkingAfterItsDriveIsReplaced)
{
	auto drive                                  = MakeScratchDrive();
	const std::weak_ptr<localDrive> drive_watch = drive;
	ASSERT_EQ(InstallDrive(TestDriveIndex, drive), DriveInstallResult::Ok);

	auto file = drive->FileOpen("DATA.TXT", OPEN_READWRITE);
	ASSERT_NE(file, nullptr);

	drive.reset();
	ASSERT_EQ(InstallDrive(TestDriveIndex, MakeLocalDrive()),
	          DriveInstallResult::Ok);
	ASSERT_TRUE(drive_watch.expired());

	std::array<uint8_t, 4> buffer = {};
	uint16_t num_bytes            = 4;
	ASSERT_TRUE(file->Read(buffer.data(), &num_bytes));
	EXPECT_EQ(num_bytes, 4);
	EXPECT_EQ(std::string(buffer.begin(), buffer.end()), "0123");

	std::array<uint8_t, 2> patch = {'x', 'y'};
	num_bytes                    = 2;
	ASSERT_TRUE(file->Write(patch.data(), &num_bytes));
	EXPECT_EQ(num_bytes, 2);

	uint32_t position = 0;
	ASSERT_TRUE(file->Seek(&position, DOS_SEEK_END));
	EXPECT_EQ(position, 10u);

	file->Close();
	file.reset();
	EXPECT_EQ(ReadHostFile(), "0123xy6789");
}

TEST_F(OpenFileRemountTest, OpenFileKeepsWorkingAfterItsDriveIsUnmounted)
{
	auto drive = MakeScratchDrive();
	ASSERT_EQ(InstallDrive(TestDriveIndex, drive), DriveInstallResult::Ok);
	auto file = drive->FileOpen("DATA.TXT", OPEN_READ);
	ASSERT_NE(file, nullptr);

	const std::weak_ptr<localDrive> drive_watch = drive;
	drive.reset();
	ASSERT_EQ(DriveManager::UnmountDrive(TestDriveIndex), 0);
	ASSERT_TRUE(drive_watch.expired());

	std::array<uint8_t, 16> buffer = {};
	uint16_t num_bytes             = 16;
	ASSERT_TRUE(file->Read(buffer.data(), &num_bytes));
	EXPECT_EQ(num_bytes, 10);
	file->Close();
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

// -- InstallDrive with guest paging on --
//
// Mounting writes the media ID table, and unmounting lets the old drive
// reach into DOS memory. Over a page that is not present, or one ring 3
// may not touch, the plain accessors would raise a page fault in the
// guest from inside a Bridge command.

class DriveInstallPagingTest : public DriveInstallTest {
protected:
	static constexpr uint32_t DirectoryPhys = 0x200000;
	static constexpr uint32_t TablePhys     = 0x201000;
	static constexpr uint32_t Present       = 0x1;
	static constexpr uint32_t Writable      = 0x2;
	static constexpr uint32_t UserAccess    = 0x4;
	static constexpr uint32_t LowPages      = 0x100;

	void SetUp() override
	{
		DriveInstallTest::SetUp();
		ASSERT_GE(MEM_TotalPages(), 0x400u)
		        << "test needs at least 4 MiB of emulated memory";
		saved_cpl = cpu.cpl;
		saved_mpl = cpu.mpl;
	}

	void TearDown() override
	{
		PAGING_Enable(false);
		cpu.cpl = saved_cpl;
		cpu.mpl = saved_mpl;
		DriveInstallTest::TearDown();
	}

	// Identity map of the first 4 MiB, the first megabyte with
	// `low_flags`.
	static void EnablePaging(const uint32_t low_flags)
	{
		for (uint32_t i = 0; i < 1024; ++i) {
			const auto flags = (i < LowPages)
			                         ? low_flags
			                         : (Present | Writable | UserAccess);
			phys_writed(DirectoryPhys + i * 4, 0);
			phys_writed(TablePhys + i * 4, (i << 12) | flags);
		}
		phys_writed(DirectoryPhys,
		            TablePhys | Present | Writable | UserAccess);
		PAGING_SetDirBase(DirectoryPhys);
		PAGING_Enable(true);
	}

	static uint32_t MediaTablePage()
	{
		return RealToPhysical(dos.tables.mediaid) >> 12;
	}

	static uint8_t MediaByteInPhysicalMemory(const int drive_index)
	{
		return phys_readb(RealToPhysical(dos.tables.mediaid) +
		                  static_cast<PhysPt>(drive_index) * 9);
	}

	Bitu saved_cpl = 0;
	Bitu saved_mpl = 0;
};

TEST_F(DriveInstallPagingTest, InstallsWithLowMemoryMapped)
{
	EnablePaging(Present | Writable | UserAccess);
	const auto drive = MakeLocalDrive();

	EXPECT_EQ(InstallDrive(TestDriveIndex, drive), DriveInstallResult::Ok);
	EXPECT_EQ(Drives.at(TestDriveIndex), drive);
	EXPECT_EQ(MediaByteInPhysicalMemory(TestDriveIndex), MediaId::HardDisk);
}

TEST_F(DriveInstallPagingTest, InstallsFromRing3OverSupervisorOnlyReadOnlyLowMemory)
{
	EnablePaging(Present);
	cpu.cpl          = 3;
	cpu.mpl          = 3;
	const auto drive = MakeLocalDrive();

	EXPECT_EQ(InstallDrive(TestDriveIndex, drive), DriveInstallResult::Ok);
	EXPECT_EQ(Drives.at(TestDriveIndex), drive);
	EXPECT_EQ(MediaByteInPhysicalMemory(TestDriveIndex), MediaId::HardDisk);

	// And replacing it again, which unmounts the first one.
	const auto second = MakeLocalDrive();
	EXPECT_EQ(InstallDrive(TestDriveIndex, second), DriveInstallResult::Ok);
	EXPECT_EQ(Drives.at(TestDriveIndex), second);

	EXPECT_EQ(cpu.cpl, Bitu{3});
	EXPECT_EQ(cpu.mpl, Bitu{3});
}

TEST_F(DriveInstallPagingTest, RefusesWhileLowMemoryIsNotMappedAndChangesNothing)
{
	EnablePaging(Present | Writable | UserAccess);
	const auto old_drive = MakeLocalDrive();
	ASSERT_EQ(InstallDrive(TestDriveIndex, old_drive), DriveInstallResult::Ok);

	const auto media_before = MediaByteInPhysicalMemory(TestDriveIndex);
	phys_writed(TablePhys + MediaTablePage() * 4, 0);
	PAGING_ClearTLB();

	constexpr uint32_t Cr2Sentinel = 0xcafe0000;
	paging.cr2                     = Cr2Sentinel;

	EXPECT_EQ(InstallDrive(TestDriveIndex, MakeLocalDrive()),
	          DriveInstallResult::LowMemoryUnmapped);

	EXPECT_EQ(Drives.at(TestDriveIndex), old_drive);
	EXPECT_EQ(DriveManager::GetFilesystemImages(TestDriveIndex).size(), 1u);
	EXPECT_EQ(MediaByteInPhysicalMemory(TestDriveIndex), media_before);
	EXPECT_EQ(paging.cr2, Cr2Sentinel);
}

// Opening a floppy image updates the BIOS equipment word. That used to
// happen before InstallDrive opened its access scope, with ring 3's
// rights on a page ring 3 may not touch.
TEST_F(DriveInstallPagingTest, FloppyImageIsOpenedUnderTheAccessScope)
{
	const auto blank_floppy = WriteImage("drive_install_paging_blank.img",
	                                     2880,
	                                     {});
	ASSERT_FALSE(blank_floppy.empty());

	EnablePaging(Present);
	cpu.cpl                     = 3;
	cpu.mpl                     = 3;
	const auto equipment_before = phys_readw(BIOS_CONFIGURATION);

	constexpr uint32_t Cr2Sentinel = 0xcafe0000;
	paging.cr2                     = Cr2Sentinel;

	EXPECT_EQ(InstallFatImage(TestDriveIndex, blank_floppy, true),
	          DriveInstallResult::ImageRejected);

	EXPECT_EQ(paging.cr2, Cr2Sentinel);
	EXPECT_EQ(phys_readw(BIOS_CONFIGURATION), equipment_before);
	EXPECT_EQ(Drives.at(TestDriveIndex), nullptr);
	EXPECT_EQ(cpu.cpl, Bitu{3});
	EXPECT_EQ(cpu.mpl, Bitu{3});
}

TEST_F(DriveInstallPagingTest, FatImageIsRefusedBeforeItIsOpened)
{
	EnablePaging(Present | Writable | UserAccess);
	phys_writed(TablePhys, 0);
	PAGING_ClearTLB();

	// The image does not exist: ImageRejected would mean it was tried.
	const auto missing_image = host_dir + "drive_install_paging_missing.img";
	EXPECT_EQ(InstallFatImage(TestDriveIndex, missing_image, true),
	          DriveInstallResult::LowMemoryUnmapped);
	EXPECT_EQ(Drives.at(TestDriveIndex), nullptr);
}

} // namespace
