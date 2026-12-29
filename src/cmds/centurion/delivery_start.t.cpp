// `centurion delivery start`: a run started through it holds the delivery budget, a plain `run start`
// keeps the defaults, and a run that waits at a gate for longer than the default deadline still runs its next activity.
#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.commands;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.transport;
import centurion.capabilities.agent_run;
import centurion.host;
import centurion.process.install;
import centurion.store;

namespace {

// These tests are about something else, so no start is held for the list of folders and programs.
auto ungated(centurion::engine::runtime::runtime_options options) -> centurion::engine::runtime::runtime_options {
  options.start_check_ = {};
  return options;
}

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace json   = centurion::engine::json;
namespace st     = centurion::engine::store;

auto write(fs::path const& path, std::string_view text) -> void {
  fs::create_directories(path.parent_path());
  auto file = std::ofstream{path, std::ios::binary | std::ios::trunc};
  file << text;
  REQUIRE(file.good());
}

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

auto string_at(std::string const& text, std::string_view pointer) -> std::string {
  INFO(text);
  auto parsed = json::document::parse(text);
  REQUIRE(parsed.has_value());
  auto found = parsed->root().at_pointer(pointer).and_then([](json::value v) { return v.get<std::string>(); });
  REQUIRE(found.has_value());
  return *found;
}

/// A database, an installed bundle that holds at a gate and then runs a check, and Centurion's registry with the process
/// install, as the binary composes them.
class bench {
  fs::path                                     _root;
  engine::async::thread_executor               _executor;
  std::shared_ptr<engine::extension::registry> _registry;
  engine::runtime::runtime_options             _options;
  engine::async::thread_executor               _client_executor;
  std::shared_ptr<engine::extension::registry> _client_registry;
  engine::runtime::runtime_options             _client_options;

  /// Where the runs' directories are: the checks run in the static worktree, and each run's `HOME` is made beside this place.
  [[nodiscard]] auto resolver() const {
    return centurion::host::worktree_resolver(
        centurion::capabilities::agent_run::options{.worktrees_root_ = _root / "worktrees"});
  }

public:
  /// @param short_root Whether the directory is under /tmp, so that a socket path beside the database fits.
  explicit bench(bool short_root = false) {
    auto pattern = ((short_root ? fs::path{"/tmp"} : fs::temp_directory_path()) / "cd-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    fs::create_directories(_root / "wt");
    auto made = centurion::host::make_extensions(_executor);
    REQUIRE(made.has_value());
    _registry = std::move(*made);
    REQUIRE(centurion::host::add_store_activity(*_registry).has_value());
    REQUIRE(centurion::host::add_store_read_activity(*_registry).has_value());
    _options = ungated(centurion::host::runtime_options(_root / "centurion.db", _registry));
    REQUIRE(centurion::process::install(*_registry, _options, {.worktree_for_root_run_ = resolver()}).has_value());
    // A client process has a registry of its own, apart from the one a daemon's runtime serves.
    auto client = centurion::host::make_extensions(_client_executor);
    REQUIRE(client.has_value());
    _client_registry = std::move(*client);
    REQUIRE(centurion::host::add_store_activity(*_client_registry).has_value());
    REQUIRE(centurion::host::add_store_read_activity(*_client_registry).has_value());
    _client_options = ungated(centurion::host::runtime_options(_root / "centurion.db", _client_registry));
    REQUIRE(centurion::process::install(*_client_registry, _client_options, {.worktree_for_root_run_ = resolver()}).has_value());
    install_bundle();
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;
  ~bench() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto options() const -> engine::runtime::runtime_options const& {
    return _options;
  }

  /// The bundle: it asks one gate, then runs `/bin/sh -c true` through `centurion.check@1` and completes.
  void install_bundle() const {
    auto const bundle = _root / "bundle";
    write(
        bundle / "bundle.json",
        std::format(
            R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":[],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"name":"hold-then-check","version":1,"entry":"main.lua","lua_version":"5.5",)"
            R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":true,)"
            R"("required":{{}}}},"authorized_principals":["local"],"needs":[)"
            R"({{"capability":"process.exec","limits":{{"worktree":"{}","programs":["/bin/sh"],)"
            R"("max_deadline_ms":60000,"max_output_bytes":4096}}}},)"
            R"({{"capability":"store.put","limits":{{"records":["gate","gate_settlement"]}}}},)"
            R"({{"capability":"store.read","limits":{{"records":["gate_answer","steering_note"]}}}}]}})",
            (_root / "wt").string()));
    write(bundle / "main.lua", R"lua(
local wf = require("centurion.workflow")
wf.gate("hold", "wait here for as long as it takes")
local ran = json.decode(workflow.activity("after-gate", "centurion.check@1",
  json.encode({ name = "after", argv = { "/bin/sh", "-c", "true" } })))
return workflow.complete(json.encode({ passed = ran.passed }))
)lua");
    auto const installed = cli({"bundle", "install", bundle.string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);
  }

  /// A bundle that makes no call and grants `agent.run` two models for each vendor, so a start can choose among them.
  void install_model_bundle() const {
    auto const repository = (_root / "repo").string();
    REQUIRE(std::system(("git init -q -b main '" + repository + "'").c_str()) == 0);
    auto const bundle = _root / "models";
    write(
        bundle / "bundle.json",
        std::format(
            R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":[],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"name":"models","version":1,"entry":"main.lua","lua_version":"5.5",)"
            R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":true,)"
            R"("required":{{}}}},"authorized_principals":["local"],"needs":[)"
            R"({{"capability":"agent.run","limits":{{"repository":"{}","vendors":["claude","codex"],)"
            R"("models":{{"claude":["haiku","sonnet"],"codex":["gpt-5","gpt-5-mini"]}},)"
            R"("efforts":{{"claude":["low"],"codex":["low"]}},"tools":["Read"],"max_budget_usd":1,)"
            R"("max_deadline_ms":120000}}}}]}})",
            repository));
    write(bundle / "main.lua", "return workflow.complete(json.encode({ done = true }))\n");
    auto const installed = cli({"bundle", "install", bundle.string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);
  }

  /// What the start recorded under @p key for the principal `local`.
  [[nodiscard]] auto choices(std::string_view key) const -> std::optional<centurion::store::start_choices_row> {
    auto const engine_db = _root / "centurion.db";
    auto       opened    = centurion::store::open_reader(centurion::store::environment_location(engine_db).value(),
                                                         centurion::store::identity_of(engine_db));
    REQUIRE(opened.has_value());
    if (!*opened) {
      return std::nullopt;
    }
    auto found = centurion::store::find_start_choices((*opened)->connection_, "local", key);
    REQUIRE(found.has_value());
    return *found;
  }

  [[nodiscard]] auto cli(std::vector<std::string> words, bool as_client = false) const -> outcome {
    words.insert(words.begin(), {"centurion", "--database", (_root / "centurion.db").string()});
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    auto application =
        app::make_application(as_client ? _client_options : _options, centurion::engine::commands::daemon_mode::join);
    REQUIRE(application.has_value());
    auto out  = std::ostringstream{};
    auto err  = std::ostringstream{};
    auto code = application->run(pointers, out, err);
    return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
  }

  /// Starts the bundle with @p start (`delivery start` or `run start`), in-process, and waits until it holds at its gate.
  [[nodiscard]] auto start(std::vector<std::string> start, std::string const& key) const -> std::string {
    start.insert(start.end(), {"hold-then-check", "--key", key, "--local", "--wait", "--timeout", "30"});
    start.insert(start.begin(), "--json");
    auto const ran = cli(std::move(start));
    INFO(ran.out_ << ran.err_);
    REQUIRE(string_at(ran.out_, "/status") == "waiting_user");
    return string_at(ran.out_, "/id");
  }

  /// Approves the run's one gate, then evaluates the run with a clock @p later than the real one, as a daemon would after
  /// the wait, until it settles. Returns the run as stored.
  [[nodiscard]] auto continue_after(std::string const& run, std::chrono::hours later) const -> st::workflow_run {
    auto const approved = cli({"gate", "approve", run, "--key", "approve-" + run});
    INFO(approved.out_ << approved.err_);
    REQUIRE(approved.code_ == 0);
    auto host = engine::runtime::runtime::open(_options);
    REQUIRE(host.has_value());
    REQUIRE(host->recover().has_value());
    auto const clock = [later] { return engine::runtime::utc_now() + later; };
    for (auto tries = 0; tries < 400; ++tries) {
      REQUIRE(host->drain(clock).has_value());
      auto const read = host->workflows().run(run);
      REQUIRE(read.has_value());
      REQUIRE(read->has_value());
      if (auto const status = (**read).status_; status == st::run_status::completed || status == st::run_status::failed) {
        return **read;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    FAIL("the run did not settle");
    return {};
  }

  /// The run as stored, and the effect settings it was started with.
  [[nodiscard]] auto stored(std::string const& run) const -> std::pair<st::workflow_run, st::effect_settings> {
    auto host = engine::runtime::runtime::open(_options);
    REQUIRE(host.has_value());
    auto const read = host->workflows().run(run);
    REQUIRE(read.has_value());
    REQUIRE(read->has_value());
    auto const settings = host->effects().settings(run);
    REQUIRE(settings.has_value());
    return {**read, *settings};
  }
};

} // namespace

TEST_CASE("the delivery profile has the documented values, each inside the engine's bounds", "[delivery][start]") {
  auto const budget = app::delivery_budget();
  CHECK(budget.run_deadline_ == std::chrono::hours{24});
  CHECK(budget.attempt_ceiling_ == std::optional<std::uint64_t>{4096});
  CHECK(budget.input_bytes_ == std::optional<std::uint64_t>{16U << 20U});
  CHECK(budget.result_bytes_ == std::optional<std::uint64_t>{16U << 20U});
  CHECK(budget.evidence_bytes_ == std::optional<std::uint64_t>{16U << 20U});
  CHECK(budget.effect_log_bytes_ == std::optional<std::uint64_t>{256U << 20U});
  CHECK(budget.activity_concurrency_ == std::optional<std::uint64_t>{4});
  auto const resolved = engine::runtime::resolve_budget({}, budget);
  CHECK(resolved.has_value());
}

TEST_CASE("a run started with delivery start holds the delivery budget, and a plain run start keeps the defaults",
          "[delivery][start]") {
  auto const space    = bench{};
  auto const delivery = space.start({"delivery", "start"}, "delivery");
  auto const plain    = space.start({"run", "start"}, "plain");

  auto const [chosen, chosen_effects] = space.stored(delivery);
  auto const expected                 = engine::runtime::resolve_budget({}, app::delivery_budget());
  REQUIRE(expected.has_value());
  CHECK(chosen.budget_snapshot_json_ == st::admission_snapshots(*expected).second);
  CHECK(chosen.budget_snapshot_json_.contains(R"("run_deadline_ms":86400000)"));
  CHECK(chosen.budget_snapshot_json_.contains(R"("attempt_ceiling":4096)"));
  CHECK(chosen.policy_snapshot_json_.contains(R"("attempt_ceiling":"invocation")"));
  CHECK(chosen_effects.byte_ceiling_ == std::uint64_t{256} << 20U);

  auto const [kept, kept_effects] = space.stored(plain);
  CHECK(kept.budget_snapshot_json_ == st::default_admission_snapshots().second);
  CHECK(kept.budget_snapshot_json_.contains(R"("run_deadline_ms":1800000)"));
  CHECK(kept_effects.byte_ceiling_ == st::default_effect_log_bytes);
}

TEST_CASE("delivery start refuses what run start refuses", "[delivery][start]") {
  auto const space   = bench{};
  auto const missing = space.cli({"delivery", "start", "no-such-bundle", "--local"});
  CHECK(missing.code_ != 0);
  CHECK(missing.err_.contains("not_found"));
  auto const bad_input = space.cli({"delivery", "start", "hold-then-check", "--local", "--input", "not json"});
  CHECK(bad_input.code_ == 2);
  CHECK(bad_input.err_.contains("--input is not JSON"));
  auto const bad_effects = space.cli({"delivery", "start", "hold-then-check", "--local", "--effects", "{"});
  CHECK(bad_effects.code_ == 2);
  auto const bad_version = space.cli({"delivery", "start", "hold-then-check@x", "--local"});
  CHECK(bad_version.code_ == 2);
}

TEST_CASE("a gate wait past 30 minutes under delivery start still runs the next activity", "[delivery][start][clock]") {
  auto const space = bench{};
  auto const run   = space.start({"delivery", "start"}, "long-wait");
  auto const done  = space.continue_after(run, std::chrono::hours{2});
  INFO(done.error_json_.value_or(""));
  CHECK(done.status_ == st::run_status::completed);
  CHECK(done.result_json_.value_or("").contains(R"("passed":true)"));
}

TEST_CASE("the same wait under a plain run start ends at the next activity with run_deadline_exceeded",
          "[delivery][start][clock]") {
  auto const space = bench{};
  auto const run   = space.start({"run", "start"}, "default-wait");
  auto const done  = space.continue_after(run, std::chrono::hours{2});
  CHECK(done.status_ == st::run_status::failed);
  CHECK(done.error_json_.value_or("").contains("run_deadline_exceeded"));
}

TEST_CASE("a wait past the delivery deadline ends the run too", "[delivery][start][clock]") {
  auto const space = bench{};
  auto const run   = space.start({"delivery", "start"}, "too-long");
  auto const done  = space.continue_after(run, std::chrono::hours{25});
  CHECK(done.status_ == st::run_status::failed);
  CHECK(done.error_json_.value_or("").contains("run_deadline_exceeded"));
}

// Every process that runs a database's work claims any run's activities, not only its own, and stops what it claimed when
// it ends. Two in-process starts that wait on one database would each run some of the other's calls, and the first to
// finish would kill the calls it took from the second. So one process runs a database's work at a time: a waiting
// in-process start holds the lock a daemon holds, and is refused while another process holds it.
TEST_CASE("an in-process start that waits is refused while another process runs the database's work, and frees it after",
          "[delivery][start][work]") {
  auto const space = bench{};
  auto const lock  = space.options().database_.path_.string() + ".centuriond.lock";
  {
    // Another process that runs this database's work: a daemon, or an in-process start that waits.
    auto const held = ::open(lock.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    REQUIRE(held >= 0);
    REQUIRE(::flock(held, LOCK_EX | LOCK_NB) == 0);
    for (auto const& start : {std::vector<std::string>{"delivery", "start"}, std::vector<std::string>{"run", "start"}}) {
      auto words = start;
      words.insert(words.end(), {"hold-then-check", "--key", "held-" + start.front(), "--local", "--wait", "--timeout", "30"});
      auto const refused = space.cli(words);
      INFO(refused.out_ << refused.err_);
      CHECK(refused.code_ == 1);
      CHECK(refused.err_.contains("conflict"));
      CHECK(refused.err_.contains("runs the work of"));
    }
    // A start that doesn't wait runs nothing here, so it is not refused.
    auto const queued = space.cli({"run", "start", "hold-then-check", "--key", "queued", "--local"});
    INFO(queued.out_ << queued.err_);
    CHECK(queued.code_ == 0);
    ::close(held);
  }
  // Once the other process is gone the start runs, and frees the lock when it returns.
  static_cast<void>(space.start({"delivery", "start"}, "after"));
  auto const again = ::open(lock.c_str(), O_RDWR | O_CLOEXEC);
  REQUIRE(again >= 0);
  CHECK(::flock(again, LOCK_EX | LOCK_NB) == 0);
  ::close(again);
}

TEST_CASE("through a daemon the start sends the delivery budget, and a plain start does not", "[delivery][start][daemon]") {
  auto const space = bench{true};
  auto const db    = space.options().database_.path_;
  auto       lock  = engine::transport::daemon_lock::acquire(db);
  REQUIRE(lock.has_value());
  auto host = engine::runtime::runtime::open(space.options());
  REQUIRE(host.has_value());
  REQUIRE(host->recover().has_value());
  auto serving = engine::transport::server::start(*host, *lock, {});
  REQUIRE(serving.has_value());
  REQUIRE(host->start().has_value());
  REQUIRE(engine::transport::served_by(db).has_value());

  auto const delivery = space.cli({"--json", "delivery", "start", "hold-then-check", "--key", "d-1"}, true);
  INFO(delivery.out_ << delivery.err_);
  REQUIRE(delivery.code_ == 0);
  auto const plain = space.cli({"--json", "run", "start", "hold-then-check", "--key", "p-1"}, true);
  INFO(plain.out_ << plain.err_);
  REQUIRE(plain.code_ == 0);
  // --local is refused while the daemon serves the database, as for run start.
  CHECK(space.cli({"delivery", "start", "hold-then-check", "--local"}, true).code_ == 1);

  auto const expected = engine::runtime::resolve_budget({}, app::delivery_budget());
  REQUIRE(expected.has_value());
  auto const chosen = host->workflows().run(string_at(delivery.out_, "/id"));
  REQUIRE(chosen.has_value());
  REQUIRE(chosen->has_value());
  CHECK((**chosen).budget_snapshot_json_ == st::admission_snapshots(*expected).second);
  auto const kept = host->workflows().run(string_at(plain.out_, "/id"));
  REQUIRE(kept.has_value());
  REQUIRE(kept->has_value());
  CHECK((**kept).budget_snapshot_json_ == st::default_admission_snapshots().second);
  auto const settings = host->effects().settings(string_at(delivery.out_, "/id"));
  REQUIRE(settings.has_value());
  CHECK(settings->byte_ceiling_ == std::uint64_t{256} << 20U);
  static_cast<void>(host->stop());
}

TEST_CASE("the start's models and resume are recorded under the start's key before the run starts", "[delivery][start][models]") {
  auto const space = bench{};
  space.install_model_bundle();

  auto const started = space.cli({"--json", "delivery", "start", "models", "--key", "k-1", "--local", "--model",
                                  "codex=gpt-5-mini", "--model", "sonnet=haiku", "--resume", "an-earlier-run"});
  INFO(started.out_ << started.err_);
  REQUIRE(started.code_ == 0);
  auto const row = space.choices("k-1");
  REQUIRE(row.has_value());
  CHECK(row->resume_run_id_ == "an-earlier-run");
  CHECK(row->models_.vendors_.at("codex") == "gpt-5-mini");
  CHECK(row->models_.models_.at("sonnet") == "haiku");

  SECTION("the same start sent again is the same start") {
    auto const again = space.cli({"--json", "delivery", "start", "models", "--key", "k-1", "--local", "--model",
                                  "codex=gpt-5-mini", "--model", "sonnet=haiku", "--resume", "an-earlier-run"});
    INFO(again.out_ << again.err_);
    CHECK(again.code_ == 0);
    CHECK(string_at(again.out_, "/id") == string_at(started.out_, "/id"));
  }
  SECTION("other choices under the same key are refused") {
    auto const other = space.cli({"delivery", "start", "models", "--key", "k-1", "--local", "--model", "codex=gpt-5"});
    CHECK(other.code_ == 1);
    CHECK(other.err_.contains("already recorded"));
  }
  SECTION("a start with neither records nothing") {
    REQUIRE(space.cli({"delivery", "start", "models", "--key", "k-2", "--local"}).code_ == 0);
    CHECK_FALSE(space.choices("k-2").has_value());
  }
}

TEST_CASE("a model the grant does not hold fails the start before any call, naming the vendor and the model",
          "[delivery][start][models]") {
  auto const space = bench{};
  space.install_model_bundle();
  auto const start = [&](std::vector<std::string> options) {
    options.insert(options.begin(), {"delivery", "start", "models", "--local", "--key", "bad-1"});
    return space.cli(std::move(options));
  };

  SECTION("a vendor's replacement") {
    auto const ran = start({"--model", "codex=gpt-9"});
    CHECK(ran.code_ == 2);
    CHECK(ran.err_.contains("codex"));
    CHECK(ran.err_.contains("gpt-9"));
  }
  SECTION("an old model's replacement") {
    auto const ran = start({"--model", "sonnet=opus"});
    CHECK(ran.code_ == 2);
    CHECK(ran.err_.contains("opus"));
    CHECK(ran.err_.contains("claude"));
  }
  SECTION("an old model no grant names") {
    auto const ran = start({"--model", "gpt-1=gpt-5"});
    CHECK(ran.code_ == 2);
    CHECK(ran.err_.contains("gpt-1"));
  }
  SECTION("a malformed choice") {
    CHECK(start({"--model", "codex"}).code_ == 2);
    CHECK(start({"--model", "codex=a b"}).code_ == 2);
    CHECK(start({"--model", "codex=gpt-5", "--model", "codex=gpt-5-mini"}).code_ == 2);
  }
  SECTION("a bundle that grants no model for the vendor") {
    auto const ran = space.cli({"delivery", "start", "hold-then-check", "--local", "--key", "bad-2", "--model", "codex=gpt-5"});
    CHECK(ran.code_ == 2);
    CHECK(ran.err_.contains("codex"));
  }
  CHECK_FALSE(space.choices("bad-1").has_value());
  CHECK_FALSE(space.choices("bad-2").has_value());
  // No run was started under the key.
  auto const runs = space.cli({"--json", "run", "list"});
  CHECK_FALSE(runs.out_.contains("models"));
}

TEST_CASE("a start that asks for models fails when the bundle's grants cannot be read, and records nothing",
          "[delivery][start][models]") {
  auto const space = bench{};
  space.install_model_bundle();
  auto const ran = space.cli({"delivery", "start", "no-such-bundle", "--local", "--key", "none-1", "--model", "codex=gpt-5"});
  CHECK(ran.code_ != 0);
  CHECK(ran.err_.contains("grants"));
  CHECK_FALSE(space.choices("none-1").has_value());
}

TEST_CASE("a key that already names a start without choices accepts no models and no resume", "[delivery][start][models]") {
  auto const space = bench{};
  space.install_model_bundle();
  auto const plain = space.cli({"--json", "delivery", "start", "models", "--key", "k-1", "--local"});
  INFO(plain.out_ << plain.err_);
  REQUIRE(plain.code_ == 0);

  auto const models = space.cli({"delivery", "start", "models", "--key", "k-1", "--local", "--model", "codex=gpt-5-mini"});
  CHECK(models.code_ == 2);
  CHECK(models.err_.contains("already names a start"));
  auto const resume = space.cli({"delivery", "start", "models", "--key", "k-1", "--local", "--resume", "an-earlier-run"});
  CHECK(resume.code_ == 2);
  CHECK_FALSE(space.choices("k-1").has_value());
  // The same start sent again, with nothing added, is still the same start.
  auto const again = space.cli({"--json", "delivery", "start", "models", "--key", "k-1", "--local"});
  CHECK(again.code_ == 0);
  CHECK(string_at(again.out_, "/id") == string_at(plain.out_, "/id"));
}

TEST_CASE("through a daemon the start's choices are recorded under the key the run's admission names",
          "[delivery][start][models][daemon]") {
  auto const space = bench{true};
  space.install_model_bundle();
  auto const db = space.options().database_.path_;
  // A daemon migrates the store when it starts, so a command may write to it.
  REQUIRE(centurion::host::migrate_store(db).has_value());
  auto lock = engine::transport::daemon_lock::acquire(db);
  REQUIRE(lock.has_value());
  auto host = engine::runtime::runtime::open(space.options());
  REQUIRE(host.has_value());
  REQUIRE(host->recover().has_value());
  auto serving = engine::transport::server::start(*host, *lock, {});
  REQUIRE(serving.has_value());
  REQUIRE(host->start().has_value());

  auto const started =
      space.cli({"--json", "delivery", "start", "models", "--model", "codex=gpt-5", "--resume", "an-earlier-run"}, true);
  INFO(started.out_ << started.err_);
  REQUIRE(started.code_ == 0);
  auto const admission = host->bundles().admission(string_at(started.out_, "/id"));
  REQUIRE(admission.has_value());
  REQUIRE(admission->has_value());
  // The row is under the principal and the key the admission names, so the host finds it from the root run alone.
  auto const row = space.choices((**admission).request_key_);
  REQUIRE(row.has_value());
  CHECK((**admission).principal_ == "local");
  CHECK(row->resume_run_id_ == "an-earlier-run");
  CHECK(row->models_.vendors_.at("codex") == "gpt-5");
  static_cast<void>(host->stop());
}
