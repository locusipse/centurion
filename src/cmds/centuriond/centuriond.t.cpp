// The `centuriond` binary (ADR-0100): started by hand with only `--database` and a cooldown it serves and retires; started on
// demand by a client with Centurion's defaults, as `centurion --daemon auto` starts it, it is joined as compatible.
#include <catch2/catch_test_macros.hpp>

#include <spawn.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

import std;
import centurion.daemon;
import centurion.engine.client;
import centurion.engine.transport;
import centurion.engine.wire;

namespace {

namespace daemon = centurion::daemon;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;

/// A short directory for a database, so its socket path fits.
class space {
  fs::path _root;

public:
  space() {
    auto pattern = std::string{"/tmp/cdb-XXXXXX"};
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
  }
  space(space const&)                    = delete;
  auto operator=(space const&) -> space& = delete;
  ~space() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }
  [[nodiscard]] auto database() const -> fs::path {
    return _root / "c.db";
  }
  [[nodiscard]] auto store_file() const -> fs::path {
    return _root / "c-store.db";
  }
};

auto served(engine::wire::welcome const& welcome, std::string_view op) -> bool {
  return std::ranges::contains(welcome.ops_, op);
}

/// The contracts digest a `centurion` client compares with its daemon's (engine ADR-0026).
auto own_contracts(fs::path const& database) -> std::string {
  auto composed = daemon::compose(database);
  REQUIRE(composed.has_value());
  auto names = std::vector<std::string>{};
  for (auto const& contract : composed->extensions_->authorized_contracts()) {
    names.push_back(contract.qualified_name_);
  }
  return engine::transport::contracts_digest(names);
}

/// Waits until no daemon serves @p database.
auto wait_retired(fs::path const& database) -> bool {
  for (auto tries = 0; tries < 500; ++tries) {
    if (!engine::transport::served_by(database)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
  }
  return false;
}

} // namespace

TEST_CASE("centuriond with only a database and a cooldown serves, then retires when idle", "[centuriond]") {
  space const here;
  auto        words = std::vector<std::string>{CENTURIOND_BIN, "--database", here.database().string(), "--idle-exit", "500ms"};
  auto        argv  = std::vector<char*>{};
  for (auto& word : words) {
    argv.push_back(word.data());
  }
  argv.push_back(nullptr);
  auto child = ::pid_t{};
  REQUIRE(::posix_spawn(&child, CENTURIOND_BIN, nullptr, nullptr, argv.data(), environ) == 0);

  auto joined = std::expected<engine::client::connection, engine::client::error>{
      std::unexpected(engine::client::error{engine::client::error_code::connect, "not yet"})};
  for (auto tries = 0; tries < 500 && !joined; ++tries) {
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    joined = engine::client::connection::open(engine::client::daemon_socket(here.database()), {.scope_ = "local"});
  }
  REQUIRE(joined.has_value());
  CHECK(joined->welcome().server_ == daemon::server_name());
  CHECK(joined->welcome().contracts_ == own_contracts(here.database()));
  CHECK_FALSE(served(joined->welcome(), "interaction.answer"));
  CHECK_FALSE(served(joined->welcome(), "run.signal"));
  CHECK(fs::exists(here.store_file()));
  auto status = joined->call("daemon.status");
  REQUIRE(status.has_value());
  CHECK(status->contains(R"("mode":"on_demand")"));
  joined = std::unexpected(engine::client::error{engine::client::error_code::closed, "done"});

  auto exit_status = 0;
  REQUIRE(::waitpid(child, &exit_status, 0) == child);
  CHECK(WIFEXITED(exit_status));
  CHECK(WEXITSTATUS(exit_status) == 0);
  CHECK_FALSE(engine::transport::served_by(here.database()).has_value());
  CHECK_FALSE(fs::exists(engine::client::daemon_socket(here.database())));
}

TEST_CASE("a client with Centurion's defaults starts centuriond on demand and joins it", "[centuriond]") {
  space const here;
  auto const  defaults = daemon::global_defaults();
  auto        joined   = engine::client::start_or_join({.database_  = here.database(),
                                                        .command_   = {CENTURIOND_BIN},
                                                        .idle_exit_ = std::chrono::milliseconds{300},
                                                        .server_    = defaults.server_,
                                                        .contracts_ = own_contracts(here.database()),
                                                        .connect_   = {.scope_ = "local"}});
  INFO((joined ? std::string{} : std::string{joined.error().message()}));
  REQUIRE(joined.has_value());
  CHECK(served(joined->welcome(), "run.start_bundle"));
  CHECK_FALSE(served(joined->welcome(), "interaction.answer"));
  CHECK_FALSE(served(joined->welcome(), "run.signal"));
  joined = std::unexpected(engine::client::error{engine::client::error_code::closed, "done"});
  CHECK(wait_retired(here.database()));
}
