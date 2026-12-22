// Exercises the grant's read-only directories: `read_dirs` in a version 3 grant, its checks, the Claude argv and
// sandbox settings that open them for reading and close them for writing, the Codex profile that opens them for reading,
// and a call against the fake `claude` that reads a file there and is refused a write there. No model is called.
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

[[maybe_unused]] auto shell(std::string const& command) -> int {
  return std::system(command.c_str());
}

[[maybe_unused]] auto uuid() -> std::string {
  auto text = centurion::engine::crypto::random_hex_token();
  while (text.size() < 32) {
    text += centurion::engine::crypto::random_hex_token();
  }
  return text.substr(0, 8) + "-" + text.substr(8, 4) + "-4" + text.substr(13, 3) + "-8" + text.substr(17, 3) + "-" +
         text.substr(20, 12);
}

[[maybe_unused]] auto slurp(std::filesystem::path const& path) -> std::string {
  auto file = std::ifstream(path, std::ios::binary);
  return {std::istreambuf_iterator<char>{file}, {}};
}

auto grant(std::string const& repository, std::string const& read_dirs, std::string const& vendors = R"(["claude"])")
    -> std::string {
  auto const codex = vendors.contains("codex");
  return R"({"repository":")" + repository + R"(","vendors":)" + vendors + R"(,"models":{"claude":["haiku"])" +
         (codex ? R"(,"codex":["gpt-6.2-astra"])" : "") + R"(},"efforts":{"claude":["low"])" +
         (codex ? R"(,"codex":["high"])" : "") +
         R"(},"tools":["Read","Grep","Glob","Edit","Write"],"max_budget_usd":2,"max_deadline_ms":1200000,"read_dirs":)" +
         read_dirs + "}";
}

auto call_text(std::string const& prompt, std::string const& vendor = "claude", bool commands = false) -> std::string {
  auto const model = vendor == "codex" ? "gpt-6.2-astra" : "haiku";
  auto const extra =
      vendor == "codex" ? std::string{R"(,"effort":"high")"} : std::string{R"(,"effort":"low","max_budget_usd":0.5)"};
  return R"({"contract":2,"vendor":")" + vendor + R"(","prompt":")" + prompt + R"(","model":")" + model + "\"" + extra +
         R"(,"tools":["Read","Grep","Glob","Edit","Write"],"deadline_ms":600000)" + (commands ? R"(,"commands":true})" : "}");
}

auto has(std::vector<std::string> const& args, std::string_view value) -> bool {
  return std::ranges::find(args, value) != args.end();
}

/// The value after the first @p flag in @p args, or empty.
auto after(std::vector<std::string> const& args, std::string_view flag) -> std::string {
  auto const at = std::ranges::find(args, flag);
  return at == args.end() || std::next(at) == args.end() ? std::string{} : *std::next(at);
}

/// A temporary repository, a directory to read beside it, worktree and evidence roots, and the fake claude.
class fixture {
  std::filesystem::path _root;

public:
  std::filesystem::path repository_;
  std::filesystem::path reference_;
  std::filesystem::path worktrees_;
  runner::options       settings_;

  fixture() {
    auto error = std::error_code{};
    _root      = std::filesystem::canonical(std::filesystem::temp_directory_path(), error) /
                 ("centurion-agent-read-dirs-" + centurion::engine::crypto::random_hex_token());
    REQUIRE(std::filesystem::create_directory(_root));
    repository_ = _root / "repo";
    reference_  = _root / "reference";
    worktrees_  = _root / "state" / "worktrees";
    REQUIRE(std::filesystem::create_directories(repository_));
    REQUIRE(std::filesystem::create_directories(reference_));
    {
      auto out = std::ofstream(reference_ / "notes.txt");
      out << "teal\n";
    }
    auto const dir = repository_.string();
    REQUIRE(shell("git init -q -b main '" + dir + "' && git -C '" + dir +
                  "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q --allow-empty -m init") ==
            0);
    settings_.claude_ = CENTURION_FAKE_CLAUDE;
    // A process the host selects when a call ends must be one the test recorded; any other fails the test.
    settings_.call_anchor_ = CENTURION_CALL_ANCHOR;
    settings_.end_process_ = centurion::capabilities::call_processes::signal_only_recorded(
        _root / "pids", std::chrono::system_clock::now(),
        [](int pid) { FAIL_CHECK("the host selected a process the test did not record: " << pid); });
    settings_.codex_          = CENTURION_FAKE_CODEX;
    settings_.environment_    = {{"FAKE_CODEX_LOG", (_root / "codex.log").string()}};
    settings_.worktrees_root_ = worktrees_;
    settings_.evidence_root_  = _root / "state" / "evidence";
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

  auto limits(std::string const& read_dirs) const -> contract::limits {
    auto checked = contract::validate_limits(grant(repository_.string(), read_dirs));
    REQUIRE(checked);
    return *checked;
  }
};

} // namespace

TEST_CASE("A grant's read_dirs are absolute, normalized, at most eight, and apart from the repository",
          "[host][agent_contract][read_dirs]") {
  auto const ok = contract::validate_limits(grant("/work/repo", R"(["/work/reference","/opt/docs"])"));
  REQUIRE(ok);
  CHECK(ok->read_dirs_ == std::vector<std::string>{"/work/reference", "/opt/docs"});
  // A new key of the grant: the grant is version 3's.
  CHECK(ok->shape_ == 3);
  CHECK(contract::validate_limits(grant("/work/repo", R"(["/work/reference"])")).value().isolated_worktrees_ == 0);

  constexpr auto bad = "read_dirs must be 1 to 8 unique absolute, normalized directory paths, none inside the repository "
                       "and none holding it";
  for (auto const* dirs : {R"([])", R"("/work/reference")", R"(["relative/dir"])", R"(["/work/../etc"])", R"(["/work/x/"])",
                           R"(["/work/repo"])", R"(["/work/repo/docs"])", R"(["/work"])", R"(["/"])", R"(["/a","/a"])",
                           R"(["/a","/b","/c","/d","/e","/f","/g","/h","/i"])", R"([5])"}) {
    CAPTURE(dirs);
    auto const refused = contract::validate_limits(grant("/work/repo", dirs));
    REQUIRE_FALSE(refused);
    CHECK(refused.error() == bad);
  }
  // A sibling whose name starts with the repository's is apart from it.
  CHECK(contract::validate_limits(grant("/work/repo", R"(["/work/repo-docs"])")));
  // The schema names the key.
  CHECK(contract::limits_schema_v3_json().find(R"("read_dirs":{"type":"array")") != std::string_view::npos);
}

TEST_CASE("A call under read_dirs gets them, whichever vendor it names", "[host][agent_contract][read_dirs]") {
  auto const both = contract::validate_limits(grant("/work/repo", R"(["/work/reference"])", R"(["claude","codex"])"));
  REQUIRE(both);
  auto const claude = contract::validate_input(call_text("look"), *both);
  REQUIRE(claude);
  CHECK(claude->read_dirs_ == std::vector<std::string>{"/work/reference"});
  auto const codex = contract::validate_input(
      R"({"contract":3,"vendor":"codex","prompt":"look","model":"gpt-6.2-astra","effort":"high","tools":["Read","Grep"],"deadline_ms":600000})",
      *both);
  INFO((codex ? std::string{} : codex.error()));
  REQUIRE(codex);
  CHECK(codex->read_dirs_ == std::vector<std::string>{"/work/reference"});
}

TEST_CASE("The argv opens each read directory for reading only", "[host][agent_contract][read_dirs]") {
  auto const granted = contract::validate_limits(grant("/work/repo", R"(["/work/reference","/opt/docs"])"));
  REQUIRE(granted);
  auto const call = contract::validate_input(call_text("look"), *granted);
  REQUIRE(call);
  auto const args = contract::argv("claude", *call, {});
  // Each directory is a working directory of the session...
  CHECK(std::ranges::count(args, std::string{"--add-dir"}) == 2);
  auto const first = std::ranges::find(args, std::string{"--add-dir"});
  REQUIRE(std::next(first) != args.end());
  CHECK(*std::next(first) == "/work/reference");
  // ...that Read, Grep and Glob may read, and that every tool that writes a file is denied, whatever the tools.
  auto const allowed = after(args, "--allowedTools");
  CHECK(allowed.contains("Read(./**)"));
  CHECK(allowed.contains("Read(//work/reference/**)"));
  CHECK(allowed.contains("Read(//opt/docs/**)"));
  CHECK_FALSE(allowed.contains("Edit(//work/reference/**)"));
  CHECK(after(args, "--disallowedTools") == "Edit(./.git),Edit(./.git/**),Edit(//work/reference/**),Edit(//opt/docs/**)");
  // The options come before the prompt.
  CHECK(std::ranges::find(args, std::string{"--disallowedTools"}) < std::ranges::find(args, std::string{"--"}));

  // Without read_dirs the argv is as before.
  auto const plain = contract::validate_limits(
      R"({"repository":"/work/repo","vendors":["claude"],"models":{"claude":["haiku"]},"efforts":{"claude":["low"]},"tools":["Read","Grep","Glob","Edit","Write"],"max_budget_usd":2,"max_deadline_ms":1200000})");
  REQUIRE(plain);
  auto const bare = contract::argv("claude", *contract::validate_input(call_text("look"), *plain), {});
  CHECK_FALSE(has(bare, "--add-dir"));
  CHECK(after(bare, "--disallowedTools") == "Edit(./.git),Edit(./.git/**)");
}

TEST_CASE("A call with commands denies the read directories to its commands' writes", "[host][agent_contract][read_dirs]") {
  auto text = grant("/work/repo", R"(["/work/reference"])");
  text.pop_back();
  text += R"(,"commands":{"claude":{"prefixes":[["make","test"]]}}})";
  auto const granted = contract::validate_limits(text);
  REQUIRE(granted);
  auto const call = contract::validate_input(call_text("look", "claude", true), *granted);
  REQUIRE(call);
  auto const args     = contract::argv("claude", *call, {.write_ = "/tmp/call", .deny_write_ = {"/tmp/claude"}});
  auto const settings = after(args, "--settings");
  CHECK(settings.contains(R"("denyWrite":["/tmp/claude","/work/reference"])"));
}

#ifdef CENTURION_IMPULSOR_SESSION
TEST_CASE("a call reads a file in a read directory and is refused a write there", "[host][agent][read_dirs]") {
  auto const f     = fixture{};
  auto const dirs  = R"([")" + f.reference_.string() + R"("])";
  auto const where = runner::scope{.root_run_id_ = uuid(), .run_id_ = uuid(), .activity_id_ = uuid(), .origin_ = "file"};
  auto const call  = contract::validate_input(call_text("stream-read-dir"), f.limits(dirs));
  REQUIRE(call);
  auto const done = runner::run(where, *call, f.limits(dirs), f.settings_);
  REQUIRE(done);
  // The fake read the file through the directory the argv names, and Claude Code's rules refused the write there.
  CHECK(done->outcome_ == outcome::blocked);
  REQUIRE(done->answer_);
  CHECK(*done->answer_ == "read teal");
  REQUIRE(done->permission_denials_.size() == 1);
  CHECK(done->permission_denials_.front().tool_ == "Write");
  CHECK(done->permission_denials_.front().target_ == (f.reference_ / "written.txt").string());
  CHECK_FALSE(std::filesystem::exists(f.reference_ / "written.txt"));
  CHECK(slurp(f.reference_ / "notes.txt") == "teal\n");
}

TEST_CASE("a read directory that is missing, not its real path, or holds the worktrees is refused before launch",
          "[host][agent][read_dirs]") {
  auto const f = fixture{};
  std::filesystem::create_directory_symlink(f.reference_, f.root() / "link");
  for (auto const& dir : {f.root() / "missing", f.root() / "link", f.root() / "state"}) {
    CAPTURE(dir);
    auto const dirs  = R"([")" + dir.string() + R"("])";
    auto const where = runner::scope{.root_run_id_ = uuid(), .run_id_ = uuid(), .activity_id_ = uuid(), .origin_ = "file"};
    auto const call  = contract::validate_input(call_text("ok-text"), f.limits(dirs));
    REQUIRE(call);
    auto const done = runner::run(where, *call, f.limits(dirs), f.settings_);
    REQUIRE_FALSE(done);
    CHECK(done.error().code_ == "agent_input_refused");
    CHECK(done.error().reason_ == "a read directory must be an existing directory named by its real path, apart from the "
                                  "worktrees, the evidence, the state stores, the host's temporary directory and the owner's "
                                  "Codex home");
  }
}

TEST_CASE("a read directory that holds or lies in the evidence or the state stores is refused before launch",
          "[host][agent][read_dirs]") {
  auto const f = fixture{};
  for (auto const* name : {"evidence", "states"}) {
    REQUIRE(std::filesystem::create_directories(f.root() / "state" / name / "inner"));
  }
  for (auto const& dir : {f.root() / "state" / "evidence", f.root() / "state" / "evidence" / "inner",
                          f.root() / "state" / "states", f.root() / "state" / "states" / "inner"}) {
    CAPTURE(dir);
    auto const dirs  = R"([")" + dir.string() + R"("])";
    auto const where = runner::scope{.root_run_id_ = uuid(), .run_id_ = uuid(), .activity_id_ = uuid(), .origin_ = "file"};
    auto const call  = contract::validate_input(call_text("ok-text"), f.limits(dirs));
    REQUIRE(call);
    auto const done = runner::run(where, *call, f.limits(dirs), f.settings_);
    REQUIRE_FALSE(done);
    CHECK(done.error().code_ == "agent_input_refused");
  }
}

TEST_CASE("a Codex call reads a read directory through its profile and never writes it", "[host][agent][read_dirs]") {
  auto const f     = fixture{};
  auto const dirs  = R"([")" + f.reference_.string() + R"("])";
  auto       text  = grant(f.repository_.string(), dirs, R"(["claude","codex"])");
  auto const limit = contract::validate_limits(text);
  REQUIRE(limit);
  auto const where = runner::scope{.root_run_id_ = uuid(), .run_id_ = uuid(), .activity_id_ = uuid(), .origin_ = "file"};
  auto const call  = contract::validate_input(
      R"({"contract":3,"vendor":"codex","prompt":"ok-text","model":"gpt-6.2-astra","effort":"high","tools":["Read","Grep"],"deadline_ms":600000})",
      *limit);
  REQUIRE(call);
  auto const done = runner::run(where, *call, *limit, f.settings_);
  REQUIRE(done);
  CHECK(done->outcome_ == outcome::completed);
  auto const log = slurp(f.root() / "codex.log");
  CHECK(log.contains("\"" + f.reference_.string() + "\"=\"read\""));
  CHECK_FALSE(log.contains("\"" + f.reference_.string() + "\"=\"write\""));
  CHECK_FALSE(log.contains("arg=--sandbox"));
}

TEST_CASE("a read directory that is missing is refused before a Codex launch too", "[host][agent][read_dirs]") {
  auto const f     = fixture{};
  auto const dirs  = R"([")" + (f.root() / "missing").string() + R"("])";
  auto const limit = contract::validate_limits(grant(f.repository_.string(), dirs, R"(["claude","codex"])"));
  REQUIRE(limit);
  auto const where = runner::scope{.root_run_id_ = uuid(), .run_id_ = uuid(), .activity_id_ = uuid(), .origin_ = "file"};
  auto const call  = contract::validate_input(
      R"({"contract":3,"vendor":"codex","prompt":"ok-text","model":"gpt-6.2-astra","effort":"high","tools":["Read","Grep"],"deadline_ms":600000})",
      *limit);
  REQUIRE(call);
  auto const done = runner::run(where, *call, *limit, f.settings_);
  REQUIRE_FALSE(done);
  CHECK(done.error().code_ == "agent_input_refused");
  CHECK_FALSE(std::filesystem::exists(f.root() / "codex.log"));
}

namespace {

/// A call of the vendor that only reads, as the neighbouring Codex tests make it.
auto codex_call_text(std::string const& vendor) -> std::string {
  return vendor == "codex"
             ? R"({"contract":3,"vendor":"codex","prompt":"ok-text","model":"gpt-6.2-astra","effort":"high","tools":["Read","Grep"],"deadline_ms":600000})"
             : call_text("ok-text");
}

/// Sets an environment variable for one scope.
class variable_guard {
  std::string                _name;
  std::optional<std::string> _old;

public:
  variable_guard(std::string name, std::string const& value) : _name(std::move(name)) {
    if (auto const* old = ::getenv(_name.c_str())) {
      _old = old;
    }
    ::setenv(_name.c_str(), value.c_str(), 1);
  }
  ~variable_guard() {
    if (_old) {
      ::setenv(_name.c_str(), _old->c_str(), 1);
    } else {
      ::unsetenv(_name.c_str());
    }
  }
  variable_guard(variable_guard const&)                    = delete;
  auto operator=(variable_guard const&) -> variable_guard& = delete;
};

} // namespace

// Each call's scratch, its TMPDIR and the host's probe files lie in the host's temporary directory, and the owner's Codex
// home holds the login: a read directory that holds the first or overlaps the second would open them to every call.
TEST_CASE("a read directory that holds the host's temporary directory or the owner's Codex home is refused",
          "[host][agent][read_dirs]") {
  auto const f         = fixture{};
  auto const temporary = f.root() / "holder" / "tmp";
  auto const owner     = f.root() / "owner" / ".codex";
  REQUIRE(std::filesystem::create_directories(temporary));
  REQUIRE(std::filesystem::create_directories(owner / "sessions"));
  auto const tmpdir = variable_guard{"TMPDIR", temporary.string()};
  auto const home   = variable_guard{"CODEX_HOME", owner.string()};
  for (auto const& dir : {f.root() / "holder", temporary, owner, owner / "sessions"}) {
    CAPTURE(dir);
    auto const dirs  = R"([")" + dir.string() + R"("])";
    auto const limit = contract::validate_limits(grant(f.repository_.string(), dirs, R"(["claude","codex"])"));
    REQUIRE(limit);
    for (auto const* vendor : {"claude", "codex"}) {
      CAPTURE(vendor);
      auto const where = runner::scope{.root_run_id_ = uuid(), .run_id_ = uuid(), .activity_id_ = uuid(), .origin_ = "file"};
      auto const call  = contract::validate_input(codex_call_text(vendor), *limit);
      REQUIRE(call);
      auto const done = runner::run(where, *call, *limit, f.settings_);
      REQUIRE_FALSE(done);
      CHECK(done.error().code_ == "agent_input_refused");
    }
  }
  // A directory beside them, which holds neither, is still read.
  auto const dirs  = R"([")" + f.reference_.string() + R"("])";
  auto const limit = contract::validate_limits(grant(f.repository_.string(), dirs, R"(["claude","codex"])"));
  REQUIRE(limit);
  auto const where = runner::scope{.root_run_id_ = uuid(), .run_id_ = uuid(), .activity_id_ = uuid(), .origin_ = "file"};
  auto const call  = contract::validate_input(codex_call_text("codex"), *limit);
  REQUIRE(call);
  CHECK(runner::run(where, *call, *limit, f.settings_));
}
#endif
