// `centuriond`'s composition (ADR-0100): its defaults, its command line, and `serve` in this process: it takes the start lock
// first, migrates the store before it takes the daemon lock, refuses a store it may not use before it serves, withholds the
// direct answer and signal, retires when idle, and `serve status` and `serve stop` reach it. And the workspace watch over
// the socket (ADR-0103 section 5), which keeps an on-demand daemon up while it is open (engine ADR-0098, decision 7).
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
import centurion.engine.cli;
import centurion.engine.client;
import centurion.engine.commands;
import centurion.engine.json;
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

auto text_field(std::string_view json_text, std::string_view pointer) -> std::string {
  auto document = engine::json::document::parse(json_text);
  REQUIRE(document.has_value());
  auto found = document->at_pointer(pointer);
  REQUIRE(found.has_value());
  return found->get<std::string>().value_or("");
}

} // namespace

TEST_CASE("centuriond streams a run's workspace: the tree, a file added within 2 s, and shutdown when it stops",
          "[daemon][watch]") {
  using namespace std::chrono_literals;
  space const       here;
  auto const        worktrees = here.database().parent_path() / "worktrees";
  environment const roots{"CENTURION_WORKTREES", worktrees.string()};
  auto              served_out = outcome{};
  auto              serving    = std::jthread([&] { served_out = run_daemon(here.database(), {"serve"}); });
  auto              owner      = join(here.database());
  CHECK(served(owner.welcome(), daemon::workspace_watch_operation));

  // A run `local` owns, and its worktree: a git repository with one file.
  auto started = owner.call("run.start_script", R"js({"name":"w","source":"return workflow.complete(workflow.input())",)js"
                                                R"js("engine_version":"lua-5.5-v9","request_key":"w1"})js");
  INFO((started ? *started : std::string{started.error().message()}));
  REQUIRE(started.has_value());
  auto const run      = text_field(*started, "/run/id");
  auto const worktree = worktrees / run;
  fs::create_directories(worktree);
  shell_ok(std::format("cd '{}' && git init -q && printf 'kept\\n' > keep.txt", worktree.string()));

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
  SECTION("the tree, a change within 2 s, and shutdown on stop") {
    watcher.send(engine::wire::request{
        .id_ = 2, .op_ = std::string{daemon::workspace_watch_operation}, .args_json_ = std::format(R"({{"run_id":"{}"}})", run)});
    auto first = watcher.next(10s);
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
    auto added = watcher.next(5s);
    REQUIRE(added.has_value());
    REQUIRE(std::holds_alternative<engine::wire::event>(*added));
    CHECK(std::chrono::steady_clock::now() - wrote < 2s);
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
  serving.join();
  CHECK(served_out.code_ == 0);
  CHECK(daemon::workspace_pollers() == 0);
}

TEST_CASE("an open workspace watch keeps an on-demand centuriond up past its cooldown; it retires after the watch closes",
          "[daemon][watch]") {
  using namespace std::chrono_literals;
  space const       here;
  auto const        worktrees = here.database().parent_path() / "worktrees";
  environment const roots{"CENTURION_WORKTREES", worktrees.string()};
  auto              served_out = outcome{};
  auto              serving = std::jthread([&] { served_out = run_daemon(here.database(), {"serve", "--idle-exit", "300ms"}); });

  auto run = std::string{};
  {
    auto owner   = join(here.database());
    auto started = owner.call("run.start_script", R"js({"name":"w","source":"return workflow.complete(workflow.input())",)js"
                                                  R"js("engine_version":"lua-5.5-v9","request_key":"w1"})js");
    INFO((started ? *started : std::string{started.error().message()}));
    REQUIRE(started.has_value());
    run = text_field(*started, "/run/id");
  }
  auto const worktree = worktrees / run;
  fs::create_directories(worktree);
  shell_ok(std::format("cd '{}' && git init -q && printf 'kept\\n' > keep.txt", worktree.string()));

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
