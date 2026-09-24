// @file launch_evidence_tests.cpp
// @brief The ordering the supervisor guarantees around a launch (task 6584).
//
// The point of these hooks is WHEN they fire relative to the child, so every
// case here observes the real process: whether a sentinel file exists at the
// moment `before_spawn` runs, whether the pid handed to `after_spawn` is alive
// and is the child, and whether `after_exit` sees the outcome the caller gets.
// Asserting only that the callbacks were invoked, in some order, would test
// nothing that matters.

#include <catch2/catch_test_macros.hpp>
#include <csignal>

import centurion.exec;
import std;

namespace {

using centurion::exec::command_outcome;
using centurion::exec::command_request;
using centurion::exec::disposition;
using centurion::exec::error_code;
using centurion::exec::launch_observer;
using centurion::exec::run;

class scratch_directory {
  std::filesystem::path _root;

public:
  explicit scratch_directory(std::string_view tag)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-launch-{}-{}", tag, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_root);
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

  [[nodiscard]] auto script(std::string_view name, std::string_view body) const -> std::filesystem::path {
    const auto file = _root / name;
    std::ofstream(file) << "#!/bin/sh\n" << body;
    std::filesystem::permissions(file, std::filesystem::perms::owner_all, std::filesystem::perm_options::add);
    return file;
  }
};

auto request_in(const scratch_directory& scratch, std::filesystem::path executable, std::vector<std::string> arguments)
    -> command_request {
  return command_request{.executable_        = std::move(executable),
                         .arguments_         = std::move(arguments),
                         .working_directory_ = scratch.path(),
                         .environment_       = {},
                         .deadline_          = std::chrono::seconds{10},
                         .termination_grace_ = std::chrono::milliseconds{250},
                         .output_limit_      = 1U << 16U,
                         .limits_            = {},
                         .transcript_        = std::nullopt,
                         .scratch_           = std::nullopt};
}

} // namespace

TEST_CASE("intent is committed before any child exists", "[exec][evidence][6584]") {
  // The ordering that makes a missing intent record proof the command never
  // ran. Observed against the filesystem rather than a counter: the command
  // creates a file, and at the moment `before_spawn` runs that file must not
  // exist yet.
  const scratch_directory scratch("before");
  const auto              marker = scratch.path() / "ran";
  const auto              writer = scratch.script("write.sh", std::format("touch {}\n", marker.string()));

  bool             marker_existed_at_intent = true;
  std::vector<int> order;

  launch_observer observer;
  observer.before_spawn = [&]() -> std::expected<void, std::string> {
    marker_existed_at_intent = std::filesystem::exists(marker);
    order.push_back(1);
    return {};
  };
  observer.after_spawn = [&](std::int64_t) { order.push_back(2); };
  observer.after_exit  = [&](const command_outcome&) { order.push_back(3); };

  auto outcome = run(request_in(scratch, writer, {}), observer);
  INFO((outcome.has_value() ? std::string{} : outcome.error().message_));
  REQUIRE(outcome.has_value());

  CHECK_FALSE(marker_existed_at_intent);
  CHECK(std::filesystem::exists(marker)); // it really did run afterwards
  CHECK(order == std::vector{1, 2, 3});
}

TEST_CASE("a refused intent starts no process at all", "[exec][evidence][6584]") {
  // If publishing intent fails, the supervisor must not spawn. A supervisor
  // that ran the command anyway would destroy the only negative knowledge
  // recovery has — it would leave an effect in the world that no record
  // claims.
  const scratch_directory scratch("refused");
  const auto              marker = scratch.path() / "must-not-exist";
  const auto              writer = scratch.script("write.sh", std::format("touch {}\n", marker.string()));

  bool spawned = false;
  bool exited  = false;

  launch_observer observer;
  observer.before_spawn = []() -> std::expected<void, std::string> {
    return std::unexpected(std::string{"durable store refused the intent"});
  };
  observer.after_spawn = [&](std::int64_t) { spawned = true; };
  observer.after_exit  = [&](const command_outcome&) { exited = true; };

  auto refused = run(request_in(scratch, writer, {}), observer);
  REQUIRE_FALSE(refused.has_value());

  // Nothing ran: the filesystem is the witness, not the flags.
  CHECK_FALSE(std::filesystem::exists(marker));
  CHECK_FALSE(spawned);
  CHECK_FALSE(exited);

  // And it is reported as a refusal rather than a spawn failure, because
  // nothing was spawned.
  CHECK(refused.error().code_ == error_code::invalid_request);
  CHECK(refused.error().message_.contains("durable store refused the intent"));
}

TEST_CASE("the pid handed over is the live child", "[exec][evidence][6584]") {
  // Attesting a process start reads a marker that only exists while the
  // process does, so a pid delivered late or belonging to something else would
  // make the checkpoint worthless.
  const scratch_directory scratch("pid");
  const auto              sleeper = scratch.script("sleep.sh", "sleep 2\n");

  std::int64_t reported   = 0;
  bool         alive_then = false;

  launch_observer observer;
  observer.after_spawn = [&](std::int64_t pid) {
    reported   = pid;
    alive_then = ::kill(static_cast<pid_t>(pid), 0) == 0;
  };

  auto outcome = run(request_in(scratch, sleeper, {}), observer);
  REQUIRE(outcome.has_value());

  CHECK(reported > 0);
  // Alive at the moment the hook ran, which is what attestation needs.
  CHECK(alive_then);
  // And gone once the supervisor returned, so nothing was left behind.
  CHECK_FALSE(::kill(static_cast<pid_t>(reported), 0) == 0);
}

TEST_CASE("the terminal hook sees exactly the outcome the caller receives", "[exec][evidence][6584]") {
  // Terminal evidence that disagreed with the returned outcome would be worse
  // than no evidence: recovery and the caller would tell different stories.
  const scratch_directory scratch("terminal");
  const auto              failing = scratch.script("fail.sh", "echo out; echo err >&2; exit 7\n");

  std::optional<command_outcome> observed;
  int                            calls = 0;

  launch_observer observer;
  observer.after_exit = [&](const command_outcome& outcome) {
    observed = outcome;
    ++calls;
  };

  auto outcome = run(request_in(scratch, failing, {}), observer);
  REQUIRE(outcome.has_value());
  REQUIRE(observed.has_value());

  CHECK(calls == 1);
  CHECK(observed->disposition_ == outcome->disposition_);
  CHECK(observed->exit_status_ == outcome->exit_status_);
  CHECK(observed->exit_status_ == 7);
  CHECK(observed->standard_output_ == outcome->standard_output_);
  CHECK(observed->standard_error_ == outcome->standard_error_);
  CHECK(observed->duration_ == outcome->duration_);
}

TEST_CASE("a deadline still reports terminally", "[exec][evidence][6584]") {
  // A command the supervisor ended is still an outcome somebody must record;
  // leaving it unreported would make every timeout look like a crash to
  // recovery.
  const scratch_directory scratch("deadline");
  const auto              sleeper = scratch.script("sleep.sh", "sleep 30\n");

  auto request      = request_in(scratch, sleeper, {});
  request.deadline_ = std::chrono::milliseconds{300};

  std::optional<disposition> observed;
  launch_observer            observer;
  observer.after_exit = [&](const command_outcome& outcome) { observed = outcome.disposition_; };

  auto outcome = run(request, observer);
  REQUIRE(outcome.has_value());
  REQUIRE(observed.has_value());
  CHECK(*observed == disposition::timed_out);
}

TEST_CASE("a command that could not be started reports no outcome", "[exec][evidence][6584]") {
  // The child forks and then fails to exec. A process really was started, so
  // `after_spawn` fires; but the supervisor produces no outcome, so
  // `after_exit` must not — closing the operation with a result nobody
  // observed would erase the difference between "the tool said no" and "we
  // could not run the tool".
  const scratch_directory scratch("unstartable");

  bool intent_published = false;
  bool spawned          = false;
  bool exited           = false;

  launch_observer observer;
  observer.before_spawn = [&]() -> std::expected<void, std::string> {
    intent_published = true;
    return {};
  };
  observer.after_spawn = [&](std::int64_t) { spawned = true; };
  observer.after_exit  = [&](const command_outcome&) { exited = true; };

  auto refused = run(request_in(scratch, scratch.path() / "not-here", {}), observer);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code_ == error_code::spawn_failed);

  CHECK(intent_published);
  CHECK(spawned);
  CHECK_FALSE(exited);
}

TEST_CASE("a launch with no observer behaves exactly as an unobserved one", "[exec][evidence][6584]") {
  // The hooks are optional, and a caller that wants no evidence must not pay
  // for a different code path.
  const scratch_directory scratch("bare");
  auto                    request = request_in(scratch, "/bin/echo", {"hello"});

  auto without = run(request);
  auto empty   = run(request, launch_observer{});
  REQUIRE(without.has_value());
  REQUIRE(empty.has_value());
  CHECK(without->standard_output_ == empty->standard_output_);
  CHECK(without->disposition_ == empty->disposition_);
  CHECK(without->exit_status_ == empty->exit_status_);
}

TEST_CASE("an invalid request is refused before intent is published", "[exec][evidence][6584]") {
  // Publishing intent for a command that was never admissible would leave a
  // record of an effect nobody could have performed.
  const scratch_directory scratch("invalid");
  bool                    intent_published = false;

  launch_observer observer;
  observer.before_spawn = [&]() -> std::expected<void, std::string> {
    intent_published = true;
    return {};
  };

  auto refused = run(request_in(scratch, "echo", {}), observer); // relative: never searched
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code_ == error_code::invalid_request);
  CHECK_FALSE(intent_published);
}
