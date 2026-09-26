// @file exec_tests.cpp
// @brief What the workspace execution supervisor starts, refuses, and ends (ADR-0058).
//
// Every case here drives a REAL child process, because each claim is about
// what the operating system actually does: what the child inherits, where it
// starts, whether it dies on a deadline, and whether its own children die
// with it. A fake would assert only that this file agrees with itself.

#include <catch2/catch_test_macros.hpp>
#include <csignal>

import std;
import centurion.exec;

namespace {

using centurion::exec::command_request;
using centurion::exec::disposition;
using centurion::exec::environment_entry;
using centurion::exec::error_code;
using centurion::exec::run;
using centurion::exec::validate;

/** @brief A temp directory that removes itself. */
class scratch_directory {
  std::filesystem::path _root;

public:
  explicit scratch_directory(std::string_view tag)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-exec-{}-{}", tag, std::chrono::steady_clock::now().time_since_epoch().count())) {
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

  /** @brief Write an executable shell script and return its absolute path. */
  [[nodiscard]] auto script(std::string_view name, std::string_view body) const -> std::filesystem::path {
    const auto file = _root / name;
    std::ofstream(file) << "#!/bin/sh\n" << body;
    std::filesystem::permissions(file, std::filesystem::perms::owner_all, std::filesystem::perm_options::add);
    return file;
  }
};

/** @brief A request with the fields every case needs, pointed at one scratch root. */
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

/** @brief Whether a pid is still alive. */
auto alive(pid_t pid) -> bool {
  return ::kill(pid, 0) == 0;
}

} // namespace

TEST_CASE("a command runs with an explicit argument vector and its output is captured", "[exec][supervisor]") {
  const scratch_directory scratch("basic");
  auto                    request = request_in(scratch, "/bin/echo", {"hello", "world"});

  auto outcome = run(request);
  INFO((outcome.has_value() ? std::string{} : outcome.error().message_));
  REQUIRE(outcome.has_value());
  CHECK(outcome->disposition_ == disposition::exited);
  CHECK(outcome->exit_status_ == 0);
  CHECK(outcome->standard_output_ == "hello world\n");
  CHECK(outcome->standard_error_.empty());
}

TEST_CASE("arguments are literal: no shell, no globbing, no metacharacters", "[exec][supervisor]") {
  // The argument is handed to the child EXACTLY. If any shell were involved
  // these would expand, redirect, or run a second command.
  const scratch_directory scratch("literal");
  auto                    request = request_in(scratch, "/bin/echo", {"*", "; touch pwned", "$HOME", "`id`", "a b"});

  auto outcome = run(request);
  REQUIRE(outcome.has_value());
  CHECK(outcome->standard_output_ == "* ; touch pwned $HOME `id` a b\n");
  // The clincher: the injected command did not run.
  CHECK_FALSE(std::filesystem::exists(scratch.path() / "pwned"));
}

TEST_CASE("a relative executable is refused rather than searched on PATH", "[exec][supervisor]") {
  // What runs must never depend on the daemon's environment or on a directory
  // someone can prepend to PATH.
  const scratch_directory scratch("relative");
  auto                    request = request_in(scratch, "echo", {"hi"});

  auto refused = run(request);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code_ == error_code::invalid_request);
  CHECK(refused.error().message_.contains("absolute"));

  SECTION("validate says so without spawning anything") {
    auto checked = validate(request);
    REQUIRE_FALSE(checked.has_value());
    CHECK(checked.error().code_ == error_code::invalid_request);
  }
}

TEST_CASE("the child's environment is exactly what the caller listed", "[exec][supervisor]") {
  // The strongest containment claim this supervisor makes. The daemon's own
  // variables — including any credential it holds — must not reach the child.
  const scratch_directory scratch("environment");
  ::setenv("CENTURION_EXEC_TEST_SECRET", "must-not-leak", 1); // NOLINT(concurrency-mt-unsafe) — single-threaded test.

  auto request         = request_in(scratch, "/usr/bin/env", {});
  request.environment_ = {environment_entry{.name_ = "HOME", .value_ = scratch.path().string()},
                          environment_entry{.name_ = "CENTURION_KIND", .value_ = "command"}};

  auto outcome = run(request);
  REQUIRE(outcome.has_value());
  const auto& printed = outcome->standard_output_;
  INFO(printed);
  CHECK(printed.contains(std::format("HOME={}", scratch.path().string())));
  CHECK(printed.contains("CENTURION_KIND=command"));
  // Nothing inherited: not the secret, and not PATH either.
  CHECK_FALSE(printed.contains("must-not-leak"));
  CHECK_FALSE(printed.contains("CENTURION_EXEC_TEST_SECRET"));
  CHECK_FALSE(printed.contains("PATH="));

  ::unsetenv("CENTURION_EXEC_TEST_SECRET"); // NOLINT(concurrency-mt-unsafe)
}

TEST_CASE("the child starts in the pinned working directory", "[exec][supervisor]") {
  const scratch_directory scratch("cwd");
  auto                    outcome = run(request_in(scratch, "/bin/pwd", {}));
  REQUIRE(outcome.has_value());
  // Compared canonically: /tmp is a symlink on macOS and pwd reports the
  // resolved path, which is the same directory by a different name.
  CHECK(std::filesystem::canonical(std::string_view{outcome->standard_output_}.substr(0, outcome->standard_output_.find('\n'))) ==
        std::filesystem::canonical(scratch.path()));
}

TEST_CASE("a command that outruns its deadline is ended and reported as timed out", "[exec][supervisor]") {
  const scratch_directory scratch("deadline");
  const auto              sleeper = scratch.script("sleep.sh", "sleep 30\n");

  auto request       = request_in(scratch, sleeper, {});
  request.deadline_  = std::chrono::milliseconds{300};
  const auto started = std::chrono::steady_clock::now();

  auto outcome = run(request);
  REQUIRE(outcome.has_value());
  // `timed_out`, not `signalled`: "we stopped it" and "something killed it"
  // are different facts, and only the first is the supervisor's own doing.
  CHECK(outcome->disposition_ == disposition::timed_out);
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{10});
}

TEST_CASE("a child that ignores SIGTERM is killed after the grace period", "[exec][supervisor]") {
  const scratch_directory scratch("stubborn");
  // Traps SIGTERM and keeps running: only SIGKILL ends this.
  const auto stubborn = scratch.script("stubborn.sh", "trap '' TERM\nsleep 30\n");

  auto request               = request_in(scratch, stubborn, {});
  request.deadline_          = std::chrono::milliseconds{200};
  request.termination_grace_ = std::chrono::milliseconds{300};

  const auto started = std::chrono::steady_clock::now();
  auto       outcome = run(request);
  REQUIRE(outcome.has_value());
  CHECK(outcome->disposition_ == disposition::timed_out);
  // It ended, and within a bound: a trapped SIGTERM cannot hold the
  // supervisor open indefinitely.
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{10});
}

TEST_CASE("the whole process group dies, not just the command", "[exec][supervisor]") {
  // The reason the child gets its own group. A command that spawned children
  // would otherwise leave them running after the supervisor said it finished.
  const scratch_directory scratch("group");
  const auto              pid_file = scratch.path() / "grandchild.pid";
  const auto parent = scratch.script("parent.sh", std::format("sleep 30 &\necho $! > {}\nsleep 30\n", pid_file.string()));

  auto request = request_in(scratch, parent, {});
  // Long enough that the script reliably reaches its `echo $! > …` before the
  // deadline fires, even on a loaded machine — a 400ms deadline killed the
  // group mid-setup and the case then failed on a missing pid file, which
  // looks nothing like the leak it is meant to detect. Still far below the
  // grandchild's own 30s lifetime, which is what the elapsed-time bound below
  // discriminates against.
  request.deadline_ = std::chrono::seconds{3};

  const auto started = std::chrono::steady_clock::now();
  auto       outcome = run(request);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  REQUIRE(outcome.has_value());
  CHECK(outcome->disposition_ == disposition::timed_out);

  // The elapsed time is load-bearing, not decoration. A surviving grandchild
  // holds the output pipes open, so `run` blocks until it exits on its own —
  // and the `sleep 30` below would then be dead by the time this case looked
  // at it, letting a supervisor that kills only the direct child pass the
  // liveness assertion. Bounding the wall clock well under that 30s is what
  // makes the leak observable at all.
  CHECK(elapsed < std::chrono::seconds{10});

  REQUIRE(std::filesystem::exists(pid_file));
  std::ifstream in(pid_file);
  pid_t         grandchild = 0;
  in >> grandchild;
  REQUIRE(grandchild > 0);

  // Give the signal time to land, then assert the grandchild is gone. The
  // claim is that the group dies, not that it dies within any particular
  // window, so the bound is generous: a tight one fails under parallel load
  // and reads as the supervisor leaking a grandchild, which is the one
  // conclusion this case exists to support. It still ends promptly in the
  // normal case, and still fails if the process is genuinely orphaned.
  for (int attempt = 0; attempt < 250 && alive(grandchild); ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
  }
  CHECK_FALSE(alive(grandchild));
}

TEST_CASE("a group member that ignores SIGTERM is killed even after the command itself died", "[exec][supervisor]") {
  // The direct child dies on the deadline's SIGTERM; a helper in its group
  // ignores it. The grace period exists for exactly this member, so it must
  // still end in SIGKILL even though the child the supervisor reaps is gone.
  // Otherwise the helper outlives the command and holds its output pipe open.
  const scratch_directory scratch("stubborn-helper");
  const auto              pid_file = scratch.path() / "helper.pid";
  const auto              parent =
      scratch.script("parent.sh", std::format("(trap '' TERM; exec sleep 30) &\necho $! > {}\nsleep 30\n", pid_file.string()));

  auto request               = request_in(scratch, parent, {});
  request.deadline_          = std::chrono::seconds{2};
  request.termination_grace_ = std::chrono::milliseconds{300};

  const auto started = std::chrono::steady_clock::now();
  auto       outcome = run(request);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  REQUIRE(outcome.has_value());
  CHECK(outcome->disposition_ == disposition::timed_out);
  // Well under the helper's own 30s: a supervisor that leaves it alive blocks
  // on the pipe the helper holds until the helper exits by itself.
  CHECK(elapsed < std::chrono::seconds{10});
  // A member needed SIGKILL, so the outcome must say whether the group is gone.
  CHECK(outcome->termination_ == centurion::exec::termination_confirmation::confirmed);

  REQUIRE(std::filesystem::exists(pid_file));
  std::ifstream in(pid_file);
  pid_t         helper = 0;
  in >> helper;
  REQUIRE(helper > 0);
  for (int attempt = 0; attempt < 250 && alive(helper); ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
  }
  CHECK_FALSE(alive(helper));
}

TEST_CASE("a child starts with default signal dispositions and an empty mask", "[exec][supervisor][signals]") {
  // An ignored disposition and a blocked mask both survive execve, so without
  // a reset the child inherits whatever the supervising process chose for
  // itself. The daemon ignores SIGPIPE (a closed client must not kill it), and
  // a command inheriting that would get EPIPE where a pipeline expects to die;
  // a blocked SIGTERM would make a deadline's SIGTERM a no-op. Each child
  // below signals itself and must die of that signal.
  const scratch_directory scratch("signals");

  struct restore_sigpipe {
    void (*previous_)(int) = ::signal(SIGPIPE, SIG_IGN);
    ~restore_sigpipe() {
      ::signal(SIGPIPE, previous_);
    }
  } ignored_here;
  auto pipe_request = request_in(scratch, "/bin/sh", {"-c", "kill -PIPE $$; echo survived"});
  auto piped        = run(pipe_request);
  REQUIRE(piped.has_value());
  INFO(piped->standard_output_);
  CHECK(piped->disposition_ == disposition::signalled);
  CHECK(piped->termination_signal_ == SIGPIPE);

  struct restore_mask {
    sigset_t previous_{};
    restore_mask() {
      sigset_t blocked;
      sigemptyset(&blocked);
      sigaddset(&blocked, SIGTERM);
      ::pthread_sigmask(SIG_BLOCK, &blocked, &previous_);
    }
    ~restore_mask() {
      ::pthread_sigmask(SIG_SETMASK, &previous_, nullptr);
    }
  } blocked_here;
  auto term_request = request_in(scratch, "/bin/sh", {"-c", "kill -TERM $$; echo survived"});
  auto termed       = run(term_request);
  REQUIRE(termed.has_value());
  INFO(termed->standard_output_);
  CHECK(termed->disposition_ == disposition::signalled);
  CHECK(termed->termination_signal_ == SIGTERM);
}

TEST_CASE("a stop request ends the whole group promptly", "[exec][supervisor][cancel]") {
  // A cancelled activity or a host shutting down must be able to end a
  // command before its deadline, and the group with it, not just the child.
  const scratch_directory scratch("stop");
  const auto              pid_file = scratch.path() / "helper.pid";
  const auto              parent =
      scratch.script("parent.sh", std::format("sleep 30 &\necho $! > {}\necho started\nsleep 30\n", pid_file.string()));

  std::stop_source stop;
  std::jthread     requester([&stop, &pid_file] {
    for (int attempt = 0; attempt < 500 && !std::filesystem::exists(pid_file); ++attempt) {
      std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    stop.request_stop();
  });

  auto request                             = request_in(scratch, parent, {});
  request.deadline_                        = std::chrono::seconds{30};
  const auto                       started = std::chrono::steady_clock::now();
  centurion::exec::launch_observer observer;
  observer.stop      = stop.get_token();
  auto       outcome = centurion::exec::run(request, observer);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  REQUIRE(outcome.has_value());
  CHECK(outcome->disposition_ == disposition::cancelled);
  CHECK(elapsed < std::chrono::seconds{10});

  REQUIRE(std::filesystem::exists(pid_file));
  std::ifstream in(pid_file);
  pid_t         helper = 0;
  in >> helper;
  REQUIRE(helper > 0);
  for (int attempt = 0; attempt < 250 && alive(helper); ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
  }
  CHECK_FALSE(alive(helper));
}

TEST_CASE("a stop against a child that ignores SIGTERM ends at the grace period", "[exec][supervisor][cancel]") {
  // The stop re-arms the grace timer from the moment of the request: SIGKILL
  // follows `grace` later, not the original deadline plus grace.
  const scratch_directory scratch("stop-stubborn");
  const auto              stubborn = scratch.script("stubborn.sh", "trap '' TERM\necho started\nwhile : ; do sleep 1; done\n");
  auto                    request  = request_in(scratch, stubborn, {});
  request.deadline_                = std::chrono::seconds{60};
  request.termination_grace_       = std::chrono::milliseconds{300};

  centurion::exec::launch_observer observer;
  observer.on_output = [](std::string_view chunk) { return !chunk.contains("started"); };
  const auto started = std::chrono::steady_clock::now();
  auto       outcome = centurion::exec::run(request, observer);
  REQUIRE(outcome.has_value());
  CHECK(outcome->disposition_ == disposition::cancelled);
  CHECK(outcome->termination_ == centurion::exec::termination_confirmation::confirmed);
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{10});
}

TEST_CASE("an output observer can end a run on what it reads", "[exec][supervisor][cancel]") {
  // How a vendor refusal ends an attempt without waiting out the vendor's
  // retries: the caller recognises it in the stream and says stop.
  const scratch_directory scratch("observe-stop");
  const auto              chatty = scratch.script("chatty.sh", "echo working\necho REFUSED\nsleep 30\n");

  bool                             saw_refusal = false;
  auto                             request     = request_in(scratch, chatty, {});
  const auto                       started     = std::chrono::steady_clock::now();
  centurion::exec::launch_observer observer;
  observer.on_output = [&saw_refusal](std::string_view chunk) {
    saw_refusal = saw_refusal || chunk.contains("REFUSED");
    return !saw_refusal;
  };
  auto outcome = centurion::exec::run(request, observer);
  REQUIRE(outcome.has_value());
  CHECK(saw_refusal);
  CHECK(outcome->disposition_ == disposition::cancelled);
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{10});
  // What was read before the stop is still the outcome's.
  CHECK(outcome->standard_output_.contains("REFUSED"));
  CHECK(centurion::exec::classify_run(*outcome, std::nullopt).classification_ == centurion::exec::run_classification::cancelled);
}

TEST_CASE("the output observer is offered every byte, even past the retention limit", "[exec][supervisor][cancel]") {
  const scratch_directory scratch("observe-all");
  const auto              noisy = scratch.script(
      "noisy.sh", "i=0\nwhile [ $i -lt 2000 ]; do echo aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa; i=$((i+1)); done\n");
  std::size_t seen      = 0;
  auto        request   = request_in(scratch, noisy, {});
  request.output_limit_ = 1024;
  centurion::exec::launch_observer observer;
  observer.on_output = [&seen](std::string_view chunk) {
    seen += chunk.size();
    return true;
  };
  auto outcome = centurion::exec::run(request, observer);
  REQUIRE(outcome.has_value());
  CHECK(outcome->disposition_ == disposition::exited);
  CHECK(outcome->output_truncated_);
  CHECK(seen == 2000U * 49U);
}

TEST_CASE("output beyond the limit is dropped and marked truncated", "[exec][supervisor]") {
  const scratch_directory scratch("truncate");
  const auto              noisy = scratch.script("noisy.sh", "i=0\nwhile [ $i -lt 400 ]; do echo aaaaaaaaaaaaaaaaaaaa; "
                                                             "i=$((i+1)); done\n");

  auto request          = request_in(scratch, noisy, {});
  request.output_limit_ = 256;

  auto outcome = run(request);
  REQUIRE(outcome.has_value());
  CHECK(outcome->standard_output_.size() <= 256);
  CHECK(outcome->output_truncated_);
}

TEST_CASE("the output ceiling never splits a multi-byte character", "[exec][supervisor][encoding][5806]") {
  // The encoder can repair invalid UTF-8, but a ceiling that cuts mid-sequence
  // would be MANUFACTURING the corruption it then repairs: the transcript gets
  // marked lossy because of our limit rather than because of what the command
  // wrote. This drives a real child so the backoff is exercised where it
  // actually runs, not only where it is unit-tested.
  const scratch_directory scratch("boundary");
  // The characters are written as LITERAL BYTES in the script, not as `\u`
  // escapes: /bin/sh does not expand those, so an escaped fixture emits plain
  // ASCII and the case silently tests nothing. Three-byte characters mean most
  // ceilings land mid-sequence.
  const auto multibyte = scratch.script("wide.sh", "i=0\nwhile [ $i -lt 200 ]; do printf '日本語'; i=$((i+1)); done\n");

  for (const std::size_t limit : {7U, 8U, 9U, 10U, 64U, 100U}) {
    INFO(limit);
    auto request          = request_in(scratch, multibyte, {});
    request.output_limit_ = limit;

    auto outcome = run(request);
    REQUIRE(outcome.has_value());
    const auto& captured = outcome->standard_output_;
    CHECK(captured.size() <= limit);

    // What survived is whole characters and nothing else.
    std::size_t offset = 0U;
    while (offset < captured.size()) {
      const auto  lead  = static_cast<unsigned char>(captured[offset]);
      std::size_t width = 0U;
      if (lead < 0x80U) {
        width = 1U;
      } else if ((lead & 0xE0U) == 0xC0U) {
        width = 2U;
      } else if ((lead & 0xF0U) == 0xE0U) {
        width = 3U;
      } else if ((lead & 0xF8U) == 0xF0U) {
        width = 4U;
      }
      REQUIRE(width > 0U);
      REQUIRE(offset + width <= captured.size());
      offset += width;
    }
    CHECK(offset == captured.size());

    // And the encoder agrees it is faithful: nothing had to be replaced.
    const auto encoded = centurion::exec::encode_stream(captured, outcome->output_truncated_);
    CHECK(encoded.encoding_ == centurion::exec::stream_encoding::utf8);
    CHECK(encoded.replacements_ == 0U);
  }
}

TEST_CASE("a failing command reports its exit status rather than an error", "[exec][supervisor]") {
  // A command that ran and failed is a RESULT, not a supervision failure:
  // collapsing the two would make "the tool said no" indistinguishable from
  // "we could not run the tool".
  const scratch_directory scratch("status");
  const auto              failing = scratch.script("fail.sh", "echo to-err >&2\nexit 3\n");

  auto outcome = run(request_in(scratch, failing, {}));
  REQUIRE(outcome.has_value());
  CHECK(outcome->disposition_ == disposition::exited);
  CHECK(outcome->exit_status_ == 3);
  CHECK(outcome->standard_error_ == "to-err\n");
}

TEST_CASE("an executable that does not exist is a spawn failure", "[exec][supervisor]") {
  const scratch_directory scratch("missing");
  auto                    refused = run(request_in(scratch, scratch.path() / "not-here", {}));
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code_ == error_code::spawn_failed);
}

TEST_CASE("a working directory that is not a directory is refused before spawning", "[exec][supervisor]") {
  const scratch_directory scratch("badcwd");
  auto                    request = request_in(scratch, "/bin/echo", {"hi"});
  request.working_directory_      = scratch.path() / "absent";
  auto refused                    = run(request);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code_ == error_code::invalid_request);
}
