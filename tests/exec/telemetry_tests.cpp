// @file telemetry_tests.cpp
// @brief Redaction in command telemetry and audit evidence (task 5808).
//
// The claim under test is about ABSENCE, which is the easiest kind of claim to
// assert badly: a case that checks a handful of fields proves nothing about
// the one that leaks. So the central cases plant a distinctive secret in every
// place a command can carry one and then search the WHOLE rendered record for
// it, rather than inspecting fields the author happened to think of.

#include <catch2/catch_test_macros.hpp>

import centurion.exec;
import std;

namespace {

using centurion::exec::command_outcome;
using centurion::exec::command_request;
using centurion::exec::disposition;
using centurion::exec::environment_entry;
using centurion::exec::limit_outcome;
using centurion::exec::redact_host_paths;
using centurion::exec::redacted_message;
using centurion::exec::resource_limit;
using centurion::exec::telemetry_for;
using centurion::exec::telemetry_json;

constexpr std::string_view secret = "s3cr3t-Bearer-TOKEN-do-not-log";

/** @brief A request carrying the secret everywhere a command could carry one. */
auto leaky_request() -> command_request {
  return command_request{
      .executable_        = std::filesystem::path("/Users/someone/private/bin/deploy-tool"),
      .arguments_         = {"push", "--token", std::string(secret), "--url", std::format("https://x/{}", secret)},
      .working_directory_ = std::filesystem::path("/Users/someone/private/workspace"),
      .environment_       = {environment_entry{.name_ = "API_TOKEN", .value_ = std::string(secret)}},
      .deadline_          = std::chrono::seconds{10},
      .termination_grace_ = std::chrono::milliseconds{250},
      .output_limit_      = 1U << 16U,
      .limits_            = {},
      .transcript_        = std::nullopt,
      .scratch_           = std::nullopt,
  };
}

/** @brief An outcome whose captured output is full of the secret. */
auto leaky_outcome() -> command_outcome {
  return command_outcome{
      .disposition_        = disposition::exited,
      .exit_status_        = 0,
      .termination_signal_ = 0,
      .standard_output_    = std::format("wrote {} to /Users/someone/private/state", secret),
      .standard_error_     = std::format("warning: {} expired", secret),
      .output_truncated_   = false,
      .error_truncated_    = false,
      .duration_           = std::chrono::milliseconds{1234},
      .limits_             = {limit_outcome{.limit_ = resource_limit::cpu_time, .applied_ = true},
                              limit_outcome{.limit_ = resource_limit::address_space, .applied_ = false}},
      .termination_        = centurion::exec::termination_confirmation::not_required,
      .transcript_         = std::nullopt,
  };
}

} // namespace

TEST_CASE("no part of a command's secret reaches its telemetry", "[exec][telemetry][5808]") {
  // Searches the entire rendered record rather than named fields: a case that
  // checked only the fields its author thought of would pass while the leak
  // sat in the one they forgot.
  const auto rendered = telemetry_json(telemetry_for(leaky_request(), leaky_outcome()));
  INFO(rendered);

  CHECK(rendered.find(secret) == std::string::npos);
  // Not even a fragment: a partial token is still a token to whoever is
  // collecting them.
  CHECK(rendered.find("Bearer") == std::string::npos);
  CHECK(rendered.find("s3cr3t") == std::string::npos);

  SECTION("the output is absent entirely, not merely shortened") {
    CHECK(rendered.find("wrote") == std::string::npos);
    CHECK(rendered.find("warning") == std::string::npos);
    CHECK(rendered.find("expired") == std::string::npos);
  }

  SECTION("the argument values are absent, including the innocuous ones") {
    // `push` is harmless, but keeping it would mean the tail is being filtered
    // by judgement rather than dropped by rule — and judgement is what fails
    // on the argument nobody anticipated.
    CHECK(rendered.find("push") == std::string::npos);
    CHECK(rendered.find("--token") == std::string::npos);
    CHECK(rendered.find("--url") == std::string::npos);
  }

  SECTION("the host path is absent, and its final component survives") {
    CHECK(rendered.find("/Users/someone") == std::string::npos);
    CHECK(rendered.find("private") == std::string::npos);
    // Reduced, not deleted: the record still says what ran.
    CHECK(rendered.find("deploy-tool") != std::string::npos);
    CHECK(rendered.find("workspace") != std::string::npos);
  }
}

TEST_CASE("telemetry still says enough to be worth having", "[exec][telemetry][5808]") {
  // Redaction that removed everything would be trivially safe and useless.
  auto telemetry             = telemetry_for(leaky_request(), leaky_outcome());
  telemetry.argument_digest_ = std::string(64, 'a');
  const auto rendered        = telemetry_json(telemetry);
  INFO(rendered);

  CHECK(telemetry.executable_name_ == "deploy-tool");
  CHECK(telemetry.working_directory_name_ == "workspace");
  // How many arguments there were, never which.
  CHECK(telemetry.argument_count_ == 5U);
  CHECK(rendered.find("\"argument_count\":5") != std::string::npos);
  // Sizes stand in for the content that was dropped.
  CHECK(telemetry.standard_output_bytes_ > 0U);
  CHECK(telemetry.standard_error_bytes_ > 0U);
  CHECK(telemetry.duration_ms_ == 1234);
  CHECK(rendered.find(std::string(64, 'a')) != std::string::npos);

  SECTION("which ceilings held, and which the platform refused") {
    REQUIRE(telemetry.applied_limits_.size() == 1U);
    CHECK(telemetry.applied_limits_.front() == resource_limit::cpu_time);
    REQUIRE(telemetry.unapplied_limits_.size() == 1U);
    CHECK(telemetry.unapplied_limits_.front() == resource_limit::address_space);
    CHECK(rendered.find("cpu_time") != std::string::npos);
    CHECK(rendered.find("address_space") != std::string::npos);
  }
}

TEST_CASE("absolute host paths are reduced wherever they appear in free text", "[exec][telemetry][5808]") {
  // A supervisor diagnostic names the executable it could not start, which is
  // absolute by construction — that is the path which would otherwise reach a
  // log verbatim.
  CHECK(redact_host_paths("cannot start /Users/someone/bin/tool: No such file") ==
        "cannot start tool: No such file");
  CHECK(redact_host_paths("/home/deploy/app and /var/run/x.sock") == "app and x.sock");
  CHECK(redact_host_paths("no paths here") == "no paths here");
  CHECK(redact_host_paths("") == "");

  SECTION("a relative path is left alone") {
    // It discloses nothing about the host, and mangling it would make a
    // diagnostic harder to read for no gain.
    CHECK(redact_host_paths("bin/tool failed") == "bin/tool failed");
  }

  SECTION("a bare root does not vanish") {
    // Deleting the token would silently change what the message says.
    CHECK(redact_host_paths("cwd is / now") == "cwd is / now");
    CHECK(redact_host_paths("trailing /a/b/ end") == "trailing b end");
  }

  SECTION("a quoted path is reduced up to the quote") {
    CHECK(redact_host_paths("opening \"/Users/someone/f.txt\" failed") == "opening \"f.txt\" failed");
  }

  SECTION("a supervision error is redacted through the same sweep") {
    const centurion::exec::error failure{.code_    = centurion::exec::error_code::spawn_failed,
                                         .message_ = "cannot start /Users/someone/secret-tool: No such file"};
    const auto                   message = redacted_message(failure);
    CHECK(message.find("/Users/someone") == std::string::npos);
    CHECK(message == "cannot start secret-tool: No such file");
  }
}

TEST_CASE("the rendered record is canonical", "[exec][telemetry][5808]") {
  // Audit evidence is compared and digested, so the same command must produce
  // the same bytes rather than whatever key order a map iterated in.
  const auto first  = telemetry_json(telemetry_for(leaky_request(), leaky_outcome()));
  const auto second = telemetry_json(telemetry_for(leaky_request(), leaky_outcome()));
  CHECK(first == second);

  // Keys ascend, which is what makes that stability a property of the format
  // rather than of this build.
  std::vector<std::string> keys;
  for (std::size_t offset = 0U; (offset = first.find('"', offset)) != std::string::npos;) {
    const auto end = first.find('"', offset + 1U);
    if (end == std::string::npos) {
      break;
    }
    const auto token = first.substr(offset + 1U, end - offset - 1U);
    // A key is followed by a colon; a value is not.
    if (end + 1U < first.size() && first[end + 1U] == ':') {
      keys.push_back(token);
    }
    offset = end + 1U;
  }
  REQUIRE(keys.size() >= 10U);
  CHECK(std::ranges::is_sorted(keys));
}

TEST_CASE("a signalled command reports its signal and no exit status", "[exec][telemetry][5808]") {
  // An exit status of zero on a child that was killed would read as success.
  auto outcome                = leaky_outcome();
  outcome.disposition_        = disposition::timed_out;
  outcome.exit_status_        = 0;
  outcome.termination_signal_ = 9;

  const auto telemetry = telemetry_for(leaky_request(), outcome);
  CHECK_FALSE(telemetry.exit_status_.has_value());
  REQUIRE(telemetry.termination_signal_.has_value());
  CHECK(*telemetry.termination_signal_ == 9);
  CHECK(telemetry.disposition_ == "timed_out");

  const auto rendered = telemetry_json(telemetry);
  INFO(rendered);
  CHECK(rendered.find("\"exit_status\":null") != std::string::npos);
}

TEST_CASE("truncation is reported so a short byte count is not mistaken for quiet",
          "[exec][telemetry][5808]") {
  auto outcome              = leaky_outcome();
  outcome.output_truncated_ = true;
  const auto rendered       = telemetry_json(telemetry_for(leaky_request(), outcome));
  INFO(rendered);
  CHECK(rendered.find("\"output_truncated\":true") != std::string::npos);
  CHECK(rendered.find("\"error_truncated\":false") != std::string::npos);
}
