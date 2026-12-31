// The `centurion` CLI's `--daemon` default is `auto`: a command that acts goes through
// the `centuriond` that serves the database, or one it starts on demand, and `--daemon never` or `--local` acts in this
// process, refused while a daemon serves. These cases run the built `centuriond` as the daemon a command starts.
#include <catch2/catch_test_macros.hpp>

#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

import std;
import centurion.cmd.centurion.application;
import centurion.daemon;
import centurion.engine.client;
import centurion.engine.commands;
import centurion.engine.store.sqlite;
import centurion.engine.transport;
import centurion.engine.wire;
import centurion.store;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace store  = centurion::store;
namespace sqlite = centurion::engine::store::sqlite;
namespace wire   = centurion::engine::wire;

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

/// Sets or clears an environment variable for one test and restores what was there.
class environment {
  std::string                _name;
  std::optional<std::string> _previous;

public:
  environment(std::string name, std::optional<std::string> value) : _name(std::move(name)) {
    if (auto const* current = std::getenv(_name.c_str())) {
      _previous = current;
    }
    if (value) {
      ::setenv(_name.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(_name.c_str());
    }
  }
  environment(environment const&)                    = delete;
  auto operator=(environment const&) -> environment& = delete;
  ~environment() {
    if (_previous) {
      ::setenv(_name.c_str(), _previous->c_str(), 1);
    } else {
      ::unsetenv(_name.c_str());
    }
  }
};

/// A short directory for a database, so its socket path fits, with `centuriond` named by `$CENTURIOND` and no
/// `CENTURION_STORE`. A daemon still serving the database when the case ends is stopped.
class space {
  environment _daemon{"CENTURIOND", std::string{CENTURIOND_BIN}};
  environment _no_store{"CENTURION_STORE", std::nullopt};
  fs::path    _root;

public:
  space() {
    auto pattern = std::string{"/tmp/cdm-XXXXXX"};
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
  }
  space(space const&)                    = delete;
  auto operator=(space const&) -> space& = delete;
  ~space() {
    if (auto const pid = engine::transport::served_by(database()); pid && *pid > 0) {
      ::kill(*pid, SIGTERM);
      static_cast<void>(wait_retired());
    }
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }
  [[nodiscard]] auto database() const -> fs::path {
    return _root / "c.db";
  }
  [[nodiscard]] auto store_file() const -> fs::path {
    return _root / "c-store.db";
  }
  /// Waits until no daemon serves the database.
  [[nodiscard]] auto wait_retired() const -> bool {
    for (auto tries = 0; tries < 500; ++tries) {
      if (!engine::transport::served_by(database())) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    return false;
  }
  /// Stops every daemon that serves the database with `serve stop`, until none has served it for a second. Under load the
  /// client may launch a second `centuriond` while the first is still starting (it retries after 500 ms, and `centuriond`
  /// migrates the store before it takes the daemon lock); the start lock makes that one exit at once, so one round is
  /// expected, and the rounds only bound a regression.
  /// @return Whether every `serve stop` exited 0 and no daemon serves the database.
  [[nodiscard]] auto stop_all() const -> bool {
    auto stopped = true;
    for (auto rounds = 0; rounds < 10; ++rounds) {
      auto quiet = 0;
      while (!engine::transport::served_by(database()) && quiet < 50) {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        ++quiet;
      }
      if (quiet == 50) {
        return stopped;
      }
      auto const answer = cli({"serve", "stop"});
      INFO(answer.out_ << answer.err_);
      stopped = stopped && answer.code_ == 0;
    }
    return false;
  }
  /// Starts the built `centurion --database <db> WORDS...` as a process of its own, its output in @p output.
  /// @return The child's pid.
  [[nodiscard]] auto spawn(std::vector<std::string> words, fs::path const& output) const -> ::pid_t {
    words.insert(words.begin(), {CENTURION_BIN, "--database", database().string()});
    auto argv = std::vector<char*>{};
    for (auto& word : words) {
      argv.push_back(word.data());
    }
    argv.push_back(nullptr);
    auto actions = ::posix_spawn_file_actions_t{};
    REQUIRE(::posix_spawn_file_actions_init(&actions) == 0);
    REQUIRE(::posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) == 0);
    REQUIRE(::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, output.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600) == 0);
    REQUIRE(::posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO) == 0);
    auto       child   = ::pid_t{};
    auto const spawned = ::posix_spawn(&child, CENTURION_BIN, &actions, nullptr, argv.data(), environ);
    ::posix_spawn_file_actions_destroy(&actions);
    REQUIRE(spawned == 0);
    return child;
  }
  /// The pids of the `centuriond` processes started for the database (`$CENTURIOND --database <db> ...`), starting or
  /// serving, as `pgrep` sees them. `pgrep` runs without a shell, so no command line but a daemon's matches.
  [[nodiscard]] auto daemons() const -> std::set<::pid_t> {
    auto pattern = std::format("centuriond --database {} ", database().string());
    auto words   = std::vector<std::string>{"pgrep", "-f", "--", pattern};
    auto argv    = std::vector<char*>{};
    for (auto& word : words) {
      argv.push_back(word.data());
    }
    argv.push_back(nullptr);
    auto ends = std::array<int, 2>{};
    REQUIRE(::pipe(ends.data()) == 0);
    auto actions = ::posix_spawn_file_actions_t{};
    REQUIRE(::posix_spawn_file_actions_init(&actions) == 0);
    REQUIRE(::posix_spawn_file_actions_adddup2(&actions, ends[1], STDOUT_FILENO) == 0);
    REQUIRE(::posix_spawn_file_actions_addclose(&actions, ends[0]) == 0);
    REQUIRE(::posix_spawn_file_actions_addclose(&actions, ends[1]) == 0);
    auto       child   = ::pid_t{};
    auto const spawned = ::posix_spawnp(&child, "pgrep", &actions, nullptr, argv.data(), environ);
    ::posix_spawn_file_actions_destroy(&actions);
    ::close(ends[1]);
    auto output = std::string{};
    auto buffer = std::array<char, 256>{};
    for (auto got = ::ssize_t{}; (got = ::read(ends[0], buffer.data(), buffer.size())) != 0;) {
      if (got < 0 && errno == EINTR) {
        continue;
      }
      REQUIRE(got > 0);
      output.append(buffer.data(), static_cast<std::size_t>(got));
    }
    ::close(ends[0]);
    REQUIRE(spawned == 0);
    auto status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    // pgrep exits 1 when nothing matches.
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) <= 1);
    auto pids  = std::set<::pid_t>{};
    auto lines = std::istringstream{output};
    for (auto pid = ::pid_t{}; lines >> pid;) {
      pids.insert(pid);
    }
    return pids;
  }
  /// Runs `centurion --database <db> WORDS...` as the binary does: the shared composition, and the binary's defaults.
  [[nodiscard]] auto cli(std::vector<std::string> words) const -> outcome {
    auto composed = centurion::daemon::compose(database());
    REQUIRE(composed.has_value());
    auto application = app::make_application(composed->options_);
    REQUIRE(application.has_value());
    words.insert(words.begin(), {"centurion", "--database", database().string()});
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    auto out  = std::ostringstream{};
    auto err  = std::ostringstream{};
    auto code = application->run(pointers, out, err);
    return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
  }
};

/// The `centurion` commands a case started; any still running when the case ends, as when a REQUIRE fails before they are
/// reaped, are killed and reaped, so none outlives the case's directory.
class commands {
  std::vector<std::pair<::pid_t, fs::path>> _running;

public:
  commands()                                   = default;
  commands(commands const&)                    = delete;
  auto operator=(commands const&) -> commands& = delete;
  ~commands() {
    for (auto const& [child, output] : _running) {
      ::kill(child, SIGKILL);
      static_cast<void>(reap(child));
    }
  }
  auto add(::pid_t child, fs::path output) -> void {
    _running.emplace_back(child, std::move(output));
  }
  /// Waits for every command to exit.
  /// @return Each command's wait status and output, in the order they were added.
  [[nodiscard]] auto wait_all() -> std::vector<std::pair<int, std::string>> {
    auto finished = std::vector<std::pair<int, std::string>>{};
    for (auto const& [child, output] : _running) {
      auto const status   = reap(child);
      auto       read     = std::ifstream{output};
      auto       answered = std::string{std::istreambuf_iterator<char>{read}, std::istreambuf_iterator<char>{}};
      finished.emplace_back(status, std::move(answered));
    }
    _running.clear();
    return finished;
  }

private:
  static auto reap(::pid_t child) -> int {
    auto status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    return status;
  }
};

/// A daemon from before a daemon said its schema: it holds the lock, answers the hello and counts what it is asked. Both
/// of its waits are bounded, so a case that goes wrong fails rather than hangs.
class older_daemon {
  fs::path                                                 _socket;
  std::optional<centurion::engine::transport::daemon_lock> _lock;
  int                                                      _listener{-1};
  std::atomic<int>                                         _asked{0};
  std::jthread                                             _thread;

  void serve(int connection) {
    auto reader = wire::frame_reader{};
    auto buffer = std::array<char, 4096>{};
    for (;;) {
      auto const got = ::recv(connection, buffer.data(), buffer.size(), 0);
      if (got <= 0) {
        return;
      }
      reader.feed(std::string_view{buffer.data(), static_cast<std::size_t>(got)});
      for (auto frame = reader.next(); frame && *frame; frame = reader.next()) {
        auto const message = wire::parse_client_message(**frame);
        if (!message) {
          return;
        }
        if (std::holds_alternative<wire::request>(*message)) {
          ++_asked;
          return;
        }
        if (std::holds_alternative<wire::hello>(*message)) {
          auto const greeting = wire::welcome{
              .engine_ = "0", .principal_ = "local", .ops_ = {"pool.acquire"}, .limits_ = {}, .server_ = "older 0.0.1"};
          auto const sent = wire::encode_frame(*wire::encode(wire::server_message{greeting}));
          static_cast<void>(::send(connection, sent->data(), sent->size(), 0));
        }
      }
    }
  }

public:
  explicit older_daemon(fs::path const& database) : _socket(database.string() + ".sock") {
    auto lock = centurion::engine::transport::daemon_lock::acquire(database);
    REQUIRE(lock.has_value());
    _lock.emplace(std::move(*lock));
    auto address       = ::sockaddr_un{};
    address.sun_family = AF_UNIX;
    auto const name    = _socket.string();
    REQUIRE(name.size() < sizeof address.sun_path);
    std::ranges::copy(name, address.sun_path);
    _listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
    REQUIRE(::bind(_listener, reinterpret_cast<::sockaddr const*>(&address), sizeof address) == 0);
    REQUIRE(::listen(_listener, 8) == 0);
    _thread = std::jthread{[this](std::stop_token const& stop) {
      while (!stop.stop_requested()) {
        auto ready = ::pollfd{.fd = _listener, .events = POLLIN, .revents = 0};
        if (::poll(&ready, 1, 20) <= 0) {
          continue;
        }
        auto const connection = ::accept(_listener, nullptr, nullptr);
        if (connection < 0) {
          continue;
        }
        auto const limit = ::timeval{.tv_sec = 10, .tv_usec = 0};
        ::setsockopt(connection, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
        serve(connection);
        ::close(connection);
      }
    }};
  }
  older_daemon(older_daemon const&)                    = delete;
  auto operator=(older_daemon const&) -> older_daemon& = delete;
  ~older_daemon() {
    _thread = {};
    ::close(_listener);
    auto error = std::error_code{};
    fs::remove(_socket, error);
    // The lock's file names this process, which `space` would otherwise signal.
    _lock.reset();
  }
  [[nodiscard]] auto asked() const -> int {
    return _asked;
  }
};

} // namespace

TEST_CASE("every command that connects asks an older daemon nothing", "[centurion][daemon-mode]") {
  auto const here     = space{};
  auto const out      = (here.database().parent_path() / "turns.jsonl").string();
  auto const commands = std::vector<std::vector<std::string>>{{"gate", "list", "r-1"},
                                                              {"gate", "approve", "r-1"},
                                                              {"gate", "reject", "r-1", "--reason", "no"},
                                                              {"run", "watch", "r-1"},
                                                              {"recording", "export", "r-1", "--out", out}};
  for (auto const& command : commands) {
    for (auto const* mode : {"join", "auto"}) {
      auto const daemon = older_daemon{here.database()};
      auto       words  = command;
      words.insert(words.begin(), {"--daemon", mode});
      auto const refused = here.cli(words);
      INFO(mode << ' ' << command[0] << ' ' << command[1] << ": " << refused.err_);
      CHECK(refused.code_ != 0);
      CHECK(refused.err_.contains("`centurion serve stop --database "));
      CHECK(daemon.asked() == 0);
    }
  }
}

// A new connection is one more place to forget the check, so the sources are read for them: one file opens
// connections, and `serve status` and `serve stop`, which work with a daemon of any version, have the one other. A third
// only looks whether a daemon answers, and asks it nothing.
TEST_CASE("Centurion connects to a daemon in one place, but to see and stop one", "[centurion][daemon-mode]") {
  auto const sources = fs::path{__FILE__}.parent_path().parent_path().parent_path();
  auto       opens   = std::map<std::string, std::size_t>{};
  auto       stops   = std::size_t{0};
  auto const count   = [](std::string const& text, std::string_view part) {
    auto found = std::size_t{0};
    for (auto at = text.find(part); at != std::string::npos; at = text.find(part, at + 1)) {
      ++found;
    }
    return found;
  };
  for (auto const& each : fs::recursive_directory_iterator{sources}) {
    auto const name = each.path().filename().string();
    if (!each.is_regular_file() || name.ends_with(".t.cpp") || (!name.ends_with(".cpp") && !name.ends_with(".cppm"))) {
      continue;
    }
    auto       in   = std::ifstream{each.path()};
    auto const text = std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    auto const made = count(text, "connection::open(") + count(text, "start_or_join(");
    if (made != 0) {
      opens[each.path().lexically_relative(sources).string()] = made;
    }
    stops += count(text, "connect_served(");
  }
  CHECK(opens == std::map<std::string, std::size_t>{{"cmds/centurion/daemon_connection.cpp", 2}, {"daemon/daemon.cpp", 2}});
  CHECK(stops == 3); // Its definition, `serve status` and `serve stop`.
}

TEST_CASE("pool run asks an older daemon nothing and says how to stop it", "[centurion][daemon-mode]") {
  auto const here = space{};
  for (auto const* mode : {"join", "auto"}) {
    auto const daemon  = older_daemon{here.database()};
    auto const ran     = here.database().parent_path() / "ran";
    auto const refused = here.cli({"--daemon", mode, "pool", "run", "--", "touch", ran.string()});
    INFO(mode << ": " << refused.err_);
    CHECK(refused.code_ != 0);
    CHECK(refused.err_.contains("`centurion serve stop --database "));
    CHECK(daemon.asked() == 0);
    CHECK_FALSE(fs::exists(ran));
  }
}

TEST_CASE("the CLI's --daemon default is auto; everything else is centuriond's", "[centurion][daemon-mode]") {
  CHECK(app::defaults.daemon_mode_ == engine::commands::daemon_mode::automatic);
  auto const shared = centurion::daemon::global_defaults();
  CHECK(app::defaults.database_variable_.view() == shared.database_variable_);
  // The database's own default is read when the command line runs (`daemon::environment`), so the tree declares none.
  CHECK(app::defaults.database_file_.view().empty());
  CHECK(app::defaults.principal_.view() == centurion::daemon::command_defaults.principal_.view());
  CHECK(app::defaults.database_variable_.view() == centurion::daemon::command_defaults.database_variable_.view());
  CHECK(centurion::daemon::command_defaults.daemon_mode_ == engine::commands::daemon_mode::join);
  auto const started = centurion::daemon::daemon_defaults();
  CHECK(started.command_ == shared.daemon_command_);
  CHECK(started.idle_exit_ == shared.daemon_idle_exit_);
  CHECK(started.server_ == shared.server_);
}

TEST_CASE("with no daemon, an actor command starts centuriond and acts through it; in-process routes are refused while it "
          "serves",
          "[centurion][daemon-mode]") {
  space const here;
  REQUIRE_FALSE(engine::transport::served_by(here.database()).has_value());

  // The default, auto: no daemon serves the database, so the command starts centuriond and lists through it.
  auto const listed = here.cli({"actor", "list"});
  INFO(listed.out_ << listed.err_);
  REQUIRE(listed.code_ == 0);
  CHECK(listed.out_.contains("owner  person  principal local"));
  auto const serving = engine::transport::served_by(here.database());
  REQUIRE(serving.has_value());
  CHECK(fs::exists(here.store_file()));

  // A write goes through the same daemon: the actor operation, with the owner's manage grant.
  auto const added = here.cli({"actor", "add", "person", "bob", "--for-principal", "bob", "--key", "add-bob"});
  INFO(added.out_ << added.err_);
  REQUIRE(added.code_ == 0);
  CHECK(added.out_.contains("added bob  person  principal bob  grants -"));
  CHECK(engine::transport::served_by(here.database()) == serving);

  // While it serves, the in-process routes of Centurion's commands are refused, and nothing is written.
  auto const never = here.cli({"--daemon", "never", "actor", "add", "person", "carol", "--for-principal", "carol"});
  INFO(never.out_ << never.err_);
  CHECK(never.code_ != 0);
  CHECK(never.err_.contains("--daemon never is refused while a daemon serves it"));
  auto const local = here.cli({"actor", "grant", "bob", "comment", "--local"});
  INFO(local.out_ << local.err_);
  CHECK(local.code_ != 0);
  CHECK(local.err_.contains("--local is refused while a daemon serves it"));
  // And the store refuses an action written beside the daemon, whichever command asks.
  auto const beside = app::open_store_writer(here.database(), app::store_write::action);
  REQUIRE_FALSE(beside.has_value());
  CHECK(beside.error().code() == store::error_code::daemon_serves);

  REQUIRE(here.stop_all());

  // With the daemon gone, --daemon never acts in this process, on the store the daemon wrote.
  auto const after = here.cli({"--daemon", "never", "actor", "list"});
  INFO(after.out_ << after.err_);
  REQUIRE(after.code_ == 0);
  CHECK(after.out_.contains("bob  person  principal bob  grants -"));
  CHECK_FALSE(after.out_.contains("carol"));
  CHECK_FALSE(engine::transport::served_by(here.database()).has_value());
}

TEST_CASE("concurrent actor commands with no daemon start exactly one centuriond, and one serve stop leaves none",
          "[centurion][daemon-mode]") {
  space const here;
  REQUIRE_FALSE(engine::transport::served_by(here.database()).has_value());

  // Hold the store's write lock, so the first centuriond is still starting (waiting in its store migration, without the
  // daemon lock) while every command's client, finding no daemon, starts one and starts another every half second. The
  // hold ends 1.5 s after the first centuriond is seen, well inside the migration's five-second busy timeout, so that one
  // waits rather than fails.
  auto holder = sqlite::database::open({.path_ = here.store_file()});
  REQUIRE(holder.has_value());
  REQUIRE(sqlite::execute_sql(holder->native_handle(), "BEGIN IMMEDIATE", "hold the store's write lock").has_value());

  constexpr auto count   = 4;
  auto           started = commands{};
  for (auto index = 0; index < count; ++index) {
    auto output = here.database().parent_path() / std::format("command-{}.out", index);
    started.add(here.spawn({"actor", "list"}, output), output);
  }

  // Once the first centuriond runs, keep the race going for a second and a half. A centuriond that loses the start race
  // exits at once, but under load or a sanitizer "at once" can take a second, and the clients start more every half
  // second, so how many run at one instant says nothing; the log, below, says which got past the start lock. The wait for
  // the first one is long, up to 30 s, because before any centuriond appears the client binaries must start, four of them,
  // and under a full suite's load or a sanitizer the start of a binary that large (the debug `centurion` is over a
  // gigabyte) can take several seconds.
  auto seen = std::set<::pid_t>{};
  for (auto tries = 0; tries < 600 && seen.empty(); ++tries) {
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    seen = here.daemons();
  }
  REQUIRE_FALSE(seen.empty());
  std::this_thread::sleep_for(std::chrono::milliseconds{1500});
  auto const racing = here.daemons();
  INFO("first seen " << seen.size() << ", before the release " << racing.size());

  REQUIRE(sqlite::execute_sql(holder->native_handle(), "COMMIT", "release the store's write lock").has_value());
  REQUIRE(holder->close().has_value());

  for (auto const& [status, answered] : started.wait_all()) {
    INFO(answered);
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    CHECK(answered.contains("owner  person  principal local"));
  }
  // The daemon that serves is one that was waiting while the store was held, not one started after the race.
  auto const serving_pid = engine::transport::served_by(here.database());
  REQUIRE(serving_pid.has_value());
  CHECK(racing.contains(*serving_pid));

  // One daemon served, so one `serve stop` leaves none, and none takes its place.
  auto const stopped = here.cli({"serve", "stop"});
  INFO(stopped.out_ << stopped.err_);
  CHECK(stopped.code_ == 0);
  REQUIRE(here.wait_retired());
  std::this_thread::sleep_for(std::chrono::seconds{1});
  CHECK_FALSE(engine::transport::served_by(here.database()).has_value());
  CHECK(here.daemons().empty());

  auto       log    = std::ifstream{engine::client::daemon_log(here.database())};
  auto const logged = std::string{std::istreambuf_iterator<char>{log}, std::istreambuf_iterator<char>{}};
  INFO(logged);
  auto const occurrences = [&logged](std::string_view text) {
    auto found = 0;
    for (auto at = logged.find(text); at != std::string::npos; at = logged.find(text, at + 1)) {
      ++found;
    }
    return found;
  };
  // Each daemon that served wrote `serving <db> on <socket>`; one that lost the start race exits naming no socket.
  CHECK(occurrences(std::format("serving {} on ", here.database().string())) == 1);
  // And every other start failed on the start lock, not later: none got as far as the store or the daemon lock. With
  // the daemons all gone, every centuriond the clients started has served or written its error.
  // `error: ` and the message are separate writes, so lines interleave, but each write is whole: count the pieces.
  CHECK(occurrences("error: ") == occurrences("conflict: another centuriond is starting or serving"));
}

TEST_CASE("an on-demand centuriond is started with [daemon] idle_exit from config.toml and retires when idle",
          "[centurion][daemon-mode][home]") {
  space const here;
  auto const  home = fs::canonical(here.database().parent_path()) / "home";
  fs::create_directories(home);
  {
    auto out = std::ofstream{home / "config.toml"};
    out << "[daemon]\nidle_exit = \"1s\"\n";
  }
  environment const homed{"CENTURION_HOME", home.string()};
  CHECK(centurion::daemon::global_defaults().daemon_idle_exit_ == std::chrono::seconds{1});

  auto const listed = here.cli({"actor", "list"});
  INFO(listed.out_ << listed.err_);
  REQUIRE(listed.code_ == 0);
  REQUIRE(engine::transport::served_by(here.database()).has_value());

  // The default cooldown is five minutes; the configured one retires the daemon within seconds.
  auto retired = false;
  for (auto tries = 0; tries < 400 && !retired; ++tries) {
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    retired = !engine::transport::served_by(here.database()).has_value();
  }
  CHECK(retired);
}

TEST_CASE("after centuriond is killed, the step tried again waits for the command that survived it",
          "[centurion][daemon-mode][lock]") {
  auto const here    = space{};
  auto const root    = here.database().parent_path();
  auto const work    = root / "wt";
  auto const folder  = root / "held";
  auto const written = [](fs::path const& file, std::string const& text) {
    fs::create_directories(file.parent_path());
    std::ofstream{file, std::ios::binary | std::ios::trunc} << text;
  };
  auto const pids = [&] {
    auto in    = std::ifstream{work / "pids"};
    auto found = std::vector<::pid_t>{};
    for (auto pid = ::pid_t{}; in >> pid;) {
      found.push_back(pid);
    }
    return found;
  };
  // A home of its own, for the grant list: never the person's.
  auto const at_home = environment{"CENTURION_HOME", (root / "home").string()};
  fs::create_directories(work);
  // The first command outlives its daemon; the second ends at once.
  written(folder / "main.lua", R"lua(
return workflow.complete(workflow.activity("c", "centurion.check@1", json.encode({ hold_folder = true,
  argv = { "/bin/sh", "-c", "echo $$ >> pids; if [ -e first ]; then exit 0; fi; touch first; exec /bin/sleep 180" } })))
)lua");
  written(folder / "bundle.json",
          std::format(R"({{"schema_version":2,"name":"held","version":1,"purpose":"p","requires":[],"entry":"main.lua",)"
                      R"("lua_version":"5.5","engine_version":"lua-5.5-v7","effects":{{"writes":[],"never":[]}},)"
                      R"("input_contract":{{"schema_version":1,"additional_properties":false,"required":{{}}}},)"
                      R"("output_contract":{{"required":{{}}}},"authorized_principals":["local"],"pools":{{}},"options":{{}},)"
                      R"("steps":[],"gates":[],"children":[],"slots":[],"needs":[{{"capability":"process.exec","limits":)"
                      R"({{"worktree":"{}","programs":["/bin/sh"],"max_deadline_ms":170000,"max_output_bytes":1024}}}}]}})",
                      work.string()));
  auto const installed = here.cli({"bundle", "install", folder.string()});
  INFO(installed.out_ << installed.err_);
  REQUIRE(installed.code_ == 0);
  auto const digests = here.cli({"--json", "workflow", "digest", folder.string()});
  auto const at      = digests.out_.find(R"("content_sha256":")");
  INFO(digests.out_ << digests.err_);
  REQUIRE(at != std::string::npos);
  auto const digest = digests.out_.substr(at + 18, 64);
  written(root / "home/config.toml",
          std::format("[grant_folder.\"held\"]\npath = \"{}\"\nworkflow = \"held@1\"\ndigest = \"{}\"\n"
                      "[grant_program.\"held\"]\npath = \"{}\"\nworkflow = \"held@1\"\ndigest = \"{}\"\n",
                      work.string(), digest, fs::canonical("/bin/sh").string(), digest));

  auto const started = here.cli({"--json", "run", "start", "held", "--input", "{}"});
  INFO(started.out_ << started.err_);
  REQUIRE(started.code_ == 0);
  auto const id_at = started.out_.find(R"("id":")");
  REQUIRE(id_at != std::string::npos);
  auto const run = started.out_.substr(id_at + 6, 36);

  auto const wait_for = [](auto const& done, std::chrono::seconds limit) {
    auto const until = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < until) {
      if (done()) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{200});
    }
    return false;
  };
  // Ends the sleeping command, which this case started, whatever happens below.
  struct survivor {
    ::pid_t pid_{};
    survivor() = default;
    survivor(survivor const&)                    = delete;
    auto operator=(survivor const&) -> survivor& = delete;
    ~survivor() {
      if (pid_ > 1) {
        ::kill(pid_, SIGKILL);
      }
    }
  } sleeping;
  REQUIRE(wait_for([&] { return pids().size() == 1; }, std::chrono::seconds{30}));
  sleeping.pid_ = pids().front();

  auto const serving = engine::transport::served_by(here.database());
  REQUIRE(serving.has_value());
  REQUIRE(*serving > 1);
  ::kill(*serving, SIGKILL);
  REQUIRE(here.wait_retired());
  REQUIRE(here.cli({"actor", "list"}).code_ == 0);

  // The lost attempt's lease ends and the step is tried again; give it time to start beside the survivor if it would.
  auto history = std::string{};
  auto const again = wait_for(
      [&] {
        history = here.cli({"run", "history", run}).out_;
        auto count = std::size_t{0};
        for (auto found = history.find("activity_started"); found != std::string::npos;
             found      = history.find("activity_started", found + 1)) {
          ++count;
        }
        return count >= 2 || pids().size() > 1;
      },
      std::chrono::seconds{90});
  INFO(history);
  REQUIRE(again);
  std::this_thread::sleep_for(std::chrono::seconds{3});
  CHECK(pids().size() == 1);
  CHECK(::kill(sleeping.pid_, 0) == 0);

  ::kill(sleeping.pid_, SIGKILL);
  sleeping.pid_ = 0;
  auto shown    = std::string{};
  auto const done = wait_for(
      [&] {
        shown = here.cli({"--json", "run", "show", run}).out_;
        return shown.contains(R"("status":"completed")") || shown.contains(R"("status":"failed")");
      },
      std::chrono::seconds{60});
  INFO(shown);
  REQUIRE(done);
  CHECK(shown.contains(R"("status":"completed")"));
  CHECK(pids().size() == 2);
}
