/**
 * @file
 * @brief Verifies the closed console command grammar and catalog.
 *
 * The suite covers parsing, aliases, ambiguity, forbidden syntax, bounded arguments, help, and completion so REPL/TUI
 * presentation and daemon dispatch remain aligned.
 */
#include "console_command.hpp"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <string>
#include <vector>

TEST_CASE("daemon command catalog has stable sorted keys and explicit availability", "[daemon][console][command][catalog]") {
  const auto& catalog = centurion::service::daemon_command_catalog();
  CHECK(catalog.version_ == 9U);
  REQUIRE(catalog.commands_.size() == 20U);
  CHECK(std::ranges::is_sorted(catalog.commands_, {}, &centurion::service::command_descriptor::key_));
  const auto help = std::ranges::find(catalog.commands_, std::string{"help"}, &centurion::service::command_descriptor::key_);
  REQUIRE(help != catalog.commands_.end());
  CHECK(help->available_);
  const auto interactions =
      std::ranges::find(catalog.commands_, std::string{"interaction.answer"}, &centurion::service::command_descriptor::key_);
  REQUIRE(interactions != catalog.commands_.end());
  CHECK_FALSE(interactions->available_);
  CHECK(interactions->required_capability_ == "centurion.interactions");
  for (const auto key : {"run.list", "run.show", "run.follow", "run.pause", "run.resume", "run.cancel", "workflow.list"}) {
    const auto command = std::ranges::find(catalog.commands_, std::string{key}, &centurion::service::command_descriptor::key_);
    REQUIRE(command != catalog.commands_.end());
    CHECK_FALSE(command->available_);
    REQUIRE(command->required_capability_.has_value());
  }
  const auto refresh =
      std::ranges::find(catalog.commands_, std::string{"models.refresh"}, &centurion::service::command_descriptor::key_);
  REQUIRE(refresh != catalog.commands_.end());
  CHECK(refresh->path_ == std::vector<std::string>{"models", "refresh"});
  CHECK(refresh->usage_ == "/models refresh");
  CHECK(refresh->mutating_);
  CHECK_FALSE(refresh->available_);
  CHECK(refresh->required_capability_ == "centurion.console.models_refresh");
  for (const auto key : {"models.list", "models.explain", "models.select"}) {
    const auto command = std::ranges::find(catalog.commands_, std::string{key}, &centurion::service::command_descriptor::key_);
    REQUIRE(command != catalog.commands_.end());
    CHECK_FALSE(command->available_);
  }

  const auto follow =
      std::ranges::find(catalog.commands_, std::string{"run.follow"}, &centurion::service::command_descriptor::key_);
  REQUIRE(follow != catalog.commands_.end());
  CHECK(follow->usage_ == "/run follow <run-id> <after-sequence>");
  REQUIRE(follow->arguments_.size() == 2U);
  CHECK(follow->arguments_[0].required_);
  CHECK(follow->arguments_[1].required_);
}

TEST_CASE("run follow requires an explicit durable cursor", "[daemon][console][command][run-follow]") {
  auto parsed = centurion::service::parse_daemon_command("/run follow 01990000-0000-7000-8000-000000005201 18446744073709551615");
  REQUIRE(parsed.has_value());
  CHECK(parsed->descriptor_->key_ == "run.follow");
  CHECK(parsed->arguments_ == std::vector<std::string>{"01990000-0000-7000-8000-000000005201", "18446744073709551615"});
  CHECK_FALSE(centurion::service::parse_daemon_command("/run follow 01990000-0000-7000-8000-000000005201").has_value());
  CHECK_FALSE(centurion::service::parse_daemon_command("/run follow 01990000-0000-7000-8000-000000005201 0 extra").has_value());
}

TEST_CASE("interaction commands enforce status token and repeated answer grammar", "[daemon][console][command][interaction]") {
  auto list = centurion::service::parse_daemon_command("/interaction list answered opaque-token");
  REQUIRE(list.has_value());
  CHECK(list->arguments_ == std::vector<std::string>{"answered", "opaque-token"});
  CHECK_FALSE(centurion::service::parse_daemon_command("/interaction list pending token extra").has_value());

  auto answer =
      centurion::service::parse_daemon_command("/interaction answer 01990000-0000-7000-8000-000000005301 blue because safe");
  REQUIRE(answer.has_value());
  CHECK(answer->arguments_ == std::vector<std::string>{"01990000-0000-7000-8000-000000005301", "blue", "because", "safe"});
  CHECK_FALSE(centurion::service::parse_daemon_command("/interaction answer id").has_value());
}

TEST_CASE("run control commands require exactly one canonical run identity", "[daemon][console][command][run-control]") {
  constexpr std::string_view run_id = "01990000-0000-7000-8000-000000005211";
  for (const auto action : {"pause", "resume", "cancel"}) {
    auto parsed = centurion::service::parse_daemon_command(std::format("/run {} {}", action, run_id));
    REQUIRE(parsed.has_value());
    CHECK(parsed->descriptor_->key_ == std::format("run.{}", action));
    CHECK(parsed->arguments_ == std::vector<std::string>{std::string(run_id)});
    CHECK_FALSE(centurion::service::parse_daemon_command(std::format("/run {}", action)).has_value());
    CHECK_FALSE(centurion::service::parse_daemon_command(std::format("/run {} {} extra", action, run_id)).has_value());
  }
}

TEST_CASE("models refresh command is exact and takes no arguments", "[daemon][console][command][models]") {
  auto parsed = centurion::service::parse_daemon_command("/models refresh");
  REQUIRE(parsed.has_value());
  CHECK(parsed->descriptor_->key_ == "models.refresh");
  CHECK(parsed->arguments_.empty());
  CHECK_FALSE(centurion::service::parse_daemon_command("/models refresh now").has_value());
}

TEST_CASE("models commands preserve exact identities and bounded grammar", "[daemon][console][command][models]") {
  auto list = centurion::service::parse_daemon_command("/models list openai qualified opaque-page");
  REQUIRE(list.has_value());
  CHECK(list->descriptor_->key_ == "models.list");
  CHECK(list->arguments_ == std::vector<std::string>{"openai", "qualified", "opaque-page"});
  CHECK_FALSE(centurion::service::parse_daemon_command("/models list openai qualified page extra").has_value());

  auto explain = centurion::service::parse_daemon_command("/models explain openai/gpt-5.4-mini");
  REQUIRE(explain.has_value());
  CHECK(explain->descriptor_->key_ == "models.explain");
  CHECK_FALSE(centurion::service::parse_daemon_command("/models explain").has_value());

  for (const auto input : {"/models select auto", "/models select openai/gpt-5.4-mini"}) {
    auto select = centurion::service::parse_daemon_command(input);
    REQUIRE(select.has_value());
    CHECK(select->descriptor_->key_ == "models.select");
  }
  CHECK_FALSE(centurion::service::parse_daemon_command("/models select auto extra").has_value());
}

TEST_CASE("workflow list accepts at most one optional opaque continuation token", "[daemon][console][command][workflow]") {
  auto first = centurion::service::parse_daemon_command("/workflow list");
  REQUIRE(first.has_value());
  CHECK(first->arguments_.empty());
  auto continued = centurion::service::parse_daemon_command("/workflow list wf1.01990000-0000-7000-8000-000000000001");
  REQUIRE(continued.has_value());
  REQUIRE(continued->arguments_.size() == 1U);
  CHECK_FALSE(centurion::service::parse_daemon_command("/workflow list one two").has_value());
}

TEST_CASE("daemon command lexer handles deterministic whitespace quoting and escaping", "[daemon][console][command][lexer]") {
  auto parsed = centurion::service::parse_daemon_command(
      "/workflow\t run  01990000-0000-7000-8000-000000005157  \"{\\\"message\\\": \\\"hello world\\\"}\"");
  REQUIRE(parsed.has_value());
  CHECK(parsed->descriptor_->key_ == "workflow.run");
  REQUIRE(parsed->arguments_.size() == 2U);
  CHECK(parsed->arguments_[1] == R"json({"message": "hello world"})json");

  auto escaped = centurion::service::parse_daemon_command("/interaction answer id answer\\ with\\ spaces");
  REQUIRE(escaped.has_value());
  CHECK(escaped->arguments_ == std::vector<std::string>{"id", "answer with spaces"});
}

TEST_CASE("daemon command parser classifies unknown ambiguous malformed forbidden and oversized input",
          "[daemon][console][command][errors][security-gate]") {
  auto unknown = centurion::service::parse_daemon_command("/does-not-exist");
  REQUIRE_FALSE(unknown.has_value());
  CHECK(unknown.error().code_ == centurion::service::command_parse_error_code::unknown);

  auto ambiguous = centurion::service::parse_daemon_command("/run");
  REQUIRE_FALSE(ambiguous.has_value());
  CHECK(ambiguous.error().code_ == centurion::service::command_parse_error_code::ambiguous);
  CHECK(std::ranges::is_sorted(ambiguous.error().candidates_));

  auto malformed = centurion::service::parse_daemon_command("/workflow run 'unterminated");
  REQUIRE_FALSE(malformed.has_value());
  CHECK(malformed.error().code_ == centurion::service::command_parse_error_code::malformed);

  auto incomplete_escape = centurion::service::parse_daemon_command("/help trailing\\");
  REQUIRE_FALSE(incomplete_escape.has_value());
  CHECK(incomplete_escape.error().code_ == centurion::service::command_parse_error_code::malformed);

  auto control = centurion::service::parse_daemon_command(std::string{"/help x\x01y", 9});
  REQUIRE_FALSE(control.has_value());
  CHECK(control.error().code_ == centurion::service::command_parse_error_code::malformed);

  for (const auto input : {"/help $(whoami)", "/help `whoami`", "/help x;rm", "/help x|y"}) {
    auto forbidden = centurion::service::parse_daemon_command(input);
    REQUIRE_FALSE(forbidden.has_value());
    CHECK(forbidden.error().code_ == centurion::service::command_parse_error_code::forbidden_syntax);
  }

  auto oversized = centurion::service::parse_daemon_command("/help " + std::string(4097U, 'x'));
  REQUIRE_FALSE(oversized.has_value());
  CHECK(oversized.error().code_ == centurion::service::command_parse_error_code::resource_exhausted);

  const auto secret_fixture = std::string{"Bearer top-secret-test-credential"};
  auto       secret_bearing = centurion::service::parse_daemon_command("/help " + secret_fixture + " | shell");
  REQUIRE_FALSE(secret_bearing.has_value());
  CHECK(secret_bearing.error().code_ == centurion::service::command_parse_error_code::forbidden_syntax);
  CHECK_FALSE(secret_bearing.error().message_.contains(secret_fixture));
}

TEST_CASE("daemon command completion is catalog-derived sorted and deterministic", "[daemon][console][command][completion]") {
  const auto first  = centurion::service::complete_daemon_command("/wo");
  const auto second = centurion::service::complete_daemon_command("/wo");
  CHECK(first == second);
  CHECK(std::ranges::is_sorted(first));
  CHECK(first == std::vector<std::string>{"/workflow list", "/workflow run", "/workflow show"});
  CHECK(centurion::service::complete_daemon_command("/run p") == std::vector<std::string>{"/run pause"});
  CHECK(centurion::service::complete_daemon_command("/run r") == std::vector<std::string>{"/run resume"});
  CHECK(centurion::service::complete_daemon_command("/run c") == std::vector<std::string>{"/run cancel"});
  CHECK(centurion::service::complete_daemon_command("/run s") == std::vector<std::string>{"/run show"});
}
