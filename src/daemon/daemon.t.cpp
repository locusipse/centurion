// `centuriond`'s composition (ADR-0100): its defaults, its command line, and `serve` in this process: it migrates the store
// before it takes the lock, refuses a store it may not use before it serves, withholds the direct answer and signal, retires
// when idle, and `serve status` and `serve stop` reach it.
#include <catch2/catch_test_macros.hpp>

#include <sqlite3.h>
#include <stdlib.h>
#include <unistd.h>

import std;
import centurion.daemon;
import centurion.engine.cli;
import centurion.engine.client;
import centurion.engine.commands;
import centurion.engine.store.sqlite;
import centurion.engine.transport;
import centurion.engine.wire;
import centurion.store;

namespace {

namespace daemon = centurion::daemon;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace sqlite = centurion::engine::store::sqlite;
namespace store  = centurion::store;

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

/// A short directory for a database, so its socket path fits, with the store beside it.
class space {
  fs::path    _root;
  environment _no_store{"CENTURION_STORE", std::nullopt};

public:
  space() {
    auto pattern = std::string{"/tmp/cdd-XXXXXX"};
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

auto versions_applied(fs::path const& file) -> std::int64_t {
  auto opened = store::database::open(sqlite::options{.path_ = file});
  REQUIRE(opened.has_value());
  auto query = sqlite::statement{};
  REQUIRE(query.prepare(opened->native_handle(), "select count(*) from _centurion_migrations").has_value());
  REQUIRE(sqlite3_step(query.get()) == SQLITE_ROW);
  return sqlite3_column_int64(query.get(), 0);
}

auto all_migrations() -> std::int64_t {
  auto versions = std::set<std::string>{};
  for (auto const& entry : store::migration_files()) {
    versions.insert(std::string{entry.name_.substr(0, 4)});
  }
  return static_cast<std::int64_t>(versions.size());
}

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

/// Runs `centuriond` with @p words over @p database, in this process.
auto run_daemon(fs::path const& database, std::vector<std::string> words) -> outcome {
  auto composed = daemon::compose(database);
  REQUIRE(composed.has_value());
  auto application = daemon::make_application(composed->options_);
  REQUIRE(application.has_value());
  words.insert(words.begin(), {"centuriond", "--database", database.string()});
  auto pointers = std::vector<char const*>{};
  for (auto const& word : words) {
    pointers.push_back(word.c_str());
  }
  auto out  = std::ostringstream{};
  auto err  = std::ostringstream{};
  auto code = application->run(pointers, out, err);
  return {code, out.str(), err.str()};
}

/// Joins the daemon serving @p database, waiting for it to listen.
auto join(fs::path const& database) -> engine::client::connection {
  for (auto tries = 0; tries < 500; ++tries) {
    auto joined = engine::client::connection::open(engine::client::daemon_socket(database), {.scope_ = "local"});
    if (joined) {
      return std::move(*joined);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
  }
  FAIL("no daemon answered on " << engine::client::daemon_socket(database));
  std::unreachable();
}

auto served(engine::wire::welcome const& welcome, std::string_view op) -> bool {
  return std::ranges::contains(welcome.ops_, op);
}

auto words(std::initializer_list<char const*> list) -> std::vector<std::string> {
  auto const pointers = std::vector<char const*>{list};
  return daemon::serve_arguments(pointers);
}

} // namespace

TEST_CASE("centurion and centuriond share defaults that start centuriond on demand", "[daemon]") {
  SECTION("by default the daemon is centuriond, looked up beside the binary") {
    environment const unset{std::string{daemon::program_variable}, std::nullopt};
    auto const        defaults = daemon::global_defaults();
    CHECK(defaults.daemon_command_ == std::vector<std::string>{"centuriond"});
    CHECK(defaults.daemon_idle_exit_ == std::chrono::minutes{5});
    CHECK(defaults.server_ == daemon::server_name());
    CHECK(defaults.database_variable_ == "CENTURION_DATABASE");
    CHECK(defaults.database_file_ == "centurion.db");
    CHECK(defaults.principal_ == "local");
  }
  SECTION("$CENTURIOND names another") {
    environment const named{std::string{daemon::program_variable}, "/opt/centurion/bin/centuriond"};
    CHECK(daemon::global_defaults().daemon_command_ == std::vector<std::string>{"/opt/centurion/bin/centuriond"});
  }
  CHECK(daemon::server_name() == std::format("centurion {}", CENTURION_VERSION));
}

TEST_CASE("centuriond's server options withhold the direct actions", "[daemon]") {
  auto const options = daemon::serve_options("/tmp/c.db");
  CHECK_FALSE(options.direct_actions_);
  CHECK(options.server_ == daemon::server_name());
  CHECK(options.operations_.size() == daemon::operations("/tmp/c.db").size());
  CHECK_FALSE(options.idle_exit_.has_value());
}

TEST_CASE("centuriond serves when its command line names no command", "[daemon][cli]") {
  using list = std::vector<std::string>;
  CHECK(words({"centuriond"}) == list{"centuriond", "serve"});
  CHECK(words({"centuriond", "--database", "x.db", "--idle-exit", "300000ms"}) ==
        list{"centuriond", "--database", "x.db", "serve", "--idle-exit", "300000ms"});
  CHECK(words({"centuriond", "--database=x.db", "--json", "--principal", "serve"}) ==
        list{"centuriond", "--database=x.db", "--json", "--principal", "serve", "serve"});
  CHECK(words({"centuriond", "--daemon", "never", "--daemon-wait", "1s"}) ==
        list{"centuriond", "--daemon", "never", "--daemon-wait", "1s", "serve"});
  CHECK(words({"centuriond", "--database", "x.db", "serve", "status"}) ==
        list{"centuriond", "--database", "x.db", "serve", "status"});
  CHECK(words({"centuriond", "serve", "--idle-exit", "5m"}) == list{"centuriond", "serve", "--idle-exit", "5m"});
}

TEST_CASE("serve migrates the store, withholds the direct actions, answers status and stops", "[daemon][store]") {
  space const here;
  auto        served_out = outcome{};
  auto        serving    = std::jthread([&] { served_out = run_daemon(here.database(), {"serve"}); });
  {
    auto connection = join(here.database());
    auto welcome    = connection.welcome();
    CHECK(welcome.server_ == daemon::server_name());
    CHECK(served(welcome, "run.start_bundle"));
    CHECK(served(welcome, "interaction.list"));
    CHECK(served(welcome, "daemon.status"));
    CHECK_FALSE(served(welcome, "interaction.answer"));
    CHECK_FALSE(served(welcome, "run.signal"));
    // Centurion's write operations are how an answer or a signal reaches a run (ADR-0102).
    CHECK(served(welcome, daemon::gate_answer_operation));
    CHECK(served(welcome, daemon::steer_operation));
    // The workspace reads (ADR-0103), owner-checked: a run the caller cannot see is not found.
    CHECK(served(welcome, daemon::workspace_tree_operation));
    CHECK(served(welcome, daemon::workspace_file_operation));
    auto tree = connection.call(daemon::workspace_tree_operation, R"({"run_id":"0b6c1c62-4f8e-4f43-9d8e-2d1a8b3f0a11"})");
    REQUIRE_FALSE(tree.has_value());
    CHECK(tree.error().code() == engine::client::error_code::not_found);
    // Withheld from the owner's scope too: it answers unsupported (engine ADR-0099).
    auto answered = connection.call("interaction.answer", R"({"interaction_id":"x","answer":true,"request_key":"k"})");
    REQUIRE_FALSE(answered.has_value());
    CHECK(answered.error().code() == engine::client::error_code::unsupported);
    // And from every other scope, with no privileged name: `default`, and `centuriond` itself (acceptance check A5).
    for (auto const* scope : {"default", "centuriond"}) {
      auto raw = engine::client::connection::open(engine::client::daemon_socket(here.database()), {.scope_ = scope});
      REQUIRE(raw.has_value());
      auto direct = raw->call("interaction.answer", R"({"interaction_id":"x","answer":true,"request_key":"k"})");
      REQUIRE_FALSE(direct.has_value());
      CHECK(direct.error().code() == engine::client::error_code::unsupported);
      auto signalled = raw->call("run.signal", R"({"run_id":"r","name":"centurion.steer","request_key":"k"})");
      REQUIRE_FALSE(signalled.has_value());
      CHECK(signalled.error().code() == engine::client::error_code::unsupported);
      // Centurion's operation refuses a principal that maps to no actor before it reads anything.
      auto steered = raw->call(daemon::steer_operation, R"({"run_id":"r","note":"hi","request_key":"k"})");
      REQUIRE_FALSE(steered.has_value());
      CHECK(steered.error().code() == engine::client::error_code::not_found);
    }
  }
  // The store was migrated before the daemon served.
  CHECK(versions_applied(here.store_file()) == all_migrations());

  auto const status = run_daemon(here.database(), {"--json", "serve", "status"});
  INFO(status.out_ << status.err_);
  CHECK(status.code_ == 0);
  CHECK(status.out_.contains(R"("served":true)"));
  CHECK(status.out_.contains(R"("mode":"long_running")"));
  CHECK(status.out_.contains(daemon::server_name()));

  auto const stopped = run_daemon(here.database(), {"serve", "stop", "--timeout", "20"});
  INFO(stopped.out_ << stopped.err_);
  CHECK(stopped.code_ == 0);
  serving.join();
  INFO(served_out.err_);
  CHECK(served_out.code_ == 0);
  CHECK(served_out.err_.contains("stopping: daemon.stop"));
  CHECK_FALSE(engine::transport::served_by(here.database()).has_value());
  CHECK_FALSE(fs::exists(engine::client::daemon_socket(here.database())));
}

TEST_CASE("serve on demand retires when idle, and a second start migrates nothing", "[daemon][store]") {
  space const here;
  for (auto round = 0; round < 2; ++round) {
    auto const retired = run_daemon(here.database(), {"serve", "--idle-exit", "200ms"});
    INFO(retired.err_);
    CHECK(retired.code_ == 0);
    CHECK(retired.err_.contains("retiring: idle"));
    CHECK(versions_applied(here.store_file()) == all_migrations());
    CHECK_FALSE(engine::transport::served_by(here.database()).has_value());
    CHECK_FALSE(fs::exists(engine::client::daemon_socket(here.database())));
  }
}

TEST_CASE("serve migrates the store before it takes the lock", "[daemon][store]") {
  space const here;
  auto        lock = engine::transport::daemon_lock::acquire(here.database());
  REQUIRE(lock.has_value());
  auto const refused = run_daemon(here.database(), {"serve", "--idle-exit", "0"});
  INFO(refused.err_);
  CHECK(refused.code_ == 1);
  CHECK(refused.err_.contains("conflict"));
  // Another process holds the lock, yet the store is current: the migration came first.
  CHECK(versions_applied(here.store_file()) == all_migrations());
}

TEST_CASE("serve refuses a store of another engine database before it serves", "[daemon][store]") {
  space const here;
  {
    auto other = store::open_writer(here.store_file(), "/somewhere/else/c.db");
    REQUIRE(other.has_value());
  }
  auto const refused = run_daemon(here.database(), {"serve", "--idle-exit", "0"});
  INFO(refused.err_);
  CHECK(refused.code_ == 2);
  CHECK(refused.err_.contains("belongs to the engine database"));
  CHECK_FALSE(engine::transport::served_by(here.database()).has_value());
  CHECK_FALSE(fs::exists(engine::client::daemon_socket(here.database())));
}

TEST_CASE("serve refuses a bad cooldown before it touches the store", "[daemon][cli]") {
  space const here;
  auto const  refused = run_daemon(here.database(), {"serve", "--idle-exit", "soon"});
  CHECK(refused.code_ == 2);
  CHECK(refused.err_.contains("--idle-exit"));
  CHECK_FALSE(fs::exists(here.store_file()));
}

// ---------------------------------------------------------------------------
// Actors and action grants (ADR-0101)

namespace {

/// Joins the daemon serving @p database as @p scope.
auto join_as(fs::path const& database, std::string scope) -> engine::client::connection {
  for (auto tries = 0; tries < 500; ++tries) {
    auto joined = engine::client::connection::open(engine::client::daemon_socket(database), {.scope_ = scope});
    if (joined) {
      return std::move(*joined);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
  }
  FAIL("no daemon answered on " << engine::client::daemon_socket(database));
  std::unreachable();
}

/// Serves @p database until the end of the scope, then stops the daemon.
class serving {
  fs::path     _database;
  outcome      _out;
  std::jthread _thread;

public:
  explicit serving(fs::path database)
      : _database(std::move(database)), _thread([this] { _out = run_daemon(_database, {"serve"}); }) {
    static_cast<void>(join(_database));
  }
  serving(serving const&)                    = delete;
  auto operator=(serving const&) -> serving& = delete;
  ~serving() {
    static_cast<void>(run_daemon(_database, {"serve", "stop", "--timeout", "20"}));
  }
};

} // namespace

TEST_CASE("centuriond serves the actor operations: reads on the read pool, changes only from a manager", "[daemon][actors]") {
  space const   here;
  serving const daemon_up{here.database()};
  auto          owner   = join_as(here.database(), "local");
  auto const    welcome = owner.welcome();
  for (auto const op : {"centurion.actor.grants", "centurion.actor.list", "centurion.actor.add", "centurion.actor.grant",
                        "centurion.actor.revoke"}) {
    CHECK(served(welcome, op));
  }

  SECTION("the principal local is the owner, with every grant") {
    auto mine = owner.call("centurion.actor.grants");
    REQUIRE(mine.has_value());
    CHECK(mine->contains(R"("name":"owner")"));
    CHECK(mine->contains(R"("grants":["comment","ready","begin","gate.answer","steer","manage"])"));
    auto listed = owner.call("centurion.actor.list");
    REQUIRE(listed.has_value());
    CHECK(listed->contains(R"("name":"centurion-delivery-conductor")"));
  }
  SECTION("a principal with no actor is refused every operation") {
    auto stranger = join_as(here.database(), "stranger");
    for (auto const op : {"centurion.actor.grants", "centurion.actor.list"}) {
      auto refused = stranger.call(op);
      REQUIRE_FALSE(refused.has_value());
      CHECK(refused.error().code() == engine::client::error_code::not_found);
    }
    auto added =
        stranger.call("centurion.actor.add", R"({"kind":"person","name":"stranger","principal":"stranger","request_key":"k1"})");
    REQUIRE_FALSE(added.has_value());
    CHECK(added.error().code() == engine::client::error_code::not_found);
  }
  SECTION("a person without manage cannot grant itself begin") {
    auto added = owner.call("centurion.actor.add", R"({"kind":"person","name":"alice","principal":"alice","request_key":"k1"})");
    REQUIRE(added.has_value());
    CHECK(added->contains(R"("added":true)"));
    auto granted = owner.call("centurion.actor.grant", R"({"name":"alice","actions":["comment","ready"],"request_key":"k2"})");
    REQUIRE(granted.has_value());
    CHECK(granted->contains(R"("granted":["comment","ready"])"));

    auto alice = join_as(here.database(), "alice");
    auto mine  = alice.call("centurion.actor.grants");
    REQUIRE(mine.has_value());
    CHECK(mine->contains(R"("grants":["comment","ready"])"));
    auto refused = alice.call("centurion.actor.grant", R"({"name":"alice","actions":["begin"],"request_key":"k3"})");
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == engine::client::error_code::invalid);
    CHECK(std::string{refused.error().message()}.contains("not_granted"));
    auto still = alice.call("centurion.actor.grants");
    REQUIRE(still.has_value());
    CHECK_FALSE(still->contains("begin"));
  }
  SECTION("granting a workflow begin is one change by a person") {
    auto added =
        owner.call("centurion.actor.add", R"({"kind":"workflow","name":"reviewer","bundle":"spec-reviewer","request_key":"k1"})");
    REQUIRE(added.has_value());
    auto granted = owner.call("centurion.actor.grant",
                              R"({"name":"reviewer","kind":"workflow","actions":["comment","begin"],"request_key":"k2"})");
    REQUIRE(granted.has_value());
    CHECK(granted->contains(R"("kind":"workflow")"));
    CHECK(granted->contains(R"("grants":["comment","begin"])"));
    auto revoked = owner.call("centurion.actor.revoke", R"({"name":"reviewer","actions":["begin"],"request_key":"k3"})");
    REQUIRE(revoked.has_value());
    CHECK(revoked->contains(R"("revoked":["begin"])"));
  }
  SECTION("args are closed, and a change needs its request key") {
    auto unknown = owner.call("centurion.actor.list", R"({"all":true})");
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().code() == engine::client::error_code::invalid);
    auto keyless = owner.call("centurion.actor.add", R"({"kind":"person","name":"bob","principal":"bob"})");
    REQUIRE_FALSE(keyless.has_value());
    CHECK(keyless.error().code() == engine::client::error_code::invalid);
  }
}
