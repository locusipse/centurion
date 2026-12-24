// Exercises the Claude runner version 2, `agent.run/claude-headless@2`, with commands under a grant against
// the fake `claude`'s `stream-json` scenarios and a temporary git repository: the argv and the environment the fake
// sees, the commands recorded from the stream, denied commands that do not end the call, the stream evidence beside the
// cast, and the 8 MiB stream bound. No model is called.
#include <catch2/catch_test_macros.hpp>

#include <stdlib.h>

import std;
import centurion.engine.crypto;
import centurion.capabilities.agent_contract;
import centurion.capabilities.agent_run;
import centurion.capabilities.call_processes;

namespace {

namespace contract = centurion::capabilities::agent_contract;
namespace runner   = centurion::capabilities::agent_run;
using contract::outcome;

// The tool names of a call's refused tool uses.
[[maybe_unused]] auto denied_tools(std::vector<contract::permission_denial> const& denials) -> std::vector<std::string> {
  auto names = std::vector<std::string>{};
  for (auto const& denial : denials) {
    names.push_back(denial.tool_);
  }
  return names;
}

auto shell(std::string const& command) -> int {
  return std::system(command.c_str());
}

auto read(std::filesystem::path const& path) -> std::string {
  auto file = std::ifstream(path, std::ios::binary);
  return {std::istreambuf_iterator<char>{file}, {}};
}

auto uuid() -> std::string {
  auto text = centurion::engine::crypto::random_hex_token();
  while (text.size() < 32) {
    text += centurion::engine::crypto::random_hex_token();
  }
  return text.substr(0, 8) + "-" + text.substr(8, 4) + "-4" + text.substr(13, 3) + "-8" + text.substr(17, 3) + "-" +
         text.substr(20, 12);
}

constexpr auto grant_tail =
    R"(","vendors":["claude"],"models":{"claude":["haiku"]},"efforts":{"claude":["low"]},"tools":["Read","Grep","Glob","Edit"],"max_budget_usd":1,"max_deadline_ms":1200000,"commands":{"claude":{"prefixes":[["make","test"]],"max_command_ms":300000}}})";

/// A temporary directory with a git repository, the fake claude and its log.
class fixture {
  std::filesystem::path _root;

public:
  std::filesystem::path repository_;
  std::filesystem::path worktrees_;
  std::filesystem::path evidence_;
  std::filesystem::path log_;
  std::filesystem::path temp_root_;
  runner::options       settings_;

  fixture() {
    auto error = std::error_code{};
    _root      = std::filesystem::canonical(std::filesystem::temp_directory_path(), error) /
                 ("centurion-claude-commands-" + centurion::engine::crypto::random_hex_token());
    REQUIRE(std::filesystem::create_directory(_root));
    repository_ = _root / "repo";
    worktrees_  = _root / "state" / "worktrees";
    evidence_   = _root / "state" / "evidence";
    log_        = _root / "fake.log";
    REQUIRE(std::filesystem::create_directories(repository_));
    {
      auto out = std::ofstream(repository_ / "NOTES.md");
      out << "The colour of the sky in this repo is teal.\n";
    }
    auto const dir = repository_.string();
    REQUIRE(shell("git init -q -b main '" + dir + "' && git -C '" + dir + "' add -A && git -C '" + dir +
                  "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init") == 0);
    settings_.claude_ = CENTURION_FAKE_CLAUDE;
    // A process the host selects when a call ends must be one the test recorded; any other fails the test.
    settings_.call_anchor_ = CENTURION_CALL_ANCHOR;
    settings_.end_process_ = centurion::capabilities::call_processes::signal_only_recorded(
        _root / "pids", std::chrono::system_clock::now(),
        [](int pid) { FAIL_CHECK("the host selected a process the test did not record: " << pid); });
    settings_.worktrees_root_ = worktrees_;
    settings_.evidence_root_  = evidence_;
    settings_.environment_    = {{"FAKE_CLAUDE_LOG", log_.string()}};
    temp_root_                = _root / "claude-tmp";
    REQUIRE(std::filesystem::create_directories(temp_root_ / "other-session"));
    REQUIRE(std::filesystem::create_directories(temp_root_ / "a-scratchpad"));
    auto touched                 = std::ofstream(temp_root_ / "a-file");
    settings_.claude_temp_roots_ = {temp_root_};
  }
  ~fixture() {
    auto error = std::error_code{};
    std::filesystem::remove_all(_root, error);
  }
  fixture(fixture const&)                    = delete;
  auto operator=(fixture const&) -> fixture& = delete;

  auto limits() const -> contract::limits {
    auto checked = contract::validate_limits(R"({"repository":")" + repository_.string() + grant_tail);
    REQUIRE(checked.has_value());
    return *checked;
  }

  auto call(std::string const& prompt, std::string_view extra = R"(,"commands":true)") const -> contract::input {
    auto const text = R"({"contract":2,"vendor":"claude","prompt":")" + prompt +
                      R"(","model":"haiku","effort":"low","max_budget_usd":0.5,"deadline_ms":600000)" + std::string{extra} + "}";
    auto       checked = contract::validate_input(text, limits());
    INFO(text << (checked ? std::string{} : checked.error()));
    REQUIRE(checked.has_value());
    return *checked;
  }

  static auto scope() -> runner::scope {
    return {.root_run_id_ = uuid(), .run_id_ = "run-" + uuid(), .activity_id_ = "act-" + uuid(), .origin_ = "file"};
  }

  auto run(runner::scope const& where, contract::input const& input) const -> contract::result {
    auto result = runner::run(where, input, limits(), settings_);
    REQUIRE(result.has_value());
    return *result;
  }

  /// The calls the fake logged: each is its lines after `call`.
  auto calls() const -> std::vector<std::vector<std::string>> {
    auto out  = std::vector<std::vector<std::string>>{};
    auto file = std::ifstream(log_);
    auto line = std::string{};
    while (std::getline(file, line)) {
      if (line == "call") {
        out.emplace_back();
      } else if (!out.empty()) {
        out.back().push_back(line);
      }
    }
    return out;
  }
};

auto with_prefix(std::vector<std::string> const& lines, std::string_view prefix) -> std::vector<std::string> {
  auto out = std::vector<std::string>{};
  for (auto const& line : lines) {
    if (line.starts_with(prefix)) {
      out.push_back(line.substr(prefix.size()));
    }
  }
  return out;
}

auto env_of(std::vector<std::string> const& lines, std::string_view name) -> std::optional<std::string> {
  for (auto const& entry : with_prefix(lines, "env=")) {
    if (entry.starts_with(std::string{name} + "=")) {
      return entry.substr(name.size() + 1);
    }
  }
  return std::nullopt;
}

auto private_file(std::filesystem::path const& path) -> bool {
  auto const mode = std::filesystem::status(path).permissions() & std::filesystem::perms::all;
  return mode == (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
}

} // namespace

#ifdef CENTURION_IMPULSOR_SESSION

TEST_CASE("a Claude call with commands runs with Bash, its rules, the sandbox, the stream and the Bash timeouts",
          "[host][agent][commands]") {
  auto const f      = fixture{};
  auto const where  = fixture::scope();
  auto const input  = f.call("stream-commands");
  auto const result = f.run(where, input);

  // Two runs and a denied curl: the call completes, and all three are recorded.
  REQUIRE(result.outcome_ == outcome::completed);
  CHECK(result.answer_ == "the answer");
  CHECK(result.permission_denials_.empty());
  REQUIRE(result.commands_.size() == 3);
  CHECK(result.commands_[0].status_ == "ran");
  CHECK(result.commands_[0].exit_code_ == 0);
  CHECK(result.commands_[1].status_ == "ran");
  CHECK(result.commands_[1].exit_code_ == 2);
  CHECK(result.commands_[2].status_ == "denied");
  CHECK(result.commands_[2].command_ == "curl https://example.invalid");

  auto const calls = f.calls();
  REQUIRE(calls.size() == 1);
  auto const& lines    = calls.front();
  auto const  call_dir = env_of(lines, "TMPDIR");
  REQUIRE(call_dir);
  // Its commands may not write the worktree's own `.git`, which names the repository git reads for the worktree.
  REQUIRE(result.workspace_);
  auto const worktree_git = std::filesystem::path{result.workspace_->path_} / ".git";
  auto       expected =
      contract::argv(CENTURION_FAKE_CLAUDE, input,
                     contract::claude_sandbox_paths{*call_dir,
                                                    {f.temp_root_ / "a-scratchpad", f.temp_root_ / "other-session", worktree_git},
                                                    {f.worktrees_.parent_path() / "states"}});
  expected.erase(expected.begin());
  auto const args = with_prefix(lines, "arg=");
  CHECK(args == expected);
  auto const at = [&](std::string_view flag) { return *std::next(std::ranges::find(args, flag)); };
  CHECK(at("--output-format") == "stream-json");
  CHECK(std::ranges::find(args, "--verbose") != args.end());
  CHECK(at("--tools") == "Read,Grep,Glob,Bash");
  CHECK(at("--allowedTools").contains("Bash(make test:*)"));
  CHECK(at("--settings")
            .contains(R"("denyWrite":[")" + (f.temp_root_ / "a-scratchpad").string() + R"(",")" +
                      (f.temp_root_ / "other-session").string() + R"(",")" + worktree_git.string() + R"("])"));
  // Its commands may not read the root runs' state stores, which hold every run's kept work.
  CHECK(at("--settings").contains(R"("denyRead":[")" + (f.worktrees_.parent_path() / "states").string() + R"("])"));

  // The Bash timeouts, and the call's own TMPDIR with the caches under it, gone after the call.
  CHECK(env_of(lines, "BASH_DEFAULT_TIMEOUT_MS") == "300000");
  CHECK(env_of(lines, "BASH_MAX_TIMEOUT_MS") == "300000");
  auto const tmpdir = env_of(lines, "TMPDIR");
  REQUIRE(tmpdir);
  CHECK(std::filesystem::path{*tmpdir}.filename().string().starts_with("centurion-call-"));
  for (auto const* name : {"XDG_CACHE_HOME", "ZIG_GLOBAL_CACHE_DIR", "ZIG_LOCAL_CACHE_DIR", "CCACHE_DIR", "GOCACHE",
                           "npm_config_cache", "PIP_CACHE_DIR"}) {
    CAPTURE(name);
    auto const value = env_of(lines, name);
    REQUIRE(value);
    CHECK(value->starts_with(*tmpdir + "/"));
  }
  CHECK_FALSE(std::filesystem::exists(*tmpdir));
  for (auto const& entry : with_prefix(lines, "env=")) {
    CHECK_FALSE(entry.starts_with("ANTHROPIC_"));
    CHECK_FALSE(entry.starts_with("CENTURION_"));
  }

  // The stream is stdout exactly, kept beside the cast, mode 0600; the cast is still the recording.
  auto const jsonl = f.evidence_ / where.run_id_ / (where.activity_id_ + ".jsonl");
  REQUIRE(result.stream_);
  CHECK(result.stream_->path_ == jsonl.string());
  CHECK(result.stream_->sha256_ == centurion::engine::crypto::sha256_hex(read(jsonl)));
  CHECK(read(jsonl).starts_with(R"({"type":"system","subtype":"init")"));
  CHECK(private_file(jsonl));
  REQUIRE(result.recording_);
  CHECK(result.recording_->path_ == (f.evidence_ / where.run_id_ / (where.activity_id_ + ".cast")).string());
}

// What a run keeps in the worktrees directory (its root worktree and the worktrees of its isolated calls) is that run's own:
// a call's commands read the worktrees of their own run and of no other.
TEST_CASE("a Claude call's commands may not read another run's worktrees", "[host][agent][commands]") {
  auto const f     = fixture{};
  auto const where = fixture::scope();
  auto const other = uuid();
  auto const own   = where.root_run_id_;
  for (auto const& name : {other, other + ".calls", other + ".home", own + ".calls", own + ".home"}) {
    REQUIRE(std::filesystem::create_directories(f.worktrees_ / name / "act"));
  }
  {
    auto lock = std::ofstream(f.worktrees_ / (other + ".lock"));
  }
  auto const result = f.run(where, f.call("stream-commands"));
  REQUIRE(result.outcome_ == outcome::completed);
  auto const calls = f.calls();
  REQUIRE(calls.size() == 1);
  auto const args     = with_prefix(calls.front(), "arg=");
  auto const settings = *std::next(std::ranges::find(args, "--settings"));
  auto const denied   = [&](std::filesystem::path const& path) { return settings.contains("\"" + path.string() + "\""); };
  CHECK(denied(f.worktrees_ / other));
  CHECK(denied(f.worktrees_ / (other + ".calls")));
  CHECK(denied(f.worktrees_ / (other + ".lock")));
  CHECK(denied(f.worktrees_ / (other + ".home")));
  CHECK(denied(f.worktrees_.parent_path() / "states"));
  // Its own run's are its own.
  CHECK_FALSE(denied(f.worktrees_ / own));
  CHECK_FALSE(denied(f.worktrees_ / (own + ".calls")));
  CHECK_FALSE(denied(f.worktrees_ / (own + ".home")));
}

// The `HOME` of a run's `process.exec` commands is made with the run's worktree, so a call that starts later lists it and
// denies it, whenever the run's first command is run.
TEST_CASE("a run's home exists with its worktree, so a later call of another run is denied it", "[host][agent][commands]") {
  auto const f     = fixture{};
  auto const first = fixture::scope();
  REQUIRE(f.run(first, f.call("stream-commands")).outcome_ == outcome::completed);
  auto const home = f.worktrees_ / (first.root_run_id_ + ".home");
  REQUIRE(std::filesystem::is_directory(home));
  CHECK(std::filesystem::is_empty(home));
  auto info = std::filesystem::status(home);
  CHECK((info.permissions() & std::filesystem::perms::mask) == std::filesystem::perms::owner_all);

  auto const second = fixture::scope();
  REQUIRE(f.run(second, f.call("stream-commands")).outcome_ == outcome::completed);
  auto const calls = f.calls();
  REQUIRE(calls.size() == 2);
  auto const args     = with_prefix(calls.back(), "arg=");
  auto const settings = *std::next(std::ranges::find(args, "--settings"));
  auto const denied   = [&](std::filesystem::path const& path) { return settings.contains("\"" + path.string() + "\""); };
  CHECK(denied(home));
  CHECK(denied(f.worktrees_ / first.root_run_id_));
  CHECK_FALSE(denied(f.worktrees_ / (second.root_run_id_ + ".home")));
}

TEST_CASE("a Claude call with commands may write its own directory inside the sandbox", "[host][agent][commands]") {
  // The caches point into the call's directory, so the sandbox must allow writes there; a live run saw `make test`
  // fail with `mkdir: ...: Operation not permitted` without it.
  auto const f      = fixture{};
  auto const result = f.run(fixture::scope(), f.call("stream-commands"));
  REQUIRE(result.outcome_ == outcome::completed);
  auto const calls = f.calls();
  REQUIRE(calls.size() == 1);
  auto const args     = with_prefix(calls.front(), "arg=");
  auto const settings = *std::next(std::ranges::find(args, "--settings"));
  auto const tmpdir   = env_of(calls.front(), "TMPDIR");
  REQUIRE(tmpdir);
  INFO(settings);
  CHECK(settings.contains(R"("filesystem":{"allowWrite":[")" + *tmpdir + R"("])"));
}

TEST_CASE("a Claude call without commands has no Bash and no sandbox, and keeps its stream", "[host][agent][commands]") {
  auto const f      = fixture{};
  auto const result = f.run(fixture::scope(), f.call("ok-text", ""));
  REQUIRE(result.outcome_ == outcome::completed);
  // Every version 2 Claude call reads the stream and keeps it as evidence.
  REQUIRE(result.stream_);
  CHECK(std::filesystem::exists(result.stream_->path_));
  auto const calls = f.calls();
  REQUIRE(calls.size() == 1);
  auto const args = with_prefix(calls.front(), "arg=");
  CHECK(std::ranges::find(args, "stream-json") != args.end());
  CHECK(std::ranges::find(args, "--settings") == args.end());
  for (auto const& arg : args) {
    CHECK_FALSE(arg.contains("Bash"));
  }
  CHECK_FALSE(env_of(calls.front(), "BASH_DEFAULT_TIMEOUT_MS"));
}

TEST_CASE("a Claude call's result lists its tool uses with their targets and status, and never their content",
          "[host][agent][commands]") {
  auto const f      = fixture{};
  auto const result = f.run(fixture::scope(), f.call("stream-tools", ""));
  CHECK(result.outcome_ == outcome::blocked);
  auto const text = *contract::to_json(result);
  CHECK(text.contains(R"("tools":[{"tool":"Read","target":"a.txt","status":"ran"},)"
                      R"({"tool":"Grep","target":"TODO in src","status":"failed"},)"
                      R"({"tool":"Write","target":"/tmp/x.txt","status":"denied"}],"tools_truncated":false)"));
  CHECK_FALSE(text.contains("TOOL-CONTENT"));
}

TEST_CASE("each end of a Claude stream maps to its outcome", "[host][agent][commands]") {
  auto const f = fixture{};
  SECTION("a denied Edit blocks the call") {
    auto const result = f.run(fixture::scope(), f.call("stream-denied-edit"));
    CHECK(result.outcome_ == outcome::blocked);
    CHECK(denied_tools(result.permission_denials_) == std::vector<std::string>{"Edit"});
  }
  SECTION("70 reported commands give 64 and commands_truncated") {
    auto const result = f.run(fixture::scope(), f.call("stream-many"));
    CHECK(result.outcome_ == outcome::completed);
    CHECK(result.commands_.size() == 64);
    CHECK(result.commands_truncated_);
  }
  SECTION("no result line, or two, is invalid_stdout") {
    CHECK(f.run(fixture::scope(), f.call("stream-no-result")).outcome_ == outcome::invalid_stdout);
    CHECK(f.run(fixture::scope(), f.call("stream-two-results")).outcome_ == outcome::invalid_stdout);
  }
  SECTION("a stream of 2 MiB is read whole") {
    auto const result = f.run(fixture::scope(), f.call("stream-big"));
    CHECK(result.outcome_ == outcome::completed);
    CHECK(result.commands_.size() == 3);
    REQUIRE(result.stream_);
    CHECK(std::filesystem::file_size(result.stream_->path_) > 2U * 1024U * 1024U);
  }
  SECTION("a stream over 8 MiB is output_limit") {
    CHECK(f.run(fixture::scope(), f.call("stream-huge")).outcome_ == outcome::output_limit);
  }
  SECTION("a structured answer comes from the stream's result line") {
    auto const result = f.run(fixture::scope(), f.call("stream-schema", R"(,"commands":true,"schema":{"type":"object"})"));
    CHECK(result.outcome_ == outcome::completed);
    CHECK(result.structured_ == R"({"colour":"teal","tags":[],"nested":{}})");
    CHECK(result.commands_.size() == 1);
  }
}

#endif
