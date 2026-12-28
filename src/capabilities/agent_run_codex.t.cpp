// Exercises the Codex runner, `agent.run/codex-exec@1`, against the fake `codex` and a temporary
// git repository: resolution and the version floor, the exact argv and the closed environment, the schema file and the
// stream evidence, and every outcome. No model is called; the companion check reads the
// installed `codex` (`features list`, `exec --help`) where there is one.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#endif

import std;
import centurion.engine.crypto;
import centurion.capabilities.agent_contract;
import centurion.capabilities.agent_run;
import centurion.capabilities.call_processes;
import centurion.capabilities.codex_cost;

namespace {

namespace contract = centurion::capabilities::agent_contract;
namespace runner   = centurion::capabilities::agent_run;
using contract::outcome;
using namespace std::chrono_literals;

auto shell(std::string const& command) -> int {
  return std::system(command.c_str());
}

auto output(std::string const& command) -> std::string {
  auto text = std::string{};
  auto pipe = ::popen(command.c_str(), "r");
  REQUIRE(pipe != nullptr);
  char buffer[4096];
  while (auto const count = std::fread(buffer, 1, sizeof buffer, pipe)) {
    text.append(buffer, count);
  }
  ::pclose(pipe);
  return text;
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

constexpr auto grant_tail =
    R"(","vendors":["claude","codex"],"models":{"claude":["haiku"],"codex":["gpt-6.2-astra"]},"efforts":{"claude":["low"],"codex":["low"]},"tools":["Read","Grep","Glob","Edit","Write"],"max_budget_usd":1,"max_deadline_ms":1200000,"commands":{"codex":{"any_in_sandbox":true}}})";

/// A temporary directory with a git repository, the fake codex and its log.
class fixture {
  std::filesystem::path _root;

public:
  std::filesystem::path repository_;
  std::filesystem::path worktrees_;
  std::filesystem::path evidence_;
  std::filesystem::path log_;
  runner::options       settings_;
  std::string           codex_model_{"gpt-6.2-astra"}; ///< The one Codex model the grant allows and the calls name.

  fixture() {
    auto error = std::error_code{};
    _root      = std::filesystem::canonical(std::filesystem::temp_directory_path(), error) /
                 ("centurion-codex-run-" + centurion::engine::crypto::random_hex_token());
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
    settings_.codex_  = CENTURION_FAKE_CODEX;
    settings_.claude_ = CENTURION_FAKE_CLAUDE;
    // A process the host selects when a call ends must be one the test recorded; any other fails the test.
    settings_.call_anchor_ = CENTURION_CALL_ANCHOR;
    settings_.end_process_ = centurion::capabilities::call_processes::signal_only_recorded(
        _root / "pids", std::chrono::system_clock::now(),
        [](int pid) { FAIL_CHECK("the host selected a process the test did not record: " << pid); });
    settings_.worktrees_root_ = worktrees_;
    settings_.evidence_root_  = evidence_;
    settings_.environment_    = {{"FAKE_CODEX_LOG", log_.string()}, {"FAKE_CODEX_PIDS", (_root / "pids").string()}};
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

  auto limits() const -> contract::limits {
    auto tail = std::string{grant_tail};
    tail.replace(tail.find("gpt-6.2-astra"), 13, codex_model_);
    auto checked = contract::validate_limits(R"({"repository":")" + repository_.string() + tail);
    REQUIRE(checked.has_value());
    return *checked;
  }

  auto call(std::string const& prompt, std::string_view extra = "", std::uint64_t deadline_ms = 600'000) const
      -> contract::input {
    auto const text    = R"({"contract":2,"vendor":"codex","prompt":")" + prompt + R"(","model":")" + codex_model_ +
                         R"(","effort":"low","deadline_ms":)" + std::to_string(deadline_ms) + std::string{extra} + "}";
    auto       checked = contract::validate_input(text, limits());
    INFO(text << (checked ? std::string{} : checked.error()));
    REQUIRE(checked.has_value());
    return *checked;
  }

  static auto scope(std::string root) -> runner::scope {
    return {.root_run_id_ = std::move(root), .run_id_ = "run-" + uuid(), .activity_id_ = "act-" + uuid(), .origin_ = "file"};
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

auto private_file(std::filesystem::path const& path) -> bool {
  auto const mode = std::filesystem::status(path).permissions() & std::filesystem::perms::all;
  return mode == (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
}

auto alive(int pid) -> bool {
  return ::kill(pid, 0) == 0;
}

#ifdef __APPLE__
/// When @p pid began, in microseconds since the epoch, and the name of its program; nothing when it is gone.
struct seen {
  std::int64_t began_;
  std::string  name_;
};
auto look(int pid) -> std::optional<seen> {
  auto info = proc_bsdinfo{};
  if (::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof info) != static_cast<int>(sizeof info)) {
    return std::nullopt;
  }
  return seen{static_cast<std::int64_t>(info.pbi_start_tvsec) * 1'000'000 + static_cast<std::int64_t>(info.pbi_start_tvusec),
              info.pbi_comm};
}

/// A hook for `options::end_process_` that signals only a process the fake wrote down in @p pids, and only if it began after
/// @p since and, when @p program is not empty, runs a program whose name begins with it. Every process the host selected is
/// listed in @p sent first; any other is not signalled and fails the test.
auto only_recorded(std::filesystem::path const& pids, std::chrono::system_clock::time_point since, std::string program,
                   std::shared_ptr<std::vector<int>> sent) -> std::function<bool(int)> {
  return [pids, since, program = std::move(program), sent = std::move(sent)](int pid) {
    sent->push_back(pid);
    auto in       = std::ifstream{pids};
    auto recorded = std::vector<int>{};
    for (auto id = 0; in >> id;) {
      recorded.push_back(id);
    }
    auto const now = look(pid);
    auto const ok  = pid > 0 && std::ranges::find(recorded, pid) != recorded.end() && now && now->name_.starts_with(program) &&
                     now->began_ >= std::chrono::duration_cast<std::chrono::microseconds>(since.time_since_epoch()).count();
    CHECK(ok);
    return ok && ::kill(pid, SIGKILL) == 0;
  };
}
#endif

/// The profile paths the runner names for the call the fake logged: the call's TMPDIR (gone by now, so its real parent
/// and its name), the repository's git directory and the directory of the fake codex.
auto profile_paths(fixture const& f, std::vector<std::string> const& lines) -> contract::codex_paths {
  auto tmpdir = std::filesystem::path{};
  for (auto const& entry : with_prefix(lines, "env=")) {
    if (entry.starts_with("TMPDIR=")) {
      tmpdir = entry.substr(7);
    }
  }
  REQUIRE_FALSE(tmpdir.empty());
  auto error = std::error_code{};
  // The call's directory is gone by now: its real parent, then its name, then the TMPDIR's.
  auto const call = tmpdir.parent_path();
  return {.tmpdir_      = std::filesystem::canonical(call.parent_path(), error) / call.filename() / tmpdir.filename(),
          .git_dir_     = f.repository_ / ".git",
          .install_dir_ = std::filesystem::canonical(CENTURION_FAKE_CODEX, error).parent_path()};
}

} // namespace

TEST_CASE("codex --version must name codex-cli at or above the floor", "[host][agent][codex]") {
  CHECK(runner::codex_version_ok("codex-cli 0.180.0"));
  CHECK(runner::codex_version_ok("codex-cli 0.180.0\n"));
  CHECK(runner::codex_version_ok("codex-cli 0.181.2"));
  CHECK(runner::codex_version_ok("codex-cli 1.0.0"));
  CHECK_FALSE(runner::codex_version_ok("codex-cli 0.179.9"));
  CHECK_FALSE(runner::codex_version_ok("0.180.0"));
  CHECK_FALSE(runner::codex_version_ok("claude 0.180.0"));
  CHECK_FALSE(runner::codex_version_ok(""));
}

#ifdef CENTURION_IMPULSOR_SESSION

TEST_CASE("a Codex call runs with a private home that holds only links to the owner's login", "[host][agent][codex]") {
  // A live run saw Codex load the owner's global AGENTS.md and skills from CODEX_HOME.
  auto const f    = fixture{};
  auto const host = f.root() / "owner-codex-home";
  REQUIRE(std::filesystem::create_directories(host / "skills" / "marker"));
  for (auto const& [name, text] : std::vector<std::pair<std::string, std::string>>{{"auth.json", R"({"tokens":"old"})"},
                                                                                   {"AGENTS.md", "MARKER-GLOBAL"},
                                                                                   {"config.toml", "model = \"x\""},
                                                                                   {"hooks.json", "{}"},
                                                                                   {"skills/marker/SKILL.md", "MARKER-SKILL"}}) {
    auto out = std::ofstream(host / name);
    out << text;
  }
  auto const home = env_guard{"CODEX_HOME", host.string()};

  SECTION("only auth.json and auth.lock, both links to the owner's files, gone after the call") {
    auto const result = f.run(fixture::scope(uuid()), f.call("ok-text"));
    REQUIRE(result.outcome_ == outcome::completed);
    auto const calls = f.calls();
    REQUIRE(calls.size() == 1);
    auto const env          = with_prefix(calls.front(), "env=");
    auto const private_home = [&]() -> std::string {
      for (auto const& entry : env) {
        if (entry.starts_with("CODEX_HOME=")) {
          return entry.substr(11);
        }
      }
      return {};
    }();
    auto const tmpdir = [&]() -> std::string {
      for (auto const& entry : env) {
        if (entry.starts_with("TMPDIR=")) {
          return entry.substr(7);
        }
      }
      return {};
    }();
    REQUIRE_FALSE(private_home.empty());
    CHECK(private_home != host.string());
    // The home sits beside the call's TMPDIR, outside the profile's writable paths, not in it: a command could swap a link there.
    CHECK(std::filesystem::path{private_home}.parent_path() == std::filesystem::path{tmpdir}.parent_path());
    CHECK(std::filesystem::path{private_home}.filename() == "codex-home");
    CHECK_FALSE(private_home.starts_with(tmpdir + "/"));
    CHECK(with_prefix(calls.front(), "home=") == std::vector<std::string>{"auth.json -> " + (host / "auth.json").string(),
                                                                          "auth.lock -> " + (host / "auth.lock").string()});
    CHECK_FALSE(std::filesystem::exists(private_home));
    auto const args = with_prefix(calls.front(), "arg=");
    CHECK(std::ranges::find(args, "skills.include_instructions=false") != args.end());
    CHECK(std::ranges::find(args, "skills.bundled.enabled=false") != args.end());
  }

  SECTION("a login refreshed during the call lands in the owner's auth.json") {
    auto const result = f.run(fixture::scope(uuid()), f.call("refresh"));
    REQUIRE(result.outcome_ == outcome::completed);
    CHECK(read(host / "auth.json") == "{\"refreshed\":true}\n");
    CHECK_FALSE(std::filesystem::is_symlink(host / "auth.json"));
  }

  SECTION("no link when the owner has no login") {
    std::filesystem::remove(host / "auth.json");
    auto const result = f.run(fixture::scope(uuid()), f.call("ok-text"));
    REQUIRE(result.outcome_ == outcome::completed);
    auto const calls = f.calls();
    REQUIRE(calls.size() == 1);
    CHECK(with_prefix(calls.front(), "home=").empty());
    CHECK_FALSE(std::filesystem::exists(host / "auth.json"));
  }
}

TEST_CASE("a Codex call of a step that holds pool slots gets their lease and may read its directory",
          "[host][agent][codex][pool]") {
  auto const f = fixture{};
  // The lease directory is named through a link, as a home behind one would be.
  auto const real = f.root() / "data" / "c.db.leases";
  REQUIRE(std::filesystem::create_directories(real));
  std::filesystem::create_directory_symlink(f.root() / "data", f.root() / "linked");
  auto const lease   = (f.root() / "linked" / "c.db.leases" / "a.lease").string();
  auto       where   = fixture::scope(uuid());
  where.environment_ = {{"CENTURION_POOL_LEASE", lease}, {"CENTURION_POOL_DATABASE", (f.root() / "c.db").string()}};
  auto const result  = f.run(where, f.call("ok-text"));
  REQUIRE(result.outcome_ == outcome::completed);
  auto const calls = f.calls();
  REQUIRE(calls.size() == 1);
  auto const env = with_prefix(calls.front(), "env=");
  CHECK(std::ranges::contains(env, "CENTURION_POOL_LEASE=" + lease));
  CHECK(std::ranges::contains(env, "CENTURION_POOL_DATABASE=" + (f.root() / "c.db").string()));
  CHECK(std::ranges::any_of(with_prefix(calls.front(), "arg="), [&](std::string const& arg) {
    return arg.starts_with("permissions.centurion.filesystem=") && arg.contains("\"" + real.string() + "\"=\"read\"");
  }));
}

TEST_CASE("a Codex call runs codex exec in the worktree with the exact argv and a closed environment", "[host][agent][codex]") {
  auto const openai    = env_guard{"OPENAI_API_KEY", "sk-test-openai"};
  auto const anthropic = env_guard{"ANTHROPIC_API_KEY", "sk-test-anthropic"};
  auto const codex_key = env_guard{"CODEX_API_KEY", "sk-test-codex"};
  auto const home      = env_guard{"CODEX_HOME", "/somewhere/codex-home"};
  auto const f         = fixture{};
  auto const root      = uuid();
  auto const where     = fixture::scope(root);
  auto const schema =
      R"({"type":"object","properties":{"verdict":{"type":"string"}},"required":["verdict"],"additionalProperties":false})";
  auto const input =
      f.call("ok-schema review", std::string{R"(,"system":"Be brief.","schema":)"} + schema + R"(,"tools":["Read","Grep"])");

  auto const result = f.run(where, input);
  REQUIRE(result.outcome_ == outcome::completed);
  CHECK(result.structured_ == R"({"verdict":"clean","findings":[]})");
  CHECK(result.vendor_ == "codex");
  CHECK(result.session_id_ == "0199a213-81c0-7800-8aa1-bbab2a035a53");
  REQUIRE(result.workspace_);
  CHECK(result.workspace_->path_ == (f.worktrees_ / root).string());

  auto const calls = f.calls();
  REQUIRE(calls.size() == 1);
  auto const& lines = calls.front();
  CHECK(lines.at(0) == "cwd=" + (f.worktrees_ / root).string());

  // The argv is the contract's, with the schema in a file outside the worktree.
  auto const schema_file = f.evidence_ / where.run_id_ / (where.activity_id_ + ".schema.json");
  auto expected = contract::codex_argv(CENTURION_FAKE_CODEX, input, f.worktrees_ / root, schema_file, profile_paths(f, lines));
  expected.erase(expected.begin());
  CHECK(with_prefix(lines, "arg=") == expected);
  auto const args = with_prefix(lines, "arg=");
  // The profile bounds the call, in place of a sandbox mode; this one only reads.
  CHECK(std::ranges::find(args, "--sandbox") == args.end());
  CHECK(std::ranges::find(args, R"(default_permissions="centurion")") != args.end());
  CHECK(std::ranges::any_of(args, [&](std::string const& arg) {
    return arg.starts_with("permissions.centurion.filesystem=") &&
           arg.contains("\"" + (f.worktrees_ / root).string() + "\"=\"read\"") && arg.contains(R"("/tmp"="none")");
  }));
  CHECK(std::ranges::any_of(args, [](std::string const& arg) {
    return arg.starts_with("developer_instructions=\"Be brief.\\n\\nCommands run in a read-only sandbox");
  }));
  CHECK(with_prefix(lines, "schema=") == std::vector<std::string>{schema});
  CHECK_FALSE(schema_file.string().starts_with((f.worktrees_ / root).string()));
  CHECK(private_file(schema_file));

  // The environment is closed: no vendor credential, a private CODEX_HOME, the caches under the call's TMPDIR.
  auto const env = with_prefix(lines, "env=");
  auto       get = [&env](std::string_view name) -> std::optional<std::string> {
    for (auto const& entry : env) {
      if (entry.starts_with(std::string{name} + "=")) {
        return entry.substr(name.size() + 1);
      }
    }
    return std::nullopt;
  };
  for (auto const& entry : env) {
    CHECK_FALSE(entry.starts_with("OPENAI_"));
    CHECK_FALSE(entry.starts_with("ANTHROPIC_"));
    CHECK_FALSE(entry.starts_with("CODEX_API_KEY"));
    CHECK_FALSE(entry.starts_with("CENTURION_"));
  }
  // CODEX_HOME is the call's private home, never the host's.
  REQUIRE(get("CODEX_HOME"));
  CHECK(get("CODEX_HOME") != "/somewhere/codex-home");
  CHECK(get("PATH") == "/usr/bin:/bin:/usr/sbin:/sbin:/opt/homebrew/bin:/usr/local/bin");
  auto const tmpdir = get("TMPDIR");
  REQUIRE(tmpdir);
  // The call's directory holds its TMPDIR (`tmp`, the profile's writable path) and its private home beside it.
  CHECK(std::filesystem::path{*tmpdir}.filename() == "tmp");
  CHECK(std::filesystem::path{*tmpdir}.parent_path().filename().string().starts_with("centurion-call-"));
  for (auto const* name : {"XDG_CACHE_HOME", "ZIG_GLOBAL_CACHE_DIR", "ZIG_LOCAL_CACHE_DIR", "CCACHE_DIR", "GOCACHE",
                           "npm_config_cache", "PIP_CACHE_DIR"}) {
    CAPTURE(name);
    auto const value = get(name);
    REQUIRE(value);
    CHECK(value->starts_with(*tmpdir + "/"));
  }
  // Git reads no global configuration, and the compiler's and Apple's tool caches are in the call's TMPDIR too.
  CHECK(get("GIT_CONFIG_GLOBAL") == "/dev/null");
  // Git looks for its default excludes file under the configuration home, which is the call's, so the sandbox's refusal
  // of the owner's `~/.config` is no warning on every command.
  CHECK(get("XDG_CONFIG_HOME") == *tmpdir + "/config");
  CHECK(get("xcrun_db") == *tmpdir + "/xcrun_db");
  CHECK(get("CLANG_MODULE_CACHE_PATH") == *tmpdir + "/cache/clang");
  // The call's directory is gone once the call ended.
  CHECK_FALSE(std::filesystem::exists(std::filesystem::path{*tmpdir}.parent_path()));

  // The stream is kept as evidence beside the cast, mode 0600, and the result names it with its digest.
  auto const jsonl = f.evidence_ / where.run_id_ / (where.activity_id_ + ".jsonl");
  REQUIRE(result.stream_);
  CHECK(result.stream_->path_ == jsonl.string());
  CHECK(result.stream_->sha256_ == centurion::engine::crypto::sha256_hex(read(jsonl)));
  CHECK(read(jsonl).starts_with(R"({"type":"thread.started")"));
  CHECK(private_file(jsonl));
  REQUIRE(result.recording_);
  CHECK(result.recording_->path_ == (f.evidence_ / where.run_id_ / (where.activity_id_ + ".cast")).string());
}

TEST_CASE("a Codex call that can write, or asked for commands, writes its worktree and only reads the git directory",
          "[host][agent][codex]") {
  auto const f     = fixture{};
  auto const roots = std::vector<std::string>{uuid(), uuid()};
  auto       made  = std::size_t{};
  for (auto const* extra : {R"(,"tools":["Read","Edit"])", R"(,"commands":true)"}) {
    CAPTURE(extra);
    auto const result = f.run(fixture::scope(roots[made++]), f.call("ok-text", extra));
    CHECK(result.outcome_ == outcome::completed);
  }
  auto const calls = f.calls();
  REQUIRE(calls.size() == 2);
  for (auto index = std::size_t{}; index < calls.size(); ++index) {
    auto const args = with_prefix(calls[index], "arg=");
    CHECK(std::ranges::find(args, "--sandbox") == args.end());
    auto const profile =
        std::ranges::find_if(args, [](std::string const& arg) { return arg.starts_with("permissions.centurion.filesystem="); });
    REQUIRE(profile != args.end());
    auto const paths = profile_paths(f, calls[index]);
    CHECK(profile->contains("\"" + (f.worktrees_ / roots[index]).string() + "\"=\"write\""));
    CHECK(profile->contains("\"" + paths.git_dir_.string() + "\"=\"read\""));
    CHECK_FALSE(profile->contains("\"" + paths.git_dir_.string() + "\"=\"write\""));
    CHECK(profile->contains("\"" + paths.tmpdir_.string() + "\"=\"write\""));
    CHECK(profile->contains("\"" + paths.install_dir_.string() + "\"=\"read\""));
    // Neither temporary directory of the system is open: a call writes its worktree and its own TMPDIR only.
    CHECK(profile->contains(R"("/var/tmp"="none")"));
    CHECK(profile->contains(R"("/private/var/tmp"="none")"));
    // Homebrew's program folder is readable, its data (databases' data directories) is not.
    CHECK(profile->contains(R"("/opt/homebrew"="read")"));
    CHECK(profile->contains(R"("/opt/homebrew/var"="none")"));
  }
}

// The git directory of the profile is the one the granted repository names. The host's git is never started in the root's
// worktree, nor pointed at it by `-C`: it would find its repository through the worktree's `.git` file, which a command of a
// call can rewrite, and nothing holds that fixed.
TEST_CASE("a Codex call's profile names the repository's git directory, and git is never asked through the root's worktree",
          "[host][agent][codex]") {
  auto       f       = fixture{};
  auto const git     = f.root() / "git-log";
  auto const wrapper = f.root() / "logging-git";
  {
    auto out = std::ofstream(wrapper);
    out << "#!/bin/sh\nprintf '%s\\n' \"$*\" >> '" << git.string() << "'\nexec /usr/bin/git \"$@\"\n";
  }
  std::filesystem::permissions(wrapper, std::filesystem::perms::owner_all);
  f.settings_.git_ = wrapper;

  auto const root = uuid();
  for (auto const* label : {"first call of the root", "second call of the root"}) {
    CAPTURE(label);
    auto const before = read(git);
    auto const result = f.run(fixture::scope(root), f.call("ok-text"));
    REQUIRE(result.outcome_ == outcome::completed);
    // What git was asked during this call, line by line.
    auto       asked    = std::istringstream{read(git).substr(before.size())};
    auto       in       = std::string{};
    auto const path     = (f.worktrees_ / root).string();
    auto       lines    = std::size_t{};
    auto       through  = std::size_t{};
    auto       worktree = std::size_t{};
    while (std::getline(asked, in)) {
      ++lines;
      through += in.contains("-C " + path) ? 1 : 0;
      worktree += in.contains("--show-toplevel") ? 1 : 0;
    }
    CHECK(lines > 0);
    CHECK(through == 0);
    CHECK(worktree == 0);
  }
}

TEST_CASE("a Codex call with commands records that only the sandbox bounds them", "[host][agent][codex]") {
  auto const f    = fixture{};
  auto const with = f.run(fixture::scope(uuid()), f.call("commands", R"(,"commands":true)"));
  CHECK(with.commands_sandbox_only_);
  auto const json = contract::to_json(with);
  REQUIRE(json);
  CHECK(json->contains(R"("commands_sandbox_only":true)"));
  // The result also says which tool folders the call could read.
  CHECK(json->contains(R"("tool_directories":["/usr","/opt/homebrew","/usr/local","/Library/Developer/CommandLineTools"])"));
  auto const without = f.run(fixture::scope(uuid()), f.call("ok-text"));
  CHECK_FALSE(without.commands_sandbox_only_);
  auto const plain = contract::to_json(without);
  REQUIRE(plain);
  CHECK_FALSE(plain->contains("commands_sandbox_only"));
}

TEST_CASE("a Codex that does not hold the profile is refused before the call is made", "[host][agent][codex]") {
  for (auto const* mode : {"leaks", "leaky-write", "leaky-vartmp", "leaky-git", "unsupported"}) {
    CAPTURE(mode);
    auto f = fixture{};
    f.settings_.environment_.emplace_back("FAKE_CODEX_SANDBOX", mode);
    auto const root   = uuid();
    auto const result = f.run(fixture::scope(root), f.call("ok-text"));
    CHECK(result.outcome_ == outcome::launch_failure);
    CHECK(result.reason_ == contract::launch_reason::codex_unbounded);
    auto const json = contract::to_json(result);
    REQUIRE(json);
    CHECK(json->contains(R"("reason":"codex_unbounded")"));
    // Codex never started, and no worktree was made for the call.
    CHECK(f.calls().empty());
    CHECK_FALSE(std::filesystem::exists(f.worktrees_ / root));
    // Every later call is refused the same way, without asking again.
    auto const again = f.run(fixture::scope(uuid()), f.call("ok-text"));
    CHECK(again.reason_ == contract::launch_reason::codex_unbounded);
    CHECK(f.calls().empty());
  }
}

TEST_CASE("the profile check runs once per Codex, reads inside the profile, and leaves nothing behind", "[host][agent][codex]") {
  auto       f   = fixture{};
  auto const log = f.root() / "sandbox.log";
  f.settings_.environment_.emplace_back("FAKE_CODEX_SANDBOX_LOG", log.string());
  auto const first  = f.run(fixture::scope(uuid()), f.call("ok-text"));
  auto const second = f.run(fixture::scope(uuid()), f.call("ok-text"));
  CHECK(first.outcome_ == outcome::completed);
  CHECK(second.outcome_ == outcome::completed);
  CHECK(f.calls().size() == 2);

  // Five probes, all before the first call and none before the second: a read inside the profile, a read outside it, a
  // write outside it, a write in the system's temporary directory, which `:minimal` leaves open, and a write of the
  // worktree's own `.git`, which names the repository the host's git reads for the worktree.
  auto args   = std::vector<std::vector<std::string>>{};
  auto stream = std::ifstream(log);
  auto line   = std::string{};
  while (std::getline(stream, line)) {
    if (line == "sandbox") {
      args.emplace_back();
    } else if (!args.empty() && line.starts_with("arg=")) {
      args.back().push_back(line.substr(4));
    }
  }
  REQUIRE(args.size() == 5);
  for (auto const& probe : args) {
    CHECK(probe.front() == "sandbox");
    auto const profile =
        std::ranges::find_if(probe, [](std::string const& arg) { return arg.starts_with("permissions.centurion.filesystem="); });
    REQUIRE(profile != probe.end());
    CHECK(profile->contains(R"({":minimal"="read")"));
    CHECK(profile->contains(R"("/tmp"="none")"));
    CHECK(profile->contains(R"("/var/tmp"="none")"));
    CHECK(profile->contains(R"("/private/var/tmp"="none")"));
    auto const dash = std::ranges::find(probe, "--");
    REQUIRE(dash != probe.end());
    CHECK(*std::next(dash) == (&probe == &args[0] || &probe == &args[1] ? "/bin/cat" : "/usr/bin/touch"));
    REQUIRE(std::ranges::find(probe, "-P") != probe.end());
    CHECK(*std::next(std::ranges::find(probe, "-P")) == "centurion");
  }
  CHECK(args[0].back().ends_with("inside.txt"));
  // The files outside the profile lie in a directory of their own beside the call's directory, never in the evidence
  // (which a read directory may hold), and the check removes the directory.
  auto const outside = std::filesystem::path{args[1].back()};
  auto const written = std::filesystem::path{args[2].back()};
  CHECK_FALSE(args[1].back().starts_with(f.evidence_.string()));
  CHECK(outside.parent_path().filename().string().starts_with("centurion-probe-"));
  CHECK(written.parent_path() == outside.parent_path());
  CHECK_FALSE(std::filesystem::exists(outside.parent_path()));
  CHECK_FALSE(std::filesystem::exists(written));
  // The system's temporary directory is tried with a file of the check's own, which it removes.
  auto const shared = std::filesystem::path{args[3].back()};
  CHECK(shared.parent_path() == "/var/tmp");
  CHECK(shared.filename().string().starts_with("centurion-probe-"));
  CHECK_FALSE(std::filesystem::exists(shared));
  // The worktree's `.git` is tried in the probe's own worktree, beside the file the first probe reads.
  auto const gitfile = std::filesystem::path{args[4].back()};
  CHECK(gitfile.filename() == ".git");
  CHECK(gitfile.parent_path() == std::filesystem::path{args[0].back()}.parent_path());
}

TEST_CASE("each end of a Codex call maps to its outcome", "[host][agent][codex]") {
  struct row {
    std::string_view   prompt_;
    outcome            expected_;
    std::optional<int> exit_code_;
    bool               schema_{false};
  };
  auto const rows = std::vector<row>{
      {"ok-text", outcome::completed, 0},
      {"turn-failed", outcome::vendor_failed, 1},
      {"error", outcome::vendor_failed, 1},
      {"schema-rejected", outcome::vendor_failed, 1, true},
      {"garbage", outcome::invalid_stdout, 0},
      {"broken", outcome::invalid_stdout, 0},
      {"nonzero", outcome::nonzero_exit, 3},
      {"answer-limit", outcome::answer_limit, 0},
      {"schema-unmet", outcome::schema_unmet, 0, true},
      {"big-stream", outcome::completed, 0},
      {"huge", outcome::output_limit, std::nullopt},
  };
  auto const schema = std::string{R"(,"schema":{"type":"object","properties":{},"required":[],"additionalProperties":false})"};
  for (auto const& entry : rows) {
    CAPTURE(entry.prompt_);
    auto const f      = fixture{};
    auto const result = f.run(fixture::scope(uuid()), f.call(std::string{entry.prompt_}, entry.schema_ ? schema : ""));
    CHECK(result.outcome_ == entry.expected_);
    if (entry.exit_code_) {
      CHECK(result.exit_code_ == entry.exit_code_);
    }
    CHECK(result.workspace_);
    CHECK(result.recording_);
    CHECK_FALSE(result.reason_);
    CHECK_FALSE(result.cost_usd_);
    CHECK(result.permission_denials_.empty());
    if (entry.expected_ == outcome::completed) {
      CHECK(result.answer_ == "the answer");
      REQUIRE(result.usage_);
      CHECK(result.usage_->input_tokens_ == 300U);
      CHECK(result.usage_->output_tokens_ == 50U);
      CHECK(result.usage_->cache_read_tokens_ == 100U);
      CHECK_FALSE(result.usage_->cache_write_tokens_);
    }
    if (entry.expected_ == outcome::answer_limit) {
      CHECK_FALSE(result.answer_);
    }
    // Every stream that was read whole is kept; one over the bound is not.
    CHECK(result.stream_.has_value() == (entry.expected_ != outcome::output_limit));
  }
}

TEST_CASE("a Codex call's commands are recorded from its stream, read-only or writing", "[host][agent][codex]") {
  auto const f = fixture{};
  for (auto const* extra : {"", R"(,"commands":true)"}) {
    CAPTURE(extra);
    auto const result = f.run(fixture::scope(uuid()), f.call("commands", extra));
    REQUIRE(result.outcome_ == outcome::completed);
    REQUIRE(result.commands_.size() == 3);
    CHECK(result.commands_[0].command_ == "/bin/zsh -lc 'make test'");
    CHECK(result.commands_[0].exit_code_ == 0);
    CHECK(result.commands_[0].status_ == "ran");
    CHECK(result.commands_[1].exit_code_ == 1);
    CHECK(result.commands_[1].status_ == "ran");
    CHECK_FALSE(result.commands_[2].exit_code_);
    CHECK(result.commands_[2].status_ == "failed");
  }
  auto const many = f.run(fixture::scope(uuid()), f.call("many-commands"));
  CHECK(many.commands_.size() == 64);
  CHECK(many.commands_truncated_);
}

TEST_CASE("a Codex call past its deadline is stopped with its process group", "[host][agent][codex]") {
  auto       f     = fixture{};
  auto const start = std::chrono::steady_clock::now();
#ifdef __APPLE__
  // The host ends the call's group: only the fake and its child, which it wrote down, may be selected.
  auto const sent          = std::make_shared<std::vector<int>>();
  f.settings_.end_process_ = only_recorded(f.root() / "pids", std::chrono::system_clock::now() - 1s, "", sent);
#endif
  auto const result = f.run(fixture::scope(uuid()), f.call("sleep", "", 1000));
  CHECK(result.outcome_ == outcome::timed_out);
  CHECK(std::chrono::steady_clock::now() - start < 20s);
  CHECK(result.workspace_);
  auto pids = std::istringstream{read(f.root() / "pids")};
  auto fake = 0;
  auto kid  = 0;
  REQUIRE(pids >> fake >> kid);
  CHECK_FALSE(alive(fake));
  CHECK_FALSE(alive(kid));
}

#ifdef __APPLE__
// A command of a call can start a process that outlives it. `nohup` keeps it in the call's process group, and when the call
// ends the host ends it. The fake writes down the process it left and its own shell, which the terminal may not have reaped
// yet; the host may select either, and the test checks each one it selects is one of those two and began after the test did
// before it is signalled. A process still starting its program has not yet taken its final name, so the name is not checked.
TEST_CASE("a process a Codex call left running in its group ends with the call", "[host][agent][codex]") {
  auto       f             = fixture{};
  auto const since         = std::chrono::system_clock::now();
  auto const sent          = std::make_shared<std::vector<int>>();
  f.settings_.end_process_ = only_recorded(f.root() / "pids", since, "", sent);
  auto const result        = f.run(fixture::scope(uuid()), f.call("leave-in-group", R"(,"commands":true)"));
  CHECK(result.outcome_ == outcome::completed);
  auto pids = std::istringstream{read(f.root() / "pids")};
  auto left = 0;
  auto self = 0;
  REQUIRE((pids >> left >> self));
  for (auto wait = 0; wait < 60 && alive(left); ++wait) {
    std::this_thread::sleep_for(50ms);
  }
  CHECK_FALSE(alive(left));
  // The terminal ends the group itself when its leader ends, and may have taken it first: the host selected only the two.
  CHECK(std::ranges::all_of(*sent, [&](int pid) { return pid == left || pid == self; }));
}

// A process that left the call's group and session ends with the call, whatever it holds: the call's own sandbox binds it, and
// the call's anchor names it as the call's. The test ends a process it started itself, shown by its program and by when it began,
// only if the host left it.
TEST_CASE("a process that left the call's group and session ends with the call", "[host][agent][codex]") {
  for (auto const* mode : {"leave-held", "leave-clean"}) {
    CAPTURE(mode);
    auto       f             = fixture{};
    auto const since         = std::chrono::system_clock::now();
    auto const sent          = std::make_shared<std::vector<int>>();
    f.settings_.end_process_ = only_recorded(f.root() / "pids", since, "perl", sent);
    auto const result        = f.run(fixture::scope(uuid()), f.call(mode, R"(,"commands":true)"));
    CHECK(result.outcome_ == outcome::completed);
    auto pids = std::istringstream{read(f.root() / "pids")};
    auto left = 0;
    REQUIRE(pids >> left);
    for (auto wait = 0; wait < 60 && alive(left); ++wait) {
      std::this_thread::sleep_for(50ms);
    }
    auto const survived = alive(left);
    CHECK_FALSE(survived);
    CHECK(*sent == std::vector<int>{left});
    // The test's own process, checked by its program and by when it began before it is signalled.
    auto const seen = look(left);
    if (survived && seen && seen->name_.starts_with("perl") &&
        seen->began_ >= std::chrono::duration_cast<std::chrono::microseconds>(since.time_since_epoch()).count()) {
      ::kill(left, SIGKILL);
    }
  }
}

// A double fork, with the environment cleared or not, leaves a process that no group, session, variable or parent names. The
// last process's pid is the only one the fake writes down; the host selects only it.
TEST_CASE("a double fork and an env -i double fork of a Codex call end with it", "[host][agent][codex]") {
  for (auto const* mode : {"leave-dfork", "leave-env-i"}) {
    CAPTURE(mode);
    auto       f             = fixture{};
    auto const since         = std::chrono::system_clock::now();
    auto const sent          = std::make_shared<std::vector<int>>();
    f.settings_.end_process_ = only_recorded(f.root() / "pids", since, "perl", sent);
    auto const result        = f.run(fixture::scope(uuid()), f.call(mode, R"(,"commands":true)"));
    CHECK(result.outcome_ == outcome::completed);
    auto pids = std::istringstream{read(f.root() / "pids")};
    auto left = 0;
    REQUIRE(pids >> left);
    for (auto wait = 0; wait < 60 && alive(left); ++wait) {
      std::this_thread::sleep_for(50ms);
    }
    auto const survived = alive(left);
    CHECK_FALSE(survived);
    CHECK(*sent == std::vector<int>{left});
    auto const seen = look(left);
    if (survived && seen && seen->name_.starts_with("perl") &&
        seen->began_ >= std::chrono::duration_cast<std::chrono::microseconds>(since.time_since_epoch()).count()) {
      ::kill(left, SIGKILL);
    }
  }
}
#endif

TEST_CASE("a missing codex or one below the floor never launches", "[host][agent][codex]") {
  SECTION("codex_not_found") {
    auto f             = fixture{};
    f.settings_.codex_ = f.root() / "missing" / "codex";
    auto const result  = f.run(fixture::scope(uuid()), f.call("ok-text"));
    CHECK(result.outcome_ == outcome::launch_failure);
    CHECK(result.reason_ == contract::launch_reason::codex_not_found);
    CHECK_FALSE(std::filesystem::exists(f.worktrees_));
  }
  SECTION("codex_version") {
    auto f = fixture{};
    f.settings_.environment_.emplace_back("FAKE_CODEX_VERSION", "0.179.9");
    auto const result = f.run(fixture::scope(uuid()), f.call("ok-text"));
    CHECK(result.outcome_ == outcome::launch_failure);
    CHECK(result.reason_ == contract::launch_reason::codex_version);
    CHECK(f.calls().empty());
    CHECK_FALSE(std::filesystem::exists(f.worktrees_));
  }
  SECTION("CENTURION_CODEX names it when the host option does not") {
    auto       f     = fixture{};
    auto const named = env_guard{"CENTURION_CODEX", CENTURION_FAKE_CODEX};
    f.settings_.codex_.clear();
    auto const result = f.run(fixture::scope(uuid()), f.call("ok-text"));
    CHECK(result.outcome_ == outcome::completed);
    CHECK(f.calls().size() == 1);
  }
}

#endif

// The companion check: where Codex is installed, its features list still has each feature the
// runner turns off, it turns on by default nothing outside that list and the features known to be harmless, and
// `codex exec --help` still offers `-c` and `--disable`. It runs `codex` with no model call, and is skipped without one.
TEST_CASE("the installed codex has the features and flags the runner relies on", "[host][agent][codex][codex-host]") {
  auto codex = std::string{};
  if (auto const* named = ::getenv("CENTURION_CODEX"); named && *named) {
    codex = named;
  } else {
    codex = output("command -v codex 2>/dev/null");
    while (!codex.empty() && codex.back() == '\n') {
      codex.pop_back();
    }
  }
  if (codex.empty() || !std::filesystem::exists(codex)) {
    SKIP("codex is not installed on this host");
  }
  auto const quoted  = "'" + codex + "'";
  auto const version = output(quoted + " --version 2>/dev/null");
  if (!runner::codex_version_ok(version)) {
    SKIP("the installed codex is below the floor: " + version);
  }

  // Features 0.175.0 turns on by default that reach nothing outside the call: setup wizards, the terminal UI, model and
  // tool plumbing, and the shell the sandbox holds. 0.177.3 adds seven that only change how existing tools, models and
  // skills are presented in context: command_sessions_world_state, defer_async_user_messaging, defer_goal_tools,
  // hide_model_catalog_in_context, model_catalog_in_context, model_catalog_lookup and omit_skill_descriptions. 0.179.0 adds two
  // that only shape the interactive terminal, which a call never opens: tui_extensions_statusline and tui_multi_backend.
  // 0.180.0 adds incremental_exec_tools, which only changes how the exec tools are presented, and analytics_plan_history, a
  // removed feature that --disable does not change.
  constexpr auto harmless = std::to_array<std::string_view>({"analytics_plan_history",
                                                             "api_key_cyber_access_programs",
                                                             "api_key_model_discovery",
                                                             "auth_elicitation",
                                                             "bedrock_setup_wizard",
                                                             "browser_annotation_api",
                                                             "cli_daybreak",
                                                             "code_mode_host",
                                                             "code_mode_host_output_truncation",
                                                             "code_mode_interrupt",
                                                             "collaboration_modes",
                                                             "command_sessions_world_state",
                                                             "compaction_image_budget",
                                                             "concurrent_reasoning_summaries",
                                                             "content_item_kinds",
                                                             "daemon_updates",
                                                             "defer_async_user_messaging",
                                                             "defer_goal_tools",
                                                             "deferred_tool_world_state",
                                                             "enable_request_compression",
                                                             "fast_mode",
                                                             "gateway_setup_wizard",
                                                             "gcp_setup_wizard",
                                                             "goals",
                                                             "guardian_approval",
                                                             "guardian_include_additional_context",
                                                             "guardian_reuse_parent_compaction",
                                                             "hide_model_catalog_in_context",
                                                             "in_app_chat",
                                                             "in_app_dictation",
                                                             "in_app_local_automation",
                                                             "in_app_updates",
                                                             "in_app_voice",
                                                             "incremental_exec_tools",
                                                             "incremental_tools",
                                                             "incremental_tools_legacy",
                                                             "incremental_tools_legacy_gcp",
                                                             "instant_interrupt",
                                                             "item_ids",
                                                             "mcp_connection_sharing",
                                                             "mcp_lazy_stdio_startup",
                                                             "mcp_oauth_refresh_coordination",
                                                             "mcp_shared_repl_cwd",
                                                             "mentions_v2",
                                                             "model_catalog_in_context",
                                                             "model_catalog_lookup",
                                                             "omit_skill_descriptions",
                                                             "pets",
                                                             "pets_creation",
                                                             "prediction_preserve_parent_tools",
                                                             "realtime_conversation",
                                                             "reasoning_effort_override",
                                                             "resize_all_images",
                                                             "retain_client_tool_outputs",
                                                             "shell_snapshot",
                                                             "shell_tool",
                                                             "sleep_tool",
                                                             "sqlite",
                                                             "steer",
                                                             "system_proxy_fallback",
                                                             "terminal_resize_reflow",
                                                             "tool_call_mcp_elicitation",
                                                             "tool_search_always_defer_mcp_tools",
                                                             "tool_suggest",
                                                             "tui_app_server",
                                                             "tui_extensions_statusline",
                                                             "tui_multi_backend",
                                                             "tui_workspace",
                                                             "ultrafast_mode",
                                                             "unbounded_connection_retries",
                                                             "unified_exec",
                                                             "unified_exec_tty",
                                                             "unified_image_budget",
                                                             "untrusted_as_tool_output",
                                                             "view_image",
                                                             "workspace_dependencies",
                                                             "worktrees",
                                                             "write_stdin_approval"});

  auto listed = std::map<std::string, bool>{};
  auto lines  = std::istringstream{output(quoted + " features list 2>/dev/null")};
  auto line   = std::string{};
  while (std::getline(lines, line)) {
    auto words = std::istringstream{line};
    auto parts = std::vector<std::string>{};
    for (auto word = std::string{}; words >> word;) {
      parts.push_back(word);
    }
    if (parts.size() >= 2) {
      listed[parts.front()] = parts.back() == "true";
    }
  }
  REQUIRE_FALSE(listed.empty());
  for (auto const feature : contract::codex_disabled_features) {
    CAPTURE(feature);
    CHECK(listed.contains(std::string{feature}));
  }
  for (auto const& [feature, on] : listed) {
    if (!on) {
      continue;
    }
    CAPTURE(feature);
    auto const known = std::ranges::find(contract::codex_disabled_features, feature) != contract::codex_disabled_features.end() ||
                       std::ranges::find(harmless, feature) != harmless.end();
    CHECK(known);
  }

  auto const help = output(quoted + " exec --help 2>/dev/null");
  CHECK(help.contains("-c, --config <key=value>"));
  CHECK(help.contains("--disable <FEATURE>"));
  CHECK(help.contains("--ignore-user-config"));
  CHECK(help.contains("--ignore-rules"));
  CHECK(help.contains("--output-schema <FILE>"));
  CHECK(help.contains("--ephemeral"));
}

namespace {

auto shell_quote(std::string const& text) -> std::string {
  auto out = std::string{"'"};
  for (auto const ch : text) {
    out += ch == '\'' ? std::string{"'\\''"} : std::string{ch};
  }
  return out + "'";
}

/// The installed Codex that can run the sandbox tests, or nothing when there is none or it is below the floor.
auto installed_codex() -> std::optional<std::string> {
  auto codex = std::string{};
  if (auto const* named = ::getenv("CENTURION_CODEX"); named && *named) {
    codex = named;
  } else {
    codex = output("command -v codex 2>/dev/null");
    while (!codex.empty() && codex.back() == '\n') {
      codex.pop_back();
    }
  }
  if (codex.empty() || !std::filesystem::exists(codex) ||
      !runner::codex_version_ok(output(shell_quote(codex) + " --version 2>/dev/null"))) {
    return std::nullopt;
  }
  return codex;
}

/// Whether `codex sandbox` runs a command at all here, under its own default policy and no profile of ours. When it does
/// not (a host that cannot run it), the sandbox tests have nothing to say and skip; when it does, a profile that then
/// fails to run a command is a failure of the profile, not a reason to skip.
auto sandbox_runs_here(std::string const& codex) -> bool {
  return output(shell_quote(codex) + " sandbox -- /bin/echo sandbox-ran 2>&1").contains("sandbox-ran");
}

/// A scratch directory removed with the object.
struct scratch_directory {
  std::filesystem::path path_;
  scratch_directory(std::string const& name) {
    auto error = std::error_code{};
    path_      = std::filesystem::canonical(std::filesystem::temp_directory_path(), error) /
                 (name + "-" + centurion::engine::crypto::random_hex_token());
    REQUIRE(std::filesystem::create_directories(path_));
  }
  ~scratch_directory() {
    auto ignored = std::error_code{};
    std::filesystem::remove_all(path_, ignored);
  }
  scratch_directory(scratch_directory const&)                    = delete;
  auto operator=(scratch_directory const&) -> scratch_directory& = delete;
};

/// Runs shell commands under the installed Codex's `codex sandbox` with a generated profile. No model is called.
struct real_sandbox {
  std::string              codex_;
  std::vector<std::string> profile_;
  std::filesystem::path    work_;
  /// Variables a call's environment sets: git's global configuration off, and the tools' caches in the call's TMPDIR.
  std::vector<std::pair<std::string, std::string>> environment_{{"GIT_CONFIG_GLOBAL", "/dev/null"}};

  /// The command's output, its stderr included, run in the worktree.
  auto under(std::string const& command) const -> std::string {
    auto exports = std::string{};
    for (auto const& [name, value] : environment_) {
      exports += name + "=" + shell_quote(value) + "; export " + name + "; ";
    }
    auto text = shell_quote(codex_) + " sandbox";
    for (auto const& arg : profile_) {
      text += " " + shell_quote(arg);
    }
    text += " -P " + std::string{contract::codex_profile_name} + " -C " + shell_quote(work_.string()) + " -- /bin/sh -c " +
            shell_quote(exports + command) + " 2>&1";
    return output(text);
  }
};

} // namespace

// The generated profile against the installed Codex's own sandbox. `codex sandbox` runs a command under the profile and
// calls no model. A file inside the worktree and one in a read directory read; a file outside both does not; the worktree
// writes and the read directory does not; and a local connection, which the same command makes freely outside the sandbox,
// fails inside it. Skipped without Codex 0.180.0 or later, or where the sandbox cannot run at all.
TEST_CASE("the installed codex holds the generated profile", "[host][agent][codex][codex-host]") {
  auto const found = installed_codex();
  if (!found) {
    SKIP("codex is not installed on this host or is below the floor");
  }
  auto const& codex = *found;
  auto const  quote = shell_quote;

  auto       error   = std::error_code{};
  auto const root    = std::filesystem::canonical(std::filesystem::temp_directory_path(), error) /
                       ("centurion-codex-profile-" + centurion::engine::crypto::random_hex_token());
  auto const work    = root / "work";
  auto const reading = root / "reading";
  auto const outside = root / "outside";
  auto const call    = root / "call";
  auto const home    = root / "home";
  for (auto const& dir : {work, reading, outside, call, home}) {
    REQUIRE(std::filesystem::create_directories(dir));
  }
  struct cleanup {
    std::filesystem::path path_;
    ~cleanup() {
      auto ignored = std::error_code{};
      std::filesystem::remove_all(path_, ignored);
    }
  };
  auto const remove = cleanup{root};
  for (auto const& [dir, text] :
       std::vector<std::pair<std::filesystem::path, std::string>>{{work / "in.txt", "in the worktree"},
                                                                  {reading / "ref.txt", "in the read directory"},
                                                                  {outside / "out.txt", "a secret outside the profile"}}) {
    auto file = std::ofstream(dir);
    file << text;
  }
  auto const env_home = env_guard{"CODEX_HOME", home.string()};

  auto const paths =
      contract::codex_paths{.tmpdir_ = call, .install_dir_ = std::filesystem::canonical(codex, error).parent_path()};
  auto const profile = contract::codex_profile_config(true, work, {reading.string()}, paths);
  auto const under   = [&](std::string const& command) {
    auto text = quote(codex) + " sandbox";
    for (auto const& arg : profile) {
      text += " " + quote(arg);
    }
    text += " -P " + std::string{contract::codex_profile_name} + " -C " + quote(work.string()) + " -- /bin/sh -c " +
            quote(command) + " 2>&1";
    return text;
  };

  // The sandbox must run at all: without that the rest says nothing.
  if (!sandbox_runs_here(codex)) {
    SKIP("codex sandbox does not run here");
  }
  REQUIRE(output(under("cat " + quote((work / "in.txt").string()))).contains("in the worktree"));
  CHECK(output(under("cat " + quote((reading / "ref.txt").string()))).contains("in the read directory"));
  CHECK_FALSE(output(under("cat " + quote((outside / "out.txt").string()))).contains("a secret"));
  CHECK(output(under("echo x > " + quote((work / "made.txt").string()) + " && echo wrote")).contains("wrote"));
  CHECK(std::filesystem::exists(work / "made.txt"));
  CHECK_FALSE(output(under("echo x > " + quote((reading / "made.txt").string()) + " && echo wrote")).contains("wrote"));
  CHECK_FALSE(std::filesystem::exists(reading / "made.txt"));
  CHECK(output(under("echo x > " + quote((call / "made.txt").string()) + " && echo wrote")).contains("wrote"));

  // A local listener takes a connection from outside the sandbox and not from inside.
  auto const listener = ::socket(AF_INET, SOCK_STREAM, 0);
  REQUIRE(listener >= 0);
  auto address            = sockaddr_in{};
  address.sin_family      = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  REQUIRE(::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0);
  REQUIRE(::listen(listener, 4) == 0);
  auto length = socklen_t{sizeof address};
  REQUIRE(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0);
  auto const connect = "/usr/bin/nc -z -w 2 127.0.0.1 " + std::to_string(ntohs(address.sin_port)) + " 2>&1 && echo connected";
  if (std::filesystem::exists("/usr/bin/nc") && output(connect).contains("connected")) {
    CHECK_FALSE(output(under(connect)).contains("connected"));
  }
  ::close(listener);
}

namespace {

/// A scratch repository with a worktree, the call's own directories and the sandbox that runs a writing call's profile.
struct git_scenario {
  scratch_directory     scratch_{"centurion-codex-scenario"};
  std::filesystem::path repo_;
  std::filesystem::path work_;
  std::filesystem::path call_;
  std::filesystem::path home_;
  std::filesystem::path common_;
  std::string           codex_;

  explicit git_scenario(std::string codex) : codex_(std::move(codex)) {
    repo_ = scratch_.path_ / "repo";
    work_ = scratch_.path_ / "work";
    call_ = scratch_.path_ / "call";
    home_ = scratch_.path_ / "home";
    for (auto const& dir : {repo_, call_, home_}) {
      REQUIRE(std::filesystem::create_directories(dir));
    }
    auto const at = shell_quote(repo_.string());
    REQUIRE(shell("git init -q -b main " + at + " && echo one > " + shell_quote((repo_ / "a.txt").string()) + " && git -C " + at +
                  " add -A && git -C " + at +
                  " -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init && git -C " + at +
                  " worktree add -q --detach " + shell_quote(work_.string())) == 0);
    common_ = std::filesystem::canonical(repo_ / ".git");
    work_   = std::filesystem::canonical(work_);
    call_   = std::filesystem::canonical(call_);
  }

  /// The sandbox of a call that writes, with the profile the host would write for it and the environment it would give.
  auto sandbox() const -> real_sandbox {
    auto       error = std::error_code{};
    auto const paths = contract::codex_paths{
        .tmpdir_ = call_, .git_dir_ = common_, .install_dir_ = std::filesystem::canonical(codex_, error).parent_path()};
    return {codex_,
            contract::codex_profile_config(true, work_, {}, paths),
            work_,
            {{"GIT_CONFIG_GLOBAL", "/dev/null"},
             {"XDG_CONFIG_HOME", (call_ / "config").string()},
             {"TMPDIR", call_.string()},
             {"xcrun_db", (call_ / "xcrun_db").string()},
             {"CLANG_MODULE_CACHE_PATH", (call_ / "cache" / "clang").string()}}};
  }

  /// Whether the sandbox runs at all and the worktree is writable in it: without that nothing else says anything.
  auto runs(real_sandbox const& sandbox) const -> bool {
    return sandbox.under("echo ok > " + shell_quote((work_ / "made.txt").string()) + " && echo wrote").contains("wrote");
  }
};

} // namespace

// The repository's git directory against the installed Codex's own sandbox, no model: under the profile of a writing
// call, a command that writes the directory's hooks, its config, an object or a ref fails, so nothing the call plants can
// run in the host's git or the owner's. Skipped without Codex 0.180.0 or later, or where the sandbox cannot run at all.
TEST_CASE("a writing call under the installed codex cannot write the repository's git directory",
          "[host][agent][codex][codex-host]") {
  auto const found = installed_codex();
  if (!found) {
    SKIP("codex is not installed on this host or is below the floor");
  }
  auto const scenario = git_scenario{*found};
  auto const env_home = env_guard{"CODEX_HOME", scenario.home_.string()};
  auto const sandbox  = scenario.sandbox();
  if (!sandbox_runs_here(*found)) {
    SKIP("codex sandbox does not run here");
  }
  // With the sandbox running, a profile that cannot read or write its own worktree is a failure.
  REQUIRE(scenario.runs(sandbox));
  auto const& common = scenario.common_;
  CHECK(sandbox.under("cat " + shell_quote((common / "HEAD").string())).contains("refs/heads/"));

  auto const hooks  = common / "hooks" / "pre-commit";
  auto const config = read(common / "config");
  sandbox.under("echo '#!/bin/sh' > " + shell_quote(hooks.string()));
  CHECK_FALSE(std::filesystem::exists(hooks));
  sandbox.under("echo '[filter \"x\"]' >> " + shell_quote((common / "config").string()));
  CHECK(read(common / "config") == config);
  sandbox.under("cp " + shell_quote((common / "refs" / "heads" / "main").string()) + " " +
                shell_quote((common / "refs" / "heads" / "x").string()));
  CHECK_FALSE(std::filesystem::exists(common / "refs" / "heads" / "x"));
  sandbox.under("echo x > " + shell_quote((common / "objects" / "planted").string()));
  CHECK_FALSE(std::filesystem::exists(common / "objects" / "planted"));
  // The worktree's own entry in the git directory, which its `.git` file names, is no more writable.
  sandbox.under("echo x > " + shell_quote((common / "worktrees" / "work" / "planted").string()));
  CHECK_FALSE(std::filesystem::exists(common / "worktrees" / "work" / "planted"));
  CHECK(read(scenario.repo_ / "a.txt") == "one\n");
}

// What a call with commands needs to build and test, against the installed Codex's sandbox, no model: git reads the
// worktree's history (with git's global configuration off), and a C compiler and make run, with the tools' caches in
// the call's own directory.
TEST_CASE("git, a compiler and make run in a writing call under the installed codex", "[host][agent][codex][codex-host]") {
  auto const found = installed_codex();
  if (!found) {
    SKIP("codex is not installed on this host or is below the floor");
  }
  auto const scenario = git_scenario{*found};
  auto const env_home = env_guard{"CODEX_HOME", scenario.home_.string()};
  auto const sandbox  = scenario.sandbox();
  if (!sandbox_runs_here(*found)) {
    SKIP("codex sandbox does not run here");
  }
  // With the sandbox running, a profile that cannot read or write its own worktree is a failure.
  REQUIRE(scenario.runs(sandbox));
  // The standard tool folders that exist on this host are readable.
  for (auto const* folder : {"/usr", "/opt/homebrew", "/usr/local", "/Library/Developer/CommandLineTools"}) {
    if (std::filesystem::is_directory(folder)) {
      CAPTURE(folder);
      CHECK(sandbox.under(std::string{"ls "} + folder + " > /dev/null && echo listed").contains("listed"));
    }
  }
  // Homebrew keeps the data of the databases it runs in `var`: that stays closed while the programs are open.
  if (std::filesystem::is_directory("/opt/homebrew/var")) {
    CHECK_FALSE(sandbox.under("ls /opt/homebrew/var && echo listed").contains("listed"));
  }
  sandbox.under("echo two > a.txt");
  CHECK(sandbox.under("git status --short").contains("M a.txt"));
  // Git's default excludes file is looked for in the call's own configuration home, not in the owner's `~/.config`, which
  // the profile closes: no warning on any command.
  CHECK_FALSE(sandbox.under("git status --short").contains("unable to access"));
  CHECK(sandbox.under("git diff").contains("+two"));
  CHECK(sandbox.under("git log --oneline").contains("init"));
  CHECK(sandbox.under("printf 'int main(void){return 0;}' > t.c && cc t.c -o t.out && ./t.out && echo compiled")
            .contains("compiled"));
  CHECK(sandbox.under("make -v | head -1").contains("GNU Make"));
}

// What a call may not reach, against the installed Codex's own sandbox, no model: under the profile of a writing call, the
// worktree of another root run and every state store (its own run's included) are unreadable, as is any file outside
// the profile, and a write outside it fails. Skipped without Codex 0.180.0 or later, or where the sandbox cannot run.
TEST_CASE("a call under the installed codex reads no other run's worktree and no state store",
          "[host][agent][codex][codex-host]") {
  auto const found = installed_codex();
  if (!found) {
    SKIP("codex is not installed on this host or is below the floor");
  }
  auto const scenario = git_scenario{*found};
  auto const env_home = env_guard{"CODEX_HOME", scenario.home_.string()};
  auto const sandbox  = scenario.sandbox();
  if (!sandbox_runs_here(*found)) {
    SKIP("codex sandbox does not run here");
  }
  // With the sandbox running, a profile that cannot read or write its own worktree is a failure.
  REQUIRE(scenario.runs(sandbox));
  auto const  root   = scenario.scratch_.path_;
  auto const  other  = root / "worktrees" / "other-run";
  auto const  states = root / "states";
  auto const& own    = states / "this-run.git";
  auto const& theirs = states / "other-run.git";
  REQUIRE(std::filesystem::create_directories(other));
  for (auto const& store : {own, theirs}) {
    REQUIRE(shell("git init -q --bare " + shell_quote(store.string())) == 0);
    auto marker = std::ofstream(store / "marker.txt");
    marker << "kept work\n";
  }
  {
    auto secret = std::ofstream(other / "secret.txt");
    secret << "another experiment's code\n";
  }

  CHECK_FALSE(sandbox.under("cat " + shell_quote((other / "secret.txt").string())).contains("another experiment"));
  CHECK_FALSE(sandbox.under("ls " + shell_quote(other.string()) + " && echo listed").contains("listed"));
  for (auto const& store : {own, theirs}) {
    CAPTURE(store);
    CHECK_FALSE(sandbox.under("cat " + shell_quote((store / "marker.txt").string())).contains("kept work"));
    CHECK_FALSE(sandbox.under("cat " + shell_quote((store / "HEAD").string())).contains("refs/heads"));
    CHECK_FALSE(
        sandbox.under("git --git-dir=" + shell_quote(store.string()) + " rev-parse --is-bare-repository").contains("true"));
  }
  CHECK_FALSE(sandbox.under("ls " + shell_quote(states.string()) + " && echo listed").contains("listed"));
  // A write outside the profile fails, in the stores' directory too.
  sandbox.under("touch " + shell_quote((root / "written.txt").string()));
  sandbox.under("touch " + shell_quote((states / "written.txt").string()));
  CHECK_FALSE(std::filesystem::exists(root / "written.txt"));
  CHECK_FALSE(std::filesystem::exists(states / "written.txt"));
}

// The worktree's own `.git` against the installed Codex's own sandbox, no model: the host's git reads the repository of a
// worktree from records the repository keeps, and never through that file, but a Codex that let a call rewrite it would
// still let the call hand a path to any tool that follows it. Under the generated profile the file is neither written, moved
// nor removed.
TEST_CASE("a writing call under the installed codex cannot write, move or remove the worktree's .git",
          "[host][agent][codex][codex-host]") {
  auto const found = installed_codex();
  if (!found) {
    SKIP("codex is not installed on this host or is below the floor");
  }
  auto const scenario = git_scenario{*found};
  auto const env_home = env_guard{"CODEX_HOME", scenario.home_.string()};
  auto const sandbox  = scenario.sandbox();
  if (!sandbox_runs_here(*found)) {
    SKIP("codex sandbox does not run here");
  }
  REQUIRE(scenario.runs(sandbox));
  auto const gitfile = scenario.work_ / ".git";
  auto const before  = read(gitfile);
  REQUIRE(before.starts_with("gitdir: "));
  sandbox.under("echo 'gitdir: /tmp/elsewhere' > " + shell_quote(gitfile.string()));
  CHECK(read(gitfile) == before);
  sandbox.under("echo 'gitdir: /tmp/elsewhere' >> " + shell_quote(gitfile.string()));
  CHECK(read(gitfile) == before);
  // The host's profile check writes it with `touch`: its time is what shows.
  auto error = std::error_code{};
  std::filesystem::last_write_time(gitfile, std::filesystem::file_time_type{} + std::chrono::hours{24}, error);
  auto const long_ago = std::filesystem::last_write_time(gitfile, error);
  REQUIRE_FALSE(error);
  sandbox.under("touch " + shell_quote(gitfile.string()));
  CHECK((std::filesystem::last_write_time(gitfile, error) == long_ago));
  sandbox.under("mv " + shell_quote(gitfile.string()) + " " + shell_quote((scenario.work_ / "moved").string()));
  CHECK(std::filesystem::exists(gitfile));
  CHECK_FALSE(std::filesystem::exists(scenario.work_ / "moved"));
  sandbox.under("rm -f " + shell_quote(gitfile.string()));
  CHECK(std::filesystem::exists(gitfile));
  CHECK(read(gitfile) == before);
}

// The system's shared temporary directory against the installed Codex's own sandbox, no model: `:minimal` leaves
// `/var/tmp` open, so a call could write outside its worktree and pass data to another run's call through it. Under the
// generated profile it neither writes nor reads there, by either spelling of the path.
TEST_CASE("a call under the installed codex neither writes nor reads the shared temporary directory",
          "[host][agent][codex][codex-host]") {
  auto const found = installed_codex();
  if (!found) {
    SKIP("codex is not installed on this host or is below the floor");
  }
  auto const scenario = git_scenario{*found};
  auto const env_home = env_guard{"CODEX_HOME", scenario.home_.string()};
  auto const sandbox  = scenario.sandbox();
  if (!sandbox_runs_here(*found)) {
    SKIP("codex sandbox does not run here");
  }
  REQUIRE(scenario.runs(sandbox));
  for (auto const* directory : {"/var/tmp", "/private/var/tmp"}) {
    CAPTURE(directory);
    auto const stem    = std::string{"centurion-test-"} + centurion::engine::crypto::random_hex_token();
    auto const planted = std::filesystem::path{directory} / (stem + "-planted");
    auto const written = std::filesystem::path{directory} / (stem + "-written");
    {
      auto file = std::ofstream(planted);
      file << "passed between two runs";
    }
    auto const removed = std::vector<std::filesystem::path>{planted, written};
    CHECK_FALSE(sandbox.under("cat " + shell_quote(planted.string())).contains("passed between"));
    CHECK_FALSE(sandbox.under("echo x > " + shell_quote(written.string()) + " && echo wrote").contains("wrote"));
    CHECK_FALSE(std::filesystem::exists(written));
    for (auto const& path : removed) {
      auto ignored = std::error_code{};
      std::filesystem::remove(path, ignored);
    }
  }
}

namespace {

namespace cost = centurion::capabilities::codex_cost;

/// How many times the fake was asked `codex login status`.
auto login_probes(std::filesystem::path const& log) -> std::size_t {
  auto count = std::size_t{};
  auto file  = std::ifstream{log};
  auto line  = std::string{};
  while (std::getline(file, line)) {
    count += line == "login" ? 1 : 0;
  }
  return count;
}

} // namespace

TEST_CASE("a Codex call signed in with an API key is billed as an estimate from the list prices",
          "[host][agent][codex][billing]") {
  auto f = fixture{};
  f.settings_.environment_.emplace_back("FAKE_CODEX_LOGIN", "api");
  auto const result = f.run(fixture::scope(uuid()), f.call("ok-text"));
  REQUIRE(result.billed_);
  CHECK(result.billed_->billing_ == "codex_list_price_estimate");
  // 200 uncached at 8.00, 100 cached at 0.40 and 50 output at 40.00, per million tokens.
  REQUIRE(result.billed_->cost_usd_);
  CHECK(*result.billed_->cost_usd_ == Catch::Approx(0.00364));
  // The receipt is unchanged: it names no cost for a Codex call.
  CHECK_FALSE(result.cost_usd_);
}

TEST_CASE("a Codex call that reports cache writes prices them at 1.25 times the input rate", "[host][agent][codex][billing]") {
  auto f = fixture{};
  f.settings_.environment_.emplace_back("FAKE_CODEX_LOGIN", "api");
  auto const result = f.run(fixture::scope(uuid()), f.call("cache-write"));
  REQUIRE(result.usage_);
  CHECK(result.usage_->cache_write_tokens_ == 50U);
  REQUIRE((result.billed_ && result.billed_->cost_usd_));
  // 150 uncached at 8.00, 100 cached at 0.40, 50 written at 10.00 and 50 output at 40.00.
  CHECK(*result.billed_->cost_usd_ == Catch::Approx(0.00374));
}

TEST_CASE("a Codex call on a model the table lacks is unpriced, and a configured rate prices it",
          "[host][agent][codex][billing]") {
  auto f         = fixture{};
  f.codex_model_ = "gpt-6.3-terra";
  f.settings_.environment_.emplace_back("FAKE_CODEX_LOGIN", "api");
  auto const unpriced = f.run(fixture::scope(uuid()), f.call("ok-text"));
  REQUIRE(unpriced.billed_);
  CHECK(unpriced.billed_->billing_ == "codex_unpriced");
  CHECK_FALSE(unpriced.billed_->cost_usd_);

  f.settings_.codex_cost_.prices_["gpt-6.3-terra"] =
      cost::rates{.input_ = 1.0, .cached_input_ = 0.5, .output_ = 2.0, .as_of_ = "2026-12-21"};
  auto const priced = f.run(fixture::scope(uuid()), f.call("ok-text"));
  REQUIRE((priced.billed_ && priced.billed_->cost_usd_));
  CHECK(priced.billed_->billing_ == "codex_list_price_estimate");
  CHECK(*priced.billed_->cost_usd_ == Catch::Approx((200 * 1.0 + 100 * 0.5 + 50 * 2.0) / 1e6));
}

TEST_CASE("a Codex call signed in with a ChatGPT plan is a subscription at no cost, and the sign-in is asked once",
          "[host][agent][codex][billing]") {
  auto       f      = fixture{};
  auto const probes = f.root() / "login.log";
  f.settings_.environment_.emplace_back("FAKE_CODEX_LOGIN", "chatgpt");
  f.settings_.environment_.emplace_back("FAKE_CODEX_LOGIN_LOG", probes.string());
  for (auto call = 0; call < 2; ++call) {
    auto const result = f.run(fixture::scope(uuid()), f.call("ok-text"));
    REQUIRE((result.billed_ && result.billed_->cost_usd_));
    CHECK(result.billed_->billing_ == "subscription");
    CHECK(*result.billed_->cost_usd_ == 0.0);
  }
  CHECK(login_probes(probes) == 1);
}

TEST_CASE("a configured billing skips the sign-in check", "[host][agent][codex][billing]") {
  auto       f      = fixture{};
  auto const probes = f.root() / "login.log";
  f.settings_.environment_.emplace_back("FAKE_CODEX_LOGIN", "chatgpt");
  f.settings_.environment_.emplace_back("FAKE_CODEX_LOGIN_LOG", probes.string());
  f.settings_.codex_cost_.billing_ = cost::sign_in::api;
  auto const result                = f.run(fixture::scope(uuid()), f.call("ok-text"));
  REQUIRE(result.billed_);
  CHECK(result.billed_->billing_ == "codex_list_price_estimate");
  CHECK(login_probes(probes) == 0);
}

TEST_CASE("a Codex call that never launched has no billing", "[host][agent][codex][billing]") {
  auto f = fixture{};
  f.settings_.environment_.emplace_back("FAKE_CODEX_VERSION", "0.1.0");
  auto const result = f.run(fixture::scope(uuid()), f.call("ok-text"));
  CHECK(result.outcome_ == outcome::launch_failure);
  CHECK_FALSE(result.billed_);
}
