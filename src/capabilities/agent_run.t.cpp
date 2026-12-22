// Exercises the agent runner against a fake `claude` and a temporary git repository: admission, resolution, the per-root
// worktree, the exact launch, and every outcome. No model is called.
#include <catch2/catch_test_macros.hpp>

#include <stdio.h>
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
using namespace std::chrono_literals;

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

auto uuid() -> std::string {
  auto text = centurion::engine::crypto::random_hex_token();
  while (text.size() < 32) {
    text += centurion::engine::crypto::random_hex_token();
  }
  return text.substr(0, 8) + "-" + text.substr(8, 4) + "-4" + text.substr(13, 3) + "-8" + text.substr(17, 3) + "-" +
         text.substr(20, 12);
}

/// Sets an environment variable for one scope.
class env_guard {
  std::string                _name;
  std::optional<std::string> _old;

public:
  env_guard(std::string name, std::optional<std::string> value) : _name(std::move(name)) {
    if (auto const* old = ::getenv(_name.c_str())) {
      _old = old;
    }
    set(value);
  }
  ~env_guard() {
    set(_old);
  }
  env_guard(env_guard const&)                    = delete;
  auto operator=(env_guard const&) -> env_guard& = delete;

private:
  void set(std::optional<std::string> const& value) const {
    if (value) {
      ::setenv(_name.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(_name.c_str());
    }
  }
};

/// A temporary directory with a git repository (a tracked symlink and a post-checkout hook), a fake claude and its log.
class fixture {
  std::filesystem::path _root;

public:
  std::filesystem::path repository_;
  std::filesystem::path worktrees_;
  std::filesystem::path evidence_;
  std::filesystem::path log_;
  std::filesystem::path marker_;
  runner::options       settings_;

  fixture() {
    auto error = std::error_code{};
    _root      = std::filesystem::canonical(std::filesystem::temp_directory_path(), error) /
                 ("centurion-agent-run-" + centurion::engine::crypto::random_hex_token());
    REQUIRE(std::filesystem::create_directory(_root));
    repository_ = _root / "repo";
    worktrees_  = _root / "state" / "worktrees";
    evidence_   = _root / "state" / "evidence";
    log_        = _root / "fake.log";
    marker_     = _root / "hook-ran";
    make_repository(repository_, "NOTES.md");
    settings_.claude_ = CENTURION_FAKE_CLAUDE;
    // A process the host selects when a call ends must be one the test recorded; any other fails the test.
    settings_.call_anchor_ = CENTURION_CALL_ANCHOR;
    settings_.end_process_ = centurion::capabilities::call_processes::signal_only_recorded(
        _root / "pids", std::chrono::system_clock::now(),
        [](int pid) { FAIL_CHECK("the host selected a process the test did not record: " << pid); });
    settings_.worktrees_root_ = worktrees_;
    settings_.evidence_root_  = evidence_;
    settings_.environment_    = {{"FAKE_CLAUDE_LOG", log_.string()}, {"FAKE_CLAUDE_PIDS", (_root / "pids").string()}};
  }
  ~fixture() {
    auto error = std::error_code{};
    std::filesystem::remove_all(_root, error);
  }
  fixture(fixture const&)                    = delete;
  auto operator=(fixture const&) -> fixture& = delete;

  auto root() const -> std::filesystem::path const& {
    return _root;
  }

  /// Creates a repository whose HEAD tracks `file`, a symlink to it, and a post-checkout hook that writes the marker.
  void make_repository(std::filesystem::path const& where, std::string const& file) const {
    REQUIRE(std::filesystem::create_directories(where));
    auto const dir = where.string();
    REQUIRE(shell("git init -q -b main '" + dir + "'") == 0);
    {
      auto out = std::ofstream(where / file);
      out << "The colour of the sky in this repo is teal.\n";
    }
    std::filesystem::create_symlink(file, where / "link");
    auto const hook = where / ".git" / "hooks" / "post-checkout";
    {
      auto out = std::ofstream(hook);
      out << "#!/bin/sh\necho ran > '" << marker_.string() << "'\n";
    }
    std::filesystem::permissions(hook, std::filesystem::perms::owner_all);
    REQUIRE(shell("git -C '" + dir + "' add -A && git -C '" + dir +
                  "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init") == 0);
  }

  auto limits_for(std::filesystem::path const& repo, std::string_view tools = R"(["Read","Grep","Glob","Edit"])") const
      -> contract::limits {
    auto const text    = R"({"repository":")" + repo.string() +
                         R"(","vendors":["claude"],"models":["haiku"],"efforts":["low"],"tools":)" + std::string{tools} +
                         R"(,"max_budget_usd":2,"max_deadline_ms":1200000})";
    auto       checked = contract::validate_limits(text);
    REQUIRE(checked.has_value());
    return *checked;
  }
  auto limits() const -> contract::limits {
    return limits_for(repository_);
  }

  static auto call(std::string const& prompt, bool schema = false, std::uint64_t deadline_ms = 600'000) -> contract::input {
    auto text = R"({"vendor":"claude","prompt":")" + prompt +
                R"(","model":"haiku","effort":"low","max_budget_usd":0.5,"deadline_ms":)" + std::to_string(deadline_ms);
    if (schema) {
      text += R"(,"schema":{"type":"object","properties":{"colour":{"type":"string"}}})";
    }
    auto const granted = contract::validate_limits(
        R"({"repository":"/x","vendors":["claude"],"models":["haiku"],"efforts":["low"],"tools":["Read","Grep","Glob","Edit"],"max_budget_usd":2,"max_deadline_ms":1200000})");
    auto const checked = contract::validate_input(text + "}", *granted);
    REQUIRE(checked.has_value());
    return *checked;
  }

  static auto scope(std::string root, std::string origin = "file") -> runner::scope {
    return {.root_run_id_ = std::move(root),
            .run_id_      = "run-" + uuid(),
            .activity_id_ = "act-" + uuid(),
            .origin_      = std::move(origin)};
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

#ifdef CENTURION_IMPULSOR_SESSION
auto output(std::string const& command) -> std::string {
  auto text = std::string{};
  auto pipe = ::popen(command.c_str(), "r");
  REQUIRE(pipe != nullptr);
  char buffer[512];
  while (auto const count = std::fread(buffer, 1, sizeof buffer, pipe)) {
    text.append(buffer, count);
  }
  ::pclose(pipe);
  while (!text.empty() && text.back() == '\n') {
    text.pop_back();
  }
  return text;
}

auto read(std::filesystem::path const& path) -> std::string {
  auto file = std::ifstream(path, std::ios::binary);
  return {std::istreambuf_iterator<char>{file}, {}};
}

auto head(std::filesystem::path const& repo) -> std::string {
  return output("git -C '" + repo.string() + "' rev-parse HEAD");
}

auto run_ok(fixture const& f, runner::scope const& where, contract::input const& call) -> contract::result {
  auto const result = runner::run(where, call, f.limits(), f.settings_);
  REQUIRE(result.has_value());
  return *result;
}

#endif

} // namespace

TEST_CASE("version comparison reads the leading dotted number", "[host][agent]") {
  CHECK(runner::version_at_least("2.1.337", "2.1.337"));
  CHECK(runner::version_at_least("2.1.339 (Claude Code)", "2.1.337"));
  CHECK(runner::version_at_least("2.2.0", "2.1.337"));
  CHECK(runner::version_at_least("10.0.0", "2.1.337"));
  CHECK_FALSE(runner::version_at_least("2.1.336", "2.1.337"));
  CHECK_FALSE(runner::version_at_least("1.9.999", "2.1.337"));
  CHECK_FALSE(runner::version_at_least("", "2.1.337"));
  CHECK_FALSE(runner::version_at_least("claude", "2.1.337"));
  CHECK_FALSE(runner::version_at_least("2.1", "2.1.337"));
}

TEST_CASE("only an installed bundle is admitted", "[host][agent]") {
  auto const f = fixture{};
  for (auto const* origin : {"generated", "", "File", "inline"}) {
    CAPTURE(origin);
    auto const result = runner::run(fixture::scope(uuid(), origin), fixture::call("ok-text"), f.limits(), f.settings_);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code_ == "agent_admission_refused");
  }
  CHECK_FALSE(std::filesystem::exists(f.log_));
  CHECK_FALSE(std::filesystem::exists(f.worktrees_));
  CHECK_FALSE(std::filesystem::exists(f.evidence_));
}

#ifdef CENTURION_IMPULSOR_SESSION

TEST_CASE("a call creates its worktree and runs claude there with the exact argv", "[host][agent]") {
  auto const secret = env_guard{"CENTURION_TEST_SECRET", "leaked"};
  auto const f      = fixture{};
  auto const root   = uuid();
  auto const where  = fixture::scope(root);
  auto const input  = fixture::call("ok-text what colour");

  // Control: an unprotected `git worktree add` would run the repository's hook.
  REQUIRE(shell("git -C '" + f.repository_.string() + "' -c core.hooksPath='" + (f.repository_ / ".git/hooks").string() +
                "' worktree add -q --detach '" + (f.root() / "control").string() + "' HEAD") == 0);
  REQUIRE(std::filesystem::exists(f.marker_));
  std::filesystem::remove(f.marker_);

  auto const result = run_ok(f, where, input);
  REQUIRE(result.outcome_ == outcome::completed);
  CHECK(result.answer_ == "the answer");
  CHECK(result.exit_code_ == 0);
  CHECK(result.model_ == "claude-haiku-5-5");
  REQUIRE(result.workspace_);
  CHECK(result.workspace_->path_ == (f.worktrees_ / root).string());
  CHECK(result.workspace_->base_commit_ == head(f.repository_));
  CHECK(std::filesystem::is_directory(f.worktrees_ / root));

  // No repository hook ran on the host, and the tracked symlink is a symlink, which plain git sees as unchanged.
  CHECK_FALSE(std::filesystem::exists(f.marker_));
  auto const link = std::filesystem::symlink_status(f.worktrees_ / root / "link");
  CHECK(std::filesystem::is_symlink(link));
  CHECK(shell("test -z \"$(git -C '" + (f.worktrees_ / root).string() + "' status --porcelain)\"") == 0);
  CHECK(std::filesystem::exists(f.worktrees_ / root / "NOTES.md"));

  // The cast is where the contract puts it, and its digest is the file's.
  auto const cast = f.evidence_ / where.run_id_ / (where.activity_id_ + ".cast");
  REQUIRE(result.recording_);
  CHECK(result.recording_->path_ == cast.string());
  REQUIRE(std::filesystem::exists(cast));
  CHECK(result.recording_->sha256_ == centurion::engine::crypto::sha256_hex(read(cast)));

  // One launch, in the worktree, with the contract's argv and an explicit environment.
  auto const calls = f.calls();
  REQUIRE(calls.size() == 1);
  auto const& lines = calls.front();
  CHECK(lines.at(0) == "cwd=" + (f.worktrees_ / root).string());
  CHECK(lines.at(2) == "path=/usr/bin:/bin:/usr/sbin:/sbin:/opt/homebrew/bin:/usr/local/bin");
  CHECK(lines.at(3) == "secret=unset");
  auto expected = contract::argv(CENTURION_FAKE_CLAUDE, input);
  auto seen     = std::vector<std::string>{CENTURION_FAKE_CLAUDE};
  for (auto const& line : lines) {
    if (line.starts_with("arg=")) {
      seen.push_back(line.substr(4));
    }
  }
  seen.erase(seen.begin());
  expected.erase(expected.begin());
  CHECK(seen == expected);
  CHECK(seen.back() == "ok-text what colour");
  CHECK(seen.at(seen.size() - 2) == "--");
}

TEST_CASE("a structured answer is returned bounded, without the result text or the credential", "[host][agent]") {
  auto const f      = fixture{};
  auto const result = run_ok(f, fixture::scope(uuid()), fixture::call("ok-schema", true));
  REQUIRE(result.outcome_ == outcome::completed);
  CHECK(result.structured_ == R"({"colour":"teal","tags":[],"nested":{}})");
  CHECK_FALSE(result.answer_);
  auto const encoded = contract::to_json(result);
  REQUIRE(encoded.has_value());
  CHECK_FALSE(encoded->contains("raw result text"));
  CHECK_FALSE(encoded->contains("credential_expires_at"));
  CHECK(encoded->contains(R"("structured":{"colour":"teal","tags":[],"nested":{}})"));
}

TEST_CASE("each end of a call maps to its outcome", "[host][agent]") {
  struct row {
    std::string_view   prompt_;
    outcome            expected_;
    std::optional<int> exit_code_;
  };
  auto const rows = std::vector<row>{
      {"ok-text", outcome::completed, 0}, {"error", outcome::vendor_failed, 1},       {"budget", outcome::vendor_failed, 1},
      {"denial", outcome::blocked, 0},    {"nonzero", outcome::nonzero_exit, 3},      {"garbage", outcome::invalid_stdout, 0},
      {"huge", outcome::output_limit, 0}, {"answer-limit", outcome::answer_limit, 0},
  };
  for (auto const& entry : rows) {
    CAPTURE(entry.prompt_);
    auto const f      = fixture{};
    auto const result = run_ok(f, fixture::scope(uuid()), fixture::call(std::string{entry.prompt_}));
    CHECK(result.outcome_ == entry.expected_);
    if (entry.expected_ != outcome::output_limit) {
      CHECK(result.exit_code_ == entry.exit_code_);
    }
    CHECK(result.workspace_);
    CHECK(result.recording_);
    CHECK_FALSE(result.reason_);
    if (entry.prompt_ == "denial") {
      CHECK(denied_tools(result.permission_denials_) == std::vector<std::string>{"Bash"});
    }
    if (entry.expected_ == outcome::answer_limit) {
      CHECK_FALSE(result.answer_);
    }
  }
  auto const f      = fixture{};
  auto const result = run_ok(f, fixture::scope(uuid()), fixture::call("schema-unmet", true));
  CHECK(result.outcome_ == outcome::schema_unmet);
}

TEST_CASE("a call past its deadline is stopped and reported", "[host][agent]") {
  auto const f = fixture{};
  SECTION("the attempt's deadline is the smaller") {
    auto where        = fixture::scope(uuid());
    where.deadline_   = std::chrono::steady_clock::now() + 1500ms;
    auto const start  = std::chrono::steady_clock::now();
    auto const result = run_ok(f, where, fixture::call("sleep"));
    CHECK(result.outcome_ == outcome::timed_out);
    CHECK(std::chrono::steady_clock::now() - start < 20s);
    CHECK(result.workspace_);
    // The host's deadline stopped it with SIGKILL, and the result says so as the shell does: 128 + 9.
    CHECK(result.exit_code_ == std::optional<int>{128 + 9});
  }
  SECTION("the call's own deadline applies") {
    auto const result = run_ok(f, fixture::scope(uuid()), fixture::call("sleep", false, 1000));
    CHECK(result.outcome_ == outcome::timed_out);
  }
}

TEST_CASE("cancellation stops the call", "[host][agent]") {
  auto f = fixture{};
  // The fake records its processes a moment after it starts, as it does on a loaded machine; a stop requested earlier ends
  // processes the test has not been told about.
  f.settings_.environment_.emplace_back("FAKE_CLAUDE_PIDS_DELAY", "1");
  auto source = std::stop_source{};
  auto where  = fixture::scope(uuid());
  where.stop_ = source.get_token();
  auto result = std::optional<contract::result>{};
  auto worker = std::jthread([&] {
    auto const done = runner::run(where, fixture::call("sleep"), f.limits(), f.settings_);
    if (done) {
      result = *done;
    }
  });
  // The stop waits for the fake's record of its own processes, which it writes last: the host ends the processes of the call's
  // group, and the test must have been told of every one of them first.
  auto const end      = std::chrono::steady_clock::now() + 20s;
  auto const recorded = [&] {
    auto in    = std::ifstream{f.root() / "pids"};
    auto first = std::string{};
    auto last  = std::string{};
    return std::getline(in, first) && std::getline(in, last) && !first.empty() && !last.empty();
  };
  while (!recorded() && std::chrono::steady_clock::now() < end) {
    std::this_thread::sleep_for(20ms);
  }
  REQUIRE(recorded());
  REQUIRE_FALSE(f.calls().empty());
  source.request_stop();
  worker.join();
  REQUIRE(result);
  CHECK(result->outcome_ == outcome::cancelled);
  // The host stopped it with SIGKILL on the stop request: 128 + 9.
  CHECK(result->exit_code_ == std::optional<int>{128 + 9});

  // A call cancelled before it starts never creates a worktree.
  auto early = fixture::scope(uuid());
  auto done  = std::stop_source{};
  done.request_stop();
  early.stop_       = done.get_token();
  auto const second = run_ok(f, early, fixture::call("ok-text"));
  CHECK(second.outcome_ == outcome::cancelled);
  CHECK_FALSE(std::filesystem::exists(f.worktrees_ / early.root_run_id_));
}

TEST_CASE("a call whose process a signal ends is a nonzero exit with 128 + the signal, even after a result line",
          "[host][agent]") {
  auto const f      = fixture{};
  auto const result = run_ok(f, fixture::scope(uuid()), fixture::call("killed"));
  CHECK(result.outcome_ == outcome::nonzero_exit);
  CHECK(result.exit_code_ == std::optional<int>{128 + 9});
  CHECK_FALSE(result.answer_);
}

TEST_CASE("calls of one root run share a worktree and concurrent first calls create one", "[host][agent]") {
  auto const f    = fixture{};
  auto const root = uuid();
  auto       outs = std::vector<std::optional<contract::result>>(4);
  {
    auto workers = std::vector<std::jthread>{};
    for (auto index = std::size_t{}; index < outs.size(); ++index) {
      workers.emplace_back([&, index] {
        auto const done = runner::run(fixture::scope(root), fixture::call("ok-text"), f.limits(), f.settings_);
        if (done) {
          outs[index] = *done;
        }
      });
    }
  }
  for (auto const& out : outs) {
    REQUIRE(out);
    CHECK(out->outcome_ == outcome::completed);
    REQUIRE(out->workspace_);
    CHECK(out->workspace_->path_ == (f.worktrees_ / root).string());
    CHECK(out->workspace_->base_commit_ == head(f.repository_));
  }
  auto const listing = output("git -C '" + f.repository_.string() + "' worktree list --porcelain | grep -c '^worktree '");
  CHECK(listing == "2");
  CHECK(f.calls().size() == 4);
}

TEST_CASE("a later call reuses the worktree and keeps its base commit", "[host][agent]") {
  auto const f     = fixture{};
  auto const root  = uuid();
  auto const first = run_ok(f, fixture::scope(root), fixture::call("ok-text"));
  REQUIRE(first.outcome_ == outcome::completed);
  {
    auto out = std::ofstream(f.worktrees_ / root / "edited.txt");
    out << "an agent's edit\n";
  }
  {
    auto out = std::ofstream(f.repository_ / "later.txt");
    out << "later\n";
  }
  REQUIRE(shell("git -C '" + f.repository_.string() + "' add -A && git -C '" + f.repository_.string() +
                "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m later") == 0);
  auto const second = run_ok(f, fixture::scope(root), fixture::call("ok-text"));
  REQUIRE(second.outcome_ == outcome::completed);
  CHECK(second.workspace_->base_commit_ == first.workspace_->base_commit_);
  CHECK(second.workspace_->base_commit_ != head(f.repository_));
  CHECK(std::filesystem::exists(f.worktrees_ / root / "edited.txt"));
  CHECK_FALSE(std::filesystem::exists(f.worktrees_ / root / "later.txt"));
  CHECK(f.calls().size() == 2);
}

TEST_CASE("a worktree of another repository, or no worktree at all, is not reused", "[host][agent]") {
  auto const f     = fixture{};
  auto const root  = uuid();
  auto const other = f.root() / "other";
  f.make_repository(other, "OTHER.md");
  REQUIRE(run_ok(f, fixture::scope(root), fixture::call("ok-text")).outcome_ == outcome::completed);

  auto const mismatch = runner::run(fixture::scope(root), fixture::call("ok-text"), f.limits_for(other), f.settings_);
  REQUIRE(mismatch.has_value());
  CHECK(mismatch->outcome_ == outcome::launch_failure);
  CHECK(mismatch->reason_ == contract::launch_reason::worktree_mismatch);
  CHECK_FALSE(mismatch->workspace_);
  CHECK(f.calls().size() == 1);

  auto const leftover = uuid();
  std::filesystem::create_directories(f.worktrees_ / leftover);
  auto const plain = run_ok(f, fixture::scope(leftover), fixture::call("ok-text"));
  CHECK(plain.outcome_ == outcome::launch_failure);
  CHECK(plain.reason_ == contract::launch_reason::worktree_failed);

  auto const bad_id = run_ok(f, fixture::scope("not-a-uuid"), fixture::call("ok-text"));
  CHECK(bad_id.reason_ == contract::launch_reason::worktree_failed);
  CHECK(f.calls().size() == 1);
}

TEST_CASE("claude is resolved from the option, then the environment, then PATH", "[host][agent]") {
  auto       f      = fixture{};
  auto const fake   = std::filesystem::path{CENTURION_FAKE_CLAUDE};
  auto const direct = [&](std::string const& root) { return run_ok(f, fixture::scope(root), fixture::call("ok-text")); };

  SECTION("a missing option is not replaced by the environment") {
    auto const named    = env_guard{"CENTURION_CLAUDE", fake.string()};
    f.settings_.claude_ = f.root() / "absent";
    auto const result   = direct(uuid());
    CHECK(result.outcome_ == outcome::launch_failure);
    CHECK(result.reason_ == contract::launch_reason::claude_not_found);
    CHECK_FALSE(result.workspace_);
  }
  SECTION("a relative option is not found") {
    f.settings_.claude_ = "fake-claude";
    CHECK(direct(uuid()).reason_ == contract::launch_reason::claude_not_found);
  }
  SECTION("CENTURION_CLAUDE") {
    f.settings_.claude_.clear();
    {
      auto const named = env_guard{"CENTURION_CLAUDE", fake.string()};
      CHECK(direct(uuid()).outcome_ == outcome::completed);
    }
    {
      auto const named = env_guard{"CENTURION_CLAUDE", "relative/claude"};
      CHECK(direct(uuid()).reason_ == contract::launch_reason::claude_not_found);
    }
  }
  SECTION("PATH, made absolute") {
    f.settings_.claude_.clear();
    auto const unset = env_guard{"CENTURION_CLAUDE", std::nullopt};
    auto const bin   = f.root() / "bin";
    std::filesystem::create_directories(bin);
    std::filesystem::copy_file(fake, bin / "claude");
    {
      auto const path = env_guard{"PATH", "relative:" + bin.string() + ":/usr/bin:/bin"};
      auto const done = direct(uuid());
      CHECK(done.outcome_ == outcome::completed);
      auto const lines = f.calls();
      REQUIRE(lines.size() == 1);
    }
    {
      auto const path = env_guard{"PATH", "/usr/bin:/bin"};
      CHECK(direct(uuid()).reason_ == contract::launch_reason::claude_not_found);
    }
  }
}

TEST_CASE("a claude older than the minimum is refused before any launch", "[host][agent]") {
  auto f = fixture{};
  SECTION("too old") {
    f.settings_.environment_.emplace_back("FAKE_CLAUDE_VERSION", "2.1.336");
  }
  SECTION("not a version") {
    f.settings_.environment_.emplace_back("FAKE_CLAUDE_VERSION", "banana");
  }
  auto const result = run_ok(f, fixture::scope(uuid()), fixture::call("ok-text"));
  CHECK(result.outcome_ == outcome::launch_failure);
  CHECK(result.reason_ == contract::launch_reason::claude_version);
  CHECK(f.calls().empty());
  CHECK_FALSE(std::filesystem::exists(f.worktrees_));
}

TEST_CASE("the launch is announced once, right before the process starts, and never for a call refused before it",
          "[host][agent]") {
  auto const f      = fixture{};
  auto       starts = 0;
  auto       where  = fixture::scope(uuid());
  where.launching_  = [&] { ++starts; };
  SECTION("a call that launches") {
    CHECK(run_ok(f, where, fixture::call("ok-text")).outcome_ == outcome::completed);
    CHECK(starts == 1);
    CHECK(f.calls().size() == 1);
  }
  SECTION("a call cancelled before it starts") {
    auto done = std::stop_source{};
    done.request_stop();
    where.stop_ = done.get_token();
    CHECK(run_ok(f, where, fixture::call("ok-text")).outcome_ == outcome::cancelled);
    CHECK(starts == 0);
  }
  SECTION("a call with an unsafe evidence id") {
    where.activity_id_ = "../escape";
    CHECK(run_ok(f, where, fixture::call("ok-text")).outcome_ == outcome::evidence_failure);
    CHECK(starts == 0);
  }
}

TEST_CASE("an unsafe evidence id is refused before launch", "[host][agent]") {
  auto const f       = fixture{};
  auto       where   = fixture::scope(uuid());
  where.activity_id_ = "../escape";
  auto const result  = run_ok(f, where, fixture::call("ok-text"));
  CHECK(result.outcome_ == outcome::evidence_failure);
  CHECK(f.calls().empty());
  CHECK_FALSE(std::filesystem::exists(f.root() / "state" / "escape.cast"));
}

#else

TEST_CASE("without the session library the runner is a stub", "[host][agent]") {
  auto const f      = fixture{};
  auto const result = runner::run(fixture::scope(uuid()), fixture::call("ok-text"), f.limits(), f.settings);
  REQUIRE(result.has_value());
  CHECK(result->outcome_ == outcome::launch_failure);
  CHECK(result->reason_ == contract::launch_reason::profile_unavailable);
  CHECK_FALSE(result->workspace_);
  CHECK(f.calls().empty());
  CHECK_FALSE(std::filesystem::exists(f.worktrees));
}

#endif
