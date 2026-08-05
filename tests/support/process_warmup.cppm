/**
 * @file
 * @brief Test-only module that absorbs a freshly linked binary's first-exec cost.
 *
 * The module owns the boundary between "the platform is validating an image for
 * the first time" and "the process under test is doing its own work". It
 * exports a single warm-up entry point consumed by every test executable that
 * spawns a built binary under a deadline — today the daemon process suite and
 * the CLI suite — so the cost is paid once per executable per test process
 * instead of being charged to whichever assertion happens to spawn first.
 *
 * @note Everything exported here requires an **active Catch2 run context**: the
 * helpers report failure through `REQUIRE`/`WARN`, which abort when no run
 * context is installed. `centurion::test_support` links Catch2 privately, so a
 * hypothetical non-Catch2 consumer would still link (Catch2 propagates as
 * `LINK_ONLY`) and then abort at first use. That trade is deliberate and
 * preferred over an `errno`-returning surface: these helpers exist to make a
 * wedged image *diagnosable inside a test report*, and Catch2's expansion and
 * `WARN` output is the diagnostic. An error-code surface would move that
 * reporting burden onto every call site, where it would be dropped. Call these
 * only from a test case, a fixture, or a listener.
 */
module;

#include <catch2/catch_test_macros.hpp>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

export module centurion.test.process_warmup;

import std;

namespace centurion::test {

namespace {

// Reaps the warm-up child without blocking past the budget, so a wedged image
// surfaces as a diagnosable warning rather than as an unbounded stall.
auto wait_for(pid_t pid, std::chrono::milliseconds timeout) -> std::optional<int> {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    int        status{};
    const auto waited = ::waitpid(pid, &status, WNOHANG);
    if (waited == pid) {
      return status;
    }
    if (waited < 0) {
      return std::nullopt;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return std::nullopt;
}

} // namespace

/**
 * @brief Pays a freshly linked executable's one-time first-exec cost up front.
 *
 * The first execution of a freshly linked image pays a one-time platform cost
 * that has nothing to do with the program's own work: macOS validates the whole
 * code signature on first exec and caches the result per file, and the
 * sanitizer-instrumented `centuriond` and `centurion-cli` binaries are several
 * hundred megabytes each. Measured there, that first exec takes six to eight
 * seconds while every later one takes about 0.15 — so whichever case happens to
 * spawn a binary first silently spends its entire per-command budget on image
 * validation and fails, while an isolated rerun passes because the kernel's
 * cache is already warm. Calling this before a timed spawn moves the cost
 * outside every assertion deadline, so the budgets that follow measure the
 * process rather than the loader.
 *
 * Only the first call per executable does work; later calls return immediately.
 * The child's exit status is deliberately ignored: this is a warm-up, not a
 * probe. Exec alone pays the validation, and every behavioral claim about the
 * binary belongs to a test case rather than to this helper.
 *
 * @param executable Absolute path of the built binary about to be spawned.
 */
export auto warm_executable(std::string_view executable) -> void {
  static std::vector<std::string> warmed;
  if (std::ranges::find(warmed, executable) != warmed.end()) {
    return;
  }
  warmed.emplace_back(executable);

  // Everything the child touches is prepared before the fork: a forked child
  // may only call async-signal-safe functions, and allocating there can wedge
  // it on an inherited allocator lock.
  std::string          program(executable);
  std::string          help("--help");
  std::array<char*, 3> argv{program.data(), help.data(), nullptr};
  const auto           pid = ::fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    const int null_fd = ::open("/dev/null", O_WRONLY);
    if (null_fd < 0 || ::dup2(null_fd, STDOUT_FILENO) < 0 || ::dup2(null_fd, STDERR_FILENO) < 0) {
      ::_exit(126);
    }
    ::execv(argv.front(), argv.data());
    ::_exit(127);
  }

  // The budget only has to exceed the cold-start cost it exists to absorb: it
  // is roughly eight times the slowest first exec measured on the largest
  // sanitizer image. Overrunning it means the warm-up itself is wedged, which
  // would otherwise present as a silent stall in an unrelated test, so say so
  // before killing the child and letting the caller proceed.
  constexpr auto budget = std::chrono::seconds(60);
  if (!wait_for(pid, budget)) {
    WARN("warm-up exec of " << executable << " did not finish within " << budget.count()
                            << "s; the timed spawns that follow may still pay first-exec validation");
    static_cast<void>(::kill(pid, SIGKILL));
    static_cast<void>(::waitpid(pid, nullptr, 0));
  }
}

} // namespace centurion::test
