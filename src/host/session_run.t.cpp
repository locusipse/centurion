// The trusted entry uses a private database and accepts only a durable session receipt.
#include <catch2/catch_test_macros.hpp>

import centurion.capability;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.store;
import centurion.engine.store.sqlite;
import centurion.capabilities.session_replay;
import centurion.host.session_run;
import std;

namespace {

namespace cap         = centurion::engine::capability;
namespace async       = centurion::engine::async;
namespace json        = centurion::engine::json;
namespace st          = centurion::engine::store;
namespace session_run = centurion::host::session_run;
using namespace std::chrono_literals;

constexpr auto source            = R"lua(
return workflow.complete(workflow.activity("session", "centurion.session_run@1", '{"task":"fixture"}'))
)lua";
constexpr auto receipt           = R"({"outcome":"completed","task":"fixture"})";
constexpr auto historical_source = R"lua(
workflow.activity("prime", "centurion.session_run@1", '{"task":"prime"}')
return workflow.complete(workflow.activity("candidate", "centurion.session_run@1", '{"task":"fixture"}'))
)lua";

enum class behavior {
  complete,
  settlement_fails,
  returns_failure,
  outcome_unknown,
  historical_failure,
};

// Mimic a candidate already retried once before the engine claims it for this test. The production entry point
// still reserves a fresh DB and its own real second claim validates the injected historical records.
auto seed_failed_history(st::sqlite::database& database) -> bool {
  return st::sqlite::execute_sql(database.native_handle(), R"sql(
CREATE TRIGGER test_seed_failed_session_call AFTER INSERT ON activities
WHEN NEW.command_key = 'candidate'
BEGIN
  UPDATE activities SET lease_generation = 1, attempt_count = 1 WHERE id = NEW.id;
  INSERT INTO activity_attempts (
    id, activity_id, ordinal, worker_id, lease_generation, dispatch_state, status, started_at, completed_at
  ) VALUES (
    '00000000-0000-7000-8000-000000000001', NEW.id, 1, 'fixture-prior-attempt', 1,
    'acknowledged', 'failed', NEW.created_at, NEW.created_at
  );
  INSERT INTO capability_calls (
    run_id, activity_id, attempt_id, position, capability, capability_version, implementation, rule,
    input_digest, input_json, capture, state, started_at, finished_at, failure_json
  ) VALUES (
    NEW.run_id, NEW.id, '00000000-0000-7000-8000-000000000001', 0, 'session.run', 1, 'fixture', 'once',
    NEW.input_sha256, NEW.input_json, 'full', 'failed', NEW.created_at, NEW.created_at,
    '{"code":"synthetic_prior_failure","retryable":true}'
  );
END;
)sql",
                                 "seed a completed historical failure for the next attempt")
      .has_value();
}

class fixture_capability final : public cap::capability {
  std::filesystem::path      _database;
  behavior                   _behavior;
  cap::capability_descriptor _descriptor{.name_                 = "session.run",
                                         .version_              = 1,
                                         .input_schema_digest_  = centurion::engine::crypto::sha256_hex("{}"),
                                         .output_schema_digest_ = centurion::engine::crypto::sha256_hex("{}"),
                                         .limits_schema_digest_ = centurion::engine::crypto::sha256_hex("{}"),
                                         .default_              = cap::call_default::once,
                                         .implementation_       = "fixture"};

public:
  std::atomic<unsigned> calls_{};
  std::atomic<bool>     blocked_settlement_{};
  std::atomic<bool>     seeded_history_{};

  fixture_capability(std::filesystem::path database, behavior behavior) : _database(std::move(database)), _behavior(behavior) {
  }

  auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }

  auto call(cap::capability_context, json::value, json::value) -> centurion::engine::async::task<cap::call_outcome> override {
    auto const invocation = ++calls_;
    if (_behavior == behavior::returns_failure) {
      co_return std::unexpected(
          cap::capability_failure{.code_ = "fixture_transport", .message_ = "synthetic transport failure", .retryable_ = true});
    }
    if (_behavior == behavior::settlement_fails) {
      auto database = st::sqlite::database::open({.path_ = _database.string(), .create_ = false});
      if (database) {
        blocked_settlement_ = st::sqlite::execute_sql(database->native_handle(), R"sql(
CREATE TRIGGER test_refuse_finish BEFORE UPDATE OF state ON capability_calls
WHEN OLD.state = 'started' AND NEW.state = 'finished'
BEGIN
  SELECT RAISE(ABORT, 'synthetic settlement failure');
END;
)sql",
                                                      "install the session settlement fault")
                                  .has_value();
      }
    }
    if (_behavior == behavior::historical_failure && invocation == 1) {
      auto database   = st::sqlite::database::open({.path_ = _database.string(), .create_ = false});
      seeded_history_ = database && seed_failed_history(*database);
    }
    auto const payload = _behavior == behavior::outcome_unknown ? R"({"outcome":"unknown","task":"fixture"})" : receipt;
    co_return cap::capability_result{.value_    = json::document::parse(payload).value(),
                                     .recorded_ = json::document::parse(payload).value()};
  }
};

auto call_raw_engine(cap::attempt_calls& calls, std::optional<cap::call_outcome>& result) -> async::task<void> {
  auto const input = json::document::parse(R"({"task":"fixture"})").value();
  result.emplace(co_await calls.call("session.run", input.root()));
}

class scratch_directory {
  std::filesystem::path _path;

public:
  scratch_directory()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-session-test-{}", centurion::engine::crypto::random_hex_token())) {
    REQUIRE(std::filesystem::create_directory(_path));
    auto failure = std::error_code{};
    std::filesystem::permissions(_path, std::filesystem::perms::owner_all, failure);
    if (failure) {
      auto ignored = std::error_code{};
      std::filesystem::remove(_path, ignored);
    }
    REQUIRE_FALSE(failure);
  }
  ~scratch_directory() {
    auto ignored = std::error_code{};
    std::filesystem::remove_all(_path, ignored);
  }
  scratch_directory(scratch_directory const&)                    = delete;
  auto operator=(scratch_directory const&) -> scratch_directory& = delete;

  auto database() const -> std::filesystem::path {
    return _path / "run.db";
  }
};

auto requests(std::filesystem::path const& database, std::shared_ptr<fixture_capability> implementation) -> session_run::request {
  return {.database_       = database,
          .source_         = source,
          .input_json_     = "{}",
          .limits_json_    = R"({"fixtures":["synthetic"]})",
          .implementation_ = centurion::capability::declare(
              std::move(implementation), centurion::capability::admission::open("a test double that enforces nothing")),
          .timeout_ = 4s};
}

} // namespace

TEST_CASE("the trusted session workflow exposes only a settled, known receipt", "[host][session_run]") {
  auto const scratch = scratch_directory{};
  auto const path    = scratch.database();
  auto       mode    = behavior::complete;
  SECTION("a durable receipt supplies the activity value") {
    mode = behavior::complete;
  }
  SECTION("the engine returned a value after effect settlement failed") {
    mode = behavior::settlement_fails;
  }
  SECTION("the capability reported a retryable transport failure") {
    mode = behavior::returns_failure;
  }
  SECTION("the capability durably recorded an unknown outcome") {
    mode = behavior::outcome_unknown;
  }
  auto implementation = std::make_shared<fixture_capability>(path, mode);
  auto run            = session_run::run(requests(path, implementation));
  INFO((run ? run->error_json_.value_or("") : run.error()));
  REQUIRE(run.has_value());
  CHECK(implementation->calls_.load() == 1);

  auto database = st::sqlite::database::open({.path_ = path.string(), .create_ = false});
  REQUIRE(database.has_value());
  auto const calls = st::effect_repository{*database}.calls(run->id_);
  REQUIRE(calls.has_value());
  REQUIRE(calls->size() == 1);
  auto const& row = calls->front();
  CHECK(row.capability_ == "session.run");
  CHECK(row.rule_ == st::call_rule::once);

  if (mode == behavior::complete) {
    CHECK(run->status_ == st::run_status::completed);
    CHECK(run->result_json_ == receipt);
    CHECK(row.state_ == st::call_state::finished);
    CHECK(row.output_json_ == receipt);
    CHECK(row.output_is_value_);
    return;
  }
  CHECK(run->status_ == st::run_status::failed);
  CHECK_FALSE(run->result_json_.has_value());
  CHECK(run->error_json_.value_or("").contains("session_outcome_unknown"));
  if (mode == behavior::settlement_fails) {
    REQUIRE(implementation->blocked_settlement_.load());
    CHECK(row.state_ == st::call_state::started);
    CHECK_FALSE(row.output_json_.has_value());
  } else if (mode == behavior::returns_failure) {
    CHECK(row.state_ == st::call_state::failed);
    CHECK(row.failure_json_.value_or("").contains("fixture_transport"));
  } else {
    CHECK(row.state_ == st::call_state::finished);
    CHECK(row.output_json_ == R"({"outcome":"unknown","task":"fixture"})");
  }
}

TEST_CASE("the trusted session entry does not open an existing database", "[host][session_run]") {
  auto const scratch = scratch_directory{};
  auto const path    = scratch.database();
  {
    auto existing = std::ofstream{path};
    existing << "existing evidence";
    REQUIRE(existing.good());
  }
  auto implementation = std::make_shared<fixture_capability>(path, behavior::complete);
  auto run            = session_run::run(requests(path, implementation));
  REQUIRE_FALSE(run.has_value());
  CHECK(run.error().contains("reserve"));
  CHECK(implementation->calls_.load() == 0);
  auto const file     = std::ifstream{path};
  auto       contents = std::ostringstream{};
  contents << file.rdbuf();
  CHECK(contents.str() == "existing evidence");
}

TEST_CASE("Centurion refuses to reissue a prior failed effect that the pinned engine would call again", "[host][session_run]") {
  auto const scratch        = scratch_directory{};
  auto const path           = scratch.database();
  auto       implementation = std::make_shared<fixture_capability>(path, behavior::historical_failure);
  auto       request        = requests(path, implementation);
  request.source_           = historical_source;
  auto const run            = session_run::run(request);
  INFO((run ? run->error_json_.value_or("") : run.error()));
  REQUIRE(run.has_value());
  REQUIRE(implementation->seeded_history_.load());
  CHECK(implementation->calls_.load() == 1); // only the priming activity called the fixture capability
  REQUIRE(run->status_ == st::run_status::failed);

  auto database = st::sqlite::database::open({.path_ = path.string(), .create_ = false});
  REQUIRE(database.has_value());
  auto       effects  = st::effect_repository{*database};
  auto const recorded = effects.calls(run->id_);
  REQUIRE(recorded.has_value());
  REQUIRE(recorded->size() == 2); // the prime receipt and the candidate's historical failed row
  auto const& prior = recorded->back();
  REQUIRE(prior.state_ == st::call_state::failed);
  CHECK(prior.failure_json_.value_or("").contains("synthetic_prior_failure"));
  auto const attempts = st::activity_repository{*database}.attempts(prior.activity_id_);
  REQUIRE(attempts.has_value());
  REQUIRE(attempts->size() == 2);
  CHECK(attempts->front().id_ == prior.attempt_id_);
  auto const& actual = attempts->back();
  CHECK(actual.ordinal_ == 2);
  CHECK(actual.error_message_ == "an earlier session call has no unique durable receipt");

  // Counterfactual: bypass Centurion's preflight and give the pinned call engine the same attempt and history.
  // This can only invoke the synthetic in-process fixture. The engine accepts a known failed prior row for reissue.
  auto registry = cap::registry{};
  REQUIRE(registry.add(implementation).has_value());
  auto calls = cap::attempt_calls{
      registry,
      effects,
      {.run_id_        = run->id_,
       .root_run_id_   = run->id_,
       .caller_        = {},
       .granted_by_    = {},
       .activity_id_   = prior.activity_id_,
       .activity_type_ = {},
       .attempt_id_    = actual.id_,
       .grants_        = {{.capability_ = "session.run", .limits_json_ = request.limits_json_}},
       .cancellation_  = {}},
      [] { return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()); }};
  auto result   = std::optional<cap::call_outcome>{};
  auto executor = async::manual_executor{};
  auto scope    = async::task_scope{executor};
  REQUIRE(scope.spawn(call_raw_engine(calls, result)));
  CHECK(scope.join().completed_ == 1);
  REQUIRE(result.has_value());
  INFO((*result ? "" : result->error().message_));
  REQUIRE(result->has_value());
  CHECK(implementation->calls_.load() == 2);
  auto const reissued = effects.calls(run->id_, prior.activity_id_);
  REQUIRE(reissued.has_value());
  REQUIRE(reissued->size() == 2);
  CHECK(reissued->back().attempt_id_ == actual.id_);
  CHECK(reissued->back().state_ == st::call_state::finished);
  CHECK(reissued->back().rule_ == st::call_rule::once);
}

TEST_CASE("scoped session dispatch binds the request and frozen workflow", "[host][session_run]") {
  auto const scratch        = scratch_directory{};
  auto const path           = scratch.database();
  auto const implementation = std::make_shared<fixture_capability>(path, behavior::complete);
  auto       request        = requests(path, implementation);
  auto       slot           = session_run::dispatch_slot{
      .source_sha256_ = centurion::engine::crypto::sha256_hex(request.source_),
      .input_sha256_  = centurion::engine::crypto::sha256_hex(R"({"task":"fixture"})"),
  };
  auto allowed = true;
  SECTION("the approved workflow and request dispatch once") {
  }
  SECTION("a different workflow cannot use the request") {
    slot.source_sha256_ = centurion::engine::crypto::sha256_hex("other workflow");
    allowed             = false;
  }
  SECTION("an unapproved request cannot use the workflow") {
    slot.input_sha256_ = centurion::engine::crypto::sha256_hex(R"({"task":"other"})");
    allowed            = false;
  }
  request.dispatch_slots_ = std::vector{slot};
  auto const run          = session_run::run(request);
  INFO((run ? run->error_json_.value_or("") : run.error()));
  REQUIRE(run.has_value());
  if (allowed) {
    CHECK(run->status_ == st::run_status::completed);
    CHECK(run->result_json_ == receipt);
    CHECK(implementation->calls_.load() == 1);
  } else {
    CHECK(run->status_ == st::run_status::failed);
    CHECK(run->error_json_.value_or("").contains("session_dispatch_refused"));
    CHECK(implementation->calls_.load() == 0);
  }
}

TEST_CASE("scoped session slots are validated before a database is created", "[host][session_run]") {
  auto const scratch        = scratch_directory{};
  auto const path           = scratch.database();
  auto const implementation = std::make_shared<fixture_capability>(path, behavior::complete);
  auto       request        = requests(path, implementation);
  auto const slot           = session_run::dispatch_slot{
      .source_sha256_ = centurion::engine::crypto::sha256_hex(request.source_),
      .input_sha256_  = centurion::engine::crypto::sha256_hex(R"({"task":"fixture"})"),
  };
  SECTION("an explicitly empty approval cannot select the built-in path") {
    request.dispatch_slots_.emplace();
  }
  SECTION("a malformed digest cannot create an admission") {
    request.dispatch_slots_ = std::vector{session_run::dispatch_slot{
        .source_sha256_ = "not a digest",
        .input_sha256_  = slot.input_sha256_,
    }};
  }
  SECTION("duplicate approval cannot increase the budget") {
    request.dispatch_slots_ = std::vector{slot, slot};
  }
  auto const run = session_run::run(request);
  REQUIRE_FALSE(run.has_value());
  CHECK(run.error().contains("unique, valid slot digests"));
  CHECK_FALSE(std::filesystem::exists(path));
  CHECK(implementation->calls_.load() == 0);
}

TEST_CASE("scoped session children share a single-use dispatch budget", "[host][session_run]") {
  auto const scratch        = scratch_directory{};
  auto const path           = scratch.database();
  auto const implementation = std::make_shared<fixture_capability>(path, behavior::complete);
  auto       request        = requests(path, implementation);
  auto const bundle         = path.parent_path() / "child";
  REQUIRE(std::filesystem::create_directory(bundle));
  {
    auto file = std::ofstream{bundle / "bundle.json"};
    file << R"({
      "schema_version": 2,
      "purpose": "A test workflow.", "requires": [], "output_contract": {"required": {}}, "needs": [], "pools": {},
      "options": {}, "steps": [], "gates": [], "children": [], "effects": {"writes": [], "never": []}, "slots": [],
      "name": "scoped-child",
      "version": 1,
      "entry": "main.lua",
      "lua_version": "5.5",
      "engine_version": "lua-5.5-v6",
      "input_contract": {"schema_version": 1, "additional_properties": false, "required": {}},
      "authorized_principals": ["centurion.session"]
    })";
    REQUIRE(file.good());
  }
  {
    auto file = std::ofstream{bundle / "main.lua"};
    file << source;
    REQUIRE(file.good());
  }
  request.bundles_ = bundle;
  auto detached    = false;
  SECTION("two owned children request the same dispatch") {
    request.source_ = R"lua(
local group = workflow.children("parallel", {
  workflow = "scoped-child@1",
  items = { { key = "one", input = "{}" }, { key = "two", input = "{}" } },
  concurrency = 2,
  on_failure = "collect_all",
})
return workflow.complete(json.encode({ succeeded = group.succeeded, failed = group.failed }))
)lua";
  }
  SECTION("the same definition and input arrive from a detached run") {
    detached        = true;
    request.source_ = R"lua(
workflow.start("detached", "scoped-child@1", "{}")
return workflow.complete(workflow.child("owned", "scoped-child@1", "{}"))
)lua";
  }
  request.dispatch_slots_ = std::vector{session_run::dispatch_slot{
      .source_sha256_ = centurion::engine::crypto::sha256_hex(source),
      .input_sha256_  = centurion::engine::crypto::sha256_hex(R"({"task":"fixture"})"),
  }};
  auto const run          = session_run::run(request);
  INFO((run ? run->error_json_.value_or("") : run.error()));
  REQUIRE(run.has_value());
  CHECK(run->status_ == st::run_status::completed);
  CHECK(implementation->calls_.load() == 1);
  if (detached) {
    CHECK(run->result_json_ == receipt);
    auto database = st::sqlite::database::open({.path_ = path.string(), .create_ = false});
    REQUIRE(database.has_value());
    auto const runs = st::workflow_repository{*database}.runs_page(std::nullopt, 10);
    REQUIRE(runs.has_value());
    auto const outside =
        std::ranges::find_if(*runs, [&](st::workflow_run const& candidate) { return candidate.root_run_id_ != run->id_; });
    REQUIRE(outside != runs->end());
    CHECK(outside->status_ == st::run_status::failed);
    CHECK(outside->error_json_.value_or("").contains("session_dispatch_refused"));
    return;
  }
  REQUIRE(run->result_json_.has_value());
  auto const result = json::document::parse(*run->result_json_);
  REQUIRE(result.has_value());
  CHECK(result->root().at_key("succeeded")->get<std::int64_t>().value() == 1);
  CHECK(result->root().at_key("failed")->get<std::int64_t>().value() == 1);
}

TEST_CASE("frozen submission preflights a named three-child bundle against approved replay receipts", "[host][session_run]") {
  namespace replay    = centurion::capabilities::session_replay;
  auto const scratch  = scratch_directory{};
  auto const path     = scratch.database();
  auto       manifest = [](std::string_view name, std::string_view fields) {
    return std::format(R"({{
      "schema_version": 2, "name": "{}", "version": 1, "entry": "main.lua",
      "lua_version": "5.5", "engine_version": "lua-5.5-v7",
      "purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"needs":[],"pools":{{}},"options":{{}},"steps":[],"gates":[],"effects":{{"writes":[],"never":[]}},"slots":[],"children":[{}],
      "input_contract": {{"schema_version": 1, "additional_properties": false, "required": {}}}
    }})",
                       name, name == "submitted-colours" ? R"("submitted-branch@1")" : "", fields);
  };
  auto candidate = session_run::submission{
      .root_name_    = "submitted-colours",
      .root_version_ = 1,
      .bundles_ =
          {
              {.manifest_ = manifest("submitted-colours", R"({"red":"string","count":"string","green":"string"})"),
               .entry_    = R"lua(
local plans = json.decode(workflow.input())
local lanes = { "red", "count", "green" }
local items = {}
for i, lane in ipairs(lanes) do
  items[i] = { key = lane, input = json.encode({ request = plans[lane] }) }
end
workflow.children("colours", {
  workflow = "submitted-branch@1", concurrency = 3, items = items, on_failure = "collect_all",
})
local receipts = {}
for _, lane in ipairs(lanes) do
  local status, body = workflow.child_result("colours", lane)
  if status ~= "completed" then
    return workflow.fail(json.encode({ code = "branch_failed", lane = lane }))
  end
  local receipt = json.decode(body)
  if receipt.outcome ~= "completed" then
    return workflow.fail(json.encode({ code = "branch_failed", lane = lane }))
  end
  receipts[lane] = receipt.task
end
return workflow.complete(json.encode(receipts))
)lua"},
              {.manifest_ = manifest("submitted-branch", R"({"request":"string"})"), .entry_ = R"lua(
local plan = json.decode(workflow.input())
return workflow.complete(workflow.activity("task", "centurion.session_run@1", plan.request))
)lua"},
          },
      .spec_       = "# Colours\nCreate three independent tasks.\n",
      .acceptance_ = "Return three distinct receipts after the join.\n",
  };
  auto preflight = session_run::preflight_request{
      .database_        = path,
      .approved_sha256_ = {},
      .limits_json_ = R"({"deadline_ms":60000,"fixture":"colours-v1","mode":"headless","profile":"codex-exec","vendor":"codex"})",
      .slots_       = {},
      .records_     = {},
      .timeout_     = 4s,
  };
  auto input = json::writer{};
  input.begin_object();
  for (auto const& [lane, task] :
       std::array{std::pair{"red", "T-001"}, std::pair{"count", "T-003"}, std::pair{"green", "T-004"}}) {
    auto const task_digest = centurion::engine::crypto::sha256_hex(task);
    // The keys use a different order from the profile's canonical digest.
    auto const session_input = std::format(
        R"({{"vendor":"codex","task_sha256":"{}","task":"{}","mode":"headless","fixture":"colours-v1","profile":"codex-exec","deadline_ms":60000}})",
        task_digest, task);
    input.key(lane).value(session_input);
    auto const digest = replay::input_digest(session_input);
    REQUIRE(digest.has_value());
    preflight.slots_.push_back({
        .source_sha256_ = centurion::engine::crypto::sha256_hex(candidate.bundles_.back().entry_),
        .input_sha256_  = *digest,
    });
    preflight.records_.push_back({
        .input_sha256_ = *digest,
        .task_sha256_  = task_digest,
        .fixture_      = "colours-v1",
        .profile_      = "codex-exec",
    });
  }
  candidate.input_json_ = input.end_object().finish().value();
  auto const approved   = session_run::submission_digest(candidate);
  REQUIRE(approved.has_value());
  preflight.approved_sha256_ = *approved;
  auto negative              = false;
  auto refused               = std::string_view{};
  SECTION("all three replay receipts reach the join") {
  }
  SECTION("the workflow fails the acceptance check when the count receipt fails") {
    negative                      = true;
    preflight.records_[1].result_ = replay::outcome::failed;
  }
  SECTION("changed Lua is refused before creating a runtime") {
    candidate.bundles_.back().entry_ += "\n-- changed";
    refused = "approved digest";
  }
  SECTION("changed acceptance checks are refused before creating a runtime") {
    candidate.acceptance_ += "\nAdditional requirement.";
    refused = "approved digest";
  }
  SECTION("an authored manifest cannot request a session grant") {
    auto&      manifest_text = candidate.bundles_.front().manifest_;
    auto const none          = manifest_text.find(R"("needs":[])");
    REQUIRE(none != std::string::npos);
    manifest_text.replace(none, std::string_view{R"("needs":[])"}.size(),
                          R"("needs":[{"capability":"session.run","limits":{}}])");
    refused = "no authored grants";
  }
  SECTION("an earlier manifest is refused with the command that converts it") {
    auto&      manifest_text = candidate.bundles_.front().manifest_;
    auto const at            = manifest_text.find(R"("schema_version": 2)");
    REQUIRE(at != std::string::npos);
    manifest_text.replace(at, std::string_view{R"("schema_version": 2)"}.size(), R"("schema_version": 1)");
    refused = "centurion workflow convert";
  }
  SECTION("a slot for a definition outside the frozen inventory is refused") {
    preflight.slots_[0].source_sha256_ = centurion::engine::crypto::sha256_hex("another definition");
    refused                            = "frozen definitions and replay records";
  }
  auto const result   = session_run::preflight(candidate, std::move(preflight));
  auto       evidence = path;
  evidence += ".submission";
  if (!refused.empty()) {
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().contains(refused));
    CHECK_FALSE(std::filesystem::exists(path));
    CHECK_FALSE(std::filesystem::exists(evidence));
    return;
  }
  INFO((result ? result->error_json_.value_or("") : result.error()));
  REQUIRE(result.has_value());
  auto const snapshot_file = [&](std::string_view name) {
    auto stream = std::ifstream{evidence / name, std::ios::binary};
    REQUIRE(stream.good());
    return std::string(std::istreambuf_iterator<char>{stream}, {});
  };
  CHECK(snapshot_file("submission.sha256") == *approved + "\n");
  CHECK(snapshot_file("spec.md") == candidate.spec_);
  CHECK(snapshot_file("acceptance.md") == candidate.acceptance_);
  CHECK(snapshot_file("bundle-1.lua") == candidate.bundles_.back().entry_);
  auto database = st::sqlite::database::open({.path_ = path.string(), .create_ = false});
  REQUIRE(database.has_value());
  auto const workflows  = st::workflow_repository{*database};
  auto const definition = workflows.definition(result->definition_id_);
  REQUIRE((definition && *definition));
  CHECK((**definition).name_ == candidate.root_name_);
  CHECK((**definition).engine_version_ == "lua-5.5-v7");
  auto const attempts = workflows.settled_children(result->id_, "colours");
  REQUIRE(attempts.has_value());
  REQUIRE(attempts->size() == 3);
  if (negative) {
    CHECK(result->status_ == st::run_status::failed);
    CHECK(result->error_json_.value_or("").contains(R"("lane":"count")"));
  } else {
    CHECK(result->status_ == st::run_status::completed);
    CHECK(result->result_json_ == R"({"count":"T-003","green":"T-004","red":"T-001"})");
  }
}
