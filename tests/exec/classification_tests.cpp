// @file classification_tests.cpp
// @brief What a finished run MEANS, as distinct from what became of the process (task 6587).
//
// The distinction is the whole point. A process that was killed and work that
// failed are different facts, and the case that matters most is where they
// disagree: an agent that printed its result and then refused to exit did the
// work, and reporting that as a timeout would discard a real result and invite
// a retry that repeats the effect.
//
// The survivor half is exercised against real processes, because "we could not
// confirm the group is gone" is a claim about the process table.
//
// ONE MUTATION THESE CASES CANNOT KILL, stated rather than left to be
// discovered: a supervisor that always reported `confirmed` would pass. A
// group that outlives SIGKILL cannot be constructed reliably — SIGKILL is
// uncatchable, and the real cause of `unconfirmed` is a narrow race where the
// kernel has not yet torn the group down. The classification of that state is
// covered below with constructed outcomes; what is not covered is the
// supervisor ever PRODUCING it. A fixture that faked it would be asserting its
// own scaffolding.

#include <catch2/catch_test_macros.hpp>
#include <csignal>

import centurion.exec;
import std;

namespace {

using centurion::exec::classify_run;
using centurion::exec::command_outcome;
using centurion::exec::command_request;
using centurion::exec::disposition;
using centurion::exec::run;
using centurion::exec::run_classification;
using centurion::exec::termination_confirmation;

class scratch_directory {
  std::filesystem::path _root;

public:
  explicit scratch_directory(std::string_view tag)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-class-{}-{}", tag, std::chrono::steady_clock::now().time_since_epoch().count())) {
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

auto request_in(const scratch_directory& scratch, std::filesystem::path executable) -> command_request {
  return command_request{.executable_        = std::move(executable),
                         .arguments_         = {},
                         .working_directory_ = scratch.path(),
                         .environment_       = {},
                         .deadline_          = std::chrono::seconds{10},
                         .termination_grace_ = std::chrono::milliseconds{250},
                         .output_limit_      = 1U << 16U,
                         .limits_            = {},
                         .transcript_        = std::nullopt,
                         .scratch_           = std::nullopt};
}

/** @brief An outcome with only the fields classification reads. */
auto ended(disposition how, termination_confirmation termination) -> command_outcome {
  command_outcome outcome;
  outcome.disposition_ = how;
  outcome.termination_ = termination;
  return outcome;
}

} // namespace

TEST_CASE("a result delivered before the deadline survives the group being killed", "[exec][classification][6587]") {
  // The case the whole classification exists for. An agent that printed its
  // terminal object and then declined to exit has done the work; the kill that
  // followed is a fact about the process, not about the result.
  const auto classified =
      classify_run(ended(disposition::timed_out, termination_confirmation::confirmed), std::chrono::milliseconds{250});

  CHECK(classified.classification_ == run_classification::succeeded);
  CHECK(classified.succeeded_);
  CHECK(classified.termination_ == termination_confirmation::confirmed);
}

TEST_CASE("a run that produced no result by the deadline is a timeout", "[exec][classification][6587]") {
  const auto classified = classify_run(ended(disposition::timed_out, termination_confirmation::confirmed), std::nullopt);

  CHECK(classified.classification_ == run_classification::timeout);
  CHECK_FALSE(classified.succeeded_);
}

TEST_CASE("an unconfirmed termination outranks the result without erasing it", "[exec][classification][6587]") {
  // A survivor still holding the workspace decides what the caller may safely
  // do next, so it takes precedence. But a caller that has finished its
  // survivor check still needs to know the work succeeded, which is why the
  // success is not overwritten.
  const auto classified =
      classify_run(ended(disposition::timed_out, termination_confirmation::unconfirmed), std::chrono::milliseconds{100});

  CHECK(classified.classification_ == run_classification::termination_unconfirmed);
  // Not erased.
  CHECK(classified.succeeded_);
  CHECK(classified.termination_ == termination_confirmation::unconfirmed);

  SECTION("and it outranks a timeout too") {
    const auto failed = classify_run(ended(disposition::timed_out, termination_confirmation::unconfirmed), std::nullopt);
    CHECK(failed.classification_ == run_classification::termination_unconfirmed);
    CHECK_FALSE(failed.succeeded_);
  }
}

TEST_CASE("a command that exited on its own needed no termination", "[exec][classification][6587]") {
  const scratch_directory scratch("clean");
  const auto              quick = scratch.script("quick.sh", "echo done\n");

  auto outcome = run(request_in(scratch, quick));
  REQUIRE(outcome.has_value());
  CHECK(outcome->disposition_ == disposition::exited);
  // Nothing was force-terminated, so there is nothing to confirm — which is a
  // third answer, not a silent "confirmed".
  CHECK(outcome->termination_ == termination_confirmation::not_required);

  const auto classified = classify_run(*outcome, std::chrono::milliseconds{5});
  CHECK(classified.classification_ == run_classification::succeeded);
}

TEST_CASE("a force-killed group with nothing left is confirmed", "[exec][classification][6587]") {
  // The supervisor kills the group, and the survivor check afterwards finds
  // nothing. This is the ordinary deadline path, and it must not report
  // `unconfirmed` — a caller that saw that on every timeout would stop
  // believing it.
  const scratch_directory scratch("confirmed");
  // The shell ITSELF must be what refuses to die. `trap '' TERM` plus `sleep`
  // does not do it: the group signal kills the sleep, the script's wait
  // returns, and it exits cleanly without SIGKILL ever being needed — so a
  // fixture written that way would test the ordinary exit path while claiming
  // to test the kill path. A builtin loop leaves nothing else to signal.
  const auto stubborn = scratch.script("stubborn.sh", "trap '' TERM\nwhile : ; do : ; done\n");

  auto request = request_in(scratch, stubborn);
  // The deadline is generous on purpose. With a short one the SIGTERM can
  // arrive before /bin/sh has installed its trap, so the shell dies of the
  // default action and SIGKILL is never reached — the case would then report
  // a clean termination while claiming to test the force-kill path. Measured:
  // a 200ms deadline on a loaded machine reaped the child with status 15.
  request.deadline_          = std::chrono::milliseconds{1500};
  request.termination_grace_ = std::chrono::milliseconds{300};

  auto outcome = run(request);
  REQUIRE(outcome.has_value());
  CHECK(outcome->disposition_ == disposition::timed_out);
  CHECK(outcome->termination_ == termination_confirmation::confirmed);

  const auto classified = classify_run(*outcome, std::nullopt);
  CHECK(classified.classification_ == run_classification::timeout);
}

TEST_CASE("a process that LEFT the group is not a group survivor", "[exec][classification][6587]") {
  // What `unconfirmed` asks is whether the child's process GROUP still exists.
  // A command that daemonizes with `setsid` leaves that group, so it is
  // correctly not a member of it and the termination is confirmed — the group
  // really is gone.
  //
  // This is not a loophole being excused: it is why the workspace LEASE, not
  // the group check, is what stops a second command entering a workspace an
  // escapee may still be writing to (ADR-0059). A group check that reported
  // `unconfirmed` for every daemonizing command would be reporting the wrong
  // fact, and callers would learn to ignore it.
  const scratch_directory scratch("escapee");
  const auto              escape_marker = scratch.path() / "escapee.pid";
  // macOS ships no `setsid` binary; perl's POSIX::setsid does it on both
  // platforms this project targets.
  const auto parent =
      scratch.script("parent.sh", std::format("perl -e 'use POSIX; POSIX::setsid(); exec \"sleep\", \"3\";' & echo $! > {}\n"
                                              "trap '' TERM\nwhile : ; do : ; done\n",
                                              escape_marker.string()));

  auto request               = request_in(scratch, parent);
  request.deadline_          = std::chrono::milliseconds{1500};
  request.termination_grace_ = std::chrono::milliseconds{300};

  auto outcome = run(request);
  REQUIRE(outcome.has_value());
  CHECK(outcome->disposition_ == disposition::timed_out);
  CHECK(outcome->termination_ == termination_confirmation::confirmed);

  const auto classified = classify_run(*outcome, std::nullopt);
  CHECK(classified.classification_ == run_classification::timeout);

  // Leave the machine as we found it: the escapee exits on its own shortly.
  if (std::filesystem::exists(escape_marker)) {
    std::ifstream in(escape_marker);
    pid_t         escapee = 0;
    in >> escapee;
    if (escapee > 0) {
      for (int attempt = 0; attempt < 100 && ::kill(escapee, 0) == 0; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
      }
    }
  }
}

TEST_CASE("classification never reports confirmed for a run that was not terminated", "[exec][classification][6587]") {
  // `not_required` and `confirmed` mean different things, and collapsing them
  // would make the confirmed answer meaningless: every clean exit would count
  // as a successful kill.
  const auto clean = classify_run(ended(disposition::exited, termination_confirmation::not_required), std::nullopt);
  CHECK(clean.termination_ == termination_confirmation::not_required);
  CHECK(clean.classification_ == run_classification::timeout);
}
