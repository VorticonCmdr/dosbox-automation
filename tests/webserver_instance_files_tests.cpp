// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/private/instance_files.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <system_error>
#include <thread>

#include <gtest/gtest.h>

#if !defined(WIN32)
#include <sys/stat.h>
#endif

using Webserver::ExclusiveListenSocketOptions;
using Webserver::IsBundledDocFile;
using Webserver::IsTokenTempFileName;
using Webserver::RemoveStaleTokenTempFiles;
using Webserver::RemoveTokenFileIfOwned;
using Webserver::StaticDirExposesTokenDir;
using Webserver::WriteNewOwnerOnlyFile;
using Webserver::WriteTokenFile;

namespace fs = std::filesystem;

namespace {

const std::string own_token =
        "8f3a1c5e9b2d4f6a8c0e2a4c6e8f0a1b"
        "3d5f7a9c1e3b5d7f9a1c3e5b7d9f1a3c";

const std::string other_token =
        "0123456789abcdef0123456789abcdef"
        "0123456789abcdef0123456789abcdef";

std::optional<std::string> ReadFile(const fs::path& path)
{
	auto* f = std::fopen(path.string().c_str(), "rb");
	if (!f) {
		return std::nullopt;
	}
	std::string contents(4096, '\0');
	contents.resize(std::fread(contents.data(), 1, contents.size(), f));
	std::fclose(f);
	return contents;
}

void WriteFile(const fs::path& path, const std::string& contents)
{
	auto* f = std::fopen(path.string().c_str(), "wb");
	ASSERT_NE(f, nullptr);
	std::fwrite(contents.data(), 1, contents.size(), f);
	std::fclose(f);
}

class WebserverTokenFile : public ::testing::Test {
protected:
	void SetUp() override
	{
		std::random_device rd;
		dir = fs::temp_directory_path() /
		      ("dosbox_token_test_" + std::to_string(rd()));
	}

	void TearDown() override
	{
		std::error_code ec;
		fs::remove_all(dir, ec);
	}

	fs::path dir = {};
};

TEST_F(WebserverTokenFile, WriteCreatesTheDirAndStoresTheToken)
{
	const auto path = WriteTokenFile(dir / "webserver", own_token);

	ASSERT_TRUE(path.has_value());
	EXPECT_EQ(*path, dir / "webserver" / "api_token");
	EXPECT_EQ(ReadFile(*path), own_token);
	EXPECT_FALSE(fs::exists(dir / "webserver" / "api_token.tmp"));
}

#if !defined(WIN32)
TEST_F(WebserverTokenFile, WrittenFileIsOwnerOnly)
{
	const auto path = WriteTokenFile(dir, own_token);

	ASSERT_TRUE(path.has_value());
	const auto perms = fs::status(*path).permissions();
	EXPECT_EQ(perms & fs::perms::all,
	          fs::perms::owner_read | fs::perms::owner_write);
}
#endif

#if !defined(WIN32)
// The mode has to come from the create call, not from a chmod after the
// write: with a permissive umask the old code left the token readable
// by everyone until the chmod ran.
TEST_F(WebserverTokenFile, NewFileIsOwnerOnlyEvenWithAPermissiveUmask)
{
	fs::create_directories(dir);
	const auto previous_umask = umask(0);
	const bool is_written = WriteNewOwnerOnlyFile(dir / "secret", own_token);
	umask(previous_umask);

	ASSERT_TRUE(is_written);
	EXPECT_EQ(fs::status(dir / "secret").permissions() & fs::perms::all,
	          fs::perms::owner_read | fs::perms::owner_write);
}

// Another local user plants a symlink where the temp file is about to
// be created, pointing at a file they want overwritten or at one they
// can read.
TEST_F(WebserverTokenFile, NewFileRefusesToWriteThroughASymlink)
{
	fs::create_directories(dir);
	const auto victim = dir / "victim";
	WriteFile(victim, "untouched");
	fs::create_symlink(victim, dir / "planted");

	EXPECT_FALSE(WriteNewOwnerOnlyFile(dir / "planted", own_token));
	EXPECT_EQ(ReadFile(victim), "untouched");
	EXPECT_TRUE(fs::is_symlink(dir / "planted"));
}

TEST_F(WebserverTokenFile, NewFileRefusesADanglingSymlink)
{
	fs::create_directories(dir);
	fs::create_symlink(dir / "not_there", dir / "planted");

	EXPECT_FALSE(WriteNewOwnerOnlyFile(dir / "planted", own_token));
	EXPECT_FALSE(fs::exists(dir / "not_there"));
}

// The temp name used to be fixed, so this symlink sent the token into
// a file of the attacker's choosing.
TEST_F(WebserverTokenFile, SymlinkAtTheOldFixedTempNameIsNotFollowed)
{
	fs::create_directories(dir);
	const auto victim = dir / "victim";
	WriteFile(victim, "untouched");
	fs::create_symlink(victim, dir / "api_token.tmp");

	const auto path = WriteTokenFile(dir, own_token);

	ASSERT_TRUE(path.has_value());
	EXPECT_EQ(ReadFile(*path), own_token);
	EXPECT_EQ(ReadFile(victim), "untouched");
}

// rename() swaps the symlink itself out; the token must not land in
// whatever it pointed at.
TEST_F(WebserverTokenFile, SymlinkAtTheTokenPathIsReplacedNotFollowed)
{
	fs::create_directories(dir);
	const auto victim = dir / "victim";
	WriteFile(victim, "untouched");
	fs::create_symlink(victim, dir / "api_token");

	const auto path = WriteTokenFile(dir, own_token);

	ASSERT_TRUE(path.has_value());
	EXPECT_FALSE(fs::is_symlink(*path));
	EXPECT_EQ(ReadFile(*path), own_token);
	EXPECT_EQ(ReadFile(victim), "untouched");
}
#endif

TEST_F(WebserverTokenFile, NewFileRefusesAnExistingFile)
{
	fs::create_directories(dir);
	WriteFile(dir / "taken", "someone else's");

	EXPECT_FALSE(WriteNewOwnerOnlyFile(dir / "taken", own_token));
	EXPECT_EQ(ReadFile(dir / "taken"), "someone else's");
}

TEST_F(WebserverTokenFile, WriteLeavesNoTempFileBehind)
{
	ASSERT_TRUE(WriteTokenFile(dir, own_token).has_value());
	ASSERT_TRUE(WriteTokenFile(dir, other_token).has_value());

	int num_entries = 0;
	for (const auto& entry : fs::directory_iterator(dir)) {
		++num_entries;
		EXPECT_EQ(entry.path().filename(), "api_token");
	}
	EXPECT_EQ(num_entries, 1);
}

// -- Temp files an instance left behind when it died mid-write --

TEST(WebserverTokenTempName, OnlyTheNamesWriteTokenFileUsesMatch)
{
	EXPECT_TRUE(IsTokenTempFileName("api_token.1234.9876543210.tmp"));
	EXPECT_TRUE(IsTokenTempFileName("api_token.1.0.tmp"));

	EXPECT_FALSE(IsTokenTempFileName("api_token"));
	EXPECT_FALSE(IsTokenTempFileName("api_token.tmp"));
	EXPECT_FALSE(IsTokenTempFileName("api_token..tmp"));
	EXPECT_FALSE(IsTokenTempFileName("api_token.12.tmp"));
	EXPECT_FALSE(IsTokenTempFileName("api_token.12..tmp"));
	EXPECT_FALSE(IsTokenTempFileName("api_token..34.tmp"));
	EXPECT_FALSE(IsTokenTempFileName("api_token.12.34.56.tmp"));
	EXPECT_FALSE(IsTokenTempFileName("api_token.12.34.tmp.bak"));
	EXPECT_FALSE(IsTokenTempFileName("api_token.12.3a.tmp"));
	EXPECT_FALSE(IsTokenTempFileName("api_token.-12.34.tmp"));
	EXPECT_FALSE(IsTokenTempFileName("api_token.12.34 .tmp"));
	EXPECT_FALSE(IsTokenTempFileName("xapi_token.12.34.tmp"));
	EXPECT_FALSE(IsTokenTempFileName("notes.12.34.tmp"));
	EXPECT_FALSE(IsTokenTempFileName("api_token.12.../../x.tmp"));
	EXPECT_FALSE(IsTokenTempFileName("api_token.123456789012345678901.34.tmp"));
	EXPECT_FALSE(IsTokenTempFileName(""));
}

TEST_F(WebserverTokenFile, SweepRemovesOldTempFilesAndNothingElse)
{
	ASSERT_TRUE(WriteTokenFile(dir, own_token).has_value());
	WriteFile(dir / "api_token.4242.1234567890.tmp", other_token);
	WriteFile(dir / "api_token.7.8.tmp", other_token);
	WriteFile(dir / "api_token.tmp", "the old fixed name");
	WriteFile(dir / "api_token.12.34.tmp.bak", "not ours");
	WriteFile(dir / "notes.txt", "user file");
	fs::create_directories(dir / "api_token.5.6.tmp");

	EXPECT_EQ(RemoveStaleTokenTempFiles(dir, std::chrono::seconds(0)), 2);

	EXPECT_FALSE(fs::exists(dir / "api_token.4242.1234567890.tmp"));
	EXPECT_FALSE(fs::exists(dir / "api_token.7.8.tmp"));
	EXPECT_EQ(ReadFile(dir / "api_token"), own_token);
	EXPECT_TRUE(fs::exists(dir / "api_token.tmp"));
	EXPECT_TRUE(fs::exists(dir / "api_token.12.34.tmp.bak"));
	EXPECT_TRUE(fs::exists(dir / "notes.txt"));
	EXPECT_TRUE(fs::is_directory(dir / "api_token.5.6.tmp"));
}

// Another instance may be between creating its temp file and renaming it
TEST_F(WebserverTokenFile, SweepLeavesAFreshTempFileAlone)
{
	fs::create_directories(dir);
	WriteFile(dir / "api_token.4242.1.tmp", other_token);

	EXPECT_EQ(RemoveStaleTokenTempFiles(dir), 0);
	EXPECT_TRUE(fs::exists(dir / "api_token.4242.1.tmp"));
}

TEST_F(WebserverTokenFile, SweepOfAMissingDirRemovesNothing)
{
	EXPECT_EQ(RemoveStaleTokenTempFiles(dir / "nowhere"), 0);
}

#if !defined(WIN32)
TEST_F(WebserverTokenFile, SweepLeavesASymlinkAndItsTargetAlone)
{
	fs::create_directories(dir);
	WriteFile(dir / "victim", "keep me");
	fs::create_symlink(dir / "victim", dir / "api_token.1.2.tmp");

	EXPECT_EQ(RemoveStaleTokenTempFiles(dir, std::chrono::seconds(0)), 0);
	EXPECT_EQ(ReadFile(dir / "victim"), "keep me");
	EXPECT_TRUE(fs::is_symlink(dir / "api_token.1.2.tmp"));
}
#endif

// Two instances that share a config dir and start together each write
// a whole token; neither may fail or leave a mix behind.
TEST_F(WebserverTokenFile, ConcurrentWritersBothSucceed)
{
	fs::create_directories(dir);
	std::optional<fs::path> first  = {};
	std::optional<fs::path> second = {};

	std::thread a([&] { first = WriteTokenFile(dir, own_token); });
	std::thread b([&] { second = WriteTokenFile(dir, other_token); });
	a.join();
	b.join();

	EXPECT_TRUE(first.has_value());
	EXPECT_TRUE(second.has_value());
	const auto contents = ReadFile(dir / "api_token");
	EXPECT_TRUE(contents == own_token || contents == other_token);
}

TEST_F(WebserverTokenFile, WriteReplacesAnOlderToken)
{
	ASSERT_TRUE(WriteTokenFile(dir, other_token).has_value());

	const auto path = WriteTokenFile(dir, own_token);

	ASSERT_TRUE(path.has_value());
	EXPECT_EQ(ReadFile(*path), own_token);
}

TEST_F(WebserverTokenFile, RemoveDeletesTheFileWhileItHoldsOurToken)
{
	const auto path = WriteTokenFile(dir, own_token);
	ASSERT_TRUE(path.has_value());

	EXPECT_TRUE(RemoveTokenFileIfOwned(*path, own_token));
	EXPECT_FALSE(fs::exists(*path));
}

// The case that stranded running instances: a later instance sharing
// the config dir overwrote the file, then the earlier one exited.
TEST_F(WebserverTokenFile, RemoveLeavesAFileAnotherInstanceOverwrote)
{
	const auto path = WriteTokenFile(dir, own_token);
	ASSERT_TRUE(path.has_value());
	ASSERT_TRUE(WriteTokenFile(dir, other_token).has_value());

	EXPECT_FALSE(RemoveTokenFileIfOwned(*path, own_token));
	EXPECT_EQ(ReadFile(*path), other_token);
}

TEST_F(WebserverTokenFile, RemoveLeavesAFileThatOnlyStartsWithOurToken)
{
	fs::create_directories(dir);
	const auto path = dir / "api_token";
	WriteFile(path, own_token + own_token);

	EXPECT_FALSE(RemoveTokenFileIfOwned(path, own_token));
	EXPECT_TRUE(fs::exists(path));
}

TEST_F(WebserverTokenFile, RemoveLeavesAnOversizedFile)
{
	fs::create_directories(dir);
	const auto path = dir / "api_token";
	WriteFile(path, std::string(1 << 20, 'a'));

	EXPECT_FALSE(RemoveTokenFileIfOwned(path, std::string(1 << 20, 'a')));
	EXPECT_TRUE(fs::exists(path));
}

TEST_F(WebserverTokenFile, RemoveOfAMissingFileReportsNothingRemoved)
{
	EXPECT_FALSE(RemoveTokenFileIfOwned(dir / "api_token", own_token));
}

TEST_F(WebserverTokenFile, RemoveWithAnEmptyTokenOrPathRemovesNothing)
{
	fs::create_directories(dir);
	const auto path = dir / "api_token";
	WriteFile(path, "");

	EXPECT_FALSE(RemoveTokenFileIfOwned(path, ""));
	EXPECT_FALSE(RemoveTokenFileIfOwned(fs::path(), own_token));
	EXPECT_TRUE(fs::exists(path));
}

// httplib only closes the listening socket in stop() once
// listen_after_bind() runs, so the tests run a real listener.
class RunningServer {
public:
	RunningServer()
	{
		server.set_socket_options(ExclusiveListenSocketOptions);
		port = server.bind_to_any_port("127.0.0.1");
		if (port > 0) {
			thread = std::thread(
			        [this] { server.listen_after_bind(); });
			server.wait_until_ready();
		}
	}

	~RunningServer()
	{
		server.stop();
		if (thread.joinable()) {
			thread.join();
		}
	}

	RunningServer(const RunningServer&)            = delete;
	RunningServer& operator=(const RunningServer&) = delete;

	httplib::Server server = {};
	int port               = 0;

private:
	std::thread thread = {};
};

TEST(WebserverListenSocket, SecondListenerOnTheSamePortIsRefused)
{
	const RunningServer first;
	ASSERT_GT(first.port, 0);

	httplib::Server second;
	second.set_socket_options(ExclusiveListenSocketOptions);
	EXPECT_FALSE(second.bind_to_port("127.0.0.1", first.port));
}

TEST(WebserverListenSocket, PortIsFreeAgainOnceTheListenerStops)
{
	int port = 0;
	{
		const RunningServer first;
		ASSERT_GT(first.port, 0);
		port = first.port;
	}

	httplib::Server second;
	second.set_socket_options(ExclusiveListenSocketOptions);
	ASSERT_TRUE(second.bind_to_port("127.0.0.1", port));
	auto listener = std::thread([&second] { second.listen_after_bind(); });
	second.wait_until_ready();
	second.stop();
	listener.join();
}

} // namespace

TEST(StaticDirExposesTokenDir, SameDirectoryIsExposed)
{
	const auto dir = fs::temp_directory_path() / "webserver";
	EXPECT_TRUE(StaticDirExposesTokenDir(dir, dir));
	EXPECT_TRUE(StaticDirExposesTokenDir(dir / "." / "", dir));
}

TEST(StaticDirExposesTokenDir, ParentOfTheTokenDirIsExposed)
{
	const auto conf = fs::temp_directory_path() / "conf";
	EXPECT_TRUE(StaticDirExposesTokenDir(conf, conf / "webserver"));
	EXPECT_TRUE(StaticDirExposesTokenDir(conf / "webserver" / "..",
	                                     conf / "webserver"));
}

TEST(StaticDirExposesTokenDir, UnrelatedOrNestedDirectoryIsNot)
{
	const auto base = fs::temp_directory_path();
	EXPECT_FALSE(StaticDirExposesTokenDir(base / "resources" / "webserver",
	                                      base / "conf" / "webserver"));
	EXPECT_FALSE(StaticDirExposesTokenDir(base / "conf" / "webserver" / "docs",
	                                      base / "conf" / "webserver"));
	// A shared name prefix is not a shared directory.
	EXPECT_FALSE(StaticDirExposesTokenDir(base / "conf" / "web",
	                                      base / "conf" / "webserver"));
}

class BundledDocFile : public ::testing::Test {
protected:
	void SetUp() override
	{
		std::random_device rd;
		root    = fs::temp_directory_path() /
		          ("dosbox_bundle_test_" + std::to_string(rd()));
		bundled = root / "bundled";
		fs::create_directories(bundled);
		WriteFile(bundled / "index.html", "bundled");
		WriteFile(bundled / "api.html", "bundled");
	}

	void TearDown() override
	{
		std::error_code ec;
		fs::remove_all(root, ec);
	}

	fs::path root    = {};
	fs::path bundled = {};
};

TEST_F(BundledDocFile, FilesInTheBundleCount)
{
	EXPECT_TRUE(IsBundledDocFile(bundled, "/index.html"));
	EXPECT_TRUE(IsBundledDocFile(bundled, "/api.html"));
}

TEST_F(BundledDocFile, RootStandsForIndexHtml)
{
	EXPECT_TRUE(IsBundledDocFile(bundled, "/"));

	fs::remove(bundled / "index.html");
	EXPECT_FALSE(IsBundledDocFile(bundled, "/"));
}

// The case the check exists for: the bundle lacks a page and the config
// directory has one of that name. Without a token it must not be served.
TEST_F(BundledDocFile, PageMissingFromTheBundleDoesNotCount)
{
	const auto config = root / "config";
	fs::create_directories(config);
	WriteFile(config / "control.html", "planted");

	EXPECT_FALSE(IsBundledDocFile(bundled, "/control.html"));
}

TEST_F(BundledDocFile, NoBundleMeansNothingCounts)
{
	EXPECT_FALSE(IsBundledDocFile(fs::path(), "/index.html"));
	EXPECT_FALSE(IsBundledDocFile(fs::path(), "/"));
}

TEST_F(BundledDocFile, DirectoriesAndNestedOrOddPathsDoNotCount)
{
	fs::create_directories(bundled / "sub");
	WriteFile(bundled / "sub" / "index.html", "nested");
	WriteFile(root / "outside.html", "outside");

	EXPECT_FALSE(IsBundledDocFile(bundled, "/sub"));
	EXPECT_FALSE(IsBundledDocFile(bundled, "/sub/index.html"));
	EXPECT_FALSE(IsBundledDocFile(bundled, "/../outside.html"));
	EXPECT_FALSE(IsBundledDocFile(bundled, "/.."));
	EXPECT_FALSE(IsBundledDocFile(bundled, "/."));
	EXPECT_FALSE(IsBundledDocFile(bundled, "/..\\outside.html"));
	EXPECT_FALSE(IsBundledDocFile(bundled, ""));
	EXPECT_FALSE(IsBundledDocFile(bundled, "index.html"));
	EXPECT_FALSE(IsBundledDocFile(bundled, std::string("/index.html\0.png", 16)));
}
