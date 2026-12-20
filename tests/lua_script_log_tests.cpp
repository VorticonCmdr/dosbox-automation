// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "lua/lua_bridge_commands.h"
#include "lua/lua_debug_log.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace {

namespace fs = std::filesystem;

fs::path MakeTempDir()
{
	std::random_device rd = {};
	auto dist             = std::uniform_int_distribution<uint64_t>();
	for (int attempt = 0; attempt < 16; ++attempt) {
		const auto name = "lua_script_log_" + std::to_string(dist(rd));
		const auto candidate = fs::temp_directory_path() / name;
		std::error_code ec   = {};
		if (fs::create_directory(candidate, ec) && !ec) {
			return candidate;
		}
	}
	return {};
}

// -- DebugLog --

class DebugLogTest : public testing::Test {
protected:
	fs::path tmp_dir = {};
	Lua::DebugLog log;

	void SetUp() override
	{
		tmp_dir = MakeTempDir();
		ASSERT_FALSE(tmp_dir.empty());
	}

	void TearDown() override
	{
		if (!tmp_dir.empty() && fs::exists(tmp_dir)) {
			fs::remove_all(tmp_dir);
		}
	}
};

TEST_F(DebugLogTest, OpenReportsOpenAndAPath)
{
	ASSERT_TRUE(log.Open(tmp_dir.string(), "myscript"));
	EXPECT_TRUE(log.IsOpen());
	EXPECT_FALSE(log.FilePath().empty());
	EXPECT_NE(log.FilePath().find("myscript"), std::string::npos);
}

TEST_F(DebugLogTest, CloseStopsWritingButKeepsReportingTheSamePath)
{
	ASSERT_TRUE(log.Open(tmp_dir.string(), "myscript"));
	const auto path = log.FilePath();

	log.Close();

	EXPECT_FALSE(log.IsOpen());
	EXPECT_EQ(log.FilePath(), path);
}

TEST_F(DebugLogTest, OpenAfterCloseReplacesThePathWithAFreshOne)
{
	ASSERT_TRUE(log.Open(tmp_dir.string(), "first"));
	const auto first_path = log.FilePath();
	log.Close();

	ASSERT_TRUE(log.Open(tmp_dir.string(), "second"));
	EXPECT_NE(log.FilePath(), first_path);
	EXPECT_NE(log.FilePath().find("second"), std::string::npos);
}

std::string ReadWholeFile(const std::string& path)
{
	std::ifstream in(path, std::ios::binary);
	return {std::istreambuf_iterator<char>(in),
	        std::istreambuf_iterator<char>()};
}

// The timestamp in the name has one-second resolution. Reopening under
// the same script name within that second must not reuse the file.
TEST_F(DebugLogTest, ReopeningInTheSameSecondDoesNotOverwriteTheEarlierLog)
{
	std::vector<std::string> paths = {};
	for (int run = 0; run < 5; ++run) {
		ASSERT_TRUE(log.Open(tmp_dir.string(), "same"));
		log.Trace(0, "run %d", run);
		log.Close();
		paths.push_back(log.FilePath());
	}

	for (size_t run = 0; run < paths.size(); ++run) {
		EXPECT_EQ(std::count(paths.begin(), paths.end(), paths[run]), 1);

		const auto name = fs::path(paths[run]).filename().string();
		EXPECT_TRUE(name.starts_with("lua-debug-")) << name;
		EXPECT_TRUE(name.ends_with("-same.log")) << name;

		EXPECT_NE(ReadWholeFile(paths[run]).find("run " + std::to_string(run)),
		          std::string::npos);
	}
}

TEST_F(DebugLogTest, ALogLeftByAnotherProcessIsNotTruncated)
{
	ASSERT_TRUE(log.Open(tmp_dir.string(), "shared"));
	log.Trace(0, "first process");
	log.Close();
	const auto first_path = log.FilePath();

	// A second instance knows nothing of the first one's files.
	Lua::DebugLog other;
	for (int attempt = 0; attempt < 3; ++attempt) {
		ASSERT_TRUE(other.Open(tmp_dir.string(), "shared"));
		EXPECT_NE(other.FilePath(), first_path);
		other.Close();
	}

	EXPECT_NE(ReadWholeFile(first_path).find("first process"), std::string::npos);
}

TEST_F(DebugLogTest, NeverOpenedReportsNoPath)
{
	EXPECT_FALSE(log.IsOpen());
	EXPECT_TRUE(log.FilePath().empty());
}

// -- LuaLogCommand::Execute --

class LuaLogCommandTest : public testing::Test {
protected:
	fs::path tmp_dir = {};

	void SetUp() override
	{
		tmp_dir = MakeTempDir();
		ASSERT_FALSE(tmp_dir.empty());
	}

	void TearDown() override
	{
		// ScriptManager::Instance() is a process-wide singleton -
		// leaving it pointed at a directory this test is about to
		// delete would break whichever test runs next and touches it.
		auto& mgr = Lua::ScriptManager::Instance();
		mgr.Log().Close();
		mgr.Params() = Lua::ScriptParams{};
		mgr.Engine().Reset();

		if (!tmp_dir.empty() && fs::exists(tmp_dir)) {
			fs::remove_all(tmp_dir);
		}
	}

	// Real, successful compile - the gate this item's fix added
	// (mgr.Engine().HasLoadedScript()) needs a genuinely loaded script,
	// not just Params()/Log() poked directly. Never touches
	// get_config_dir() (unlike a debug=true LuaLoadCommand::Execute),
	// so it's safe to call outside a full engine/webserver bring-up.
	void LoadValidScript(const std::string& name)
	{
		auto& mgr = Lua::ScriptManager::Instance();
		const auto r = mgr.Engine().LoadScript("dosbox.output.ok = 1", name);
		ASSERT_TRUE(r.ok) << r.error;
	}
};

TEST_F(LuaLogCommandTest, ReportsNoLogWhenNoScriptIsLoaded)
{
	Lua::LuaLogCommand cmd;
	cmd.Execute();
	EXPECT_TRUE(cmd.log_path.empty());
	EXPECT_FALSE(cmd.debug_script_loaded);
}

TEST_F(LuaLogCommandTest, ReportsNoLogWhenTheLoadedScriptIsNotADebugScript)
{
	LoadValidScript("test");
	auto& mgr          = Lua::ScriptManager::Instance();
	mgr.Params().debug = false;

	Lua::LuaLogCommand cmd;
	cmd.Execute();
	EXPECT_TRUE(cmd.log_path.empty());
}

TEST_F(LuaLogCommandTest, ReportsThePathWhileTheDebugLogIsOpen)
{
	LoadValidScript("test");
	auto& mgr          = Lua::ScriptManager::Instance();
	mgr.Params().debug = true;
	ASSERT_TRUE(mgr.Log().Open(tmp_dir.string(), "test"));

	Lua::LuaLogCommand cmd;
	cmd.Execute();
	EXPECT_EQ(cmd.log_path, mgr.Log().FilePath());
	EXPECT_FALSE(cmd.log_path.empty());
	EXPECT_TRUE(cmd.debug_script_loaded);
}

TEST_F(LuaLogCommandTest, StillReportsThePathAfterTheScriptFinishesAndCloses)
{
	// Reproduces the exact scenario this item exists for: an agent
	// polling script/status after a debug script completes or errors,
	// then wanting to read the log through script/log.
	LoadValidScript("test");
	auto& mgr          = Lua::ScriptManager::Instance();
	mgr.Params().debug = true;
	ASSERT_TRUE(mgr.Log().Open(tmp_dir.string(), "test"));
	const auto path = mgr.Log().FilePath();

	mgr.Log().Close();

	Lua::LuaLogCommand cmd;
	cmd.Execute();
	EXPECT_EQ(cmd.log_path, path);
}

TEST_F(LuaLogCommandTest, StopsReportingThePathOnceANonDebugScriptReplacesIt)
{
	LoadValidScript("old");
	auto& mgr          = Lua::ScriptManager::Instance();
	mgr.Params().debug = true;
	ASSERT_TRUE(mgr.Log().Open(tmp_dir.string(), "old"));
	mgr.Log().Close();

	// A fresh load with debug=false: LuaLoadCommand::Execute does this
	// exact sequence (params.debug false -> mgr.Log().Close(), no Open).
	LoadValidScript("new");
	mgr.Params().debug = false;
	mgr.Log().Close();

	Lua::LuaLogCommand cmd;
	cmd.Execute();
	EXPECT_TRUE(cmd.log_path.empty());
}

TEST_F(LuaLogCommandTest, DropsThePathWhenAReloadResetsTheEngineWithoutLoadingAnything)
{
	// mgr.Engine().Reset() is what LuaLoadCommand::Execute calls before
	// every load attempt, success or failure - this isolates that half
	// of the real bug (see the next test for the full reload-failure
	// reproduction via the real LuaLoadCommand).
	LoadValidScript("old");
	auto& mgr          = Lua::ScriptManager::Instance();
	mgr.Params().debug = true;
	ASSERT_TRUE(mgr.Log().Open(tmp_dir.string(), "old"));
	mgr.Log().Close();
	ASSERT_TRUE(mgr.Engine().HasLoadedScript());

	mgr.Engine().Reset();
	ASSERT_FALSE(mgr.Engine().HasLoadedScript());

	Lua::LuaLogCommand cmd;
	cmd.Execute();
	EXPECT_TRUE(cmd.log_path.empty());
}

TEST_F(LuaLogCommandTest, FailedReloadKeepsThePreviousScriptAndItsLog)
{
	// A script that does not compile must not destroy the one that is
	// loaded. LuaLoadCommand::Execute used to reset the engine and
	// commit the new parameters before compiling.
	LoadValidScript("first");
	auto& mgr          = Lua::ScriptManager::Instance();
	mgr.Params()       = Lua::ScriptParams{.name = "first", .debug = true};
	ASSERT_TRUE(mgr.Log().Open(tmp_dir.string(), "first"));
	const auto first_log = mgr.Log().FilePath();

	// A failing load never reaches the debug-log-open code, so this is
	// safe to call directly - see ReadLogTailTest/DebugLogTest's own
	// comments on why a *successful* debug=true LuaLoadCommand::Execute
	// is not.
	Lua::LuaLoadCommand cmd("this is not valid lua (((",
	                        Lua::ScriptParams{.name = "second", .debug = false});
	cmd.Execute();
	ASSERT_FALSE(cmd.error.empty());

	EXPECT_TRUE(mgr.Engine().HasLoadedScript());
	EXPECT_EQ(mgr.Params().name, "first");
	EXPECT_TRUE(mgr.Params().debug);
	EXPECT_TRUE(mgr.Log().IsOpen());

	Lua::LuaLogCommand logCmd;
	logCmd.Execute();
	EXPECT_TRUE(logCmd.debug_script_loaded);
	EXPECT_EQ(logCmd.log_path, first_log);
}

// -- LuaStatusCommand::Execute (log_path gate only) --

class LuaStatusCommandLogPathTest : public testing::Test {
protected:
	fs::path tmp_dir = {};

	void SetUp() override
	{
		tmp_dir = MakeTempDir();
		ASSERT_FALSE(tmp_dir.empty());
	}

	void TearDown() override
	{
		auto& mgr = Lua::ScriptManager::Instance();
		mgr.Log().Close();
		mgr.Params() = Lua::ScriptParams{};
		mgr.Engine().Reset();

		if (!tmp_dir.empty() && fs::exists(tmp_dir)) {
			fs::remove_all(tmp_dir);
		}
	}

	void LoadValidScript(const std::string& name)
	{
		auto& mgr = Lua::ScriptManager::Instance();
		const auto r = mgr.Engine().LoadScript("dosbox.output.ok = 1", name);
		ASSERT_TRUE(r.ok) << r.error;
	}
};

TEST_F(LuaStatusCommandLogPathTest, OmitsLogPathWhenNoScriptIsLoaded)
{
	Lua::LuaStatusCommand cmd;
	cmd.Execute();
	EXPECT_TRUE(cmd.result.log_path.empty());
}

TEST_F(LuaStatusCommandLogPathTest, ReportsLogPathWhileTheDebugLogIsOpen)
{
	LoadValidScript("test");
	auto& mgr          = Lua::ScriptManager::Instance();
	mgr.Params().debug = true;
	ASSERT_TRUE(mgr.Log().Open(tmp_dir.string(), "test"));

	Lua::LuaStatusCommand cmd;
	cmd.Execute();
	EXPECT_EQ(cmd.result.log_path, mgr.Log().FilePath());
}

TEST_F(LuaStatusCommandLogPathTest, StillReportsLogPathAfterTheScriptFinishesAndCloses)
{
	LoadValidScript("test");
	auto& mgr          = Lua::ScriptManager::Instance();
	mgr.Params().debug = true;
	ASSERT_TRUE(mgr.Log().Open(tmp_dir.string(), "test"));
	const auto path = mgr.Log().FilePath();
	mgr.Log().Close();

	Lua::LuaStatusCommand cmd;
	cmd.Execute();
	EXPECT_EQ(cmd.result.log_path, path);
}

TEST_F(LuaStatusCommandLogPathTest,
       AgreesWithLuaLogCommandOnAvailabilityAfterAFailedReload)
{
	// The specific property an adversarial review flagged as untested:
	// script/status and script/log must never disagree about whether a
	// log is currently available.
	LoadValidScript("first");
	auto& mgr    = Lua::ScriptManager::Instance();
	mgr.Params() = Lua::ScriptParams{.name = "first", .debug = true};
	ASSERT_TRUE(mgr.Log().Open(tmp_dir.string(), "first"));
	mgr.Log().Close();

	Lua::LuaLoadCommand loadCmd("this is not valid lua (((",
	                            Lua::ScriptParams{.name  = "second",
	                                              .debug = true});
	loadCmd.Execute();
	ASSERT_FALSE(loadCmd.error.empty());

	Lua::LuaStatusCommand statusCmd;
	statusCmd.Execute();
	Lua::LuaLogCommand logCmd;
	logCmd.Execute();

	// The failed load changed nothing: both still describe "first".
	EXPECT_EQ(statusCmd.result.log_path, logCmd.log_path);
	EXPECT_FALSE(statusCmd.result.log_path.empty());
	EXPECT_EQ(statusCmd.result.name, "first");
}

// -- ReadLogTail --

class ReadLogTailTest : public testing::Test {
protected:
	fs::path tmp_dir = {};

	void SetUp() override
	{
		tmp_dir = MakeTempDir();
		ASSERT_FALSE(tmp_dir.empty());
	}

	void TearDown() override
	{
		if (!tmp_dir.empty() && fs::exists(tmp_dir)) {
			fs::remove_all(tmp_dir);
		}
	}

	fs::path WriteFile(const std::string& name, const std::string& content)
	{
		const auto path = tmp_dir / name;
		std::ofstream f(path, std::ios::binary);
		f << content;
		return path;
	}
};

TEST_F(ReadLogTailTest, NonexistentFileReturnsNullopt)
{
	bool truncated    = false;
	const auto result = Lua::ReadLogTail((tmp_dir / "missing.log").string(),
	                                     truncated);
	EXPECT_FALSE(result.has_value());
}

TEST_F(ReadLogTailTest, SmallFileReadsInFullAndReportsNotTruncated)
{
	const auto path = WriteFile("small.log", "hello debug log\n");

	bool truncated    = false;
	const auto result = Lua::ReadLogTail(path.string(), truncated);
	ASSERT_TRUE(result.has_value());
	EXPECT_EQ(*result, "hello debug log\n");
	EXPECT_FALSE(truncated);
}

TEST_F(ReadLogTailTest, EmptyFileReadsAsEmptyAndNotTruncated)
{
	const auto path = WriteFile("empty.log", "");

	bool truncated    = false;
	const auto result = Lua::ReadLogTail(path.string(), truncated);
	ASSERT_TRUE(result.has_value());
	EXPECT_TRUE(result->empty());
	EXPECT_FALSE(truncated);
}

TEST_F(ReadLogTailTest, FileExactlyAtTheCapIsNotTruncated)
{
	const std::string content(Lua::MaxLogTailBytes, 'x');
	const auto path = WriteFile("exact.log", content);

	bool truncated    = false;
	const auto result = Lua::ReadLogTail(path.string(), truncated);
	ASSERT_TRUE(result.has_value());
	EXPECT_EQ(result->size(), Lua::MaxLogTailBytes);
	EXPECT_FALSE(truncated);
}

TEST_F(ReadLogTailTest, OversizedFileKeepsOnlyTheTailAndReportsTruncated)
{
	// Distinct prefix/suffix bytes so a boundary-arithmetic error (off
	// by one on the seek offset) shows up as wrong content, not just a
	// wrong length.
	const std::string prefix(1000, 'a');
	const std::string tail(Lua::MaxLogTailBytes, 'b');
	const auto path = WriteFile("oversized.log", prefix + tail);

	bool truncated    = false;
	const auto result = Lua::ReadLogTail(path.string(), truncated);
	ASSERT_TRUE(result.has_value());
	EXPECT_TRUE(truncated);
	EXPECT_EQ(result->size(), Lua::MaxLogTailBytes);
	EXPECT_EQ(*result, tail);
}

// -- DebugLog bounds what a script can write --

size_t CountLines(const std::string& text)
{
	return static_cast<size_t>(std::count(text.begin(), text.end(), '\n'));
}

TEST_F(DebugLogTest, OpenFailsWithoutThrowingWhenTheDirectoryCannotBeCreated)
{
	// A regular file where a directory is needed.
	const auto blocker = tmp_dir / "blocker";
	std::ofstream(blocker) << "x";

	bool opened = true;
	EXPECT_NO_THROW(opened = log.Open((blocker / "logs").string(), "script"));
	EXPECT_FALSE(opened);
	EXPECT_FALSE(log.IsOpen());
	EXPECT_TRUE(log.FilePath().empty());
}

TEST_F(DebugLogTest, FailedOpenForgetsThePathOfTheEarlierLog)
{
	ASSERT_TRUE(log.Open(tmp_dir.string(), "first"));
	ASSERT_FALSE(log.FilePath().empty());

	const auto blocker = tmp_dir / "blocker";
	std::ofstream(blocker) << "x";
	EXPECT_FALSE(log.Open((blocker / "logs").string(), "second"));
	EXPECT_TRUE(log.FilePath().empty());
}

TEST_F(DebugLogTest, TraceKeepsScriptTextOnOneLine)
{
	ASSERT_TRUE(log.Open(tmp_dir.string(), "forge"));
	const auto header_lines = CountLines(ReadWholeFile(log.FilePath()));

	log.Trace(1,
	          "dosbox.log(\"%s\")",
	          "real\n[F:99999 T:00:00:00.000] script completed: ok");
	log.TraceMessage(2, "msg\r\nsecond line");
	log.Close();

	const auto content = ReadWholeFile(log.FilePath());
	EXPECT_EQ(CountLines(content), header_lines + 2);
	EXPECT_NE(content.find("real\\n[F:99999"), std::string::npos);
	EXPECT_NE(content.find("msg\\r\\nsecond line"), std::string::npos);
}

TEST_F(DebugLogTest, TraceTruncatesLongArguments)
{
	ASSERT_TRUE(log.Open(tmp_dir.string(), "long"));
	const std::string huge(1024 * 1024, 'x');

	log.Trace(1, "dosbox.type(\"%s\")", huge.c_str());
	log.TraceMessage(2, huge);
	log.Close();

	const auto content = ReadWholeFile(log.FilePath());
	EXPECT_LT(content.size(), 4 * Lua::DebugLog::MaxLineBytes);
	EXPECT_NE(content.find("(truncated)"), std::string::npos);
}

TEST_F(DebugLogTest, TraceMessageStopsAtItsLengthNotAtATerminator)
{
	ASSERT_TRUE(log.Open(tmp_dir.string(), "view"));
	const std::string text = "visible-hidden";

	log.TraceMessage(1, std::string_view(text).substr(0, 7));
	log.Close();

	const auto content = ReadWholeFile(log.FilePath());
	EXPECT_NE(content.find("debugmsg: visible\n"), std::string::npos);
	EXPECT_EQ(content.find("hidden"), std::string::npos);
}

TEST_F(DebugLogTest, FileSizeIsCappedPerRun)
{
	ASSERT_TRUE(log.Open(tmp_dir.string(), "flood"));
	const std::string line(900, 'x');

	// About 27 MB of trace lines if nothing stopped them.
	for (int i = 0; i < 30000; ++i) {
		log.Trace(static_cast<uint64_t>(i), "%s", line.c_str());
	}
	EXPECT_TRUE(log.IsOpen());
	log.Close();

	const auto size = fs::file_size(log.FilePath());
	EXPECT_LE(size,
	          static_cast<uintmax_t>(Lua::DebugLog::MaxFileBytes) +
	                  2 * Lua::DebugLog::MaxLineBytes);
	EXPECT_NE(ReadWholeFile(log.FilePath()).find("log size limit reached"),
	          std::string::npos);
}

TEST_F(DebugLogTest, ReopeningStartsANewSizeBudget)
{
	ASSERT_TRUE(log.Open(tmp_dir.string(), "flood"));
	const std::string line(900, 'x');
	for (int i = 0; i < 30000; ++i) {
		log.Trace(static_cast<uint64_t>(i), "%s", line.c_str());
	}

	ASSERT_TRUE(log.Open(tmp_dir.string(), "again"));
	log.Trace(1, "after reopen");
	log.Close();

	EXPECT_NE(ReadWholeFile(log.FilePath()).find("after reopen"),
	          std::string::npos);
}

// -- Load, start and status through the script manager --

class ScriptLifecycleTest : public testing::Test {
protected:
	void SetUp() override
	{
		ResetManager();
	}

	void TearDown() override
	{
		ResetManager();
	}

	static void ResetManager()
	{
		auto& mgr = Lua::ScriptManager::Instance();
		mgr.Coroutine().Stop();
		mgr.Log().Close();
		mgr.Params() = Lua::ScriptParams{};
		mgr.Engine().Reset();
	}

	static std::string Load(const std::string& source, const std::string& name)
	{
		Lua::LuaLoadCommand cmd(source, Lua::ScriptParams{.name = name});
		cmd.Execute();
		return cmd.error;
	}

	static std::string Start()
	{
		Lua::LuaStartCommand cmd;
		cmd.Execute();
		return cmd.error;
	}

	static Lua::LuaStatusResult Status()
	{
		Lua::LuaStatusCommand cmd;
		cmd.Execute();
		return cmd.result;
	}

	static Lua::ScriptState RunFrames(const uint64_t count)
	{
		auto& mgr = Lua::ScriptManager::Instance();
		for (uint64_t frame = 1; frame <= count; ++frame) {
			mgr.DispatchFrame(frame);
		}
		return mgr.Coroutine().State();
	}
};

TEST_F(ScriptLifecycleTest, LoadReportsLoadedAndDropsThePreviousError)
{
	ASSERT_TRUE(Load("error('old failure')", "old").empty());
	ASSERT_TRUE(Start().empty());
	ASSERT_EQ(RunFrames(1), Lua::ScriptState::Error);
	ASSERT_NE(Status().error.find("old failure"), std::string::npos);

	ASSERT_TRUE(Load("dosbox.output.ok = true", "new").empty());

	// A script_done wait issued now must keep waiting: Loaded is not a
	// terminal state, the stale Error was.
	const auto status = Status();
	EXPECT_EQ(status.state, Lua::ScriptState::Loaded);
	EXPECT_TRUE(status.error.empty());
	EXPECT_EQ(status.name, "new");
	EXPECT_EQ(status.frame, 0u);
	EXPECT_TRUE(status.output.IsEmpty());
}

TEST_F(ScriptLifecycleTest, FailedLoadKeepsThePreviousScriptRunnable)
{
	ASSERT_TRUE(Load("dosbox.output.which = 'first'", "first").empty());

	const auto error = Load("this is not valid lua (((", "second");
	EXPECT_FALSE(error.empty());

	EXPECT_EQ(Status().name, "first");
	EXPECT_EQ(Status().state, Lua::ScriptState::Loaded);

	ASSERT_TRUE(Start().empty());
	EXPECT_EQ(RunFrames(1), Lua::ScriptState::Completed);

	const auto status = Status();
	ASSERT_EQ(status.output.object_value.size(), 1u);
	EXPECT_EQ(status.output.object_value[0].second.string_value, "first");
}

TEST_F(ScriptLifecycleTest, LoadIsRefusedWhileAScriptRuns)
{
	ASSERT_TRUE(Load("dosbox.wait_frames(1000)", "running").empty());
	ASSERT_TRUE(Start().empty());
	ASSERT_EQ(RunFrames(1), Lua::ScriptState::Yielded);

	EXPECT_NE(Load("return 1", "intruder").find("already running"),
	          std::string::npos);
	EXPECT_EQ(Status().name, "running");
	EXPECT_EQ(Status().state, Lua::ScriptState::Yielded);
}

TEST_F(ScriptLifecycleTest, SecondStartSeesNothingOfTheFirstRun)
{
	ASSERT_TRUE(Load("assert(leaked == nil, 'dirty state')\n"
	                 "assert(string.rep and math.floor, 'library tables not restored')\n"
	                 "leaked = true\n"
	                 "string.rep = nil\n"
	                 "math.floor = nil\n"
	                 "dosbox.output.runs = 1\n",
	                 "rerun")
	                    .empty());

	ASSERT_TRUE(Start().empty());
	ASSERT_EQ(RunFrames(1), Lua::ScriptState::Completed) << Status().error;

	ASSERT_TRUE(Start().empty());
	EXPECT_EQ(RunFrames(1), Lua::ScriptState::Completed) << Status().error;
}

TEST_F(ScriptLifecycleTest, SeedGivesEveryRunTheSameNumbers)
{
	Lua::LuaLoadCommand cmd("dosbox.output.value = math.random(1, 1000000)",
	                        Lua::ScriptParams{.name = "seeded", .seed = 42});
	cmd.Execute();
	ASSERT_TRUE(cmd.error.empty());

	ASSERT_TRUE(Start().empty());
	ASSERT_EQ(RunFrames(1), Lua::ScriptState::Completed);
	const auto first = Status().output.object_value.at(0).second.int_value;

	// The second start runs in a new state, which is seeded again.
	ASSERT_TRUE(Start().empty());
	ASSERT_EQ(RunFrames(1), Lua::ScriptState::Completed);
	EXPECT_EQ(Status().output.object_value.at(0).second.int_value, first);
}

TEST_F(ScriptLifecycleTest, StartWithNothingLoadedIsAnError)
{
	EXPECT_EQ(Start(), "no script loaded");
}

TEST_F(ScriptLifecycleTest, HugeErrorDoesNotBloatTheStatus)
{
	ASSERT_TRUE(Load("error(string.rep('x', 4 * 1024 * 1024))", "huge").empty());
	ASSERT_TRUE(Start().empty());
	ASSERT_EQ(RunFrames(1), Lua::ScriptState::Error);

	EXPECT_LE(Status().error.size(), Lua::MaxErrorMessageBytes + 32);
}

TEST_F(ScriptLifecycleTest, StatusSurvivesAScriptThatRemovedTheOutputTable)
{
	ASSERT_TRUE(Load("dosbox.output = nil", "no-output").empty());
	ASSERT_TRUE(Start().empty());
	ASSERT_EQ(RunFrames(1), Lua::ScriptState::Completed);
	EXPECT_TRUE(Status().output.IsEmpty());

	ASSERT_TRUE(Load("dosbox = nil", "no-dosbox").empty());
	ASSERT_TRUE(Start().empty());
	ASSERT_EQ(RunFrames(1), Lua::ScriptState::Completed);
	EXPECT_TRUE(Status().output.IsEmpty());
}

// -- Rate limiter --

TEST(ScriptRateLimiter, RefundGivesTheSlotBack)
{
	Lua::ScriptRateLimiter limiter;
	int64_t retry_after_ms = 0;

	ASSERT_FALSE(limiter.ShouldReject(retry_after_ms));
	ASSERT_TRUE(limiter.ShouldReject(retry_after_ms));
	EXPECT_GT(retry_after_ms, 0);

	// The accepted load never reached the emulation thread.
	limiter.Refund();
	EXPECT_FALSE(limiter.ShouldReject(retry_after_ms));
	EXPECT_TRUE(limiter.ShouldReject(retry_after_ms));
}

TEST(ScriptRateLimiter, FailedLoadShortensTheWaitButKeepsAFloor)
{
	Lua::ScriptRateLimiter limiter;
	int64_t retry_after_ms = 0;

	ASSERT_FALSE(limiter.ShouldReject(retry_after_ms));
	limiter.RefundFailedLoad();

	// Hammering the compiler with broken scripts is still refused.
	ASSERT_TRUE(limiter.ShouldReject(retry_after_ms));
	EXPECT_GT(retry_after_ms, 0);
	EXPECT_LE(retry_after_ms, Lua::ScriptRateLimiter::FailedLoadIntervalMs);

	std::this_thread::sleep_for(std::chrono::milliseconds(
	        Lua::ScriptRateLimiter::FailedLoadIntervalMs + 20));
	EXPECT_FALSE(limiter.ShouldReject(retry_after_ms));

	// That one was not refunded and holds the slot for the full interval.
	ASSERT_TRUE(limiter.ShouldReject(retry_after_ms));
	EXPECT_GT(retry_after_ms, Lua::ScriptRateLimiter::FailedLoadIntervalMs);
}

TEST(ScriptRateLimiter, FailedLoadDoesNotShortenTheWindowOfAnEarlierLoad)
{
	Lua::ScriptRateLimiter limiter;
	int64_t retry_after_ms = 0;

	// Nothing was ever accepted: a stray refund changes nothing.
	limiter.RefundFailedLoad();
	ASSERT_FALSE(limiter.ShouldReject(retry_after_ms));

	// Nor does a second refund for the same load.
	limiter.RefundFailedLoad();
	limiter.RefundFailedLoad();
	EXPECT_TRUE(limiter.ShouldReject(retry_after_ms));
}

TEST(ScriptRateLimiter, RefundDoesNotOpenTheWindowOfAnEarlierLoad)
{
	Lua::ScriptRateLimiter limiter;
	int64_t retry_after_ms = 0;

	// Nothing was ever accepted: a stray refund changes nothing.
	limiter.Refund();
	ASSERT_FALSE(limiter.ShouldReject(retry_after_ms));
	EXPECT_TRUE(limiter.ShouldReject(retry_after_ms));
}
} // namespace
