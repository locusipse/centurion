// The `centurion` CLI's `--daemon` default is `auto` (ADR-0100 section 4, ADR-0102 section 6): a command that acts goes through
// the `centuriond` that serves the database, or one it starts on demand, and `--daemon never` or `--local` acts in this
// process, refused while a daemon serves. These cases run the built `centuriond` as the daemon a command starts.
#include <catch2/catch_test_macros.hpp>

#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.daemon;
import centurion.engine.commands;
import centurion.engine.transport;
import centurion.store;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace store  = centurion::store;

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
  /// migrates the store before it takes the lock); that one can take the lock only after the first stops.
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

} // namespace

TEST_CASE("the CLI's --daemon default is auto; everything else is centuriond's", "[centurion][daemon-mode]") {
  CHECK(app::defaults.daemon_mode_ == engine::commands::daemon_mode::automatic);
  auto const joined = app::cli_defaults(engine::commands::daemon_mode::join);
  CHECK(joined.daemon_mode_ == engine::commands::daemon_mode::join);
  auto const shared = centurion::daemon::global_defaults();
  CHECK(joined.database_variable_ == shared.database_variable_);
  CHECK(joined.database_file_ == shared.database_file_);
  CHECK(joined.principal_ == shared.principal_);
  CHECK(joined.daemon_command_ == shared.daemon_command_);
  CHECK(joined.daemon_idle_exit_ == shared.daemon_idle_exit_);
  CHECK(joined.server_ == shared.server_);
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
