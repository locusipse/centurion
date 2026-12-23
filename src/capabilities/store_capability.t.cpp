// The `store.put` capability and `centurion.store@1`: an installed bundle records a plan revision in
// Centurion's own store through a granted, engine-neutral capability. The write commits before the call completes, a
// retry or a replay leaves one row set, and the store sits where `runtime_options` says.
#include <catch2/catch_test_macros.hpp>

#include <sqlite3.h>
#include <stdlib.h>
#include <unistd.h>

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.engine.store.sqlite;
import centurion.engine.workflow;
import centurion.host;
import centurion.capabilities.store_capability;
import centurion.store;

namespace {

namespace fs     = std::filesystem;
namespace engine = centurion::engine;
namespace cap    = centurion::engine::capability;
namespace json   = centurion::engine::json;
namespace host   = centurion::host;
namespace sc     = centurion::capabilities::store_capability;
namespace store  = centurion::store;

/// A directory that exists for one test.
class directory {
  fs::path _root;

public:
  directory() {
    auto pattern = (fs::temp_directory_path() / "centurion-store-capability-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
  }
  directory(directory const&)                    = delete;
  auto operator=(directory const&) -> directory& = delete;
  ~directory() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }
  [[nodiscard]] auto path(std::string_view name = "") const -> fs::path {
    return name.empty() ? _root : _root / name;
  }
};

/// Sets an environment variable for one test and restores what was there.
class environment {
  std::string                _name;
  std::optional<std::string> _previous;

public:
  environment(std::string name, std::optional<std::string> value) : _name(std::move(name)) {
    if (auto const* current = std::getenv(_name.c_str())) {
      _previous = current;
    }
    set(value);
  }
  environment(environment const&)                    = delete;
  auto operator=(environment const&) -> environment& = delete;
  ~environment() {
    set(_previous);
  }

private:
  void set(std::optional<std::string> const& value) const {
    if (value) {
      ::setenv(_name.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(_name.c_str());
    }
  }
};

/// The JSON text of a plan value with @p steps steps; every step differs by its number and @p title.
auto plan_value(int steps = 2, std::string_view title = "Write the failing test") -> std::string {
  auto out = std::string{R"({"summary":"Add the feature in small steps.","steps":[)"};
  for (auto step = 1; step <= steps; ++step) {
    out += std::format(
        R"({}{{"id":"step-{}","title":"{} {}","commit":"feat: step {}","instructions":"Do step {}.","paths":["src/a.cpp","src/b.cpp"],"checks":[{{"name":"unit","argv":["make","test"]}}]}})",
        step == 1 ? "" : ",", step, title, step, step, step);
  }
  return out + "]}";
}

/// The JSON text of one activity input.
auto put_input(std::string_view value, std::string_view key = "1", std::string_view record = "plan") -> std::string {
  return std::format(R"({{"record":"{}","key":"{}","value":{}}})", record, key, value);
}

/// The JSON text of a bundle input.
auto calls_input(std::vector<std::string> const& calls, int attempts = 1) -> std::string {
  auto out = json::writer{};
  out.begin_object().key("calls").begin_array();
  for (auto const& call : calls) {
    out.value(std::string_view{call});
  }
  out.end_array().key("attempts").value(static_cast<std::int64_t>(attempts)).end_object();
  auto text = out.finish();
  REQUIRE(text.has_value());
  return *text;
}

/// A runtime that serves `centurion.store@1`, with the test bundles installed.
struct bench {
  environment                                  env_;
  directory                                    space_;
  engine::async::thread_executor               executor_;
  std::shared_ptr<engine::extension::registry> registry_;
  std::shared_ptr<sc::probe>                   probe_ = std::make_shared<sc::probe>();
  engine::runtime::runtime_options             options_;
  std::optional<engine::runtime::runtime>      runtime_;

  /// @param store_env The value of CENTURION_STORE while the bench lives; unset by default.
  explicit bench(std::optional<std::string> store_env = std::nullopt) : env_("CENTURION_STORE", std::move(store_env)) {
    auto extensions = host::make_extensions(executor_);
    REQUIRE(extensions.has_value());
    registry_ = *extensions;
    REQUIRE(host::add_store_activity(*registry_).has_value());
    options_ = host::runtime_options(space_.path("centurion.db"), registry_, {},
                                     sc::options{.file_ = std::nullopt, .identity_ = {}, .probe_ = probe_});
    open();
  }

  /// Opens the runtime on the same database again, as a restarted process does.
  void open() {
    runtime_.reset();
    auto opened = engine::runtime::runtime::open(options_);
    REQUIRE(opened.has_value());
    runtime_.emplace(std::move(*opened));
    REQUIRE(runtime_->recover().has_value());
    REQUIRE(engine::runtime::install_bundles(
                runtime_->bundles(), CENTURION_HOST_TEST_BUNDLES, [this] { return runtime_->new_identifier(); },
                engine::runtime::utc_now())
                .has_value());
  }

  [[nodiscard]] auto store_file() const -> fs::path {
    return space_.path("centurion-store.db");
  }

  /// Starts the `store-put` bundle and waits for it to end.
  auto run(std::string input) -> engine::store::workflow_run {
    auto started =
        engine::runtime::start_bundle_run(*runtime_, engine::runtime::bundle_start{.name_        = "store-put",
                                                                                   .input_json_  = std::move(input),
                                                                                   .principal_   = "local",
                                                                                   .request_key_ = runtime_->new_identifier()});
    REQUIRE(started.has_value());
    return settle(started->id_);
  }

  auto settle(std::string const& id) -> engine::store::workflow_run {
    auto const waited = runtime_->run_until_settled(id, std::chrono::seconds{30});
    REQUIRE(waited.has_value());
    REQUIRE(waited->outcome_ == engine::scheduler::wait_outcome::settled);
    REQUIRE(waited->run_.has_value());
    return *waited->run_;
  }
};

auto parse(std::string_view text) -> json::document {
  auto document = json::document::parse(text);
  REQUIRE(document.has_value());
  return std::move(*document);
}

auto text_at(json::document const& document, std::string_view pointer) -> std::string {
  CAPTURE(pointer);
  auto text = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<std::string>(); });
  REQUIRE(text.has_value());
  return *text;
}

/// The engine database a store file is taken to belong to in these tests: `centurion.db` beside it.
auto engine_identity(fs::path const& file) -> std::string {
  return store::identity_of(file.parent_path() / "centurion.db");
}

/// Reads the plan rows back through the store module.
auto stored(fs::path const& file, std::string_view run_id, std::optional<std::int64_t> revision = 1)
    -> std::optional<store::stored_plan> {
  auto reader = store::open_reader(file, engine_identity(file));
  REQUIRE(reader.has_value());
  if (!*reader) {
    return std::nullopt;
  }
  auto plan = store::get_plan((*reader)->connection_, run_id, revision);
  REQUIRE(plan.has_value());
  return std::move(*plan);
}

/// Plan rows times 1000 plus step rows, in the file.
auto plan_rows(fs::path const& file, std::optional<std::string_view> identity = std::nullopt) -> std::int64_t {
  auto reader = store::open_writer(file, identity ? std::string{*identity} : engine_identity(file));
  REQUIRE(reader.has_value());
  auto query = centurion::engine::store::sqlite::statement{};
  REQUIRE(query.prepare(reader->native_handle(), "SELECT (SELECT count(*) FROM plans) * 1000 + (SELECT count(*) FROM plan_steps)")
              .has_value());
  REQUIRE(sqlite3_step(query.get()) == SQLITE_ROW);
  return sqlite3_column_int64(query.get(), 0);
}

/// One direct call of a capability as an installed bundle's run would make it, or as another origin would.
auto invoke(cap::capability& implementation, std::string_view source, std::string_view grant = R"({"records":["plan"]})",
            engine::store::workflow_origin origin = engine::store::workflow_origin::file) -> cap::call_outcome {
  auto data   = json::document::parse(source);
  auto limits = json::document::parse(grant);
  REQUIRE(data.has_value());
  REQUIRE(limits.has_value());
  auto executor = engine::async::thread_executor{};
  auto scope    = engine::async::task_scope{executor};
  auto result   = std::optional<cap::call_outcome>{};
  auto consume  = [&]() -> engine::async::task<void> {
    auto context                = cap::capability_context{};
    context.run_id_             = "01a2595a-7588-7988-8083-c03b5c56b70b";
    context.root_run_id_        = "01a2595a-7588-7988-8083-c03b5c56b70a";
    context.caller_.origin_     = origin;
    context.granted_by_.origin_ = origin;
    result                      = co_await implementation.call(std::move(context), data->root(), limits->root());
  };
  REQUIRE(scope.spawn(consume()));
  REQUIRE(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

constexpr auto root_id   = "01a2595a-7588-7988-8083-c03b5c56b70a";
constexpr auto writer_id = "01a2595a-7588-7988-8083-c03b5c56b70b";

} // namespace

TEST_CASE("a granted bundle records a plan revision under its root run, and the rows read back", "[host][store]") {
  auto       test = bench{};
  auto const run  = test.run(calls_input({put_input(plan_value())}));
  INFO(run.error_json_.value_or("") << run.result_json_.value_or(""));
  REQUIRE(run.status_ == engine::store::run_status::completed);

  auto const result = parse(*run.result_json_);
  auto const reply  = std::string{"/replies/0"};
  CHECK(text_at(result, reply + "/record") == "plan");
  CHECK(text_at(result, reply + "/run_id") == run.id_);
  CHECK(text_at(result, reply + "/key") == "1");
  CHECK(result.root().at_pointer(reply + "/created").and_then([](json::value v) { return v.get<bool>(); }) == true);

  // The record is Centurion's, in its own file beside the engine's database.
  REQUIRE(fs::exists(test.store_file()));
  auto const plan = stored(test.store_file(), run.id_);
  REQUIRE(plan.has_value());
  CHECK(plan->run_id_ == run.id_);
  CHECK(plan->writer_run_id_ == run.id_);
  CHECK(plan->sha256_ == text_at(result, reply + "/sha256"));
  CHECK(plan->content_.steps_.size() == 2);
  CHECK(plan->content_.steps_[1].id_ == "step-2");
  CHECK(plan->content_.steps_[0].paths_ == std::vector<std::string>{"src/a.cpp", "src/b.cpp"});
  CHECK(plan->content_.steps_[0].checks_.at(0).argv_ == std::vector<std::string>{"make", "test"});
  CHECK(test.probe_->puts_.load() == 1);
}

TEST_CASE("a store write that fails after it committed is retried and leaves one row set", "[host][store]") {
  auto test                       = bench{};
  test.probe_->fail_after_commit_ = 1;
  auto const run                  = test.run(calls_input({put_input(plan_value())}, 3));
  INFO(run.error_json_.value_or("") << run.result_json_.value_or(""));
  REQUIRE(run.status_ == engine::store::run_status::completed);

  // Two attempts reached the store; the second found the record and changed nothing.
  CHECK(test.probe_->puts_.load() == 2);
  auto const result = parse(*run.result_json_);
  CHECK(result.root().at_pointer("/replies/0/created").and_then([](json::value v) { return v.get<bool>(); }) == false);
  CHECK(plan_rows(test.store_file()) == 1 * 1000 + 2);
  auto const plan = stored(test.store_file(), run.id_);
  REQUIRE(plan.has_value());
  CHECK(plan->sha256_ == text_at(result, "/replies/0/sha256"));
}

TEST_CASE("replaying a run re-evaluates it from history and does not write again", "[host][store]") {
  auto       test = bench{};
  auto const run  = test.run(calls_input({put_input(plan_value())}));
  REQUIRE(run.status_ == engine::store::run_status::completed);
  REQUIRE(test.probe_->puts_.load() == 1);

  // The engine runs the frozen source against the recorded history: the write is read from the effect it recorded, and the
  // activity is not called again.
  auto const replayed = test.runtime_->replay(run.id_);
  REQUIRE(replayed.has_value());
  INFO(replayed->detail_);
  CHECK(replayed->verdict_ == engine::workflow::replay_verdict::consistent);
  CHECK(replayed->commands_ >= 1);
  CHECK(test.probe_->puts_.load() == 1);
  CHECK(plan_rows(test.store_file()) == 1 * 1000 + 2);

  // The same after a restart: a runtime opened afresh on the same database.
  test.open();
  auto const again = test.runtime_->replay(run.id_);
  REQUIRE(again.has_value());
  CHECK(again->verdict_ == engine::workflow::replay_verdict::consistent);
  CHECK(test.probe_->puts_.load() == 1);
  CHECK(test.settle(run.id_).result_json_ == run.result_json_);
}

TEST_CASE("a run resumed across a restart after its write does not write again", "[host][store]") {
  auto test    = bench{};
  auto started = engine::runtime::start_bundle_run(
      *test.runtime_,
      engine::runtime::bundle_start{.name_        = "store-put-wait",
                                    .input_json_  = std::format(R"({{"call":{}}})",
                                                                [] {
                                                                 auto out = json::writer{};
                                                                 out.value(std::string_view{put_input(plan_value())});
                                                                 return *out.finish();
                                                                }()),
                                    .principal_   = "local",
                                    .request_key_ = test.runtime_->new_identifier()});
  REQUIRE(started.has_value());
  auto const id = started->id_;

  // The write happens, then the run waits for its signal.
  auto const blocked = test.runtime_->run_until_settled(id, std::chrono::seconds{30});
  REQUIRE(blocked.has_value());
  REQUIRE(blocked->outcome_ == engine::scheduler::wait_outcome::blocked);
  CHECK(test.probe_->puts_.load() == 1);
  CHECK(plan_rows(test.store_file()) == 1 * 1000 + 2);

  // A runtime opened afresh resumes the run from its history. The suspended run is consistent under replay.
  test.open();
  auto const midway = test.runtime_->replay(id);
  REQUIRE(midway.has_value());
  INFO(midway->detail_);
  CHECK(midway->verdict_ == engine::workflow::replay_verdict::consistent);
  auto const sent = test.runtime_->signal(
      engine::runtime::signal_send{.run_id_ = id, .name_ = "go", .payload_json_ = R"({"n":1})", .principal_ = "local"});
  REQUIRE(sent.has_value());
  auto const run = test.settle(id);
  INFO(run.error_json_.value_or(""));
  REQUIRE(run.status_ == engine::store::run_status::completed);

  // The resumed evaluation took the write from history: the counter stays at the one write made before the restart.
  CHECK(test.probe_->puts_.load() == 1);
  CHECK(plan_rows(test.store_file()) == 1 * 1000 + 2);
  auto const result = parse(*run.result_json_);
  CHECK(result.root().at_pointer("/stored/created").and_then([](json::value v) { return v.get<bool>(); }) == true);
  auto const plan = stored(test.store_file(), id);
  REQUIRE(plan.has_value());
  CHECK(plan->sha256_ == text_at(result, "/stored/sha256"));

  auto const final_replay = test.runtime_->replay(id);
  REQUIRE(final_replay.has_value());
  CHECK(final_replay->verdict_ == engine::workflow::replay_verdict::consistent);
  CHECK(test.probe_->puts_.load() == 1);
}

TEST_CASE("the same record again changes nothing, and other content under the same key is a conflict", "[host][store]") {
  auto test = bench{};
  // One run, three calls under three activity keys: the first writes, the second repeats it, the third differs.
  auto const run = test.run(calls_input({put_input(plan_value()), put_input(plan_value()), put_input(plan_value(3))}));
  INFO(run.error_json_.value_or("") << run.result_json_.value_or(""));
  REQUIRE(run.status_ == engine::store::run_status::completed);
  auto const result = parse(*run.result_json_);
  CHECK(result.root().at_pointer("/replies/0/created").and_then([](json::value v) { return v.get<bool>(); }) == true);
  CHECK(result.root().at_pointer("/replies/1/created").and_then([](json::value v) { return v.get<bool>(); }) == false);
  CHECK(text_at(result, "/replies/1/sha256") == text_at(result, "/replies/0/sha256"));
  CHECK(result.root().at_pointer("/replies/2/failed").and_then([](json::value v) { return v.get<bool>(); }) == true);
  CHECK(text_at(result, "/replies/2/error").contains("record_conflict"));
  // The conflicting write left the first revision as it was.
  auto const plan = stored(test.store_file(), run.id_);
  REQUIRE(plan.has_value());
  CHECK(plan->content_.steps_.size() == 2);
  CHECK(plan_rows(test.store_file()) == 1 * 1000 + 2);
}

TEST_CASE("revisions of one run are separate rows under their keys", "[host][store]") {
  auto       test = bench{};
  auto const run  = test.run(calls_input({put_input(plan_value(2), "1"), put_input(plan_value(3), "2")}));
  REQUIRE(run.status_ == engine::store::run_status::completed);
  auto const first  = stored(test.store_file(), run.id_, 1);
  auto const second = stored(test.store_file(), run.id_, 2);
  auto const latest = stored(test.store_file(), run.id_, std::nullopt);
  REQUIRE((first && second && latest));
  CHECK(first->content_.steps_.size() == 2);
  CHECK(second->content_.steps_.size() == 3);
  CHECK(latest->revision_ == 2);
}

TEST_CASE("the store sits where the runtime options say: beside the database, or at CENTURION_STORE", "[host][store]") {
  SECTION("beside the engine database by default") {
    auto test = bench{};
    REQUIRE(test.run(calls_input({put_input(plan_value())})).status_ == engine::store::run_status::completed);
    CHECK(fs::exists(test.space_.path("centurion-store.db")));
    CHECK(fs::exists(test.space_.path("centurion.db")));
  }
  SECTION("at CENTURION_STORE when it is set") {
    auto const where = directory{};
    auto const named = where.path("elsewhere.db");
    // The bench passes no file, so the options derive it from the environment.
    auto test = bench{named.string()};
    REQUIRE(test.run(calls_input({put_input(plan_value())})).status_ == engine::store::run_status::completed);
    CHECK(fs::exists(named));
    CHECK_FALSE(fs::exists(test.space_.path("centurion-store.db")));
  }
}

TEST_CASE("runtime_options derives the store from the database path and the environment", "[host][store]") {
  auto const unset = environment{"CENTURION_STORE", std::nullopt};
  auto const space = directory{};
  // No file is given: the capability writes where store::location says, and a run's records end up there.
  auto options = host::runtime_options(space.path("centurion.db"), nullptr);
  auto found   = std::ranges::find(options.capabilities_, "store.put", [](auto const& c) { return c->descriptor().name_; });
  REQUIRE(found != options.capabilities_.end());
  auto const written = invoke(**found, put_input(plan_value()));
  INFO(std::string{written ? "" : written.error().message_});
  REQUIRE(written.has_value());
  CHECK(fs::exists(space.path("centurion-store.db")));
  auto const plan = stored(space.path("centurion-store.db"), root_id);
  REQUIRE(plan.has_value());
  // The run id comes from the call's context, never from the input.
  CHECK(plan->run_id_ == root_id);
  CHECK(plan->writer_run_id_ == writer_id);
}

TEST_CASE("a database of :memory: has no store, so a write fails store_unavailable", "[host][store]") {
  auto const unset   = environment{"CENTURION_STORE", std::nullopt};
  auto       options = host::runtime_options(":memory:", nullptr);
  auto       found   = std::ranges::find(options.capabilities_, "store.put", [](auto const& c) { return c->descriptor().name_; });
  REQUIRE(found != options.capabilities_.end());
  auto const written = invoke(**found, put_input(plan_value()));
  REQUIRE_FALSE(written.has_value());
  CHECK(written.error().code_ == "store_unavailable");
  CHECK(written.error().message_.contains("no store"));
}

TEST_CASE("a call is refused for its origin, its grant and its input, and nothing is written", "[host][store]") {
  auto const space = directory{};
  auto const file  = space.path("store.db");
  auto const probe = std::make_shared<sc::probe>();
  auto       store = sc::make(sc::options{.file_ = file, .identity_ = engine_identity(file), .probe_ = probe});
  auto const code  = [&](cap::call_outcome const& outcome) {
    REQUIRE_FALSE(outcome.has_value());
    return outcome.error().code_;
  };

  SECTION("code that is not an installed bundle's") {
    CHECK(code(invoke(*store, put_input(plan_value()), R"({"records":["plan"]})", engine::store::workflow_origin::generated)) ==
          "store_admission_refused");
  }
  SECTION("a grant with another key, no key or no kinds") {
    CHECK(code(invoke(*store, put_input(plan_value()), R"({"records":["plan"],"extra":1})")) == "store_admission_refused");
    CHECK(code(invoke(*store, put_input(plan_value()), R"({})")) == "store_admission_refused");
    CHECK(code(invoke(*store, put_input(plan_value()), R"({"records":[]})")) == "store_admission_refused");
    CHECK(code(invoke(*store, put_input(plan_value()), R"({"records":["plan","plan"]})")) == "store_admission_refused");
    CHECK(code(invoke(*store, put_input(plan_value()), R"({"records":["note"]})")) == "store_admission_refused");
  }
  SECTION("an input with another key or a missing one") {
    CHECK(code(invoke(*store, R"({"record":"plan","key":"1","value":{},"extra":true})")) == "invalid_input");
    CHECK(code(invoke(*store, R"({"record":"plan","key":"1"})")) == "invalid_input");
    CHECK(code(invoke(*store, R"({"record":"plan","key":1,"value":{}})")) == "invalid_input");
  }
  SECTION("a kind the store does not keep") {
    CHECK(code(invoke(*store, put_input(plan_value(), "1", "note"))) == "invalid_input");
  }
  SECTION("a value that is not the kind's shape") {
    CHECK(code(invoke(*store, put_input(R"({"summary":"x","steps":[]})"))) == "invalid_input");
    CHECK(code(invoke(*store, put_input(R"({"summary":"x"})"))) == "invalid_input");
    CHECK(code(invoke(*store, put_input(R"({"summary":"x","steps":[],"extra":1})"))) == "invalid_input");
    CHECK(code(invoke(*store, put_input(R"({"summary":7,"steps":[]})"))) == "invalid_input");
    auto step = std::string{R"({"id":"a","title":"t","commit":"c","instructions":"i","paths":[],"checks":[]})"};
    CHECK(code(invoke(*store, put_input(R"({"summary":"x","steps":[)" + step + "," + step + "]}"))) == "invalid_input");
    auto unknown = step;
    unknown.insert(unknown.size() - 1, R"(,"extra":1)");
    CHECK(code(invoke(*store, put_input(R"({"summary":"x","steps":[)" + unknown + "]}"))) == "invalid_input");
  }
  SECTION("a key that is not a revision") {
    for (auto const* key : {"0", "01", "-1", "a", "1.5", "1234567890"}) {
      CAPTURE(key);
      CHECK(code(invoke(*store, put_input(plan_value(), key))) == "invalid_input");
    }
  }
  SECTION("a value over the byte bound") {
    auto const big = std::string{R"({"summary":")"} + std::string(sc::max_value_bytes, 'x') + R"(","steps":[]})";
    CHECK(code(invoke(*store, put_input(big))) == "invalid_input");
  }
  SECTION("more steps than a plan may have") {
    CHECK(code(invoke(*store, put_input(plan_value(13)))) == "invalid_input");
  }
  CHECK(probe->puts_.load() == 0);
  CHECK_FALSE(fs::exists(file));
}

TEST_CASE("a run without the grant, or with code of another origin, writes nothing", "[host][store]") {
  auto       test    = bench{};
  auto const started = engine::runtime::start_script_run(
      *test.runtime_, engine::runtime::script_start{.source_         = R"lua(
local body, failure = workflow.try_activity("put", "centurion.store@1", ')lua" +
                                                                       put_input(plan_value()) + R"lua(')
return workflow.complete(json.encode({ failed = body == nil, error = failure }))
)lua",
                                                    .name_           = "store-without-grant",
                                                    .engine_version_ = "lua-5.5-v11",
                                                    .principal_      = "local",
                                                    .request_key_    = test.runtime_->new_identifier(),
                                                    .grants_         = {}});
  REQUIRE(started.has_value());
  auto const run = test.settle(started->id_);
  REQUIRE(run.result_json_.has_value());
  auto const result = parse(*run.result_json_);
  CHECK(result.root().at_pointer("/failed").and_then([](json::value v) { return v.get<bool>(); }) == true);
  CHECK(text_at(result, "/error").contains("capability_not_granted"));
  CHECK(test.probe_->puts_.load() == 0);
  CHECK_FALSE(fs::exists(test.store_file()));
}

TEST_CASE("the regular Centurion runtime checks store.put's limits against their closed schema", "[host][store]") {
  auto const options = host::runtime_options(":memory:", nullptr);
  REQUIRE(options.grant_policy_);
  auto const grant = [](std::string limits) {
    return std::array{engine::store::capability_grant{.capability_ = "store.put", .limits_json_ = std::move(limits)}};
  };
  CHECK(options.grant_policy_("local", grant(R"({"records":["plan"]})")).has_value());
  CHECK_FALSE(options.grant_policy_("local", grant("{}")).has_value());
  CHECK_FALSE(options.grant_policy_("local", grant(R"({"records":[]})")).has_value());
  CHECK_FALSE(options.grant_policy_("local", grant(R"({"records":["plan"],"extra":1})")).has_value());
  CHECK_FALSE(options.grant_policy_("local", grant(R"({"records":["note"]})")).has_value());
  CHECK_FALSE(options.grant_policy_("local", grant(R"({"records":"plan"})")).has_value());
}

TEST_CASE("the store activity is registered, authorized and refused a second time", "[host][store]") {
  auto executor   = engine::async::thread_executor{};
  auto extensions = host::make_extensions(executor);
  REQUIRE(extensions.has_value());
  REQUIRE(host::add_store_activity(**extensions).has_value());
  CHECK_FALSE(host::add_store_activity(**extensions).has_value());
  auto const options = host::runtime_options(":memory:", *extensions);
  auto const found   = std::ranges::find(options.capabilities_, "store.put", [](auto const& c) { return c->descriptor().name_; });
  REQUIRE(found != options.capabilities_.end());
  // A retry calls it again, which is safe because the same record again changes nothing.
  CHECK((*found)->descriptor().default_ == cap::call_default::run_again);
  CHECK((*found)->descriptor().version_ == 1);
}

namespace {

/// The JSON text of a gate value.
auto gate_value(std::string_view summary = "Review the change before the merge step.") -> std::string {
  return std::format(R"({{"name":"review","summary":"{}","answers":["approve","reject"]}})", summary);
}

/// The JSON text of a gate settlement value.
auto settlement_value(std::string_view decision = "approve", std::optional<std::string_view> answer = std::nullopt)
    -> std::string {
  return answer ? std::format(R"({{"decision":"{}","answer_id":"{}"}})", decision, *answer)
                : std::format(R"({{"decision":"{}"}})", decision);
}

auto flag(json::document const& document, std::string_view pointer) -> bool {
  return document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<bool>(); }).value_or(false);
}

/// The gate and its settlement as the store holds them, found by the root run and the run that wrote them.
struct stored_gate_state {
  std::optional<store::stored_gate>            gate_;
  std::optional<store::stored_gate_settlement> settlement_;
};

auto stored_gate(fs::path const& file, std::string_view run_id, std::string_view key) -> stored_gate_state {
  auto reader = store::open_reader(file, engine_identity(file));
  REQUIRE(reader.has_value());
  auto state = stored_gate_state{};
  if (!*reader) {
    return state;
  }
  auto gate = store::get_gate((*reader)->connection_, run_id, run_id, key);
  REQUIRE(gate.has_value());
  state.gate_     = std::move(*gate);
  auto settlement = store::get_gate_settlement((*reader)->connection_, run_id, run_id, key);
  REQUIRE(settlement.has_value());
  state.settlement_ = std::move(*settlement);
  return state;
}

} // namespace

TEST_CASE("a granted bundle records a gate and then its settlement under its own keys", "[host][store][gate]") {
  auto       test = bench{};
  auto const run  = test.run(calls_input({put_input(gate_value(), "phase-1.gate-1", "gate"),
                                          put_input(settlement_value("reject"), "phase-1.gate-1", "gate_settlement")}));
  INFO(run.error_json_.value_or("") << run.result_json_.value_or(""));
  REQUIRE(run.status_ == engine::store::run_status::completed);

  auto const result = parse(*run.result_json_);
  CHECK(text_at(result, "/replies/0/record") == "gate");
  CHECK(text_at(result, "/replies/0/key") == "phase-1.gate-1");
  CHECK(flag(result, "/replies/0/created"));
  CHECK(text_at(result, "/replies/1/record") == "gate_settlement");
  CHECK(flag(result, "/replies/1/created"));

  auto const state = stored_gate(test.store_file(), run.id_, "phase-1.gate-1");
  REQUIRE(state.gate_.has_value());
  CHECK(state.gate_->content_.name_ == "review");
  CHECK(state.gate_->content_.summary_ == "Review the change before the merge step.");
  CHECK(state.gate_->content_.answers_ == std::vector<std::string>{"approve", "reject"});
  CHECK(state.gate_->sha256_ == text_at(result, "/replies/0/sha256"));
  REQUIRE(state.settlement_.has_value());
  CHECK(state.settlement_->content_.decision_ == "reject");
  CHECK_FALSE(state.settlement_->content_.answer_id_.has_value());
  CHECK(state.settlement_->sha256_ == text_at(result, "/replies/1/sha256"));
}

TEST_CASE("a settlement names the answer the engine's answer pointed at", "[host][store][gate]") {
  auto       test = bench{};
  auto const run =
      test.run(calls_input({put_input(gate_value(), "phase-1.gate-1", "gate"),
                            put_input(settlement_value("approve", "answer-1"), "phase-1.gate-1", "gate_settlement")}));
  REQUIRE(run.status_ == engine::store::run_status::completed);
  auto const state = stored_gate(test.store_file(), run.id_, "phase-1.gate-1");
  REQUIRE(state.settlement_.has_value());
  CHECK(state.settlement_->content_.answer_id_ == std::optional<std::string>{"answer-1"});
}

TEST_CASE("a gate and a settlement repeat as no-ops, and other content is a conflict", "[host][store][gate]") {
  auto       test = bench{};
  auto const run =
      test.run(calls_input({put_input(gate_value(), "phase-1.gate-1", "gate"), put_input(gate_value(), "phase-1.gate-1", "gate"),
                            put_input(gate_value("Another summary."), "phase-1.gate-1", "gate"),
                            put_input(settlement_value("approve"), "phase-1.gate-1", "gate_settlement"),
                            put_input(settlement_value("approve"), "phase-1.gate-1", "gate_settlement"),
                            put_input(settlement_value("reject"), "phase-1.gate-1", "gate_settlement")}));
  INFO(run.error_json_.value_or("") << run.result_json_.value_or(""));
  REQUIRE(run.status_ == engine::store::run_status::completed);
  auto const result = parse(*run.result_json_);
  CHECK(flag(result, "/replies/0/created"));
  CHECK_FALSE(flag(result, "/replies/1/created"));
  CHECK(flag(result, "/replies/2/failed"));
  CHECK(text_at(result, "/replies/2/error").contains("record_conflict"));
  CHECK(flag(result, "/replies/3/created"));
  CHECK_FALSE(flag(result, "/replies/4/created"));
  CHECK(flag(result, "/replies/5/failed"));
  CHECK(text_at(result, "/replies/5/error").contains("record_conflict"));
  // The conflicting writes left the first rows as they were.
  auto const state = stored_gate(test.store_file(), run.id_, "phase-1.gate-1");
  REQUIRE((state.gate_ && state.settlement_));
  CHECK(state.gate_->content_.summary_ == "Review the change before the merge step.");
  CHECK(state.settlement_->content_.decision_ == "approve");
}

TEST_CASE("a settlement for a gate that was never recorded is refused", "[host][store][gate]") {
  auto       test = bench{};
  auto const run  = test.run(calls_input({put_input(settlement_value("approve"), "phase-1.gate-1", "gate_settlement")}));
  REQUIRE(run.status_ == engine::store::run_status::completed);
  auto const result = parse(*run.result_json_);
  CHECK(flag(result, "/replies/0/failed"));
  CHECK(text_at(result, "/replies/0/error").contains("invalid_input"));
}

TEST_CASE("a workflow cannot write an answer, a note or a snapshot, whatever it is granted", "[host][store][gate]") {
  auto const space = directory{};
  auto const file  = space.path("store.db");
  auto const probe = std::make_shared<sc::probe>();
  auto       store = sc::make(sc::options{.file_ = file, .identity_ = engine_identity(file), .probe_ = probe});
  auto const code  = [&](cap::call_outcome const& outcome) {
    REQUIRE_FALSE(outcome.has_value());
    return outcome.error().code_;
  };
  auto const everything =
      R"({"records":["plan","gate","gate_settlement","delivery_request","pull_request","review","decision"]})";
  for (auto const* kind : {"gate_answer", "steering_note", "workspace_snapshot"}) {
    CAPTURE(kind);
    CHECK(code(invoke(*store, put_input(R"({"decision":"approve"})", "phase-1.gate-1", kind), everything)) ==
          "record_not_writable");
    // A grant cannot name them either.
    auto const grant = std::format(R"({{"records":["{}"]}})", kind);
    CHECK(code(invoke(*store, put_input(R"({"decision":"approve"})", "phase-1.gate-1", kind), grant)) ==
          "store_admission_refused");
  }
  CHECK(probe->puts_.load() == 0);
  CHECK_FALSE(fs::exists(file));
}

TEST_CASE("a gate or a settlement that breaks its shape or its key is refused and nothing is written", "[host][store][gate]") {
  auto const space = directory{};
  auto const file  = space.path("store.db");
  auto const probe = std::make_shared<sc::probe>();
  auto       store = sc::make(sc::options{.file_ = file, .identity_ = engine_identity(file), .probe_ = probe});
  auto const grant = R"({"records":["plan","gate","gate_settlement"]})";
  auto const code  = [&](std::string_view input) {
    auto const outcome = invoke(*store, input, grant);
    REQUIRE_FALSE(outcome.has_value());
    return outcome.error().code_;
  };
  SECTION("a gate value") {
    CHECK(code(put_input(R"({"name":"review","summary":"s"})", "phase-1.gate-1", "gate")) == "invalid_input");
    CHECK(code(put_input(R"({"name":"review","summary":"s","answers":["approve"],"extra":1})", "phase-1.gate-1", "gate")) ==
          "invalid_input");
    CHECK(code(put_input(R"({"name":"Review","summary":"s","answers":["approve"]})", "phase-1.gate-1", "gate")) ==
          "invalid_input");
    CHECK(code(put_input(R"({"name":"review","summary":"","answers":["approve"]})", "phase-1.gate-1", "gate")) ==
          "invalid_input");
    CHECK(code(put_input(R"({"name":"review","summary":"s","answers":[]})", "phase-1.gate-1", "gate")) == "invalid_input");
    CHECK(code(put_input(R"({"name":"review","summary":"s","answers":["a","a"]})", "phase-1.gate-1", "gate")) == "invalid_input");
    CHECK(code(put_input(R"({"name":"review","summary":"s","answers":[1]})", "phase-1.gate-1", "gate")) == "invalid_input");
  }
  SECTION("a gate value that names a publication") {
    auto const gate = [](std::string_view publication) {
      return std::format(R"({{"name":"pr","summary":"s","answers":["approve","reject"],"publication":{}}})", publication);
    };
    CHECK(code(put_input(gate("7"), "phase-1.gate-1", "gate")) == "invalid_input");
    CHECK(code(put_input(gate(R"("")"), "phase-1.gate-1", "gate")) == "invalid_input");
  }
  SECTION("a settlement value") {
    CHECK(code(put_input("{}", "phase-1.gate-1", "gate_settlement")) == "invalid_input");
    CHECK(code(put_input(R"({"decision":"approve","extra":1})", "phase-1.gate-1", "gate_settlement")) == "invalid_input");
    CHECK(code(put_input(R"({"decision":"Approve"})", "phase-1.gate-1", "gate_settlement")) == "invalid_input");
    CHECK(code(put_input(R"({"decision":"approve","answer_id":7})", "phase-1.gate-1", "gate_settlement")) == "invalid_input");
    CHECK(code(put_input(R"({"answer_id":"a"})", "phase-1.gate-1", "gate_settlement")) == "invalid_input");
  }
  SECTION("a key that is not a gate key") {
    for (auto const* key :
         {"1", "gate-1", "phase-1", "phase-.gate-1", "phase-1.gate-", "phase-1.gate-1x", "phase-1234567.gate-1"}) {
      CAPTURE(key);
      CHECK(code(put_input(gate_value(), key, "gate")) == "invalid_input");
      CHECK(code(put_input(settlement_value(), key, "gate_settlement")) == "invalid_input");
    }
  }
  CHECK(probe->puts_.load() == 0);
  CHECK_FALSE(fs::exists(file));
}

TEST_CASE("the regular Centurion runtime checks store.put's kinds and store.read's limits", "[host][store]") {
  auto const options = host::runtime_options(":memory:", nullptr);
  REQUIRE(options.grant_policy_);
  auto const put = [](std::string limits) {
    return std::array{engine::store::capability_grant{.capability_ = "store.put", .limits_json_ = std::move(limits)}};
  };
  auto const read = [](std::string limits) {
    return std::array{engine::store::capability_grant{.capability_ = "store.read", .limits_json_ = std::move(limits)}};
  };
  CHECK(options.grant_policy_("local", put(R"({"records":["plan","gate","gate_settlement"]})")).has_value());
  CHECK_FALSE(options.grant_policy_("local", put(R"({"records":["gate_answer"]})")).has_value());
  CHECK_FALSE(options.grant_policy_("local", put(R"({"records":["steering_note"]})")).has_value());
  CHECK_FALSE(options.grant_policy_("local", put(R"({"records":["workspace_snapshot"]})")).has_value());

  CHECK(options.grant_policy_("local", read(R"({"records":["gate_answer"]})")).has_value());
  CHECK(options.grant_policy_("local", read(R"({"records":["gate_answer","steering_note"]})")).has_value());
  CHECK_FALSE(options.grant_policy_("local", read(R"({"records":["plan"]})")).has_value());
  CHECK_FALSE(options.grant_policy_("local", read(R"({"records":["gate"]})")).has_value());
  CHECK_FALSE(options.grant_policy_("local", read("{}")).has_value());
  CHECK_FALSE(options.grant_policy_("local", read(R"({"records":[]})")).has_value());
  CHECK_FALSE(options.grant_policy_("local", read(R"({"records":["steering_note","steering_note"]})")).has_value());
  CHECK_FALSE(options.grant_policy_("local", read(R"({"records":["steering_note"],"extra":1})")).has_value());
}

TEST_CASE("a store that belongs to another engine database refuses a host's write", "[host][store][gate]") {
  auto test = bench{};
  {
    auto other = store::open_writer(test.store_file(), "/somewhere/else/centurion.db");
    REQUIRE(other.has_value());
  }
  auto const run = test.run(calls_input({put_input(plan_value())}));
  REQUIRE(run.status_ == engine::store::run_status::completed);
  auto const result = parse(*run.result_json_);
  CHECK(flag(result, "/replies/0/failed"));
  CHECK(text_at(result, "/replies/0/error").contains("store_mismatch"));
  CHECK(plan_rows(test.store_file(), "/somewhere/else/centurion.db") == 0);
}

namespace {

/// The JSON text of a delivery request value.
auto request_value(std::string_view prompt = "Add two files.") -> std::string {
  return std::format(
      R"({{"prompt":"{}","spec_path":"docs/spec.md","branch":"feat/chain","shape_name":"baseline","max_rounds":2,"fix_rounds":1,"max_revisions":3,"attempt_budget":4096,"budget_micro_usd":2500000,"max_call_micro_usd":500000,"lenses":["correctness","risk"],"block_on_major":false}})",
      prompt);
}

/// The JSON text of a pull request value.
auto pull_request_value(std::string_view title = "Add two files", bool head = true) -> std::string {
  return std::format(
      R"({{"verdict":"done","reason":"every acceptance check passed","title":"{}","body":"## Summary\nAdd two files.","branch":"feat/chain"{}}})",
      title, head ? std::format(R"(,"head":"{}")", std::string(40, 'a')) : std::string{});
}

/// The JSON text of a review value with one finding.
auto review_value(std::string_view summary = "One finding.") -> std::string {
  return std::format(
      R"({{"actor":"centurion-delivery-review@1","summary":"{}","lenses":["correctness","risk"],"truncated":false,"files_changed":2,"findings":[{{"severity":"blocking","scope":"build","title":"Wrong","detail":"Line one.\nLine two.","path":"a.txt","line":3,"lens":"risk"}}]}})",
      summary);
}

/// The JSON text of a decision value.
auto decision_value(std::string_view action = "rework_build") -> std::string {
  return std::format(
      R"({{"action":"{}","reason":"an acceptance check failed: files-exist","blocking":1,"acceptance":[{{"name":"build","passed":true}},{{"name":"files-exist","passed":false}}],"steps":[{{"id":"one","passed":true,"commit":"{}"}},{{"id":"two","passed":false,"failure":"checks_failed"}}],"rework":{{"summary":"One check failed.","findings":[{{"severity":"blocking","scope":"build","title":"Acceptance check failed: files-exist","detail":"The check did not pass."}}]}}}})",
      action, std::string(40, 'b'));
}

} // namespace

TEST_CASE("a granted bundle records the pull request, a review and a decision under its own keys", "[host][store][delivery]") {
  auto       test = bench{};
  auto const run  = test.run(
      calls_input({put_input(pull_request_value(), "pr", "pull_request"), put_input(review_value(), "1", "review"),
                   put_input(decision_value(), "1", "decision"), put_input(decision_value("escalate"), "2", "decision")}));
  INFO(run.error_json_.value_or("") << run.result_json_.value_or(""));
  REQUIRE(run.status_ == engine::store::run_status::completed);
  auto const result = parse(*run.result_json_);
  CHECK(text_at(result, "/replies/0/record") == "pull_request");
  CHECK(text_at(result, "/replies/0/key") == "pr");
  CHECK(text_at(result, "/replies/1/record") == "review");
  CHECK(text_at(result, "/replies/2/record") == "decision");
  for (auto index = 0; index < 4; ++index) {
    CHECK(flag(result, std::format("/replies/{}/created", index)));
  }

  auto reader = store::open_reader(test.store_file(), engine_identity(test.store_file()));
  REQUIRE(reader.has_value());
  REQUIRE(reader->has_value());
  auto&      connection = (*reader)->connection_;
  auto const requests   = store::list_pull_requests(connection, run.id_, std::nullopt);
  REQUIRE(requests.has_value());
  REQUIRE(requests->size() == 1);
  CHECK(requests->front().writer_run_id_ == run.id_);
  CHECK(requests->front().sha256_ == text_at(result, "/replies/0/sha256"));
  CHECK(requests->front().content_.title_ == "Add two files");
  CHECK(requests->front().content_.head_ == std::optional<std::string>{std::string(40, 'a')});
  auto const reviews = store::list_reviews(connection, run.id_, std::nullopt, std::nullopt);
  REQUIRE(reviews.has_value());
  REQUIRE(reviews->size() == 1);
  CHECK(reviews->front().round_ == 1);
  CHECK(reviews->front().content_.lenses_ == std::vector<std::string>{"correctness", "risk"});
  REQUIRE(reviews->front().content_.findings_.size() == 1);
  CHECK(reviews->front().content_.findings_[0].detail_ == "Line one.\nLine two.");
  CHECK(reviews->front().content_.findings_[0].line_ == std::optional<std::int64_t>{3});
  auto const decisions = store::list_decisions(connection, run.id_, std::nullopt, std::nullopt);
  REQUIRE(decisions.has_value());
  REQUIRE(decisions->size() == 2);
  CHECK(decisions->at(0).round_ == 1);
  CHECK(decisions->at(0).content_.steps_.at(1).failure_ == std::optional<std::string>{"checks_failed"});
  CHECK(decisions->at(0).content_.acceptance_.at(1).passed_ == false);
  CHECK(decisions->at(1).content_.action_ == "escalate");
}

TEST_CASE("a granted bundle records the delivery request under its own key, once", "[host][store][delivery][request]") {
  auto       test = bench{};
  auto const run  = test.run(calls_input({put_input(request_value(), "request", "delivery_request"),
                                          put_input(request_value(), "request", "delivery_request"),
                                          put_input(request_value("Another task."), "request", "delivery_request")}));
  INFO(run.error_json_.value_or("") << run.result_json_.value_or(""));
  REQUIRE(run.status_ == engine::store::run_status::completed);
  auto const result = parse(*run.result_json_);
  CHECK(text_at(result, "/replies/0/record") == "delivery_request");
  CHECK(text_at(result, "/replies/0/key") == "request");
  CHECK(flag(result, "/replies/0/created"));
  CHECK_FALSE(flag(result, "/replies/1/created"));
  CHECK(flag(result, "/replies/2/failed"));
  CHECK(text_at(result, "/replies/2/error").contains("record_conflict"));

  auto reader = store::open_reader(test.store_file(), engine_identity(test.store_file()));
  REQUIRE((reader.has_value() && reader->has_value()));
  auto const requests = store::list_delivery_requests((*reader)->connection_, run.id_, std::nullopt);
  REQUIRE(requests.has_value());
  REQUIRE(requests->size() == 1);
  CHECK(requests->front().writer_run_id_ == run.id_);
  CHECK(requests->front().sha256_ == text_at(result, "/replies/0/sha256"));
  CHECK(requests->front().content_.prompt_ == "Add two files.");
  CHECK(requests->front().content_.budget_micro_usd_ == 2'500'000);
}

TEST_CASE("a delivery request holds its revisions limit, and another limit under the key is a conflict",
          "[host][store][delivery][request]") {
  auto const other = [] {
    auto text = request_value();
    auto at   = text.find(R"("max_revisions":3)");
    REQUIRE(at != std::string::npos);
    text.replace(at, 17, R"("max_revisions":4)");
    return text;
  }();
  auto       test = bench{};
  auto const run  = test.run(
      calls_input({put_input(request_value(), "request", "delivery_request"),
                   put_input(request_value(), "request", "delivery_request"), put_input(other, "request", "delivery_request")}));
  INFO(run.error_json_.value_or("") << run.result_json_.value_or(""));
  REQUIRE(run.status_ == engine::store::run_status::completed);
  auto const result = parse(*run.result_json_);
  CHECK(flag(result, "/replies/0/created"));
  CHECK_FALSE(flag(result, "/replies/1/created"));
  CHECK(flag(result, "/replies/2/failed"));
  CHECK(text_at(result, "/replies/2/error").contains("record_conflict"));

  auto reader = store::open_reader(test.store_file(), engine_identity(test.store_file()));
  REQUIRE((reader.has_value() && reader->has_value()));
  auto const requests = store::list_delivery_requests((*reader)->connection_, run.id_, std::nullopt);
  REQUIRE(requests.has_value());
  REQUIRE(requests->size() == 1);
  CHECK(requests->front().content_.max_revisions_ == 3);
}

TEST_CASE("a delivery request that breaks its shape, its bounds or its key is refused and nothing is written",
          "[host][store][delivery][request]") {
  auto const space = directory{};
  auto const file  = space.path("store.db");
  auto const probe = std::make_shared<sc::probe>();
  auto       store = sc::make(sc::options{.file_ = file, .identity_ = engine_identity(file), .probe_ = probe});
  auto const grant = R"({"records":["delivery_request"]})";
  auto const code  = [&](std::string_view input) {
    auto const outcome = invoke(*store, input, grant);
    REQUIRE_FALSE(outcome.has_value());
    return outcome.error().code_;
  };
  auto const with = [](std::string_view from, std::string_view to) {
    auto text = request_value();
    auto at   = text.find(from);
    REQUIRE(at != std::string::npos);
    text.replace(at, from.size(), to);
    return text;
  };
  CHECK(code(put_input(request_value(), "pr", "delivery_request")) == "invalid_input");
  CHECK(code(put_input(request_value(), "1", "delivery_request")) == "invalid_input");
  CHECK(code(put_input(R"({"prompt":"p"})", "request", "delivery_request")) == "invalid_input");
  CHECK(code(put_input(with(R"("block_on_major":false)", R"("block_on_major":false,"extra":1)"), "request",
                       "delivery_request")) == "invalid_input");
  CHECK(code(put_input(with(R"("max_rounds":2)", R"("max_rounds":"2")"), "request", "delivery_request")) == "invalid_input");
  CHECK(code(put_input(with(R"("max_rounds":2)", R"("max_rounds":9)"), "request", "delivery_request")) == "invalid_input");
  CHECK(code(put_input(with(R"("max_revisions":3)", R"("max_revisions":9)"), "request", "delivery_request")) == "invalid_input");
  CHECK(code(put_input(with(R"("max_revisions":3,)", ""), "request", "delivery_request")) == "invalid_input");
  CHECK(code(put_input(with(R"("budget_micro_usd":2500000)", R"("budget_micro_usd":0)"), "request", "delivery_request")) ==
        "invalid_input");
  CHECK(code(put_input(with(R"("lenses":["correctness","risk"])", R"("lenses":[])"), "request", "delivery_request")) ==
        "invalid_input");
  CHECK(code(put_input(with(R"("lenses":["correctness","risk"])", R"("lenses":["a","b","c","d"])"), "request",
                       "delivery_request")) == "invalid_input");
  CHECK(code(put_input(with(R"("block_on_major":false)", R"("block_on_major":"no")"), "request", "delivery_request")) ==
        "invalid_input");
  CHECK(code(put_input(with("Add two files.", ""), "request", "delivery_request")) == "invalid_input");
  auto const not_granted = invoke(*store, put_input(request_value(), "request", "delivery_request"), R"({"records":["review"]})");
  REQUIRE_FALSE(not_granted.has_value());
  CHECK(not_granted.error().code_ == "record_not_granted");
  CHECK(probe->puts_.load() == 0);
  CHECK_FALSE(fs::exists(file));
}

TEST_CASE("the delivery records repeat as no-ops, and other content is a conflict", "[host][store][delivery]") {
  auto       test = bench{};
  auto const run  = test.run(
      calls_input({put_input(pull_request_value(), "pr", "pull_request"), put_input(pull_request_value(), "pr", "pull_request"),
                   put_input(pull_request_value("Another title"), "pr", "pull_request"), put_input(review_value(), "1", "review"),
                   put_input(review_value(), "1", "review"), put_input(review_value("Other."), "1", "review"),
                   put_input(decision_value(), "1", "decision"), put_input(decision_value(), "1", "decision"),
                   put_input(decision_value("rework_plan"), "1", "decision")}));
  INFO(run.error_json_.value_or("") << run.result_json_.value_or(""));
  REQUIRE(run.status_ == engine::store::run_status::completed);
  auto const result = parse(*run.result_json_);
  for (auto const first : {0, 3, 6}) {
    CHECK(flag(result, std::format("/replies/{}/created", first)));
    CHECK_FALSE(flag(result, std::format("/replies/{}/created", first + 1)));
    CHECK(flag(result, std::format("/replies/{}/failed", first + 2)));
    CHECK(text_at(result, std::format("/replies/{}/error", first + 2)).contains("record_conflict"));
  }
  auto reader = store::open_reader(test.store_file(), engine_identity(test.store_file()));
  REQUIRE((reader.has_value() && reader->has_value()));
  auto const reviews = store::list_reviews((*reader)->connection_, run.id_, std::nullopt, std::nullopt);
  REQUIRE(reviews.has_value());
  REQUIRE(reviews->size() == 1);
  CHECK(reviews->front().content_.summary_ == "One finding.");
  auto const decisions = store::list_decisions((*reader)->connection_, run.id_, std::nullopt, std::nullopt);
  REQUIRE(decisions.has_value());
  CHECK(decisions->front().content_.action_ == "rework_build");
}

TEST_CASE("a delivery record that breaks its shape, its bounds or its key is refused and nothing is written",
          "[host][store][delivery]") {
  auto const space = directory{};
  auto const file  = space.path("store.db");
  auto const probe = std::make_shared<sc::probe>();
  auto       store = sc::make(sc::options{.file_ = file, .identity_ = engine_identity(file), .probe_ = probe});
  auto const grant = R"({"records":["pull_request","review","decision"]})";
  auto const code  = [&](std::string_view input) {
    auto const outcome = invoke(*store, input, grant);
    REQUIRE_FALSE(outcome.has_value());
    return outcome.error().code_;
  };
  SECTION("a pull request") {
    CHECK(code(put_input(R"({"verdict":"done","reason":"r","title":"t","body":"b"})", "pr", "pull_request")) == "invalid_input");
    CHECK(code(put_input(R"({"verdict":"maybe","reason":"r","title":"t","body":"b","branch":"x"})", "pr", "pull_request")) ==
          "invalid_input");
    CHECK(code(put_input(R"({"verdict":"done","reason":"r","title":"t","body":"b","branch":"x","head":"abc"})", "pr",
                         "pull_request")) == "invalid_input");
    CHECK(code(put_input(R"({"verdict":"done","reason":"r","title":"t","body":"b","branch":"x","extra":1})", "pr",
                         "pull_request")) == "invalid_input");
    CHECK(code(put_input(R"({"verdict":"done","reason":"r","title":"two\nlines","body":"b","branch":"x"})", "pr",
                         "pull_request")) == "invalid_input");
    // The key is `pr` and nothing else.
    CHECK(code(put_input(pull_request_value(), "1", "pull_request")) == "invalid_input");
    CHECK(code(put_input(pull_request_value(), "PR", "pull_request")) == "invalid_input");
  }
  SECTION("a review") {
    CHECK(code(put_input(R"({"actor":"a@1","summary":"s","lenses":[],"truncated":false})", "1", "review")) == "invalid_input");
    CHECK(code(put_input(R"({"actor":"a@1","summary":"s","lenses":[],"truncated":"no","findings":[]})", "1", "review")) ==
          "invalid_input");
    CHECK(code(put_input(R"({"actor":"a@1","summary":"s","lenses":["a","b","c","d"],"truncated":false,"findings":[]})", "1",
                         "review")) == "invalid_input");
    CHECK(
        code(put_input(
            R"({"actor":"a@1","summary":"s","lenses":[],"truncated":false,"findings":[{"severity":"fatal","scope":"build","title":"t","detail":"d"}]})",
            "1", "review")) == "invalid_input");
    CHECK(
        code(put_input(
            R"({"actor":"a@1","summary":"s","lenses":[],"truncated":false,"findings":[{"severity":"nit","scope":"build","title":"t","detail":"d","extra":1}]})",
            "1", "review")) == "invalid_input");
    CHECK(
        code(put_input(
            R"({"actor":"a@1","summary":"s","lenses":[],"truncated":false,"findings":[{"severity":"nit","scope":"build","title":"t","detail":"d","line":"3"}]})",
            "1", "review")) == "invalid_input");
    for (auto const* key : {"0", "01", "100", "a", "-1"}) {
      CAPTURE(key);
      CHECK(code(put_input(review_value(), key, "review")) == "invalid_input");
    }
  }
  SECTION("a decision") {
    CHECK(code(put_input(R"({"action":"done","reason":"r","blocking":0,"acceptance":[]})", "1", "decision")) == "invalid_input");
    CHECK(code(put_input(R"({"action":"retry","reason":"r","blocking":0,"acceptance":[],"steps":[]})", "1", "decision")) ==
          "invalid_input");
    CHECK(code(put_input(R"({"action":"done","reason":"r","blocking":"0","acceptance":[],"steps":[]})", "1", "decision")) ==
          "invalid_input");
    CHECK(code(put_input(R"({"action":"done","reason":"r","blocking":0,"acceptance":[{"name":"n"}],"steps":[]})", "1",
                         "decision")) == "invalid_input");
    CHECK(code(put_input(
              R"({"action":"done","reason":"r","blocking":0,"acceptance":[],"steps":[{"id":"s","passed":true,"extra":1}]})", "1",
              "decision")) == "invalid_input");
    CHECK(code(put_input(
              R"({"action":"done","reason":"r","blocking":0,"acceptance":[],"steps":[],"rework":{"summary":"s","findings":[]}})",
              "1", "decision")) == "invalid_input");
    CHECK(code(put_input(decision_value(), "0", "decision")) == "invalid_input");
  }
  SECTION("a kind that is not granted") {
    auto const only_review = R"({"records":["review"]})";
    auto const outcome     = invoke(*store, put_input(decision_value(), "1", "decision"), only_review);
    REQUIRE_FALSE(outcome.has_value());
    CHECK(outcome.error().code_ == "record_not_granted");
  }
  CHECK(probe->puts_.load() == 0);
  CHECK_FALSE(fs::exists(file));
}

namespace {

/// The JSON text of an eval case value with one pass scorer and one score.
auto eval_case_value(std::string_view name = "first", std::string_view verdict = "pass", bool passed = true) -> std::string {
  return std::format(
      R"({{"name":"{}","verdict":"{}","scores":[{{"name":"exact","kind":"pass","passed":{},"met":{}}},{{"name":"close","kind":"score","score":0.75,"threshold":0.5,"met":true,"note":"near"}}]}})",
      name, verdict, passed ? "true" : "false", passed ? "true" : "false");
}

/// The JSON text of an eval summary value.
auto eval_summary_value(int passed = 1, int failed = 0) -> std::string {
  return std::format(
      R"({{"mode":"replay","models":{{}},"spent_usd":0,"cases":{},"passed":{},"failed":{},"errors":0,"skipped":0,"eval_sha256":"{}","case_files":{{"one.json":"{}"}}}})",
      passed + failed, passed, failed, std::string(64, 'a'), std::string(64, 'b'));
}

} // namespace

TEST_CASE("a granted bundle records an eval's cases and its summary under their own keys, once", "[host][store][eval]") {
  auto       test = bench{};
  auto const run  = test.run(calls_input(
      {put_input(eval_case_value(), "1", "eval_case"), put_input(eval_case_value("second", "fail", false), "2", "eval_case"),
       put_input(eval_case_value(), "1", "eval_case"), put_input(eval_summary_value(1, 1), "summary", "eval_summary")}));
  INFO(run.error_json_.value_or("") << run.result_json_.value_or(""));
  REQUIRE(run.status_ == engine::store::run_status::completed);
  auto const result = parse(*run.result_json_);
  CHECK(text_at(result, "/replies/0/record") == "eval_case");
  CHECK(flag(result, "/replies/0/created"));
  CHECK(flag(result, "/replies/1/created"));
  CHECK_FALSE(flag(result, "/replies/2/created"));
  CHECK(text_at(result, "/replies/3/record") == "eval_summary");

  auto reader = store::open_reader(test.store_file(), engine_identity(test.store_file()));
  REQUIRE(reader.has_value());
  REQUIRE(reader->has_value());
  auto& connection = (*reader)->connection_;
  auto  cases      = store::list_eval_cases(connection, run.id_);
  REQUIRE(cases.has_value());
  REQUIRE(cases->size() == 2);
  CHECK(cases->at(0).writer_run_id_ == run.id_);
  CHECK(cases->at(0).content_.name_ == "first");
  CHECK(cases->at(0).content_.scores_.at(1).score_ == std::optional<double>{0.75});
  CHECK(cases->at(1).content_.verdict_ == "fail");
  auto summary = store::get_eval_summary(connection, run.id_);
  REQUIRE(summary.has_value());
  REQUIRE(summary->has_value());
  CHECK((*summary)->content_.failed_ == 1);
}

TEST_CASE("an eval record that breaks its shape, its rules or its key is refused and nothing is written", "[host][store][eval]") {
  auto const space = directory{};
  auto const file  = space.path("store.db");
  auto const probe = std::make_shared<sc::probe>();
  auto       store = sc::make(sc::options{.file_ = file, .identity_ = engine_identity(file), .probe_ = probe});
  auto const grant = R"({"records":["eval_case","eval_summary"]})";
  auto const code  = [&](std::string_view input) {
    auto const outcome = invoke(*store, input, grant);
    REQUIRE_FALSE(outcome.has_value());
    return outcome.error().code_;
  };
  SECTION("a case") {
    CHECK(code(put_input(R"({"name":"a","verdict":"pass"})", "1", "eval_case")) == "invalid_input");
    CHECK(code(put_input(R"({"name":"a","verdict":"pass","scores":[],"extra":1})", "1", "eval_case")) == "invalid_input");
    CHECK(code(put_input(R"({"name":"a","verdict":"maybe","scores":[]})", "1", "eval_case")) == "invalid_input");
    // A verdict that the scores do not bear out.
    CHECK(code(put_input(eval_case_value("a", "pass", false), "1", "eval_case")) == "invalid_input");
    CHECK(code(put_input(R"({"name":"a","verdict":"pass","scores":[{"name":"s","kind":"score","score":2,"met":true}]})", "1",
                         "eval_case")) == "invalid_input");
    // The key is the place: 1 to 64, no leading zero.
    CHECK(code(put_input(eval_case_value(), "0", "eval_case")) == "invalid_input");
    CHECK(code(put_input(eval_case_value(), "65", "eval_case")) == "invalid_input");
    CHECK(code(put_input(eval_case_value(), "01", "eval_case")) == "invalid_input");
    CHECK(code(put_input(eval_case_value(), "summary", "eval_case")) == "invalid_input");
  }
  SECTION("a summary") {
    CHECK(code(put_input(eval_summary_value(), "1", "eval_summary")) == "invalid_input");
    // Counts that do not add up to the cases.
    CHECK(
        code(put_input(
            R"({"mode":"replay","models":{},"spent_usd":0,"cases":3,"passed":1,"failed":0,"errors":0,"skipped":0,"eval_sha256":")" +
                std::string(64, 'a') + R"(","case_files":{}})",
            "summary", "eval_summary")) == "invalid_input");
    CHECK(code(put_input(R"({"mode":"replay"})", "summary", "eval_summary")) == "invalid_input");
  }
  SECTION("a kind the grant does not name") {
    auto const refused = invoke(*store, put_input(eval_case_value(), "1", "eval_case"), R"({"records":["plan"]})");
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code_ == "record_not_granted");
  }
  CHECK(probe->puts_.load() == 0);
}

TEST_CASE("an eval case names the group and the item that ran it, and the capability records that run's identifier",
          "[host][store][eval]") {
  auto const space    = directory{};
  auto const file     = space.path("store.db");
  auto const children = std::make_shared<sc::child_runs>();
  auto const grant    = R"({"records":["eval_case"]})";
  auto const named    = [](std::string_view name, std::string_view group, std::string_view item) {
    auto const value = eval_case_value(name);
    return put_input(value.substr(0, value.size() - 1) + std::format(R"(,"child_group":"{}","child_item":"{}"}})", group, item),
                     "1", "eval_case");
  };

  SECTION("a runtime that cannot name the runs refuses the case, and writes nothing") {
    auto       store   = sc::make(sc::options{.file_ = file, .identity_ = engine_identity(file), .probe_ = nullptr});
    auto const refused = invoke(*store, named("first", "cases-1", "case-1"), grant);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code_ == "invalid_input");
    CHECK_FALSE(fs::exists(file));
  }
  SECTION("a lookup that answers is asked under the root run, and its answer is the row's case run") {
    auto asked = std::vector<std::string>{};
    children->bind([&asked](std::string_view root, std::string_view group, std::string_view item) -> std::optional<std::string> {
      asked.push_back(std::format("{}/{}/{}", root, group, item));
      return item == "case-1" ? std::optional<std::string>{"child-run-1"} : std::nullopt;
    });
    auto store =
        sc::make(sc::options{.file_ = file, .identity_ = engine_identity(file), .probe_ = nullptr, .children_ = children});
    REQUIRE(invoke(*store, named("first", "cases-1", "case-1"), grant).has_value());
    auto const again = invoke(*store, named("first", "cases-1", "case-1"), grant);
    REQUIRE(again.has_value());
    CHECK(asked ==
          std::vector<std::string>{std::format("{}/cases-1/case-1", root_id), std::format("{}/cases-1/case-1", root_id)});

    auto reader = store::open_reader(file, engine_identity(file));
    REQUIRE(reader.has_value());
    REQUIRE(reader->has_value());
    auto const rows = store::list_eval_cases((*reader)->connection_, root_id);
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 1);
    CHECK(rows->at(0).content_.case_run_id_ == std::optional<std::string>{"child-run-1"});
  }
  SECTION("an item that never started a run is recorded without one") {
    children->bind([](std::string_view, std::string_view, std::string_view) { return std::optional<std::string>{}; });
    auto store =
        sc::make(sc::options{.file_ = file, .identity_ = engine_identity(file), .probe_ = nullptr, .children_ = children});
    REQUIRE(invoke(*store, named("first", "cases-1", "case-9"), grant).has_value());
    auto reader = store::open_reader(file, engine_identity(file));
    REQUIRE(reader.has_value());
    REQUIRE(reader->has_value());
    auto const rows = store::list_eval_cases((*reader)->connection_, root_id);
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 1);
    CHECK_FALSE(rows->at(0).content_.case_run_id_.has_value());
  }
  SECTION("the group and the item come together, and a case gives no run of its own") {
    children->bind([](std::string_view, std::string_view, std::string_view) { return std::optional<std::string>{"child"}; });
    auto store =
        sc::make(sc::options{.file_ = file, .identity_ = engine_identity(file), .probe_ = nullptr, .children_ = children});
    auto const only_group =
        put_input(R"({"name":"a","verdict":"skipped","scores":[],"child_group":"cases-1"})", "1", "eval_case");
    auto const own = put_input(R"({"name":"a","verdict":"skipped","scores":[],"case_run_id":"forged"})", "1", "eval_case");
    for (auto const& input : {only_group, own}) {
      auto const refused = invoke(*store, input, grant);
      REQUIRE_FALSE(refused.has_value());
      CHECK(refused.error().code_ == "invalid_input");
    }
  }
}
