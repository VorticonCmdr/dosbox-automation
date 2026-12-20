// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/private/instance_files.h"

#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <system_error>
#include <thread>

#include <gtest/gtest.h>

using Webserver::ExclusiveListenSocketOptions;
using Webserver::RemoveTokenFileIfOwned;
using Webserver::StaticDirExposesTokenDir;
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
