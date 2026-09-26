// One provider attempt end to end (plan 1045 task 6600): every error class,
// driven through the fixture vendor under the real supervisor.

#include <catch2/catch_test_macros.hpp>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iterator>

import centurion.config;
import centurion.exec;
import centurion.provider;
import std;

namespace {

using centurion::provider::launch_setting;
using centurion::provider::parse_request;
using centurion::provider::provider_class;
using centurion::provider::provider_outcome;
using centurion::provider::run_provider;

/// A temp directory that removes itself.
class scratch_directory {
  std::filesystem::path _root;

public:
  explicit scratch_directory(std::string_view tag)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-launch-{}-{}", tag, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_root / "workspace");
  }
  ~scratch_directory() {
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }
  scratch_directory(const scratch_directory&)                    = delete;
  auto operator=(const scratch_directory&) -> scratch_directory& = delete;

  [[nodiscard]] auto path() const -> const std::filesystem::path& {
    return _root;
  }
};

auto fixture_settings(std::string_view vendor = "fixture") -> centurion::config::provider_settings {
  return centurion::config::provider_settings{
      .vendor_           = std::string(vendor),
      .command_          = CENTURION_FIXTURE_VENDOR,
      .credential_       = {},
      .state_dir_        = "/opt/vendor/state",
      .path_             = {"/usr/bin", "/bin"},
      .version_range_    = {.at_least_ = "1.4.0", .below_ = "2.0.0"},
      .default_model_    = std::nullopt,
      .default_deadline_ = std::nullopt,
      .usage_trusted_    = std::nullopt,
  };
}

auto launch_in(const scratch_directory& scratch, std::string_view attempt = "attempt") -> launch_setting {
  return launch_setting{.workspace_root_    = scratch.path() / "workspace",
                        .attempt_root_      = scratch.path() / attempt,
                        .default_deadline_  = std::chrono::seconds{20},
                        .termination_grace_ = std::chrono::milliseconds{300},
                        .output_limit_      = 1U << 20U,
                        .transcript_        = std::nullopt,
                        .stop_              = {}};
}

auto attempt(std::string_view behaviour, std::string_view vendor = "fixture", std::string_view deadline = "",
             std::string_view tag = "attempt") -> provider_outcome {
  const scratch_directory scratch(tag);
  const auto              extra = deadline.empty() ? std::string{} : std::format(R"(, "deadline": "{}")", deadline);
  auto request = parse_request(vendor, std::format(R"json({{"vendor": "{}", "brief": "fixture:{}", "workspace": "w",
      "tool_access": "read-only"{}}})json",
                                                   vendor, behaviour, extra));
  REQUIRE(request.has_value());
  auto settings = fixture_settings(vendor);
  return run_provider(settings, *request, launch_in(scratch));
}

auto name_of(const provider_outcome& outcome) -> std::string {
  return std::string(centurion::provider::provider_class_name(outcome.class_));
}

} // namespace

TEST_CASE("a successful attempt returns the answer, session and usage", "[provider][launch][6600]") {
  for (const std::string_view vendor : {"fixture", "codex"}) {
    INFO(vendor);
    // "codex" runs the same fixture through the Codex argv and parser.
    const auto outcome = attempt("succeed", vendor);
    INFO(outcome.diagnostic_);
    CHECK(name_of(outcome) == "succeeded");
    CHECK(outcome.stream_.final_text_ == std::optional<std::string>{"fixture reply"});
    CHECK(outcome.stream_.session_id_.has_value());
    REQUIRE(outcome.stream_.usage_.has_value());
    CHECK(outcome.stream_.usage_->output_tokens_ == std::optional<std::uint64_t>{7U});
    CHECK(outcome.diagnostic_.empty());
  }
}

TEST_CASE("exit zero without a terminal object is unproven", "[provider][launch][6600]") {
  // Tech spec D9: the exit status is recorded, never sufficient.
  const auto outcome = attempt("exit-zero-no-result");
  CHECK(name_of(outcome) == "unproven");
  REQUIRE(outcome.process_.has_value());
  CHECK(outcome.process_->exit_status_ == 0);
  CHECK(outcome.diagnostic_.contains("status 0"));
  CHECK(name_of(attempt("crash", "fixture", "", "crash")) == "unproven");
}

TEST_CASE("the deadline without a terminal object is timeout, but an answer given first wins", "[provider][launch][6600]") {
  CHECK(name_of(attempt("hang", "fixture", "1s", "hang")) == "timeout");
  // A vendor that answers and then will not exit has still done the work.
  const auto answered = attempt("succeed-then-hang", "fixture", "1s", "answered");
  CHECK(name_of(answered) == "succeeded");
  CHECK(answered.stream_.final_text_ == std::optional<std::string>{"fixture reply"});
}

TEST_CASE("a refusal is blocked, and ends the vendor without waiting out its retries", "[provider][launch][6600]") {
  CHECK(name_of(attempt("blocked-auth")) == "blocked");
  CHECK(name_of(attempt("blocked-rate", "fixture", "", "rate")) == "blocked");
  CHECK(name_of(attempt("blocked-auth", "codex", "", "codex-auth")) == "blocked");

  // The slow fixture announces its refusal, then waits 60s as a real CLI
  // backs off. Stopped on the announcement, the attempt ends in seconds, and
  // before the 20s default deadline would have called it a timeout.
  for (const std::string_view vendor : {"fixture", "codex"}) {
    INFO(vendor);
    const auto started = std::chrono::steady_clock::now();
    const auto slow    = attempt("blocked-auth-slow", vendor, "", std::format("slow-{}", vendor));
    CHECK(name_of(slow) == "blocked");
    CHECK(slow.stream_.error_status_ == std::optional{401});
    CHECK(slow.diagnostic_.contains("HTTP 401"));
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{10});
  }
}

TEST_CASE("a missing credential is blocked and nothing is started", "[provider][launch][6600]") {
  const scratch_directory scratch("no-credential");
  ::unsetenv("CENTURION_6600_ABSENT");
  auto settings        = fixture_settings();
  settings.credential_ = {
      .source_ = centurion::config::credential_source::environment, .variable_ = "CENTURION_6600_ABSENT", .file_ = {}};
  auto request = parse_request("fixture", R"json({"vendor":"fixture","brief":"b","workspace":"w","tool_access":"edit"})json");
  REQUIRE(request.has_value());
  const auto outcome = run_provider(settings, *request, launch_in(scratch));
  CHECK(name_of(outcome) == "blocked");
  CHECK_FALSE(outcome.process_.has_value());
  CHECK(outcome.diagnostic_.contains("CENTURION_6600_ABSENT"));
  // Nothing was started, so no attempt directory was created either.
  CHECK_FALSE(std::filesystem::exists(scratch.path() / "attempt"));
}

TEST_CASE("an error that is not a refusal is vendor_error", "[provider][launch][6600]") {
  for (const std::string_view vendor : {"fixture", "codex"}) {
    INFO(vendor);
    const auto outcome = attempt("vendor-error", vendor, "", std::format("err-{}", vendor));
    CHECK(name_of(outcome) == "vendor_error");
    CHECK_FALSE(outcome.stream_.blocked_.has_value());
  }
}

TEST_CASE("a transcript that outgrows its ceiling is output_limit", "[provider][launch][6600]") {
  const scratch_directory scratch("partial");
  auto                    launch = launch_in(scratch);
  launch.output_limit_           = 64U * 1024U;
  auto request = parse_request("fixture", R"json({"vendor":"fixture","brief":"fixture:partial","workspace":"w",
      "tool_access":"read-only"})json");
  REQUIRE(request.has_value());
  const auto outcome = run_provider(fixture_settings(), *request, launch);
  // The fixture writes 4 MiB and then its result. The parser, offered every
  // byte, does see that result, but the retained transcript stops at the
  // ceiling and does not contain it, and the transcript is the evidence
  // (tech spec D4/D6). An answer that cannot be proven is not a success.
  INFO(outcome.diagnostic_);
  REQUIRE(outcome.process_.has_value());
  CHECK(outcome.process_->output_truncated_);
  CHECK(name_of(outcome) == "output_limit");
}

TEST_CASE("an answer inside the ceiling still succeeds when later output overflows it", "[provider][launch][6600]") {
  // The complement of output_limit: the terminal object is in the retained
  // transcript, so it is provable, whatever was cut after it.
  const scratch_directory scratch("chatter");
  auto                    launch = launch_in(scratch);
  launch.output_limit_           = 64U * 1024U;
  auto request = parse_request("fixture", R"json({"vendor":"fixture","brief":"fixture:succeed-then-chatter","workspace":"w",
      "tool_access":"read-only"})json");
  REQUIRE(request.has_value());
  const auto outcome = run_provider(fixture_settings(), *request, launch);
  INFO(outcome.diagnostic_);
  REQUIRE(outcome.process_.has_value());
  CHECK(outcome.process_->output_truncated_);
  CHECK(name_of(outcome) == "succeeded");
  CHECK(outcome.stream_.final_text_ == std::optional<std::string>{"fixture reply"});
}

TEST_CASE("a CLI that cannot be started is spawn_failed", "[provider][launch][6600]") {
  const scratch_directory scratch("spawn");
  auto                    settings = fixture_settings();
  settings.command_                = scratch.path() / "no-such-cli";
  auto request = parse_request("fixture", R"json({"vendor":"fixture","brief":"b","workspace":"w","tool_access":"edit"})json");
  REQUIRE(request.has_value());
  const auto outcome = run_provider(settings, *request, launch_in(scratch));
  CHECK(name_of(outcome) == "spawn_failed");
  CHECK_FALSE(outcome.process_.has_value());
}

TEST_CASE("a caller's stop is cancelled, not timeout", "[provider][launch][6600]") {
  const scratch_directory scratch("stop");
  std::stop_source        stop;
  auto                    launch = launch_in(scratch);
  launch.stop_                   = stop.get_token();
  std::jthread requester([&stop] {
    std::this_thread::sleep_for(std::chrono::milliseconds{500});
    stop.request_stop();
  });
  auto         request = parse_request("fixture", R"json({"vendor":"fixture","brief":"fixture:hang","workspace":"w",
      "tool_access":"read-only"})json");
  REQUIRE(request.has_value());
  const auto started = std::chrono::steady_clock::now();
  const auto outcome = run_provider(fixture_settings(), *request, launch);
  CHECK(name_of(outcome) == "cancelled");
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{10});
}

TEST_CASE("the outcome carries no credential the vendor echoed, in any field", "[provider][launch][credential][6599]") {
  // finish() is the one place every vendor-derived string passes, so it is
  // where the credential is scrubbed: the answer, the captured stdout and
  // stderr, and a diagnostic that quotes the supervisor.
  constexpr std::string_view canary = "cnry-launch-6599-R2mW8qZt";
  REQUIRE(::setenv("CENTURION_6599_LAUNCH", std::string(canary).c_str(), 1) == 0);
  auto settings        = fixture_settings();
  settings.credential_ = centurion::config::provider_credential{
      .source_ = centurion::config::credential_source::environment, .variable_ = "CENTURION_6599_LAUNCH", .file_ = {}};

  SECTION("an answer echoing the environment") {
    const scratch_directory scratch("canary-echo");
    auto                    request = parse_request(
        "fixture", R"json({"vendor":"fixture","brief":"fixture:echo-env","workspace":"w","tool_access":"read-only"})json");
    REQUIRE(request.has_value());
    const auto outcome = run_provider(settings, *request, launch_in(scratch));
    REQUIRE(name_of(outcome) == "succeeded");
    REQUIRE(outcome.process_.has_value());
    CHECK(outcome.process_->standard_output_.contains("[redacted]"));
    CHECK_FALSE(outcome.process_->standard_output_.contains(canary));
    CHECK(outcome.process_->standard_error_.contains("[redacted]"));
    CHECK_FALSE(outcome.process_->standard_error_.contains(canary));
    CHECK_FALSE(outcome.stream_.final_text_.value_or("").contains(canary));
  }
  SECTION("a diagnostic quoting a path that contains it") {
    const scratch_directory scratch("canary-spawn");
    settings.command_ = scratch.path() / std::string(canary);
    auto request =
        parse_request("fixture", R"json({"vendor":"fixture","brief":"b","workspace":"w","tool_access":"read-only"})json");
    REQUIRE(request.has_value());
    const auto outcome = run_provider(settings, *request, launch_in(scratch));
    REQUIRE(name_of(outcome) == "spawn_failed");
    CHECK(outcome.diagnostic_.contains("[redacted]"));
    CHECK_FALSE(outcome.diagnostic_.contains(canary));
  }
  ::unsetenv("CENTURION_6599_LAUNCH");
}

namespace {

/** @brief One recorded Claude stream, offered to a prepared launch that never ran. */
auto finished_with(std::string_view capture, centurion::exec::termination_confirmation termination) -> provider_outcome {
  const scratch_directory scratch("unconfirmed");
  auto                    settings = fixture_settings("claude");
  auto request = parse_request("claude", R"json({"vendor":"claude","brief":"b","workspace":"w","tool_access":"read-only"})json");
  REQUIRE(request.has_value());
  auto prepared = centurion::provider::prepare_provider(settings, *request, launch_in(scratch));
  REQUIRE(prepared.has_value());
  std::ifstream input(std::filesystem::path(CENTURION_PROVIDER_CAPTURES) / std::format("{}.jsonl", capture), std::ios::binary);
  const std::string transcript((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  REQUIRE_FALSE(transcript.empty());
  static_cast<void>((*prepared)->offer(transcript));
  // What the supervisor returns when it force-terminated the group on the
  // deadline and could not confirm the group gone: a descendant survived.
  centurion::exec::command_outcome process;
  process.disposition_        = centurion::exec::disposition::timed_out;
  process.termination_signal_ = 9;
  process.standard_output_    = transcript;
  process.termination_        = termination;
  return (*prepared)->finish(std::move(process));
}

} // namespace

TEST_CASE("an unconfirmed force termination is termination_unconfirmed, even after an answer", "[provider][launch][6600]") {
  // The survivor check decides (tech spec § Error classes): a group that may
  // still be writing to the workspace outranks an answer already given, so
  // recovery, not this attempt, finalises the class.
  const auto unconfirmed = finished_with("claude-2.1.282-succeed", centurion::exec::termination_confirmation::unconfirmed);
  CHECK(name_of(unconfirmed) == "termination_unconfirmed");
  CHECK(unconfirmed.diagnostic_.contains("survivor check"));
  // The same stream with the group confirmed gone is the answer it gave.
  CHECK(name_of(finished_with("claude-2.1.282-succeed", centurion::exec::termination_confirmation::confirmed)) == "succeeded");
  // A refusal is still a refusal: nothing was done that a survivor could continue.
  CHECK(name_of(finished_with("claude-2.1.282-blocked-auth", centurion::exec::termination_confirmation::unconfirmed)) ==
        "blocked");
}

TEST_CASE("a trusted attempt is charged what it reported, else its reservation once its group is gone",
          "[provider][launch][tokens][6601]") {
  // ADR-0070 / tech spec D12, one rule per way an attempt can end.
  using centurion::provider::charge_for;
  const auto ended = [](centurion::provider::provider_class which, bool ran,
                        std::optional<centurion::provider::stream_usage> usage) {
    provider_outcome outcome;
    outcome.class_         = which;
    outcome.stream_.usage_ = std::move(usage);
    if (ran) {
      outcome.process_ = centurion::exec::command_outcome{};
    }
    return outcome;
  };
  using centurion::provider::provider_class;

  // Reported: every count the vendor gave, cache included.
  const auto reported = charge_for(ended(provider_class::succeeded, true,
                                         centurion::provider::stream_usage{.input_tokens_          = 12U,
                                                                           .output_tokens_         = 7U,
                                                                           .cache_read_tokens_     = 100U,
                                                                           .cache_creation_tokens_ = 5U,
                                                                           .cost_usd_              = std::nullopt}),
                                   50U);
  REQUIRE(reported.has_value());
  CHECK(reported->tokens_ == 124U);
  CHECK(reported->reported_);
  // Usage outranks the class: a vendor that answered then timed out still said what it spent.
  const auto after_answer = charge_for(ended(provider_class::timeout, true,
                                             centurion::provider::stream_usage{.input_tokens_          = std::nullopt,
                                                                               .output_tokens_         = 3U,
                                                                               .cache_read_tokens_     = std::nullopt,
                                                                               .cache_creation_tokens_ = std::nullopt,
                                                                               .cost_usd_              = std::nullopt}),
                                       50U);
  REQUIRE(after_answer.has_value());
  CHECK(after_answer->tokens_ == 3U);
  // A usage object with no counts is no usage.
  const auto empty = charge_for(ended(provider_class::unproven, true, centurion::provider::stream_usage{}), 50U);
  REQUIRE(empty.has_value());
  CHECK(empty->tokens_ == 50U);
  CHECK_FALSE(empty->reported_);
  // No usage, group gone: the reserved maximum.
  for (const auto which : {provider_class::unproven, provider_class::timeout, provider_class::cancelled, provider_class::blocked,
                           provider_class::output_limit, provider_class::vendor_error}) {
    const auto maximum = charge_for(ended(which, true, std::nullopt), 50U);
    REQUIRE(maximum.has_value());
    CHECK(maximum->tokens_ == 50U);
    CHECK_FALSE(maximum->reported_);
  }
  // Never spawned: nothing spent.
  const auto never = charge_for(ended(provider_class::spawn_failed, false, std::nullopt), 50U);
  REQUIRE(never.has_value());
  CHECK(never->tokens_ == 0U);
  CHECK(never->reported_);
  // Unconfirmed: held for the survivor check, not settled.
  CHECK_FALSE(charge_for(ended(provider_class::termination_unconfirmed, true, std::nullopt), 50U).has_value());
}
