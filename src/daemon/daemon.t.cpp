// `centuriond`'s composition: its defaults, its command line, and `serve` in this process: it takes the start lock
// first, migrates the store before it takes the daemon lock, refuses a store it may not use before it serves, withholds the
// direct answer and signal, retires when idle, and `serve status` and `serve stop` reach it. And the workspace watch over
// the socket, which keeps an on-demand daemon up while it is open.
#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <poll.h>
#include <sqlite3.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

import std;
import centurion.daemon;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.client;
import centurion.engine.commands;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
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

/// A home directory for one case: `CENTURION_HOME` names it, with no `CENTURION_DATABASE` or `CENTURION_STORE`, so nothing
/// a test does reaches the real home.
class test_home {
  fs::path    _root;
  environment _home;
  environment _no_database{"CENTURION_DATABASE", std::nullopt};
  environment _no_store{"CENTURION_STORE", std::nullopt};

  static auto make() -> fs::path {
    auto pattern = std::string{"/tmp/cdh-XXXXXX"};
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    return fs::canonical(pattern);
  }

public:
  test_home() : _root(make()), _home("CENTURION_HOME", _root.string()) {
  }
  test_home(test_home const&)                    = delete;
  auto operator=(test_home const&) -> test_home& = delete;
  ~test_home() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }
  [[nodiscard]] auto path() const -> fs::path const& {
    return _root;
  }
  /// Writes the home's `config.toml`.
  void write_config(std::string_view text) const {
    auto out = std::ofstream{_root / "config.toml"};
    out << text;
  }
};

auto choose(std::vector<std::string> words) -> daemon::database_choice {
  words.insert(words.begin(), "centurion");
  auto pointers = std::vector<char const*>{};
  for (auto const& word : words) {
    pointers.push_back(word.c_str());
  }
  return daemon::choose_database(pointers);
}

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

/// Stops the daemon serving a database when a test leaves before it did: a failed REQUIRE would otherwise join the
/// serving thread for good, and a test that fails must end, not hang.
class stop_on_exit {
  fs::path _database;
  bool     _armed = true;

public:
  explicit stop_on_exit(fs::path database) : _database{std::move(database)} {
  }
  stop_on_exit(stop_on_exit const&)                    = delete;
  auto operator=(stop_on_exit const&) -> stop_on_exit& = delete;
  /// The test stopped the daemon itself.
  void disarm() {
    _armed = false;
  }
  ~stop_on_exit() {
    if (!_armed) {
      return;
    }
    try {
      static_cast<void>(run_daemon(_database, {"serve", "stop", "--timeout", "20"}));
    } catch (...) { // NOLINT(bugprone-empty-catch): nothing more can be done for a daemon that did not stop.
    }
  }
};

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

// Works until it is stopped the first time, and finishes at once after that.
class slow_first final : public engine::extension::activity_handler {
  std::shared_ptr<std::atomic_int> _attempts;

public:
  explicit slow_first(std::shared_ptr<std::atomic_int> attempts) : _attempts(std::move(attempts)) {
  }
  auto execute(engine::async::task_scope& /*owned_work*/, engine::activity::activity_context context)
      -> engine::async::task<engine::activity::execution_result> override {
    if (_attempts->fetch_add(1) == 0) {
      co_await engine::async::sleep_for(std::chrono::minutes{5}, context.cancellation_);
    }
    co_return engine::activity::execution_result{.status_        = engine::activity::execution_status::succeeded,
                                                 .result_json_   = "{}",
                                                 .error_class_   = {},
                                                 .error_message_ = {},
                                                 .error_json_    = {},
                                                 .retry_after_   = std::nullopt};
  }
};

/// `centuriond serve` on a thread over options a test has changed, with what it printed and whether it has ended.
class served_here {
  outcome          _out;
  std::atomic_bool _ended{};
  std::jthread     _thread;
  stop_on_exit     _leaving; // after the thread, so it stops the daemon before the thread is joined

public:
  served_here(fs::path const& database, daemon::composition& composed)
      : _thread{[this, database, &composed] {
          auto application = daemon::make_application(composed.options_);
          if (application) {
            auto const name     = database.string();
            auto const pointers = std::array{"centuriond", "--database", name.c_str(), "serve"};
            auto       out      = std::ostringstream{};
            auto       err      = std::ostringstream{};
            auto const code     = application->run(pointers, out, err);
            _out                = {code, out.str(), err.str()};
          }
          _ended.store(true);
        }},
        _leaving{database} {
  }
  [[nodiscard]] auto ended() const -> bool {
    return _ended.load();
  }
  /// What it printed. Only after it ended.
  auto finished() -> outcome const& {
    _leaving.disarm();
    _thread.join();
    return _out;
  }
};

auto within(std::chrono::seconds limit, auto const& condition) -> bool {
  auto const deadline = std::chrono::steady_clock::now() + limit;
  while (!condition()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
  }
  return true;
}

/// Runs @p sql on a connection of its own, as another process would, and returns the first column of the first row.
auto other_process(fs::path const& database, std::string const& sql) -> std::string {
  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open(database.c_str(), &connection) == SQLITE_OK);
  sqlite3_busy_timeout(connection, 5000);
  auto       found = std::string{};
  auto const take  = [](void* out, int, char** values, char**) -> int {
    *static_cast<std::string*>(out) = values[0] != nullptr ? values[0] : "";
    return 0;
  };
  CHECK(sqlite3_exec(connection, sql.c_str(), take, &found, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return found;
}

} // namespace

TEST_CASE("centurion and centuriond share defaults that start centuriond on demand", "[daemon]") {
  SECTION("by default the daemon is centuriond, looked up beside the binary") {
    environment const unset{std::string{daemon::program_variable}, std::nullopt};
    auto const        home     = test_home{};
    auto const        defaults = daemon::global_defaults();
    CHECK(defaults.daemon_command_ == std::vector<std::string>{"centuriond"});
    CHECK(defaults.daemon_idle_exit_ == std::chrono::minutes{5});
    CHECK(defaults.server_ == daemon::server_name());
    CHECK(defaults.database_variable_ == "CENTURION_DATABASE");
    CHECK(defaults.database_file_ == (home.path() / "data" / "centurion.db").string());
    CHECK(daemon::command_defaults.principal_.view() == "local");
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
  auto        leaving    = stop_on_exit{here.database()};
  {
    auto connection = join(here.database());
    auto welcome    = connection.welcome();
    CHECK(welcome.server_ == daemon::server_name());
    CHECK(served(welcome, "run.start_bundle"));
    CHECK(served(welcome, "interaction.list"));
    CHECK(served(welcome, "daemon.status"));
    CHECK_FALSE(served(welcome, "interaction.answer"));
    CHECK_FALSE(served(welcome, "run.signal"));
    // Centurion's write operations are how an answer or a signal reaches a run.
    CHECK(served(welcome, daemon::gate_answer_operation));
    CHECK(served(welcome, daemon::steer_operation));
    // The workspace reads, owner-checked: a run the caller cannot see is not found.
    CHECK(served(welcome, daemon::workspace_tree_operation));
    CHECK(served(welcome, daemon::workspace_file_operation));
    auto tree = connection.call(daemon::workspace_tree_operation, R"({"run_id":"0b6c1c62-4f8e-4f43-9d8e-2d1a8b3f0a11"})");
    REQUIRE_FALSE(tree.has_value());
    CHECK(tree.error().code() == engine::client::error_code::not_found);
    // Withheld from the owner's scope too: it answers unsupported.
    auto answered = connection.call("interaction.answer", R"({"interaction_id":"x","answer":true,"request_key":"k"})");
    REQUIRE_FALSE(answered.has_value());
    CHECK(answered.error().code() == engine::client::error_code::unsupported);
    // And from every other scope, with no privileged name: `default`, and `centuriond` itself.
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
  leaving.disarm();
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

TEST_CASE("serve exits at once while another centuriond holds the start lock, before it touches the store", "[daemon][store]") {
  space const here;
  // What a centuriond that is still starting holds: the start lock, before the store migration and the daemon lock.
  auto const lock_file  = fs::path{here.database().string() + ".centuriond.lock"};
  auto const descriptor = ::open(lock_file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  REQUIRE(descriptor >= 0);
  REQUIRE(::flock(descriptor, LOCK_EX | LOCK_NB) == 0);
  auto const refused = run_daemon(here.database(), {"serve", "--idle-exit", "0"});
  ::close(descriptor);
  INFO(refused.err_);
  CHECK(refused.code_ == 1);
  CHECK(refused.err_.contains("conflict: another centuriond is starting or serving"));
  CHECK_FALSE(fs::exists(here.store_file()));
  CHECK_FALSE(engine::transport::served_by(here.database()).has_value());

  // Released, as it is when that centuriond exits, the next start serves.
  auto const served = run_daemon(here.database(), {"serve", "--idle-exit", "0"});
  INFO(served.err_);
  CHECK(served.code_ == 0);
  CHECK(served.err_.contains("retiring: idle"));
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
// Actors and action grants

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
    CHECK(mine->contains(R"("grants":["comment","ready","begin","gate.answer","steer","manage","publish","question.answer"])"));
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

namespace {

/// A raw protocol client for a stream, which `engine::client::connection` does not open: frames in, messages out.
class raw_client {
  int                        _descriptor{-1};
  engine::wire::frame_reader _reader{};

public:
  explicit raw_client(fs::path const& socket) {
    _descriptor = ::socket(AF_UNIX, SOCK_STREAM, 0);
    REQUIRE(_descriptor >= 0);
    auto address       = ::sockaddr_un{};
    address.sun_family = AF_UNIX;
    std::ranges::copy(socket.string(), address.sun_path);
    REQUIRE(::connect(_descriptor, reinterpret_cast<::sockaddr const*>(&address), sizeof address) == 0);
  }
  raw_client(raw_client const&)                    = delete;
  auto operator=(raw_client const&) -> raw_client& = delete;
  ~raw_client() {
    ::close(_descriptor);
  }

  auto send(engine::wire::client_message const& message) -> void {
    auto body = engine::wire::encode(message);
    REQUIRE(body.has_value());
    auto frame = engine::wire::encode_frame(*body);
    REQUIRE(frame.has_value());
    REQUIRE(::send(_descriptor, frame->data(), frame->size(), 0) == static_cast<::ssize_t>(frame->size()));
  }

  /// The next message, or none when nothing came within @p wait.
  auto next(std::chrono::milliseconds wait) -> std::optional<engine::wire::server_message> {
    auto const deadline = std::chrono::steady_clock::now() + wait;
    while (true) {
      auto body = _reader.next();
      REQUIRE(body.has_value());
      if (*body) {
        auto message = engine::wire::parse_server_message(**body);
        REQUIRE(message.has_value());
        return std::move(*message);
      }
      auto const left =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
      if (left <= 0) {
        return std::nullopt;
      }
      auto ready = ::pollfd{.fd = _descriptor, .events = POLLIN, .revents = 0};
      if (::poll(&ready, 1, static_cast<int>(left)) <= 0) {
        return std::nullopt;
      }
      auto       buffer = std::array<char, 4096>{};
      auto const read   = ::read(_descriptor, buffer.data(), buffer.size());
      if (read <= 0) {
        return std::nullopt;
      }
      _reader.feed(std::string_view{buffer.data(), static_cast<std::size_t>(read)});
    }
  }
};

auto shell_ok(std::string const& command) -> void {
  REQUIRE(std::system((command + " >/dev/null 2>&1").c_str()) == 0);
}

/// A git repository at @p where with one committed file, `keep.txt`.
auto make_repository(fs::path const& where) -> fs::path {
  fs::create_directories(where);
  shell_ok(std::format("cd '{}' && git init -q -b main && printf 'kept\\n' > keep.txt && git add -A && git -c user.name=t "
                       "-c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m base",
                       where.string()));
  return where;
}

/// A worktree of @p repository at @p where, as the agent activity makes one.
auto add_worktree(fs::path const& repository, fs::path const& where) -> void {
  fs::create_directories(where.parent_path());
  shell_ok(std::format("git -C '{}' worktree add -q --detach '{}' HEAD", repository.string(), where.string()));
}

/// A script that ends at once, holding the grant to read @p repository's worktrees: the root's granted repository is where
/// the workspace reads find a worktree.
auto watched_script(fs::path const& repository) -> std::string {
  return std::format(R"js({{"name":"w","source":"return workflow.complete(workflow.input())","engine_version":"lua-5.5-v9",)js"
                     R"js("request_key":"w1","grants":[{{"capability":"workspace.changes","limits":{{"repository":"{}"}}}}]}})js",
                     repository.string());
}

auto text_field(std::string_view json_text, std::string_view pointer) -> std::string {
  auto document = engine::json::document::parse(json_text);
  REQUIRE(document.has_value());
  auto found = document->at_pointer(pointer);
  REQUIRE(found.has_value());
  return found->get<std::string>().value_or("");
}

} // namespace

TEST_CASE(
    "centuriond streams a run's workspace: the tree, a file added within an interval and a listing, and shutdown when it stops",
    "[daemon][watch]") {
  using namespace std::chrono_literals;
  space const       here;
  auto const        worktrees  = here.database().parent_path() / "worktrees";
  auto const        repository = make_repository(here.database().parent_path() / "repository");
  environment const roots{"CENTURION_WORKTREES", worktrees.string()};
  auto              served_out = outcome{};
  auto              serving    = std::jthread([&] { served_out = run_daemon(here.database(), {"serve"}); });
  auto              leaving    = stop_on_exit{here.database()};
  auto              owner      = join(here.database());
  CHECK(served(owner.welcome(), daemon::workspace_watch_operation));

  // A run `local` owns, and its worktree: a git repository with one file.
  auto started = owner.call("run.start_script", watched_script(repository));
  INFO((started ? *started : std::string{started.error().message()}));
  REQUIRE(started.has_value());
  auto const run      = text_field(*started, "/run/id");
  auto const worktree = worktrees / run;
  add_worktree(repository, worktree);

  raw_client watcher{engine::client::daemon_socket(here.database())};
  auto       watch_open = false;
  watcher.send(engine::wire::hello{.protocols_ = {1}, .client_ = "watch-test", .scope_ = "local"});
  auto welcome = watcher.next(10s);
  REQUIRE(welcome.has_value());
  REQUIRE(std::holds_alternative<engine::wire::welcome>(*welcome));

  SECTION("a run the caller cannot see is not found") {
    watcher.send(engine::wire::request{.id_        = 1,
                                       .op_        = std::string{daemon::workspace_watch_operation},
                                       .args_json_ = R"({"run_id":"0b6c1c62-4f8e-4f43-9d8e-2d1a8b3f0a11"})"});
    auto refused = watcher.next(10s);
    REQUIRE(refused.has_value());
    REQUIRE(std::holds_alternative<engine::wire::response>(*refused));
    auto const& response = std::get<engine::wire::response>(*refused);
    REQUIRE_FALSE(response.outcome_.has_value());
    CHECK(response.outcome_.error().code_ == engine::wire::status::not_found);
  }
  SECTION("the tree, a change within an interval and a listing, and shutdown on stop") {
    watcher.send(engine::wire::request{
        .id_ = 2, .op_ = std::string{daemon::workspace_watch_operation}, .args_json_ = std::format(R"({{"run_id":"{}"}})", run)});
    auto const asked = std::chrono::steady_clock::now();
    auto       first = watcher.next(30s);
    // What one listing costs on this machine now: the first answer waits for the open and one listing of the worktree.
    auto const listing = std::chrono::steady_clock::now() - asked;
    REQUIRE(first.has_value());
    REQUIRE(std::holds_alternative<engine::wire::event>(*first));
    auto const& tree = std::get<engine::wire::event>(*first).data_json_;
    CHECK(text_field(tree, "/type") == "tree");
    CHECK(text_field(tree, "/state") == "live");
    CHECK(text_field(tree, "/files/0/path") == "keep.txt");

    // Let the first listing's interval start, so the change below is found by the poller's own pace.
    std::this_thread::sleep_for(200ms);
    auto const wrote = std::chrono::steady_clock::now();
    shell_ok(std::format("printf 'new\\n' > '{}'", (worktree / "new.txt").string()));
    auto added = watcher.next(30s);
    REQUIRE(added.has_value());
    REQUIRE(std::holds_alternative<engine::wire::event>(*added));
    // The poller lists once an interval of 1 s, then the next listing takes what the first did. On an idle machine that is
    // within 2 s; on a loaded one each listing, which starts several git processes, takes longer, so the allowance
    // grows with the measured cost of a listing instead of a fixed limit that load can exceed. A poller that listed less
    // often than it should still misses it.
    auto const latency = std::chrono::steady_clock::now() - wrote;
    INFO("found after " << std::chrono::duration<double>(latency).count() << " s; a listing took "
                        << std::chrono::duration<double>(listing).count() << " s");
    CHECK(latency < 2s + 2 * listing);
    auto const& change = std::get<engine::wire::event>(*added).data_json_;
    CHECK(text_field(change, "/type") == "added");
    CHECK(text_field(change, "/path") == "new.txt");
    watch_open = true;
  }

  auto const stopped = run_daemon(here.database(), {"serve", "stop", "--timeout", "20"});
  INFO(stopped.out_ << stopped.err_);
  CHECK(stopped.code_ == 0);
  // An open watch ends with shutdown, as the daemon retires; nothing else comes before it.
  auto ended = false;
  for (auto message = watcher.next(10s); message; message = watcher.next(10s)) {
    if (std::holds_alternative<engine::wire::stream_end>(*message)) {
      ended = true;
      CHECK(std::get<engine::wire::stream_end>(*message).id_ == 2);
      CHECK(std::get<engine::wire::stream_end>(*message).reason_ == engine::wire::end_reason::shutdown);
      break;
    }
    CHECK_FALSE(std::holds_alternative<engine::wire::response>(*message));
  }
  CHECK(ended == watch_open);
  leaving.disarm();
  serving.join();
  CHECK(served_out.code_ == 0);
  CHECK(daemon::workspace_pollers() == 0);
}

TEST_CASE("an open workspace watch keeps an on-demand centuriond up past its cooldown; it retires after the watch closes",
          "[daemon][watch]") {
  using namespace std::chrono_literals;
  space const       here;
  auto const        worktrees  = here.database().parent_path() / "worktrees";
  auto const        repository = make_repository(here.database().parent_path() / "repository");
  environment const roots{"CENTURION_WORKTREES", worktrees.string()};
  auto              served_out = outcome{};
  auto              serving = std::jthread([&] { served_out = run_daemon(here.database(), {"serve", "--idle-exit", "300ms"}); });

  auto run = std::string{};
  {
    auto owner   = join(here.database());
    auto started = owner.call("run.start_script", watched_script(repository));
    INFO((started ? *started : std::string{started.error().message()}));
    REQUIRE(started.has_value());
    run = text_field(*started, "/run/id");
  }
  auto const worktree = worktrees / run;
  add_worktree(repository, worktree);

  auto watcher = std::optional<raw_client>{};
  watcher.emplace(engine::client::daemon_socket(here.database()));
  watcher->send(engine::wire::hello{.protocols_ = {1}, .client_ = "watch-test", .scope_ = "local"});
  auto welcome = watcher->next(10s);
  REQUIRE(welcome.has_value());
  REQUIRE(std::holds_alternative<engine::wire::welcome>(*welcome));
  watcher->send(engine::wire::request{
      .id_ = 1, .op_ = std::string{daemon::workspace_watch_operation}, .args_json_ = std::format(R"({{"run_id":"{}"}})", run)});
  auto first = watcher->next(10s);
  REQUIRE(first.has_value());
  REQUIRE(std::holds_alternative<engine::wire::event>(*first));
  CHECK(text_field(std::get<engine::wire::event>(*first).data_json_, "/type") == "tree");

  // Well past the cooldown, the watch is the only activity: the daemon is still up and the stream still delivers.
  std::this_thread::sleep_for(1500ms);
  CHECK(engine::transport::served_by(here.database()).has_value());
  shell_ok(std::format("printf 'new\\n' > '{}'", (worktree / "new.txt").string()));
  auto added = watcher->next(5s);
  REQUIRE(added.has_value());
  REQUIRE(std::holds_alternative<engine::wire::event>(*added));
  CHECK(text_field(std::get<engine::wire::event>(*added).data_json_, "/type") == "added");

  // Closing the watch leaves nothing to keep the daemon up: it retires after the cooldown.
  watcher.reset();
  auto retired = false;
  for (auto const deadline = std::chrono::steady_clock::now() + 10s; std::chrono::steady_clock::now() < deadline;) {
    if (!engine::transport::served_by(here.database())) {
      retired = true;
      break;
    }
    std::this_thread::sleep_for(20ms);
  }
  if (!retired) {
    static_cast<void>(run_daemon(here.database(), {"serve", "stop", "--timeout", "20"}));
  }
  CHECK(retired);
  serving.join();
  INFO(served_out.err_);
  CHECK(served_out.code_ == 0);
  CHECK(served_out.err_.contains("retiring: idle"));
  CHECK(daemon::workspace_pollers() == 0);
}

TEST_CASE("the database is the flag, else the variable, else config.toml, else the home's data directory", "[daemon][home]") {
  auto const home     = test_home{};
  auto const standard = (home.path() / "data" / "centurion.db").string();
  auto const variable = std::string{"CENTURION_DATABASE"};

  SECTION("with nothing set it is <home>/data/centurion.db, as the engine defaults resolve it") {
    auto const chosen = choose({});
    CHECK(chosen.path_ == standard);
    CHECK(chosen.source_ == daemon::database_source::standard);
    CHECK(daemon::global_defaults().database_file_ == standard);
    CHECK(daemon::resolve_database(std::vector<char const*>{"centurion"}) == standard);
  }
  SECTION("without CENTURION_HOME the home is ~/.centurion") {
    environment const no_home{"CENTURION_HOME", std::nullopt};
    environment const user{"HOME", "/home/someone"};
    CHECK(choose({}).path_ == "/home/someone/.centurion/data/centurion.db");
    environment const empty{"CENTURION_HOME", ""};
    CHECK(choose({}).path_ == "/home/someone/.centurion/data/centurion.db");
  }
  SECTION("config.toml wins over the default, relative to the home or absolute") {
    home.write_config("[daemon]\ndatabase = \"state/c.db\"\n");
    auto chosen = choose({});
    CHECK(chosen.path_ == (home.path() / "state" / "c.db").string());
    CHECK(chosen.source_ == daemon::database_source::config);
    CHECK(daemon::global_defaults().database_file_ == chosen.path_);

    home.write_config("[daemon]\ndatabase = \"/elsewhere/c.db\"\n");
    CHECK(choose({}).path_ == "/elsewhere/c.db");
  }
  SECTION("unknown tables and keys in config.toml change nothing") {
    home.write_config("[explorer]\nport = 4317\n[daemon]\nfuture = true\n");
    CHECK(choose({}).path_ == standard);
    CHECK(choose({}).source_ == daemon::database_source::standard);
  }
  SECTION("CENTURION_DATABASE wins over config.toml") {
    home.write_config("[daemon]\ndatabase = \"state/c.db\"\n");
    environment const named{variable, "/env/e.db"};
    auto const        chosen = choose({});
    CHECK(chosen.path_ == "/env/e.db");
    CHECK(chosen.source_ == daemon::database_source::environment);
    CHECK(daemon::global_defaults().database_variable_ == variable);
  }
  SECTION("an empty CENTURION_DATABASE is not set") {
    environment const named{variable, ""};
    CHECK(choose({}).path_ == standard);
  }
  SECTION("--database wins over the variable and config.toml, in both spellings") {
    home.write_config("[daemon]\ndatabase = \"state/c.db\"\n");
    environment const named{variable, "/env/e.db"};
    auto const        flag = choose({"--database", "/flag/f.db"});
    CHECK(flag.path_ == "/flag/f.db");
    CHECK(flag.source_ == daemon::database_source::flag);
    CHECK(choose({"--database=g.db"}).path_ == "g.db");
  }
}

TEST_CASE("select_database creates the directory of a default or configured database only", "[daemon][home]") {
  auto const home   = test_home{};
  auto const select = [](std::vector<std::string> words) {
    words.insert(words.begin(), "centurion");
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    return daemon::select_database(pointers);
  };

  SECTION("the default") {
    auto const chosen = select({});
    REQUIRE(chosen.has_value());
    CHECK(*chosen == (home.path() / "data" / "centurion.db").string());
    CHECK(fs::is_directory(home.path() / "data"));
    CHECK_FALSE(fs::exists(*chosen));
  }
  SECTION("config.toml's database") {
    home.write_config("[daemon]\ndatabase = \"deep/er/c.db\"\n");
    REQUIRE(select({}).has_value());
    CHECK(fs::is_directory(home.path() / "deep" / "er"));
    CHECK_FALSE(fs::exists(home.path() / "data"));
  }
  SECTION("the variable and the flag name a directory the caller owns") {
    environment const named{"CENTURION_DATABASE", (home.path() / "from-env" / "e.db").string()};
    REQUIRE(select({}).has_value());
    REQUIRE(select({"--database", (home.path() / "from-flag" / "f.db").string()}).has_value());
    CHECK_FALSE(fs::exists(home.path() / "from-env"));
    CHECK_FALSE(fs::exists(home.path() / "from-flag"));
    CHECK_FALSE(fs::exists(home.path() / "data"));
  }
}

TEST_CASE("the on-demand daemon's cooldown is [daemon] idle_exit, else five minutes", "[daemon][home]") {
  auto const home = test_home{};
  CHECK(daemon::global_defaults().daemon_idle_exit_ == std::chrono::minutes{5});
  home.write_config("[daemon]\nidle_exit = \"90s\"\n");
  CHECK(daemon::global_defaults().daemon_idle_exit_ == std::chrono::seconds{90});
  auto const settings = daemon::load_settings();
  REQUIRE(settings.has_value());
  CHECK(settings->idle_exit_ == std::chrono::seconds{90});
  CHECK_FALSE(settings->configured_);
  home.write_config("[daemon]\nidle_exit = \"2h\"\n");
  CHECK(daemon::global_defaults().daemon_idle_exit_ == std::chrono::hours{2});
}

TEST_CASE("a config.toml that cannot be used fails with its path and line", "[daemon][home]") {
  auto const home   = test_home{};
  auto const select = [] {
    auto const words = std::vector<char const*>{"centurion"};
    return daemon::select_database(words);
  };
  auto const path = (home.path() / "config.toml").string();

  SECTION("a construct the reader does not support") {
    home.write_config("[daemon]\ndatabase = \"data/c.db\"\nidle_exit = [\"5m\"]\n");
    auto const failed = select();
    REQUIRE_FALSE(failed.has_value());
    CHECK(failed.error().starts_with(path + ":3: "));
    CHECK(failed.error().contains("arrays are not supported"));
    CHECK_FALSE(fs::exists(home.path() / "data"));
  }
  SECTION("a value of the wrong kind") {
    home.write_config("# first\n[daemon]\nidle_exit = 300\n");
    auto const failed = select();
    REQUIRE_FALSE(failed.has_value());
    CHECK(failed.error().starts_with(path + ":3: "));
    CHECK(failed.error().contains("idle_exit is a string"));
  }
  SECTION("a cooldown that is not a duration") {
    home.write_config("[daemon]\nidle_exit = \"soon\"\n");
    auto const failed = select();
    REQUIRE_FALSE(failed.has_value());
    CHECK(failed.error().starts_with(path + ":2: "));
    CHECK(failed.error().contains("not a duration"));
  }
  SECTION("an empty database") {
    home.write_config("[daemon]\ndatabase = \"\"\n");
    auto const failed = select();
    REQUIRE_FALSE(failed.has_value());
    CHECK(failed.error().contains("database is empty"));
  }
  SECTION("the defaults still resolve, as the standard ones") {
    home.write_config("[daemon]\nidle_exit = [\n");
    CHECK(daemon::global_defaults().daemon_idle_exit_ == std::chrono::minutes{5});
  }
}

TEST_CASE("[pools] names each pool's capacity, and heavy has one slot unless it says otherwise", "[daemon][home][pool]") {
  auto const home     = test_home{};
  auto const path     = (home.path() / "config.toml").string();
  auto const capacity = [](std::string_view name) {
    auto const loaded = daemon::load_settings();
    REQUIRE(loaded.has_value());
    for (auto const& pool : loaded->pools_) {
      if (pool.name_ == name) {
        return std::optional{pool.capacity_};
      }
    }
    return std::optional<std::uint32_t>{};
  };
  CHECK(capacity("heavy") == 1);
  home.write_config("[pools]\ngpu = 2\n");
  CHECK(capacity("heavy") == 1);
  CHECK(capacity("gpu") == 2);
  home.write_config("[pools]\nheavy = 3\n");
  CHECK(capacity("heavy") == 3);

  for (auto const* wrong : {"heavy = 0", "heavy = -1", "heavy = 1000001", "heavy = \"2\"", "heavy = true"}) {
    home.write_config(std::format("[pools]\n{}\n", wrong));
    auto const failed = daemon::load_settings();
    INFO(wrong);
    REQUIRE_FALSE(failed.has_value());
    CHECK(failed.error() == path + ":2: [pools] heavy is a capacity from 1 to 1000000");
  }
  home.write_config("[pools]\nHeavy = 1\n");
  auto const named = daemon::load_settings();
  REQUIRE_FALSE(named.has_value());
  CHECK(named.error().starts_with(path + ":2: [pools] Heavy is not a pool's name"));
}

TEST_CASE("[anthropic] names the API's address, for tests only a loopback one, and a CA bundle", "[daemon][home][anthropic]") {
  auto const home = test_home{};
  auto const path = (home.path() / "config.toml").string();
  auto       none = daemon::load_settings();
  REQUIRE(none.has_value());
  CHECK_FALSE(none->anthropic_base_url_);
  CHECK_FALSE(none->anthropic_ca_bundle_);

  home.write_config("[anthropic]\nbase_url = \"http://127.0.0.1:8080\"\nca_bundle = \"certs/ca.pem\"\n");
  auto const loaded = daemon::load_settings();
  REQUIRE(loaded.has_value());
  CHECK(loaded->anthropic_base_url_ == "http://127.0.0.1:8080");
  CHECK(loaded->anthropic_ca_bundle_ == (home.path() / "certs" / "ca.pem").string());

  home.write_config("[anthropic]\nbase_url = \"https://proxy.example.com\"\n");
  auto const remote = daemon::load_settings();
  REQUIRE_FALSE(remote.has_value());
  CHECK(remote.error().starts_with(path + ":2: "));
  CHECK(remote.error().contains("base_url is https://api.anthropic.com or a loopback http:// server"));

  home.write_config("[anthropic]\nca_bundle = 3\n");
  auto const wrong = daemon::load_settings();
  REQUIRE_FALSE(wrong.has_value());
  CHECK(wrong.error().contains("ca_bundle is a non-empty string"));
}

// A machine that sleeps, or a process that is stopped, comes back with the leases of its running steps over. The test
// ends the lease itself, so it waits for no real one.
TEST_CASE("centuriond goes on after a step's lease ran out under it", "[daemon][lease]") {
  auto const  home = test_home{};
  space const here;
  auto        attempts = std::make_shared<std::atomic_int>();
  auto        composed = daemon::compose(here.database());
  REQUIRE(composed.has_value());
  REQUIRE(composed->extensions_
              ->register_extension(
                  engine::extension::activity_descriptor{.namespace_               = "test",
                                                         .name_                    = "slow",
                                                         .contract_version_        = 1,
                                                         .input_schema_digest_     = std::string(64, 'a'),
                                                         .result_schema_digest_    = std::string(64, 'a'),
                                                         .result_nullable_         = false,
                                                         .effect_                  = engine::store::activity_effect::pure,
                                                         .required_capabilities_   = {},
                                                         .max_concurrent_attempts_ = 4},
                  [attempts] { return std::make_unique<slow_first>(attempts); }, *composed->executor_)
              .has_value());
  REQUIRE(composed->extensions_->authorize("test.slow@1", {}).has_value());
  composed->options_.heartbeat_interval_            = std::chrono::milliseconds{50};
  composed->options_.scheduling_.fallback_interval_ = std::chrono::milliseconds{20};
  auto run                                          = std::string{};
  {
    auto host = engine::runtime::runtime::open(composed->options_);
    REQUIRE(host.has_value());
    auto started = engine::runtime::start_script_run(
        *host, engine::runtime::script_start{.source_ = "return workflow.complete(workflow.activity('a', 'test.slow@1', '{}'))\n",
                                             .name_   = "lease",
                                             .engine_version_ = "lua-5.5-v7",
                                             .principal_      = "local"});
    INFO((started ? std::string_view{} : started.error().message()));
    REQUIRE(started.has_value());
    run = started->id_;
  }
  auto serving = served_here{here.database(), *composed};
  REQUIRE(within(std::chrono::seconds{20}, [&] { return attempts->load() == 1; }));

  other_process(here.database(), "UPDATE activities SET lease_expires_at = 1 WHERE status = 'running'");

  CHECK(within(std::chrono::seconds{20}, [&] {
    return other_process(here.database(), "SELECT status FROM workflow_runs WHERE id = '" + run + "'") == "completed";
  }));
  CHECK(attempts->load() == 2);
  CHECK_FALSE(serving.ended());
  auto const stopped = run_daemon(here.database(), {"serve", "stop", "--timeout", "20"});
  CHECK(stopped.code_ == 0);
  auto const& served_out = serving.finished();
  INFO(served_out.err_);
  CHECK(served_out.code_ == 0);
  CHECK(served_out.err_.contains("stopping: daemon.stop"));
}

TEST_CASE("centuriond whose scheduler ends on an error says so, and does not call it idle", "[daemon]") {
  auto const  home = test_home{};
  space const here;
  auto        composed = daemon::compose(here.database());
  REQUIRE(composed.has_value());
  composed->options_.scheduling_.fallback_interval_ = std::chrono::milliseconds{20};
  auto serving                                      = served_here{here.database(), *composed};
  static_cast<void>(join(here.database()));

  other_process(here.database(), "ALTER TABLE durable_timers RENAME TO gone");

  REQUIRE(within(std::chrono::seconds{20}, [&] { return serving.ended(); }));
  auto const& served_out = serving.finished();
  INFO(served_out.err_);
  CHECK(served_out.code_ == 1);
  CHECK(served_out.err_.contains("stopping: the scheduler ended on an error"));
  CHECK_FALSE(served_out.err_.contains("retiring: idle"));
}
