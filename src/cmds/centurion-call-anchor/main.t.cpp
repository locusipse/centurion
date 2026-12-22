// Runs the built `centurion-call-anchor` as Centurion does: as the leader of a session of its own, with a report file, and checks
// what it reports, what it passes on and which processes it is responsible for. Every process here is started by the test or by
// the program under test; the test signals only a process whose unique id it recorded and still finds the same.
#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

import std;
import centurion.engine.crypto;
import centurion.capabilities.call_processes;

#ifdef __APPLE__
namespace {

namespace calls = centurion::capabilities::call_processes;
using namespace std::chrono_literals;

auto read(std::filesystem::path const& path) -> std::string {
  auto file = std::ifstream(path, std::ios::binary);
  return {std::istreambuf_iterator<char>{file}, {}};
}

/// The processes the test knows, each by the unique id it had when the test saw it: the only ones it ever signals.
class known {
  std::vector<calls::identity> _processes;

public:
  known() = default;
  ~known() {
    for (auto const& process : _processes) {
      end(process);
    }
  }
  known(known const&)                    = delete;
  auto operator=(known const&) -> known& = delete;

  void add(int pid) {
    auto const unique = calls::unique_id(pid);
    if (unique) {
      _processes.push_back({pid, *unique});
    }
  }
  void add(calls::identity process) {
    _processes.push_back(process);
  }
  static auto same(calls::identity const& process) -> bool {
    return calls::unique_id(process.pid_) == std::optional{process.unique_};
  }
  /// Signals @p process only if it is still the process the test recorded.
  static auto end(calls::identity const& process, int signal = SIGKILL) -> bool {
    return same(process) && ::kill(process.pid_, signal) == 0;
  }
};

/// A scratch directory.
class scratch {
  std::filesystem::path _root;

public:
  scratch() {
    auto error = std::error_code{};
    _root      = std::filesystem::canonical(std::filesystem::temp_directory_path(), error) /
                 ("centurion-call-anchor-" + centurion::engine::crypto::random_hex_token());
    REQUIRE(std::filesystem::create_directories(_root));
  }
  ~scratch() {
    auto error = std::error_code{};
    std::filesystem::remove_all(_root, error);
  }
  scratch(scratch const&)                    = delete;
  auto operator=(scratch const&) -> scratch& = delete;

  auto path(std::string_view name) const -> std::filesystem::path {
    return _root / name;
  }
};

/// One run of the program: its leader, started in a session of its own as the terminal does.
struct run {
  pid_t                 leader_{0};
  std::filesystem::path report_;
  std::filesystem::path output_;
};

/// How the program is started.
struct setup {
  std::vector<std::string>                command_;
  std::optional<std::vector<std::string>> environment_{};
  pid_t                                   host_{0}; ///< 0 for the test itself.
  std::int64_t                            seconds_{60};
};

/// Starts the program with @p how in a session of its own, its standard output in `output`, and gives its leader. The test is
/// the leader's parent, so it reads the leader's end.
auto launch(scratch const& place, setup const& how, known& mine) -> run {
  auto const report = place.path("report");
  auto const output = place.path("output");
  auto const until  = std::chrono::duration_cast<std::chrono::seconds>(
                          (std::chrono::system_clock::now() + std::chrono::seconds{how.seconds_}).time_since_epoch())
                          .count();
  auto       words  = std::vector<std::string>{CENTURION_CALL_ANCHOR,
                                               "--report",
                                               report.string(),
                                               "--host",
                                               std::to_string(how.host_ == 0 ? ::getpid() : how.host_),
                                               "--until",
                                               std::to_string(until),
                                               "--"};
  words.insert(words.end(), how.command_.begin(), how.command_.end());
  auto argv = std::vector<char*>{};
  for (auto& word : words) {
    argv.push_back(word.data());
  }
  argv.push_back(nullptr);
  auto environment = std::vector<std::string>{};
  auto variables   = std::vector<char*>{};
  if (how.environment_) {
    environment = *how.environment_;
    for (auto& entry : environment) {
      variables.push_back(entry.data());
    }
    variables.push_back(nullptr);
  }
  auto const pid = ::fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    ::setsid();
    auto const out = ::open(output.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (out >= 0) {
      ::dup2(out, STDOUT_FILENO);
      ::close(out);
    }
    if (how.environment_) {
      ::execve(argv[0], argv.data(), variables.data());
    } else {
      ::execv(argv[0], argv.data());
    }
    ::_exit(126);
  }
  mine.add(pid);
  return {pid, report, output};
}

/// The wait status of @p leader, waited for up to @p limit.
auto finish(run const& started, std::chrono::seconds limit = 30s) -> std::optional<int> {
  auto const give_up = std::chrono::steady_clock::now() + limit;
  auto       status  = 0;
  while (std::chrono::steady_clock::now() < give_up) {
    if (::waitpid(started.leader_, &status, WNOHANG) == started.leader_) {
      return status;
    }
    std::this_thread::sleep_for(10ms);
  }
  return std::nullopt;
}

/// The anchor the report names, once it is written; waited for.
auto anchor_of(run const& started, known& mine) -> std::optional<calls::identity> {
  for (auto wait = 0; wait < 600; ++wait) {
    if (auto const report = calls::read_report(started.report_); report && report->anchor_) {
      mine.add(*report->anchor_);
      return report->anchor_;
    }
    std::this_thread::sleep_for(10ms);
  }
  return std::nullopt;
}

auto gone(calls::identity const& process, std::chrono::seconds limit = 5s) -> bool {
  auto const give_up = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < give_up) {
    if (!known::same(process) || ::kill(process.pid_, 0) != 0) {
      return true;
    }
    std::this_thread::sleep_for(10ms);
  }
  return false;
}

/// A shell command, as a vendor program's argument list.
auto shell(std::string_view script) -> std::vector<std::string> {
  return {"/bin/sh", "-c", std::string{script}};
}

} // namespace

TEST_CASE("the anchor reports itself and passes the vendor's exit through", "[call-anchor]") {
  SECTION("an exit code") {
    for (auto const code : {0, 3}) {
      auto const place   = scratch{};
      auto       mine    = known{};
      auto const started = launch(place, {.command_ = shell("exit " + std::to_string(code))}, mine);
      auto const anchor  = anchor_of(started, mine);
      REQUIRE(anchor);
      auto const status = finish(started);
      REQUIRE(status);
      CAPTURE(code);
      CHECK(WIFEXITED(*status));
      CHECK(WEXITSTATUS(*status) == code);
      auto const report = calls::read_report(started.report_);
      REQUIRE(report);
      CHECK(report->anchor_ == anchor);
      CHECK(report->vendor_exit_ == std::optional{code << 8});
      CHECK_FALSE(report->lost_);
      CHECK_FALSE(report->failed_);
      // The anchor stays after the vendor program ends, responsible for itself, until it is ended.
      CHECK(known::same(*anchor));
      CHECK(calls::responsible_for(anchor->pid_) == std::optional{anchor->pid_});
    }
  }
  SECTION("a signal") {
    auto const place   = scratch{};
    auto       mine    = known{};
    auto const started = launch(place, {.command_ = shell("kill -KILL $$")}, mine);
    auto const status  = finish(started);
    REQUIRE(status);
    CHECK(WIFSIGNALED(*status));
    CHECK(WTERMSIG(*status) == SIGKILL);
  }
}

TEST_CASE("the vendor runs with exactly the arguments and environment given", "[call-anchor]") {
  auto const place   = scratch{};
  auto       mine    = known{};
  auto const started = launch(
      place, {.command_ = {"/usr/bin/env", "-0"}, .environment_ = std::vector<std::string>{"ONE=1", "TWO=two words"}}, mine);
  REQUIRE(finish(started));
  CHECK(read(started.output_) == std::string{"ONE=1\0TWO=two words\0", 20});

  auto const second  = scratch{};
  auto const echoing = launch(second, {.command_ = {"/bin/echo", "a b", "--report", "-x", "--", "last"}}, mine);
  REQUIRE(finish(echoing));
  CHECK(read(echoing.output_) == "a b --report -x -- last\n");
}

TEST_CASE("the anchor is responsible for itself and every descendant names it", "[call-anchor]") {
  auto const place = scratch{};
  auto       mine  = known{};
  // Four descendants that detach in different ways, each writing its own id: a child, a session of its own, a double fork and
  // a double fork with an empty environment.
  auto const perl =
      std::string{"use POSIX; my ($f, $how) = @ARGV; "
                  "if ($how eq q(session)) { POSIX::setsid(); } "
                  "elsif ($how eq q(double) || $how eq q(empty)) { defined(my $a = fork) or die; exit 0 if $a; POSIX::setsid(); "
                  "defined(my $b = fork) or die; exit 0 if $b; } "
                  "open(my $o, q(>>), $f) or die; print $o \"$$\\n\"; close $o; sleep 120"};
  auto const pids  = place.path("pids");
  auto const start = std::string{"/usr/bin/perl -e '"} + perl + "' " + pids.string();
  auto const body  = start + " plain & " + start + " session & " + start + " double & /usr/bin/env -i " + start + " empty & wait";
  auto const started = launch(place, {.command_ = shell(body)}, mine);
  auto const anchor  = anchor_of(started, mine);
  REQUIRE(anchor);
  auto recorded = std::vector<int>{};
  for (auto wait = 0; wait < 600 && recorded.size() < 4; ++wait) {
    recorded.clear();
    auto in = std::istringstream{read(pids)};
    for (auto id = 0; in >> id;) {
      recorded.push_back(id);
    }
    std::this_thread::sleep_for(10ms);
  }
  REQUIRE(recorded.size() == 4);
  for (auto const pid : recorded) {
    mine.add(pid);
    INFO("descendant " << pid);
    CHECK(calls::responsible_for(pid) == std::optional{anchor->pid_});
  }
  CHECK(calls::responsible_for(anchor->pid_) == std::optional{anchor->pid_});
  // The test is not responsible for them: the program that started the anchor is not the anchor.
  CHECK(calls::responsible_for(started.leader_) != std::optional{anchor->pid_});
}

TEST_CASE("the anchor leaves the call's group, stays in its session and ignores hangup, interrupt and terminate",
          "[call-anchor]") {
  auto const place   = scratch{};
  auto       mine    = known{};
  auto const probe   = place.path("group");
  auto const started = launch(place, {.command_ = shell("ps -o pgid= -p $$ > " + probe.string() + "; sleep 1")}, mine);
  auto const anchor  = anchor_of(started, mine);
  REQUIRE(anchor);
  CHECK(::getpgid(anchor->pid_) == anchor->pid_);
  CHECK(::getsid(anchor->pid_) == started.leader_);
  CHECK(::getpgid(started.leader_) == started.leader_);
  REQUIRE(finish(started));
  auto group = 0;
  auto in    = std::istringstream{read(probe)};
  REQUIRE((in >> group));
  // The vendor program runs in the call's group, so that the terminal's group signals and foreground reach it.
  CHECK(group == started.leader_);
  for (auto const signal : {SIGHUP, SIGINT, SIGTERM, SIGQUIT, SIGPIPE}) {
    CAPTURE(signal);
    REQUIRE(known::end(*anchor, signal));
    std::this_thread::sleep_for(50ms);
    CHECK(known::same(*anchor));
  }
}

TEST_CASE("the anchor ends when the host it names ends", "[call-anchor]") {
  auto const place = scratch{};
  auto       mine  = known{};
  // The host is a process of the test's own that ends when the test says.
  auto const host = ::fork();
  REQUIRE(host >= 0);
  if (host == 0) {
    ::execl("/bin/sleep", "sleep", "60", static_cast<char*>(nullptr));
    ::_exit(127);
  }
  mine.add(host);
  auto const started = launch(place, {.command_ = {"/usr/bin/true"}, .host_ = host}, mine);
  auto const anchor  = anchor_of(started, mine);
  REQUIRE(anchor);
  REQUIRE(finish(started));
  std::this_thread::sleep_for(200ms);
  CHECK(known::same(*anchor));
  auto const identity = calls::identity{host, calls::unique_id(host).value_or(0)};
  REQUIRE(known::end(identity));
  ::waitpid(host, nullptr, 0);
  CHECK(gone(*anchor));
}

TEST_CASE("the anchor ends at its deadline", "[call-anchor]") {
  auto const place   = scratch{};
  auto       mine    = known{};
  auto const started = launch(place, {.command_ = {"/usr/bin/true"}, .seconds_ = 2}, mine);
  auto const anchor  = anchor_of(started, mine);
  REQUIRE(anchor);
  REQUIRE(finish(started));
  CHECK(gone(*anchor, 10s));
}

TEST_CASE("a vendor that cannot be started is reported failed and nothing runs", "[call-anchor]") {
  auto const place   = scratch{};
  auto       mine    = known{};
  auto const started = launch(place, {.command_ = {"/nonexistent/vendor"}}, mine);
  auto const status  = finish(started);
  REQUIRE(status);
  CHECK(WIFEXITED(*status));
  CHECK(WEXITSTATUS(*status) == 127);
  auto const report = calls::read_report(started.report_);
  REQUIRE(report);
  REQUIRE(report->failed_);
  CHECK(report->failed_->starts_with("spawn-vendor "));
  CHECK_FALSE(report->vendor_exit_);
}

TEST_CASE("the trampoline reports the anchor lost when it dies before the vendor", "[call-anchor]") {
  auto const place   = scratch{};
  auto       mine    = known{};
  auto const started = launch(place, {.command_ = shell("sleep 1")}, mine);
  auto const anchor  = anchor_of(started, mine);
  REQUIRE(anchor);
  REQUIRE(known::end(*anchor));
  auto const status = finish(started);
  REQUIRE(status);
  CHECK(WIFEXITED(*status));
  CHECK(WEXITSTATUS(*status) == 125);
  auto const report = calls::read_report(started.report_);
  REQUIRE(report);
  CHECK(report->lost_);
  CHECK_FALSE(report->vendor_exit_);
}

TEST_CASE("a program that is not an absolute path is refused", "[call-anchor]") {
  auto const place   = scratch{};
  auto       mine    = known{};
  auto const started = launch(place, {.command_ = {"true"}}, mine);
  auto const status  = finish(started);
  REQUIRE(status);
  CHECK(WIFEXITED(*status));
  CHECK(WEXITSTATUS(*status) == 1);
  CHECK_FALSE(std::filesystem::exists(started.report_));
}
#endif
