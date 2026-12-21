// Exercises fixed profile resolution without launching a vendor or constructing a container.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.crypto;
import centurion.capabilities.session_profile;
import std;

namespace {

namespace profile = centurion::capabilities::session_profile;
using namespace std::chrono_literals;

// Frozen digests from the Colours workflow's approved replay requests.
constexpr auto red_digest   = "3fa301da09d85853d277fff846931ede111c4b0a3bd66e797312ddb5e037157e";
constexpr auto blue_digest  = "db2e73e4995f72a7a7b5d67191c9255dda860f7a1f555d13274817a439cbab12";
constexpr auto count_digest = "a57443d46d9b4aa52a31a1832f7c7d9e0116e00e616f0075969c40742fafd007";

} // namespace

TEST_CASE("The native Codex profiles select pinned guest arguments and a single task entry point", "[host][session-profile]") {
  auto const interactive =
      profile::resolve({"codex", "interactive", "colours-v1", "codex-interactive", "T-001", red_digest, 60'000});
  auto const exec = profile::resolve({"codex", "headless", "colours-v1", "codex-exec", "T-002", blue_digest, 1});
  REQUIRE(interactive);
  REQUIRE(exec);
  auto const red  = profile::approved_task("T-001");
  auto const blue = profile::approved_task("T-002");
  REQUIRE(red);
  REQUIRE(blue);
  CHECK(interactive->interactive_prompt_ == red);
  CHECK_FALSE(exec->interactive_prompt_);
  CHECK(interactive->terminal_replies_);
  CHECK_FALSE(exec->terminal_replies_);
  CHECK(interactive->deadline_ == 60s);
  CHECK(exec->deadline_ == 1ms);
  CHECK(interactive->argv_ == std::vector<std::string>{"/usr/local/bin/codex", "--sandbox", "workspace-write", "-c",
                                                       R"(approval_policy="never")", "-c", R"(history.persistence="none")",
                                                       "--cd", "/fixture"});
  CHECK(exec->argv_ == std::vector<std::string>{"/usr/local/bin/codex", "exec", "--json", "--ephemeral", "--color", "never",
                                                "--sandbox", "workspace-write", "-c", R"(approval_policy="never")", "--cd",
                                                "/fixture", "--skip-git-repo-check", "--", std::string{*blue}});
  for (auto const* launch : {&*interactive, &*exec}) {
    CHECK(launch->cwd_ == "/fixture");
    CHECK(launch->vendor_version_ == "0.174.0");
    CHECK_FALSE(launch->inherit_environment_);
    CHECK(launch->environment_ == std::vector<std::pair<std::string, std::string>>{{"HOME", "/home/node"},
                                                                                   {"PATH", "/usr/local/bin:/usr/bin:/bin"},
                                                                                   {"CODEX_HOME", "/home/node/codex"}});
  }
}

TEST_CASE("The native Claude profiles select task-file rules and private prompt handling", "[host][session-profile]") {
  auto const interactive =
      profile::resolve({"claude", "interactive", "colours-v1", "claude-interactive", "T-002", blue_digest, 60'000});
  auto const print = profile::resolve({"claude", "headless", "colours-v1", "claude-print", "T-003", count_digest, 500});
  REQUIRE(interactive);
  REQUIRE(print);
  auto const count = profile::approved_task("T-003");
  REQUIRE(count);
  CHECK(interactive->interactive_prompt_ == profile::approved_task("T-002"));
  CHECK_FALSE(print->interactive_prompt_);
  CHECK(interactive->terminal_replies_);
  CHECK_FALSE(print->terminal_replies_);
  CHECK(interactive->argv_ == std::vector<std::string>{"/usr/local/bin/claude", "--restricted", "--strict-mcp-config",
                                                       "--mcp-config", R"({"mcpServers":{}})", "--tools", "Read,Edit,Write",
                                                       "--allowedTools", "Read(//fixture/NOTES.md)", "Edit(//fixture/NOTES.md)",
                                                       "--permission-mode", "default"});
  CHECK(print->argv_ == std::vector<std::string>{"/usr/local/bin/claude",
                                                 "--restricted",
                                                 "--strict-mcp-config",
                                                 "--mcp-config",
                                                 R"({"mcpServers":{}})",
                                                 "--tools",
                                                 "Read,Edit,Write",
                                                 "--allowedTools",
                                                 "Read(//fixture/COLOURS.md)",
                                                 "Edit(//fixture/COLOURS.md)",
                                                 "--permission-mode",
                                                 "dontAsk",
                                                 "-p",
                                                 "--input-format",
                                                 "text",
                                                 "--output-format",
                                                 "json",
                                                 "--no-session-persistence",
                                                 "--permission-prompts",
                                                 "none",
                                                 "--",
                                                 std::string{*count}});
  for (auto const* launch : {&*interactive, &*print}) {
    CHECK(launch->cwd_ == "/fixture");
    CHECK(launch->vendor_version_ == "2.1.337");
    CHECK_FALSE(launch->inherit_environment_);
    CHECK(launch->environment_ == std::vector<std::pair<std::string, std::string>>{{"HOME", "/home/node"},
                                                                                   {"PATH", "/usr/local/bin:/usr/bin:/bin"},
                                                                                   {"CLAUDE_CONFIG_DIR", "/home/node/claude"},
                                                                                   {"CLAUDE_CODE_SKIP_PROMPT_HISTORY", "1"}});
  }
}

TEST_CASE("Native profile resolution rejects unrecognized, mismatched and unbounded requests", "[host][session-profile]") {
  auto wanted = profile::request{"codex", "headless", "colours-v1", "codex-exec", "T-001", red_digest, 1};
  SECTION("different vendor") {
    wanted.vendor_ = "claude";
  }
  SECTION("different mode") {
    wanted.mode_ = "interactive";
  }
  SECTION("arbitrary fixture path") {
    wanted.fixture_ = "/tmp/fixture";
  }
  SECTION("unknown profile") {
    wanted.profile_ = "/bin/sh";
  }
  SECTION("arbitrary task text") {
    wanted.task_ = "--something-else";
  }
  SECTION("different valid task digest") {
    wanted.task_sha256_ = blue_digest;
  }
  SECTION("malformed task digest") {
    wanted.task_sha256_ = "not-a-digest";
  }
  SECTION("zero deadline") {
    wanted.deadline_ms_ = 0;
  }
  SECTION("deadline beyond the frozen bound") {
    wanted.deadline_ms_ = 60'001;
  }
  CHECK_FALSE(profile::resolve(wanted));
  CHECK_FALSE(profile::approved_task("T-005"));
}

TEST_CASE("the authored fixture binds its filenames and prompt digests", "[host][session-profile]") {
  auto const revision = profile::fixture_revision::workbench;
  auto const fixture  = profile::fixture_id(revision);
  CHECK(fixture == "colours-workbench-v1");
  for (auto const id : {"T-001", "T-002", "T-003", "T-004"}) {
    auto const expected = std::string_view{id} == "T-003" ? "count.txt" : "notes.txt";
    CHECK(profile::output_name(id, revision) == expected);
    auto const prompt = profile::approved_task(id, revision);
    REQUIRE(prompt.has_value());
    CHECK(prompt->contains(expected));
    auto const digest = centurion::engine::crypto::sha256_hex(*prompt);
    auto const legacy = centurion::engine::crypto::sha256_hex(profile::approved_task(id).value());
    REQUIRE(profile::resolve({"codex", "interactive", fixture, "codex-interactive", id, digest, 60'000}));
    CHECK_FALSE(profile::resolve({"codex", "interactive", fixture, "codex-interactive", id, legacy, 60'000}));
    CHECK_FALSE(profile::resolve({"codex", "interactive", "colours-v1", "codex-interactive", id, digest, 60'000}));
  }
  auto const prompt = profile::approved_task("T-004", revision);
  REQUIRE(prompt);
  auto const digest = centurion::engine::crypto::sha256_hex(*prompt);
  auto const exec   = profile::resolve({"codex", "headless", fixture, "codex-exec", "T-004", digest, 60'000});
  REQUIRE(exec);
  CHECK_FALSE(exec->interactive_prompt_);
  CHECK(std::ranges::find(exec->argv_, "--ephemeral") == exec->argv_.end());
  CHECK(std::ranges::find(exec->argv_, "daybreak=false") != exec->argv_.end());
  CHECK(exec->argv_.back() == *prompt);
  auto const legacy = centurion::engine::crypto::sha256_hex(profile::approved_task("T-004").value());
  CHECK_FALSE(profile::resolve({"codex", "headless", "colours-v1", "codex-exec", "T-004", legacy, 60'000}));
  CHECK_FALSE(profile::resolve({"claude", "headless", fixture, "claude-print", "T-004", digest, 60'000}));
  CHECK(profile::output_name("T-001", profile::fixture_revision::legacy) == "NOTES.md");
  CHECK(profile::output_name("T-003", profile::fixture_revision::legacy) == "COLOURS.md");
}
