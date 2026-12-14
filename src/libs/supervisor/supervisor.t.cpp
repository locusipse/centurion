// The supervisor against the fixture tool, with a short grace. No shell, network or vendor binary.
#include <catch2/catch_test_macros.hpp>

#include <csignal>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

import std;
import centurion.supervisor;

namespace {

namespace sup = centurion::supervisor;
using namespace std::chrono_literals;

/// A directory that exists for one test, opened for the child to `fchdir` on.
class scratch {
  std::filesystem::path _path;
  int                   _fd;

public:
  scratch() {
    auto pattern = (std::filesystem::temp_directory_path() / "centurion-supervisor-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _path = std::filesystem::canonical(pattern);
    _fd   = ::open(_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    REQUIRE(_fd >= 3);
  }
  scratch(const scratch&)                    = delete;
  auto operator=(const scratch&) -> scratch& = delete;
  ~scratch() {
    ::close(_fd);
    auto error = std::error_code{};
    std::filesystem::remove_all(_path, error);
  }
  auto path() const -> const std::filesystem::path& {
    return _path;
  }
  auto fd() const -> int {
    return _fd;
  }
};

auto fixture_call(const scratch& where, std::vector<std::string> flags) -> sup::request {
  auto call        = sup::request{};
  call.executable_ = CENTURION_SUPERVISOR_FIXTURE;
  call.argv_       = {"fixture"};
  call.argv_.insert(call.argv_.end(), flags.begin(), flags.end());
  call.cwd_          = where.fd();
  call.deadline_     = 30s;
  call.grace_        = 200ms;
  call.output_limit_ = 1U << 20U;
  return call;
}

auto run_ok(const sup::request& call) -> sup::outcome {
  auto result = sup::run(call);
  REQUIRE(result.has_value());
  return std::move(*result);
}

/// The pid the fixture printed as `child=PID`.
auto child_pid(const sup::outcome& outcome) -> long {
  const auto at = outcome.stdout_.text_.find("child=");
  REQUIRE(at != std::string::npos);
  return std::stol(outcome.stdout_.text_.substr(at + 6U));
}

auto exists(long pid) -> bool {
  return ::kill(static_cast<pid_t>(pid), 0) == 0;
}

} // namespace

TEST_CASE("argv is literal, the environment is exact and the working directory is pinned", "[supervisor]") {
  const auto where = scratch{};

  const auto literal = run_ok(fixture_call(where, {"--out", "a b;$HOME `x` *\n'q'"}));
  CHECK(literal.stdout_.text_ == "a b;$HOME `x` *\n'q'");
  CHECK(literal.exit_status_ == 0);

  auto env_call         = fixture_call(where, {"--print-env"});
  env_call.environment_ = {{.name_ = "ALPHA", .value_ = "1"}, {.name_ = "BETA", .value_ = "two words"}};
  CHECK(run_ok(env_call).stdout_.text_ == "ALPHA=1\nBETA=two words\n");

  CHECK(run_ok(fixture_call(where, {"--print-env"})).stdout_.text_.empty());
  CHECK(run_ok(fixture_call(where, {"--print-cwd"})).stdout_.text_ == where.path().string() + "\n");
}

TEST_CASE("a nonzero exit is a value", "[supervisor]") {
  const auto where   = scratch{};
  const auto outcome = run_ok(fixture_call(where, {"--err", "fail", "--exit", "7"}));
  CHECK(outcome.exit_status_ == 7);
  CHECK_FALSE(outcome.signal_.has_value());
  CHECK_FALSE(outcome.timed_out_);
  CHECK_FALSE(outcome.stopped_);
  CHECK(outcome.stderr_.text_ == "fail");
  CHECK(outcome.stdout_.text_.empty());
  CHECK(outcome.group_ == sup::confirmation::not_required);
}

TEST_CASE("a signal that ends the leader is reported", "[supervisor]") {
  const auto where   = scratch{};
  const auto outcome = run_ok(fixture_call(where, {"--kill-self", "15"}));
  CHECK_FALSE(outcome.exit_status_.has_value());
  CHECK(outcome.signal_ == SIGTERM);
  CHECK_FALSE(outcome.timed_out_);
}

TEST_CASE("a request that breaks a precondition is refused, and a missing program is spawn_failed", "[supervisor]") {
  const auto where = scratch{};

  auto missing        = fixture_call(where, {});
  missing.executable_ = "/nonexistent/centurion/program";
  const auto failed   = sup::run(missing);
  REQUIRE_FALSE(failed.has_value());
  CHECK(failed.error().code_ == sup::error_code::spawn_failed);

  auto relative        = fixture_call(where, {});
  relative.executable_ = "supervisor-fixture";
  CHECK(sup::run(relative).error().code_ == sup::error_code::invalid_request);

  auto no_argv  = fixture_call(where, {});
  no_argv.argv_ = {};
  CHECK(sup::run(no_argv).error().code_ == sup::error_code::invalid_request);

  auto low_fd = fixture_call(where, {});
  low_fd.cwd_ = 1;
  CHECK(sup::run(low_fd).error().code_ == sup::error_code::invalid_request);

  auto bad_env         = fixture_call(where, {});
  bad_env.environment_ = {{.name_ = "A=B", .value_ = "x"}};
  CHECK(sup::run(bad_env).error().code_ == sup::error_code::invalid_request);

  auto nul_arg = fixture_call(where, {});
  nul_arg.argv_.push_back(std::string{"a\0b", 3U});
  CHECK(sup::run(nul_arg).error().code_ == sup::error_code::invalid_request);

  auto no_limit          = fixture_call(where, {});
  no_limit.output_limit_ = 0U;
  CHECK(sup::run(no_limit).error().code_ == sup::error_code::invalid_request);
}

TEST_CASE("the deadline ends the group and the call is timed out", "[supervisor]") {
  const auto where   = scratch{};
  auto       call    = fixture_call(where, {"--sleep", "30000"});
  call.deadline_     = 300ms;
  const auto outcome = run_ok(call);
  CHECK(outcome.timed_out_);
  CHECK_FALSE(outcome.stopped_);
  CHECK(outcome.signal_ == SIGTERM);
  CHECK(outcome.group_ == sup::confirmation::confirmed);
  CHECK(outcome.duration_ < 5s);
}

TEST_CASE("a leader that ignores SIGTERM is killed after the grace", "[supervisor]") {
  const auto where   = scratch{};
  auto       call    = fixture_call(where, {"--ignore-term", "--sleep", "30000"});
  call.deadline_     = 600ms;
  const auto outcome = run_ok(call);
  CHECK(outcome.timed_out_);
  CHECK(outcome.signal_ == SIGKILL);
  CHECK(outcome.group_ == sup::confirmation::confirmed);
  CHECK(outcome.duration_ >= 700ms);
  CHECK(outcome.duration_ < 5s);
}

TEST_CASE("a member that outlives the leader is ended at once and the leader's status is reported", "[supervisor]") {
  const auto where   = scratch{};
  const auto outcome = run_ok(fixture_call(where, {"--child-outlives", "--exit", "3"}));
  CHECK(outcome.exit_status_ == 3);
  CHECK_FALSE(outcome.timed_out_);
  CHECK_FALSE(outcome.stopped_);
  CHECK(outcome.group_ == sup::confirmation::confirmed);
  CHECK(outcome.duration_ < 3s);
  CHECK_FALSE(exists(child_pid(outcome)));
}

TEST_CASE("a process that leaves the group and holds stdout does not hold the call", "[supervisor]") {
  const auto where   = scratch{};
  const auto outcome = run_ok(fixture_call(where, {"--setsid-child-holding-stdout"}));
  const auto escaped = child_pid(outcome);
  CHECK(outcome.exit_status_ == 0);
  CHECK(outcome.duration_ < 2s); // the escaped child holds the pipes for three seconds
  if (exists(escaped)) {
    ::kill(static_cast<pid_t>(escaped), SIGKILL); // the documented limit: it survived the call
  }
}

TEST_CASE("the child starts with default signals and an empty mask", "[supervisor]") {
  const auto where = scratch{};
  // A host that ignores a signal or blocks one on its thread must not hand that to the command.
  struct sigaction ignore = {};
  ignore.sa_handler       = SIG_IGN;
  struct sigaction before = {};
  REQUIRE(::sigaction(SIGUSR1, &ignore, &before) == 0);
  auto blocked = sigset_t{};
  auto saved   = sigset_t{};
  sigemptyset(&blocked);
  sigaddset(&blocked, SIGUSR2);
  sigaddset(&blocked, SIGTERM);
  REQUIRE(::pthread_sigmask(SIG_BLOCK, &blocked, &saved) == 0);

  const auto outcome = run_ok(fixture_call(where, {"--print-signals"}));

  ::pthread_sigmask(SIG_SETMASK, &saved, nullptr);
  ::sigaction(SIGUSR1, &before, nullptr);
  CHECK(outcome.stdout_.text_ == "ignored:\nblocked:\n");
}

TEST_CASE("a stop request ends the group", "[supervisor]") {
  const auto where   = scratch{};
  auto       source  = std::stop_source{};
  auto       call    = fixture_call(where, {"--sleep", "30000"});
  call.stop_         = source.get_token();
  auto       stopper = std::jthread{[&source] {
    std::this_thread::sleep_for(200ms);
    source.request_stop();
  }};
  const auto outcome = run_ok(call);
  CHECK(outcome.stopped_);
  CHECK_FALSE(outcome.timed_out_);
  CHECK(outcome.signal_ == SIGTERM);
  CHECK(outcome.duration_ < 3s);
}

TEST_CASE("stdin is delivered and then closed", "[supervisor]") {
  const auto where = scratch{};

  auto small   = fixture_call(where, {"--read-stdin"});
  small.stdin_ = "hello\nworld";
  CHECK(run_ok(small).stdout_.text_ == "hello\nworld");

  auto large          = fixture_call(where, {"--read-stdin"});
  large.stdin_        = std::string(1U << 20U, 'z');
  large.output_limit_ = 2U << 20U;
  const auto echoed   = run_ok(large);
  CHECK(echoed.stdout_.bytes_ == (1U << 20U));
  CHECK_FALSE(echoed.stdout_.truncated_);

  auto empty   = fixture_call(where, {"--read-stdin"});
  empty.stdin_ = "";
  CHECK(run_ok(empty).stdout_.text_.empty()); // end of file at once

  CHECK(run_ok(fixture_call(where, {"--read-stdin"})).stdout_.text_.empty()); // /dev/null
}

TEST_CASE("a child that exits without reading its stdin is neither a crash nor an error", "[supervisor]") {
  const auto where   = scratch{};
  auto       call    = fixture_call(where, {"--exit-before-stdin", "--exit", "3"});
  call.stdin_        = std::string(1U << 20U, 'z');
  const auto outcome = run_ok(call);
  CHECK(outcome.exit_status_ == 3);
}

TEST_CASE("output past the ceiling is counted, not kept, and never blocks the child", "[supervisor]") {
  const auto where   = scratch{};
  auto       call    = fixture_call(where, {"--bytes", "300000", "--err", "tail"});
  call.output_limit_ = 1000U;
  const auto outcome = run_ok(call);
  CHECK(outcome.stdout_.text_ == std::string(1000U, 'a'));
  CHECK(outcome.stdout_.truncated_);
  CHECK(outcome.stdout_.bytes_ == 300000U);
  CHECK(outcome.stderr_.text_ == "tail");
  CHECK_FALSE(outcome.stderr_.truncated_);
  CHECK(outcome.stderr_.bytes_ == 4U);
}

TEST_CASE("the UTF-8 cut, lossy output and control characters meet the encoded limit", "[supervisor]") {
  const auto where = scratch{};

  auto cut          = fixture_call(where, {"--out", "\xC3\xA9\xC3\xA9\xC3\xA9"});
  cut.output_limit_ = 5U;
  const auto text   = run_ok(cut).stdout_;
  CHECK(text.text_ == "\xC3\xA9\xC3\xA9");
  CHECK(text.truncated_);
  CHECK(text.bytes_ == 6U);

  const auto lossy = run_ok(fixture_call(where, {"--invalid-utf8"})).stdout_;
  CHECK(lossy.lossy_);
  CHECK(lossy.text_ == "a\xEF\xBF\xBD"
                       "b\xEF\xBF\xBD(c");
  CHECK(lossy.bytes_ == 6U);

  auto controls          = fixture_call(where, {"--out", std::string(100U, '\x01')});
  controls.output_limit_ = 60U;
  const auto bounded     = run_ok(controls).stdout_;
  CHECK(bounded.text_.size() == 60U);
  CHECK(bounded.truncated_);
  CHECK(bounded.bytes_ == 100U);
}

TEST_CASE("a secret is scrubbed from both streams across reads and at the ceiling", "[supervisor]") {
  const auto where   = scratch{};
  const auto secrets = std::vector<sup::secret>{{.name_ = "TOKEN", .value_ = "s3cr3t-value"}};

  auto split = fixture_call(
      where, {"--out", "pre s3cr3t", "--err", "e s3cr3t-", "--sleep", "150", "--out", "-value post", "--err", "value e"});
  split.secrets_     = secrets;
  const auto outcome = run_ok(split);
  CHECK(outcome.stdout_.text_ == "pre [redacted:TOKEN] post");
  CHECK(outcome.stderr_.text_ == "e [redacted:TOKEN] e");
  CHECK(outcome.stdout_.bytes_ == 21U);

  auto ceiling          = fixture_call(where, {"--out", "abcd", "--out", "s3cr3t-value", "--out", "tail"});
  ceiling.secrets_      = secrets;
  ceiling.output_limit_ = 9U;
  const auto cut        = run_ok(ceiling).stdout_;
  CHECK(cut.text_ == "abcd[reda");
  CHECK(cut.truncated_);
}

TEST_CASE("stdout reaches the callback as it is read, scrubbed, and the pieces are the whole of it (ADR-0123)", "[supervisor]") {
  const auto where  = scratch{};
  auto       call   = fixture_call(where, {"--out", "first s3cr3t-", "--sleep", "300", "--out", "value then", "--out", " last"});
  auto       pieces = std::vector<std::string>{};
  auto       before = std::optional<std::chrono::steady_clock::time_point>{};
  call.secrets_     = {{.name_ = "TOKEN", .value_ = "s3cr3t-value"}};
  call.on_stdout_   = [&](std::string_view piece) {
    if (!before && !piece.empty()) { // the tail that may start the secret is held, so the first piece is only part of "first "
      before = std::chrono::steady_clock::now();
    }
    if (!piece.empty()) {
      pieces.emplace_back(piece);
    }
  };
  const auto started = std::chrono::steady_clock::now();
  const auto result  = run_ok(call);
  const auto ended   = std::chrono::steady_clock::now();
  auto       joined  = std::string{};
  for (const auto& piece : pieces) {
    CHECK_FALSE(piece.contains("s3cr3t"));
    joined += piece;
  }
  CHECK(joined == result.stdout_.text_);
  CHECK(joined == "first [redacted:TOKEN] then last");
  // The first piece came while the program slept, not when it ended.
  REQUIRE(before.has_value());
  CHECK(*before - started < ended - started - 200ms);
  CHECK(pieces.size() >= 2);
}

TEST_CASE("a call without a callback is unchanged", "[supervisor]") {
  const auto where = scratch{};
  const auto plain = run_ok(fixture_call(where, {"--out", "same"}));
  CHECK(plain.stdout_.text_ == "same");
}
