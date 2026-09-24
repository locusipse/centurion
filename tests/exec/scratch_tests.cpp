// @file scratch_tests.cpp
// @brief Per-attempt HOME and TMPDIR, and their removal (task 6590).
//
// Removal is a DESTRUCTIVE operation driven by paths a caller supplies, so
// most of these cases are about what it refuses to delete. The confinement is
// structural — the supervisor creates what it may remove, and marks it — and
// the cases below try to get it to delete something it did not create.

#include <catch2/catch_test_macros.hpp>

import centurion.exec;
import std;

namespace {

using centurion::exec::attempt_scratch;
using centurion::exec::command_request;
using centurion::exec::create_attempt_scratch;
using centurion::exec::error_code;
using centurion::exec::remove_attempt_scratch;
using centurion::exec::run;

class scratch_directory {
  std::filesystem::path _root;

public:
  explicit scratch_directory(std::string_view tag)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-scratch-{}-{}", tag, std::chrono::steady_clock::now().time_since_epoch().count())) {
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

  /** @brief Paths for an attempt's scratch, not yet created. */
  [[nodiscard]] auto attempt(std::string_view name) const -> attempt_scratch {
    return attempt_scratch{.home_ = _root / name / "home", .temp_ = _root / name / "tmp"};
  }
};

auto request_in(const scratch_directory& scratch, std::filesystem::path executable, std::vector<std::string> arguments)
    -> command_request {
  return command_request{.executable_        = std::move(executable),
                         .arguments_         = std::move(arguments),
                         .working_directory_ = scratch.path(),
                         .environment_       = {},
                         .deadline_          = std::chrono::seconds{15},
                         .termination_grace_ = std::chrono::milliseconds{250},
                         .output_limit_      = 1U << 16U,
                         .limits_            = {},
                         .transcript_        = std::nullopt,
                         .scratch_           = std::nullopt};
}

} // namespace

TEST_CASE("the child sees its own HOME and TMPDIR", "[exec][scratch][6590]") {
  const scratch_directory scratch("visible");
  const auto              reporter = scratch.script("env.sh", "echo \"$HOME\"\necho \"$TMPDIR\"\n");

  auto request      = request_in(scratch, reporter, {});
  request.scratch_  = scratch.attempt("a1");
  const auto paths  = *request.scratch_;

  auto outcome = run(request);
  INFO((outcome.has_value() ? std::string{} : outcome.error().message_));
  REQUIRE(outcome.has_value());

  const auto reported = outcome->standard_output_;
  INFO(reported);
  CHECK(reported.contains(paths.home_.string()));
  CHECK(reported.contains(paths.temp_.string()));
}

TEST_CASE("the scratch is gone once the attempt ends", "[exec][scratch][6590]") {
  const scratch_directory scratch("removed");
  // The command writes into both, so removal is deleting real content rather
  // than an empty directory.
  const auto writer = scratch.script("write.sh", "echo state > \"$HOME/leftover\"\necho tmp > \"$TMPDIR/scratch\"\n");

  auto request     = request_in(scratch, writer, {});
  request.scratch_ = scratch.attempt("a2");
  const auto paths = *request.scratch_;

  auto outcome = run(request);
  REQUIRE(outcome.has_value());
  CHECK(outcome->exit_status_ == 0);

  CHECK_FALSE(std::filesystem::exists(paths.home_));
  CHECK_FALSE(std::filesystem::exists(paths.temp_));
}

TEST_CASE("every way an attempt can end removes its scratch", "[exec][scratch][6590]") {
  // The leak this prevents is per-path, so each terminal path is driven rather
  // than trusting that they share one exit.
  const scratch_directory scratch("paths");

  SECTION("a command that failed") {
    const auto failing = scratch.script("fail.sh", "echo x > \"$HOME/f\"\nexit 3\n");
    auto       request = request_in(scratch, failing, {});
    request.scratch_   = scratch.attempt("failed");
    const auto paths   = *request.scratch_;

    auto outcome = run(request);
    REQUIRE(outcome.has_value());
    CHECK(outcome->exit_status_ == 3);
    CHECK_FALSE(std::filesystem::exists(paths.home_));
    CHECK_FALSE(std::filesystem::exists(paths.temp_));
  }

  SECTION("a command stopped on its deadline") {
    const auto sleeper = scratch.script("sleep.sh", "echo x > \"$HOME/f\"\nsleep 30\n");
    auto       request = request_in(scratch, sleeper, {});
    request.scratch_   = scratch.attempt("timed-out");
    request.deadline_  = std::chrono::milliseconds{400};
    const auto paths   = *request.scratch_;

    auto outcome = run(request);
    REQUIRE(outcome.has_value());
    CHECK_FALSE(std::filesystem::exists(paths.home_));
    CHECK_FALSE(std::filesystem::exists(paths.temp_));
  }

  SECTION("a command that could not be started") {
    auto request     = request_in(scratch, scratch.path() / "not-here", {});
    request.scratch_ = scratch.attempt("unstartable");
    const auto paths = *request.scratch_;

    auto refused = run(request);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code_ == error_code::spawn_failed);
    // The scratch was created before the fork, so this is the path most likely
    // to leak it.
    CHECK_FALSE(std::filesystem::exists(paths.home_));
    CHECK_FALSE(std::filesystem::exists(paths.temp_));
  }

  SECTION("a request that was never valid") {
    auto request     = request_in(scratch, "echo", {}); // relative: refused
    request.scratch_ = scratch.attempt("invalid");
    const auto paths = *request.scratch_;

    auto refused = run(request);
    REQUIRE_FALSE(refused.has_value());
    // Never created in the first place: validation runs first.
    CHECK_FALSE(std::filesystem::exists(paths.home_));
  }
}

TEST_CASE("a path that already exists is refused rather than adopted", "[exec][scratch][6590]") {
  // The safety property the whole design rests on. A caller that passed a real
  // home directory must get an error, not have it deleted when the attempt
  // ends.
  const scratch_directory scratch("existing");
  const auto              precious = scratch.path() / "precious";
  std::filesystem::create_directories(precious);
  std::ofstream(precious / "irreplaceable.txt") << "do not delete";

  const attempt_scratch reusing{.home_ = precious, .temp_ = scratch.path() / "fresh-tmp"};

  auto refused = create_attempt_scratch(reusing);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code_ == error_code::invalid_request);
  CHECK(refused.error().message_.contains("already exists"));

  // Still there, untouched.
  CHECK(std::filesystem::exists(precious / "irreplaceable.txt"));

  SECTION("and the same refusal reaches a caller through run") {
    const auto talker = scratch.script("talk.sh", "echo hi\n");
    auto       request = request_in(scratch, talker, {});
    request.scratch_   = reusing;

    auto rejected = run(request);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(std::filesystem::exists(precious / "irreplaceable.txt"));
  }
}

TEST_CASE("an unmarked directory is never removed", "[exec][scratch][6590]") {
  // Recovery acts on paths recorded earlier, and the thing at that path may no
  // longer be what it was. Deleting it anyway is the worst available response,
  // so the marker — not the path — is what authorizes removal.
  const scratch_directory scratch("unmarked");
  const auto              impostor = scratch.path() / "not-ours";
  std::filesystem::create_directories(impostor);
  std::ofstream(impostor / "someone-elses.txt") << "keep me";

  const attempt_scratch claimed{.home_ = impostor, .temp_ = scratch.path() / "absent-tmp"};

  auto refused = remove_attempt_scratch(claimed);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code_ == error_code::invalid_request);
  CHECK(refused.error().message_.contains("marker"));
  CHECK(std::filesystem::exists(impostor / "someone-elses.txt"));
}

TEST_CASE("removing an absent scratch is success", "[exec][scratch][6590]") {
  // Recovery's goal is that the scratch not be there. Reporting an error for a
  // directory that is already gone would make a clean recovery look failed and
  // invite a retry that can never succeed.
  const scratch_directory scratch("absent");
  const attempt_scratch   gone{.home_ = scratch.path() / "never-made", .temp_ = scratch.path() / "also-never"};

  CHECK(remove_attempt_scratch(gone).has_value());
}

TEST_CASE("creation is all or nothing", "[exec][scratch][6590]") {
  // A half-made scratch would be inherited by the next attempt, which is the
  // state this whole mechanism exists to prevent.
  const scratch_directory scratch("partial");
  const auto              occupied = scratch.path() / "occupied";
  std::filesystem::create_directories(occupied);

  // The home is fresh, the temp already exists: creation must refuse AND leave
  // nothing behind.
  const attempt_scratch mixed{.home_ = scratch.path() / "fresh-home", .temp_ = occupied};

  auto refused = create_attempt_scratch(mixed);
  REQUIRE_FALSE(refused.has_value());
  CHECK_FALSE(std::filesystem::exists(mixed.home_));
  CHECK(std::filesystem::exists(occupied));
}

TEST_CASE("recovery can remove a scratch the supervisor left behind", "[exec][scratch][6590]") {
  // The case recovery exists for: the supervisor died, so nothing removed the
  // scratch at the time. The marker is what lets a later pass do it safely.
  const scratch_directory scratch("recovery");
  const auto              abandoned = scratch.attempt("orphan");

  REQUIRE(create_attempt_scratch(abandoned).has_value());
  std::ofstream(abandoned.home_ / "left-behind") << "state";
  REQUIRE(std::filesystem::exists(abandoned.home_ / "left-behind"));

  REQUIRE(remove_attempt_scratch(abandoned).has_value());
  CHECK_FALSE(std::filesystem::exists(abandoned.home_));
  CHECK_FALSE(std::filesystem::exists(abandoned.temp_));

  SECTION("and doing it twice is still success") {
    CHECK(remove_attempt_scratch(abandoned).has_value());
  }
}

TEST_CASE("a command without scratch keeps the closed environment exactly", "[exec][scratch][6590]") {
  // HOME and TMPDIR are the only entries this supervisor adds, and only when
  // asked. Without scratch, ADR-0058's claim that the environment is exactly
  // what the caller listed must still hold literally.
  const scratch_directory scratch("closed");
  auto                    request = request_in(scratch, "/usr/bin/env", {});
  request.scratch_                = std::nullopt;

  auto outcome = run(request);
  REQUIRE(outcome.has_value());
  INFO(outcome->standard_output_);
  CHECK(outcome->standard_output_.empty());
}
