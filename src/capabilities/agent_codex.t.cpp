// The Codex part of the agent activity's version 2 contract: the exact `codex exec` argv, the
// sandbox each call gets, and how a Codex JSONL stream maps to a result. Pure: no process.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.capabilities.agent_contract;
import centurion.capabilities.session_stdout;

namespace {

namespace contract = centurion::capabilities::agent_contract;
namespace stdout_  = centurion::capabilities::session_stdout;
using contract::outcome;

// The read-only note, pinned word for word.
constexpr auto read_only_note =
    "Commands run in a read-only sandbox with no network. A command that writes, such as a build or a test run, fails "
    "because of the sandbox; such a failure is not a defect in the code under review.";

constexpr auto limits_text =
    R"({"repository":"/work/repo","vendors":["claude","codex"],"models":{"claude":["haiku"],"codex":["gpt-6.2-astra"]},"efforts":{"claude":["low"],"codex":["low","high"]},"tools":["Read","Grep","Glob","Edit","Write"],"max_budget_usd":1,"max_deadline_ms":1200000,"commands":{"codex":{"any_in_sandbox":true}}})";

auto codex_call(std::string_view extra = "") -> contract::input {
  auto const granted = contract::validate_limits(limits_text);
  REQUIRE(granted.has_value());
  auto const text =
      R"({"contract":2,"vendor":"codex","prompt":"review it","model":"gpt-6.2-astra","effort":"high","deadline_ms":600000)" +
      std::string{extra} + "}";
  auto const checked = contract::validate_input(text, *granted);
  INFO(text << (checked ? std::string{} : checked.error()));
  REQUIRE(checked.has_value());
  return *checked;
}

constexpr auto thread  = R"({"type":"thread.started","thread_id":"0199a213-81c0-7800-8aa1-bbab2a035a53"})";
constexpr auto started = R"({"type":"turn.started"})";
constexpr auto done    = R"({"type":"turn.completed","usage":{"input_tokens":300,"cached_input_tokens":100,"output_tokens":50}})";

auto message(std::string_view text) -> std::string {
  return R"({"type":"item.completed","item":{"id":"m1","type":"agent_message","text":")" + std::string{text} + R"("}})";
}

auto stream(std::initializer_list<std::string_view> lines) -> std::string {
  auto out = std::string{};
  for (auto const line : lines) {
    out += line;
    out += '\n';
  }
  return out;
}

} // namespace

TEST_CASE("A Codex call's argv has its fixed order", "[host][agent_contract][codex]") {
  auto const call     = codex_call(R"(,"system":"Be \"brief\".\nNo shell.")");
  auto const args     = contract::codex_argv("/opt/bin/codex", call, "/state/worktrees/w1", "/state/evidence/r/a.schema.json");
  auto       expected = std::vector<std::string>{
      "/opt/bin/codex",
      "exec",
      "--json",
      "--color",
      "never",
      "--ephemeral",
      "--ignore-user-config",
      "--ignore-rules",
      "--cd",
      "/state/worktrees/w1",
      "--model",
      "gpt-6.2-astra",
      "-c",
      R"(permissions.centurion.filesystem={":minimal"="read", "/state/worktrees/w1"="read", "/usr"="read", "/opt/homebrew"="read", "/usr/local"="read", "/Library/Developer/CommandLineTools"="read", "/opt/homebrew/var"="none", "/tmp"="none", "/private/tmp"="none", "/var/tmp"="none", "/private/var/tmp"="none"})",
      "-c",
      R"(default_permissions="centurion")",
      "-c",
      R"(approval_policy="never")",
      "-c",
      R"(model_reasoning_effort="high")",
      "-c",
      "project_doc_max_bytes=0",
      "-c",
      R"(web_search="disabled")",
      "-c",
      "skills.include_instructions=false",
      "-c",
      "skills.bundled.enabled=false"};
  for (auto const feature : {"apps", "plugins", "remote_plugin", "plugin_sharing", "skill_mcp_dependency_install", "browser_use",
                             "browser_use_external", "browser_use_full_cdp_access", "in_app_browser", "computer_use",
                             "image_generation", "hooks", "multi_agent", "daemon_auto_start", "external_agent_memory_import",
                             "statsig_gates"}) {
    expected.emplace_back("--disable");
    expected.emplace_back(feature);
  }
  expected.insert(expected.end(),
                  {"-c", std::string{"developer_instructions=\"Be \\\"brief\\\".\\nNo shell.\\n\\n"} + read_only_note + "\"",
                   "--output-schema", "/state/evidence/r/a.schema.json", "--", "review it"});
  CHECK(args == expected);

  // Nothing that widens the call is ever passed.
  for (auto const& arg : args) {
    CHECK_FALSE(arg.contains("danger"));
    CHECK_FALSE(arg.starts_with("--dangerously"));
    CHECK(arg != "--add-dir");
    CHECK(arg != "--sandbox");
    CHECK(arg != "--enable");
    CHECK(arg != "--approve-for-me");
    CHECK(arg != "-p");
    CHECK(arg != "--profile");
    CHECK(arg != "--trust");
    CHECK(arg != "--skip-git-repo-check");
  }

  // Without system and schema those flags are absent, and the prompt still follows `--`.
  auto const plain = contract::codex_argv("/opt/bin/codex", codex_call(), "/w", {});
  CHECK(std::ranges::find(plain, "--output-schema") == plain.end());
  // Without system, a read-only call's developer instructions are the note alone.
  CHECK(std::ranges::find(plain, contract::toml_string(read_only_note).insert(0, "developer_instructions=")) != plain.end());
  CHECK(plain.at(plain.size() - 2) == "--");
  CHECK(plain.back() == "review it");
}

TEST_CASE("A Codex call runs read-only unless it can write or asked for commands", "[host][agent_contract][codex]") {
  CHECK(contract::codex_sandbox(codex_call()) == "read-only");
  CHECK(contract::codex_sandbox(codex_call(R"(,"tools":["Read","Grep"])")) == "read-only");
  CHECK(contract::codex_sandbox(codex_call(R"(,"tools":["Read","Edit"])")) == "workspace-write");
  CHECK(contract::codex_sandbox(codex_call(R"(,"tools":["Write"])")) == "workspace-write");
  CHECK(contract::codex_sandbox(codex_call(R"(,"commands":true)")) == "workspace-write");
}

TEST_CASE("A Codex call's permission profile names only what the call may reach", "[host][agent_contract][codex]") {
  auto const filesystem = [](bool writes, std::vector<std::string> const& read_dirs, contract::codex_paths const& paths) {
    return contract::codex_filesystem_profile(writes, "/state/worktrees/w1", read_dirs, paths);
  };
  SECTION("a read-only call reads its worktree and the git directory, and nothing is writable") {
    CHECK(
        filesystem(false, {}, {.tmpdir_ = "/state/tmp/c1", .git_dir_ = "/repo/.git", .install_dir_ = "/opt/codex/bin"}) ==
        R"({":minimal"="read", "/state/worktrees/w1"="read", "/state/tmp/c1"="write", "/repo/.git"="read", "/opt/codex/bin"="read", "/usr"="read", "/opt/homebrew"="read", "/usr/local"="read", "/Library/Developer/CommandLineTools"="read", "/opt/homebrew/var"="none", "/tmp"="none", "/private/tmp"="none", "/var/tmp"="none", "/private/var/tmp"="none"})");
  }
  SECTION("a writing call writes its worktree and never the git directory") {
    CHECK(
        filesystem(true, {}, {.tmpdir_ = "/state/tmp/c1", .git_dir_ = "/repo/.git", .install_dir_ = "/opt/codex/bin"}) ==
        R"({":minimal"="read", "/state/worktrees/w1"="write", "/state/tmp/c1"="write", "/repo/.git"="read", "/opt/codex/bin"="read", "/usr"="read", "/opt/homebrew"="read", "/usr/local"="read", "/Library/Developer/CommandLineTools"="read", "/opt/homebrew/var"="none", "/tmp"="none", "/private/tmp"="none", "/var/tmp"="none", "/private/var/tmp"="none"})");
  }
  SECTION("each read directory is read, between the worktree and the call's own paths") {
    CHECK(
        filesystem(true, {"/work/reference", "/opt/docs"}, {.tmpdir_ = "/state/tmp/c1"}) ==
        R"({":minimal"="read", "/state/worktrees/w1"="write", "/work/reference"="read", "/opt/docs"="read", "/state/tmp/c1"="write", "/usr"="read", "/opt/homebrew"="read", "/usr/local"="read", "/Library/Developer/CommandLineTools"="read", "/opt/homebrew/var"="none", "/tmp"="none", "/private/tmp"="none", "/var/tmp"="none", "/private/var/tmp"="none"})");
  }
  SECTION("a path named twice is one key, with its widest access") {
    CHECK(
        filesystem(false, {"/state/worktrees/w1", "/opt/codex/bin"}, {.install_dir_ = "/opt/codex/bin"}) ==
        R"({":minimal"="read", "/state/worktrees/w1"="read", "/opt/codex/bin"="read", "/usr"="read", "/opt/homebrew"="read", "/usr/local"="read", "/Library/Developer/CommandLineTools"="read", "/opt/homebrew/var"="none", "/tmp"="none", "/private/tmp"="none", "/var/tmp"="none", "/private/var/tmp"="none"})");
    CHECK(
        filesystem(true, {"/state/worktrees/w1"}, {}) ==
        R"({":minimal"="read", "/state/worktrees/w1"="write", "/usr"="read", "/opt/homebrew"="read", "/usr/local"="read", "/Library/Developer/CommandLineTools"="read", "/opt/homebrew/var"="none", "/tmp"="none", "/private/tmp"="none", "/var/tmp"="none", "/private/var/tmp"="none"})");
  }
  SECTION("a path with a quote or a backslash is a TOML string, not table syntax") {
    CHECK(filesystem(false, {R"(/odd "dir"\x)"}, {}).contains(R"("/odd \"dir\"\\x"="read")"));
  }
}

TEST_CASE("The profile is passed in place of --sandbox, with the grant's read directories", "[host][agent_contract][codex]") {
  auto const granted = contract::validate_limits(
      R"({"repository":"/work/repo","vendors":["claude","codex"],"models":{"claude":["haiku"],"codex":["gpt-6.2-astra"]},"efforts":{"claude":["low"],"codex":["low","high"]},"tools":["Read","Grep","Glob","Edit","Write"],"max_budget_usd":1,"max_deadline_ms":1200000,"commands":{"codex":{"any_in_sandbox":true}},"read_dirs":["/work/reference"]})");
  REQUIRE(granted.has_value());
  auto const call = contract::validate_input(
      R"({"contract":3,"vendor":"codex","prompt":"review it","model":"gpt-6.2-astra","effort":"high","deadline_ms":600000,"commands":true})",
      *granted);
  INFO((call ? std::string{} : call.error()));
  REQUIRE(call.has_value());
  CHECK(call->read_dirs_ == std::vector<std::string>{"/work/reference"});
  auto const paths =
      contract::codex_paths{.tmpdir_ = "/state/tmp/c1", .git_dir_ = "/repo/.git", .install_dir_ = "/opt/codex/bin"};
  auto const args = contract::codex_argv("/opt/bin/codex", *call, "/state/worktrees/w1", {}, paths);
  CHECK(std::ranges::find(args, "--sandbox") == args.end());
  auto const profile = contract::codex_profile_config(true, "/state/worktrees/w1", {"/work/reference"}, paths);
  REQUIRE(profile.size() == 4);
  CHECK(profile.at(0) == "-c");
  CHECK(profile.at(1).starts_with("permissions.centurion.filesystem={"));
  CHECK(profile.at(2) == "-c");
  CHECK(profile.at(3) == R"(default_permissions="centurion")");
  // The call has commands, so its worktree is writable, and the profile is in the argv as one block.
  CHECK_FALSE(std::ranges::search(args, profile).empty());
  CHECK(profile.at(1).contains(R"("/state/worktrees/w1"="write")"));
  CHECK(profile.at(1).contains(R"("/work/reference"="read")"));
}

TEST_CASE("Only a Codex call in the read-only sandbox carries the read-only note", "[host][agent_contract][codex]") {
  auto const instructions = [](contract::input const& call) {
    auto const args = contract::codex_argv("/opt/bin/codex", call, "/w", {});
    auto const found =
        std::ranges::find_if(args, [](std::string const& arg) { return arg.starts_with("developer_instructions="); });
    return found == args.end() ? std::string{} : *found;
  };
  CHECK(instructions(codex_call()) == "developer_instructions=" + contract::toml_string(read_only_note));
  CHECK(instructions(codex_call(R"(,"system":"Be brief.")")) ==
        "developer_instructions=" + contract::toml_string(std::string{"Be brief.\n\n"} + read_only_note));
  CHECK(instructions(codex_call(R"(,"commands":true)")).empty());
  CHECK(instructions(codex_call(R"(,"tools":["Read","Edit"],"system":"Be brief.")")) == R"(developer_instructions="Be brief.")");
}

TEST_CASE("Text reaches a Codex configuration key as a TOML basic string", "[host][agent_contract][codex]") {
  CHECK(contract::toml_string("plain") == R"("plain")");
  CHECK(contract::toml_string("a \"b\" \\ c") == R"("a \"b\" \\ c")");
  CHECK(contract::toml_string("line\nnext\ttab\r") == R"("line\nnext\ttab\r")");
  CHECK(contract::toml_string(std::string{"bell\x07"}) == R"("bell\u0007")");
  CHECK(contract::toml_string("é") == "\"é\"");
}

TEST_CASE("A Codex stream maps to its outcome in a fixed order", "[host][agent_contract][codex]") {
  SECTION("completed with an answer, usage and the thread as session") {
    auto const result = contract::parse_codex(stream({thread, started, message("the answer"), done}), false, 0);
    CHECK(result.outcome_ == outcome::completed);
    CHECK(result.answer_ == "the answer");
    CHECK(result.session_id_ == "0199a213-81c0-7800-8aa1-bbab2a035a53");
    REQUIRE(result.usage_);
    CHECK(result.usage_->input_tokens_ == 300U);
    CHECK(result.usage_->cache_read_tokens_ == 100U);
    CHECK(result.usage_->output_tokens_ == 50U);
    CHECK_FALSE(result.usage_->cache_write_tokens_);
    CHECK_FALSE(result.cost_usd_);
    CHECK_FALSE(result.num_turns_);
    CHECK(result.permission_denials_.empty());
    CHECK(result.vendor_ == "codex");
    CHECK(result.contract_ == 2);
    auto const encoded = contract::to_json(result);
    REQUIRE(encoded);
    CHECK(encoded->contains(R"("implementation":"agent.run/codex-exec@1")"));
    CHECK_FALSE(encoded->contains("cost_usd"));
  }
  SECTION("the last agent message is the answer") {
    auto const result = contract::parse_codex(stream({thread, started, message("first"), message("last"), done}), false, 0);
    CHECK(result.answer_ == "last");
  }
  SECTION("completed with a structured answer, minified") {
    auto const result =
        contract::parse_codex(stream({thread, started, message(R"({ \"verdict\" : \"clean\" })"), done}), true, 0);
    CHECK(result.outcome_ == outcome::completed);
    CHECK(result.structured_ == R"({"verdict":"clean"})");
    CHECK_FALSE(result.answer_);
  }
  SECTION("a final message that is not one object under a schema is schema_unmet") {
    CHECK(contract::parse_codex(stream({thread, started, message("not json"), done}), true, 0).outcome_ == outcome::schema_unmet);
    CHECK(contract::parse_codex(stream({thread, started, message("[1]"), done}), true, 0).outcome_ == outcome::schema_unmet);
    CHECK(contract::parse_codex(stream({thread, started, done}), true, 0).outcome_ == outcome::schema_unmet);
  }
  SECTION("turn.failed and a fatal error are vendor_failed, before schema_unmet and nonzero_exit") {
    auto const failed = R"({"type":"turn.failed","error":{"message":"schema refused"}})";
    CHECK(contract::parse_codex(stream({thread, started, failed}), true, 1).outcome_ == outcome::vendor_failed);
    CHECK(contract::parse_codex(stream({R"({"type":"error","message":"gone"})"}), false, 1).outcome_ == outcome::vendor_failed);
  }
  SECTION("a broken grammar is invalid_stdout") {
    CHECK(contract::parse_codex("not json\n", false, 0).outcome_ == outcome::invalid_stdout);
    CHECK(contract::parse_codex(stream({thread, done}), false, 0).outcome_ == outcome::invalid_stdout);
    CHECK(contract::parse_codex(stream({thread, started, message("a"), done, done}), false, 0).outcome_ ==
          outcome::invalid_stdout);
    CHECK(contract::parse_codex("", false, 0).outcome_ == outcome::invalid_stdout);
    // A completed turn with no agent message has no answer.
    CHECK(contract::parse_codex(stream({thread, started, done}), false, 0).outcome_ == outcome::invalid_stdout);
  }
  SECTION("a non-zero exit after a good stream is nonzero_exit") {
    CHECK(contract::parse_codex(stream({thread, started, message("a"), done}), false, 3).outcome_ == outcome::nonzero_exit);
  }
  SECTION("an answer over 65,536 bytes is answer_limit, without the answer") {
    auto const result = contract::parse_codex(stream({thread, started, message(std::string(70'000, 'a')), done}), false, 0);
    CHECK(result.outcome_ == outcome::answer_limit);
    CHECK_FALSE(result.answer_);
  }
  SECTION("a stream over 8 MiB is output_limit") {
    CHECK(contract::parse_codex(std::string(contract::max_stream_bytes + 1, 'x'), false, 0).outcome_ == outcome::output_limit);
  }
}

TEST_CASE("A Codex stream's commands are recorded with their exit codes", "[host][agent_contract][codex]") {
  auto const command = [](int id, std::string_view text, std::string_view code, std::string_view status) {
    return R"({"type":"item.completed","item":{"id":"c)" + std::to_string(id) + R"(","type":"command_execution","command":")" +
           std::string{text} + R"(","aggregated_output":"out","exit_code":)" + std::string{code} + R"(,"status":")" +
           std::string{status} + R"("}})";
  };
  auto const started_item =
      R"({"type":"item.started","item":{"id":"c1","type":"command_execution","command":"make test","aggregated_output":"","exit_code":null,"status":"in_progress"}})";
  auto const lines = std::vector<std::string>{thread,
                                              started,
                                              started_item,
                                              command(1, "make test", "0", "completed"),
                                              command(2, "grep x", "1", "failed"),
                                              command(3, "curl https://example.com", "null", "failed"),
                                              command(4, "touch outside", "null", "declined"),
                                              message("done"),
                                              done};
  auto       text  = std::string{};
  for (auto const& line : lines) {
    text += line + "\n";
  }
  auto const result = contract::parse_codex(text, false, 0);
  REQUIRE(result.outcome_ == outcome::completed);
  REQUIRE(result.commands_.size() == 4);
  CHECK(result.commands_[0].command_ == "make test");
  CHECK(result.commands_[0].exit_code_ == 0);
  CHECK(result.commands_[0].status_ == "ran");
  CHECK(result.commands_[1].exit_code_ == 1);
  CHECK(result.commands_[1].status_ == "ran");
  CHECK_FALSE(result.commands_[2].exit_code_);
  CHECK(result.commands_[2].status_ == "failed");
  CHECK(result.commands_[3].status_ == "denied");
  CHECK_FALSE(result.commands_truncated_);
  // Command output stays in the evidence stream, never in the result.
  auto const encoded = contract::to_json(result);
  REQUIRE(encoded);
  CHECK(encoded->contains(R"("commands":[{"command":"make test","exit_code":0,"status":"ran"})"));
  CHECK_FALSE(encoded->contains("\"out\""));

  // Commands are kept when the turn fails too.
  auto const failed =
      stream({thread, started, command(1, "make test", "2", "failed"), R"({"type":"turn.failed","error":{"message":"x"}})"});
  auto const ended = contract::parse_codex(failed, false, 1);
  CHECK(ended.outcome_ == outcome::vendor_failed);
  CHECK(ended.commands_.size() == 1);

  // More than 64 are cut at 64 and marked.
  auto many = std::string{thread} + "\n" + started + "\n";
  for (auto index = 0; index < 70; ++index) {
    many += command(index, "echo", "0", "completed") + "\n";
  }
  many += message("ok") + "\n" + done + "\n";
  auto const cut = contract::parse_codex(many, false, 0);
  CHECK(cut.commands_.size() == 64);
  CHECK(cut.commands_truncated_);
}

TEST_CASE("The Codex reader and the Colours classifier read one grammar", "[host][session_stdout][codex]") {
  auto const good = stream({thread, started, message("a"), done});
  auto const turn = stdout_::read_codex(good, 1024);
  CHECK(turn.outcome_ == stdout_::outcome::completed);
  CHECK(turn.message_ == "a");
  CHECK(turn.thread_ == "0199a213-81c0-7800-8aa1-bbab2a035a53");
  CHECK(stdout_::classify("codex", good) == stdout_::outcome::completed);
  // The reader takes its caller's bound; classify keeps its own.
  CHECK(stdout_::read_codex(good, 16).outcome_ == stdout_::outcome::invalid);
  auto const failed = stream({thread, started, R"({"type":"turn.failed","error":{"message":"x"}})"});
  CHECK(stdout_::read_codex(failed, 1024).outcome_ == stdout_::outcome::failed);
  CHECK(stdout_::classify("codex", failed) == stdout_::outcome::failed);
}
