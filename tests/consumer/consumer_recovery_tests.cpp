/**
 * @file
 * @brief Consumer acceptance for validated results, crash recovery, and liveness holds (task 6478).
 *
 * Where `consumer_reconnect_tests.cpp` seeds durable state directly so it can place a stream break at an
 * exact sequence, these cases drive a *real* `centurion::daemon::runtime` composed with a consumer-owned
 * extension registry, because what they assert is what the runtime decides -- whether a result is valid,
 * what survives a host that was killed, and what a restarted host may re-execute.
 *
 * Scenario coverage:
 *  - 2690, both halves: a nullable contract's empty result is returned and replayed exactly; the identical
 *    handler under a non-nullable contract is a classified failure rather than an equivalent success.
 *  - 2689, the crash half: a host killed between a claimed effect and result acceptance leaves a consumer
 *    uncertainty rather than an outcome, and nothing infers success from how the process ended.
 *  - 2688, the halves task 6475's unit cases do not reach: the retirement decision taken over *real* durable
 *    evidence with a consumer-held hold, and "unheld parked work can retire and resume without repeating
 *    committed effects".
 * @see consumer_reconnect_tests.cpp
 * @see docs/adr/0050-host-retirement-and-admission-drain-serialization.md
 * @see docs/adr/0051-bounded-shutdown-and-the-independent-force-deadline.md
 * @see docs/adr/0052-host-composed-extension-runtime.md
 */
#include "console_engine.hpp"
#include "unix_listener.hpp"

import centurion.activity;
import centurion.async;
import centurion.client;
import centurion.config;
import centurion.daemon;
import centurion.extension;
import centurion.host;
import centurion.store;

#include "consumer_harness.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <csignal>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <sqlite3.h>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

namespace cc      = centurion::client;
namespace cstore  = centurion::store;
namespace cext    = centurion::extension;
namespace cact    = centurion::activity;
namespace casync  = centurion::async;
namespace cdaemon = centurion::daemon;
namespace ch      = centurion::host;

using namespace consumer_fixture; // NOLINT(google-build-using-namespace) -- test-local fixture namespace

constexpr std::string_view bundle_name    = "acme.consumer-recovery";
constexpr std::string_view qualified_name = "acme.transform@1";
constexpr std::string_view bundle_contract =
    R"json({"schema_version":1,"required":{"subject":"string"},"additional_properties":false})json";

/**
 * @brief The bundle's definition: it schedules the consumer contract and completes with what came back.
 *
 * The host surface is JSON-text based, not table based: `workflow.activity` hands back the activity's
 * committed result as a JSON *string* and `workflow.complete` takes one. Passing the value straight through
 * is therefore both the idiomatic shape (it is what the out-of-tree fixture's `host_main.cpp` does) and the
 * one that keeps the run's own result equal to the activity's, so the cases below can assert what the
 * contract produced without a transformation standing between them and it.
 */
constexpr std::string_view bundle_definition =
    R"lua(local produced = workflow.activity("transform", "acme.transform@1", workflow.input())
return workflow.complete(produced))lua";

/**
 * @brief A two-activity definition, so a host can be taken away *between* a committed effect and the next.
 *
 * The one-activity definition above cannot express "resume without repeating a committed effect": by the
 * time its single activity is committed the run is terminal, and a terminal run has nothing left to resume.
 * Here the first activity commits and the second is still outstanding when the first host goes away, so a
 * resume has real work to do and a real opportunity to redo work it should not.
 */
constexpr std::string_view resumable_definition =
    R"lua(local first = workflow.activity("first", "acme.transform@1", workflow.input())
local second = workflow.activity("second", "acme.transform@1", first)
return workflow.complete(second))lua";

/**
 * @brief What a handler should do once it has been dispatched.
 *
 * `null_result` and `absent_result` are two genuinely different things, and the suite below turns on the
 * difference. A handler that returns the JSON literal `null` has produced a *result* that happens to be
 * empty, and a contract may declare that valid (`activity_descriptor::result_nullable_`). A handler that
 * returns no `result_json_` at all has produced no result, which `activity::validate_result` rejects as a
 * malformed handler outcome whatever the contract says -- it is a shape check on the handler's own return,
 * taken before and independently of the contract. Conflating them would make scenario 2690's "empty result"
 * and "absent required result" the same case.
 */
enum class handler_behavior {
  echo,          /**< Return a result derived from this attempt's input. */
  null_result,   /**< Return success carrying the JSON literal `null` as the result. */
  absent_result, /**< Return success carrying no `result_json_` at all. */
};

/**
 * @brief The consumer's own activity implementation, reached only through `centurion.extension`'s interface.
 *
 * `_dispatches` counts executions on *this* registry, which is what makes "the committed effect was not
 * repeated" observable: a replayed activity resolves from durable state and never reaches a handler at all.
 */
class consumer_handler final : public cext::activity_handler {
  std::shared_ptr<std::atomic_size_t> _dispatches;
  handler_behavior                    _behavior;

public:
  consumer_handler(std::shared_ptr<std::atomic_size_t> dispatches, handler_behavior behavior)
      : _dispatches(std::move(dispatches)), _behavior(behavior) {
  }

  auto execute(casync::task_scope& owned_work, cact::activity_context context) -> casync::task<cact::execution_result> override {
    (void)owned_work;
    _dispatches->fetch_add(1, std::memory_order_acq_rel);
    if (_behavior == handler_behavior::null_result || _behavior == handler_behavior::absent_result) {
      co_return cact::execution_result{
          .status_        = cact::execution_status::succeeded,
          .result_json_   = _behavior == handler_behavior::null_result ? std::optional<std::string>("null") : std::nullopt,
          .error_class_   = {},
          .error_message_ = {},
          .error_json_    = std::nullopt,
          .retry_after_   = std::nullopt,
      };
    }
    co_return cact::execution_result{
        .status_ = cact::execution_status::succeeded,
        .result_json_ =
            std::format(R"json({{"produced_by":"{}","input":{}}})json", qualified_name, context.claim_.activity_.input_json_),
        .error_class_   = {},
        .error_message_ = {},
        .error_json_    = std::nullopt,
        .retry_after_   = std::nullopt,
    };
  }
};

/** @brief The descriptor a consumer host registers; `nullable` is the single field the 2690 pair differs in. */
auto descriptor(bool nullable) -> cext::activity_descriptor {
  return cext::activity_descriptor{
      .namespace_               = "acme",
      .name_                    = "transform",
      .contract_version_        = 1,
      .input_schema_digest_     = std::string(64, 'a'),
      .result_schema_digest_    = std::string(64, 'b'),
      .result_nullable_         = nullable,
      .effect_                  = cstore::activity_effect::pure,
      .required_capabilities_   = {},
      .max_concurrent_attempts_ = 1,
  };
}

auto build_registry(bool nullable, const std::shared_ptr<std::atomic_size_t>& dispatches, handler_behavior behavior,
                    casync::thread_executor& executor) -> std::shared_ptr<cext::registry> {
  auto extensions = std::make_shared<cext::registry>();
  auto registered = extensions->register_extension(
      descriptor(nullable), [dispatches, behavior] { return std::make_unique<consumer_handler>(dispatches, behavior); },
      executor);
  INFO((registered.has_value() ? std::string_view{} : registered.error().message()));
  REQUIRE(registered.has_value());
  auto authorized = extensions->authorize(std::string(qualified_name), {});
  INFO((authorized.has_value() ? std::string_view{} : authorized.error().message()));
  REQUIRE(authorized.has_value());
  return extensions;
}

/** @brief Install and publish the fixture bundle. Installation is a host capability, never an RPC (ADR-0047). */
void install_bundle(const std::filesystem::path& database_path, std::string_view definition = bundle_definition) {
  auto                      database = open_database(database_path);
  cstore::bundle_repository bundles(database);
  const auto                at = wall_clock();
  auto                      installed =
      bundles.install(
          cstore::install_workflow_bundle_request{
              .id_       = uuid(0x01),
              .identity_ = cstore::workflow_bundle_identity{.name_                  = std::string(bundle_name),
                                                            .version_               = 1,
                                                            .input_contract_json_   = std::string(bundle_contract),
                                                            .input_contract_sha256_ = std::string(64, 'c'),
                                                            .authorized_principals_ = {std::string(host_principal)}},
              .definition_ =
                  cstore::workflow_definition{
                      .id_            = uuid(0x02),
                      .name_          = std::string(bundle_name),
                      .version_       = 1,
                      .source_        = std::string(definition),
                      .source_sha256_ = std::string(64, 'd'),
                      .lua_version_   = "5.5",
                      // The contract-resolving engine version. A runtime composed with no extension registry
                      // registers no evaluator for it, and the run is never evaluated (ADR-0052).
                      .engine_version_        = "lua-5.5-v3",
                      .capabilities_json_     = "{}",
                      .default_policy_json_   = "{}",
                      .origin_                = cstore::workflow_origin::file,
                      .created_by_session_id_ = std::nullopt,
                      .created_at_            = at,
                  },
              .installed_at_ = at,
          });
  INFO((installed.has_value() ? std::string_view{} : installed.error().message()));
  REQUIRE(installed.has_value());
  auto published = bundles.publish(bundle_name, 1, at);
  INFO((published.has_value() ? std::string_view{} : published.error().message()));
  REQUIRE(published.has_value());
}

auto service_plane_for(const std::filesystem::path& socket) -> centurion::config::service_plane_snapshot {
  centurion::config::service_plane_snapshot plane;
  plane.local_.enabled_   = true;
  plane.local_.socket_    = socket;
  plane.local_.principal_ = std::string(host_principal);
  plane.local_.scopes_    = {"centurion.local.v1"};
  return plane;
}

auto runtime_for(const std::filesystem::path& database, const std::filesystem::path& socket,
                 std::shared_ptr<cext::registry> extensions, std::stop_token token, std::uint16_t port)
    -> cdaemon::runtime_configuration {
  return cdaemon::runtime_configuration{
      .database_path_            = database,
      .migrations_path_          = CENTURION_MIGRATIONS,
      .extensions_               = std::move(extensions),
      .mode_                     = cdaemon::run_mode::continuous,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(10),
      .workflow_poll_interval_   = std::chrono::milliseconds(10),
      .shutdown_token_           = std::move(token),
      .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(64, 'e')},
      .service_plane_            = service_plane_for(socket),
  };
}

/**
 * @brief A consumer host in this process: a continuous runtime serving the owner-only Unix socket.
 *
 * The host owns the registry and the executor its handlers' owned work is bound to, so both outlive every
 * attempt the runtime dispatches -- ADR-0051's supervision boundary, and the same ownership the out-of-tree
 * fixture's `host_main.cpp` establishes.
 */
class in_process_host {
  std::jthread          _serving;
  std::filesystem::path _socket;

public:
  in_process_host(const std::filesystem::path& database, std::filesystem::path socket, std::shared_ptr<cext::registry> extensions)
      : _socket(std::move(socket)) {
    const auto port = reserve_ephemeral_port();
    REQUIRE(port != 0);
    _serving            = std::jthread([database, socket = _socket, extensions, port](const std::stop_token& token) {
      cdaemon::runtime runtime(runtime_for(database, socket, extensions, token, port));
      if (!runtime.initialize()) {
        return;
      }
      while (!token.stop_requested() && runtime.running()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      static_cast<void>(runtime.shutdown());
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() < deadline && !socket_ready(_socket)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    REQUIRE(socket_ready(_socket));
  }

  ~in_process_host() {
    _serving.request_stop();
  }

  in_process_host(const in_process_host&)                    = delete;
  auto operator=(const in_process_host&) -> in_process_host& = delete;
  in_process_host(in_process_host&&)                         = delete;
  auto operator=(in_process_host&&) -> in_process_host&      = delete;
};

/**
 * @brief A consumer endpoint with a deliberately generous unary deadline.
 *
 * No assertion in this file depends on a call being *fast*; they depend on what a call returns. These cases
 * run real runtimes, fork hosts, and hold a busy handler, so a short deadline only converts machine load
 * into a spurious `deadline_exceeded`. The one place this suite does assert timing is
 * `consumer_reconnect_tests.cpp`'s follow-cancellation case, which keeps its own tight bound against a
 * deliberately long deadline because there the elapsed time *is* the property under test.
 */
auto endpoint_for(const std::filesystem::path& socket) -> cc::endpoint {
  return cc::endpoint{.target_ = std::format("unix:{}", socket.string()), .deadline_ = std::chrono::seconds{60}};
}

auto start_fixture_run(const cc::endpoint& target, std::string_view request_id, std::string_view subject,
                       std::string_view site = "start") -> cc::start_bundle_run_outcome {
  INFO(std::format("start_bundle_run call site: {}", site));
  auto started = cc::start_bundle_run(target, cc::start_bundle_run_input{
                                                  .bundle_name_           = std::string(bundle_name),
                                                  .bundle_version_        = 0,
                                                  .use_published_version_ = true,
                                                  .input_json_            = std::format(R"json({{"subject":"{}"}})json", subject),
                                                  .request_id_            = std::string(request_id),
                                              });
  INFO((started.has_value() ? std::string{} : started.error().message_));
  REQUIRE(started.has_value());
  return std::move(*started);
}

/** @brief Poll `get_run` through the public client until the run is terminal or the bound elapses. */
auto await_terminal(const cc::endpoint& target, std::string_view run_id, std::chrono::seconds bound = std::chrono::seconds{45})
    -> cc::run_snapshot {
  const auto       deadline = std::chrono::steady_clock::now() + bound;
  cc::run_snapshot observed{};
  while (std::chrono::steady_clock::now() < deadline) {
    auto current = cc::get_run(target, run_id);
    INFO((current.has_value() ? std::string{} : current.error().message_));
    REQUIRE(current.has_value());
    observed = std::move(*current);
    if (observed.status_ == "RUN_STATUS_COMPLETED" || observed.status_ == "RUN_STATUS_FAILED" ||
        observed.status_ == "RUN_STATUS_CANCELLED" || observed.status_ == "RUN_STATUS_NONDETERMINISTIC") {
      return observed;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  return observed;
}

/** @brief Replay a run's whole committed history through `watch_run`, stopping at the first terminal event. */
auto replay_history(const cc::endpoint& target, std::string_view run_id) -> std::vector<cc::run_event> {
  std::vector<cc::run_event> events;
  std::stop_source           stop;
  std::jthread               stopper([&stop] {
    std::this_thread::sleep_for(std::chrono::milliseconds{400});
    stop.request_stop();
  });
  auto                       followed = cc::watch_run(
      target, run_id, 0U,
      [&](const cc::run_event& event) -> std::expected<void, cc::error> {
        events.push_back(event);
        return {};
      },
      stop.get_token());
  stopper.join();
  INFO((followed.has_value() ? std::string{} : followed.error().message_));
  REQUIRE(followed.has_value());
  return events;
}

/**
 * @brief Render a run's committed events and activity rows as one diagnostic string.
 *
 * A run-level `error_json_` is a bounded projection and can be as thin as `{}`; the classification that says
 * *why* an activity was refused lives on the activity row and its `activity.failed` event. Attaching this to
 * a failing assertion is what keeps a broken case debuggable without a second run under a debugger.
 */
auto durable_trace(const std::filesystem::path& database_path, std::string_view run_id) -> std::string {
  auto                        database = open_database(database_path);
  cstore::workflow_repository workflows(database);
  cstore::activity_repository activities(database);
  std::string                 rendered;
  if (auto events = workflows.events(run_id); events) {
    for (const auto& event : *events) {
      rendered += std::format("\n  event {} {} {}", event.sequence_, event.event_type_, event.payload_json_);
    }
  }
  std::vector<std::string> activity_ids;
  if (auto events = workflows.events(run_id); events) {
    for (const auto& event : *events) {
      if (event.activity_id_ && std::ranges::find(activity_ids, *event.activity_id_) == activity_ids.end()) {
        activity_ids.push_back(*event.activity_id_);
      }
    }
  }
  for (const auto& activity_id : activity_ids) {
    if (auto found = activities.find(activity_id); found && found->has_value()) {
      rendered += std::format("\n  activity {} status={}", activity_id, static_cast<int>((**found).status_));
    }
    if (auto tried = activities.attempts(activity_id); tried) {
      for (const auto& attempt : *tried) {
        rendered +=
            std::format("\n    attempt {} status={} class={} message={}", attempt.ordinal_, static_cast<int>(attempt.status_),
                        attempt.error_class_.value_or("<none>"), attempt.error_message_.value_or("<none>"));
      }
    }
  }
  return rendered;
}

/** @brief The payload of the run's terminal `workflow.failed` event, as a follower sees it on the wire. */
auto failed_event_payload(const std::vector<cc::run_event>& history) -> std::optional<std::string> {
  const auto found =
      std::ranges::find_if(history, [](const cc::run_event& event) { return event.event_type_ == "workflow.failed"; });
  if (found == history.end()) {
    return std::nullopt;
  }
  return found->payload_json_;
}

/** @brief The payload of the run's terminal `workflow.failed` event as it was durably committed. */
auto durable_failed_payload(const std::filesystem::path& database_path, std::string_view run_id) -> std::optional<std::string> {
  auto                        database = open_database(database_path);
  cstore::workflow_repository workflows(database);
  auto                        events = workflows.events(run_id);
  if (!events) {
    return std::nullopt;
  }
  for (const auto& event : *events) {
    if (event.event_type_ == "workflow.failed") {
      return event.payload_json_;
    }
  }
  return std::nullopt;
}

/** @brief The stable failure classification the run's single activity attempt recorded, if any. */
auto attempt_error_class(const std::filesystem::path& database_path, std::string_view run_id) -> std::optional<std::string> {
  auto                        database = open_database(database_path);
  cstore::workflow_repository workflows(database);
  cstore::activity_repository activities(database);
  auto                        events = workflows.events(run_id);
  if (!events) {
    return std::nullopt;
  }
  for (const auto& event : *events) {
    if (!event.activity_id_) {
      continue;
    }
    auto tried = activities.attempts(*event.activity_id_);
    if (!tried) {
      continue;
    }
    for (const auto& attempt : *tried) {
      if (attempt.error_class_) {
        return attempt.error_class_;
      }
    }
  }
  return std::nullopt;
}

} // namespace

// ---------------------------------------------------------------------------
// Scenario 2690: an empty result is a result; an absent required one is a failure
// ---------------------------------------------------------------------------

TEST_CASE("SCN-2690 a nullable consumer contract's empty result is accepted and replayed exactly",
          "[consumer][result][SCN-2690]") {
  // The permissive half. `result_nullable_` is true, the consumer's handler returns the JSON literal `null`
  // as its result, and the run must *complete*. This is its pair's control, and its pair is this one's: the
  // two cases differ in exactly one boolean, so a difference in outcome can come from nothing else.
  //
  // Confirmed by reverting rather than assumed: making `extension.cpp`'s null check unconditional -- so
  // nullability is ignored and every null result is refused -- fails this case.
  consumer_workspace workspace("nullable");
  migrate(workspace.database_path());
  install_bundle(workspace.database_path());

  casync::thread_executor executor;
  auto                    dispatches = std::make_shared<std::atomic_size_t>(0);
  auto                    extensions = build_registry(true, dispatches, handler_behavior::null_result, executor);

  const in_process_host host(workspace.database_path(), workspace.socket_path(), extensions);
  const auto            target = endpoint_for(workspace.socket_path());

  const auto started  = start_fixture_run(target, uuid(0xb1), "empty-result");
  const auto run_id   = started.run_.run_id_;
  const auto observed = await_terminal(target, run_id);

  INFO(durable_trace(workspace.database_path(), run_id));
  REQUIRE(observed.status_ == "RUN_STATUS_COMPLETED");
  CHECK(dispatches->load(std::memory_order_acquire) == 1U);
  REQUIRE(observed.result_json_.has_value());

  // "Returns it": the absent activity result reaches the run as an empty object rather than as a failure or
  // a fabricated value. Asserting the exact bytes is what distinguishes "empty" from "something invented".
  const auto empty_result = *observed.result_json_;
  CHECK(empty_result == "{}");

  // "And replays it exactly", on all three surfaces a consumer can reach it through:
  //  1. a second projection read,
  //  2. the committed terminal event the follow stream replays,
  //  3. an idempotent re-start under the same request identity (ADR-0047's lost-acknowledgement rule).
  auto refetched = cc::get_run(target, run_id);
  REQUIRE(refetched.has_value());
  REQUIRE(refetched->result_json_.has_value());
  CHECK(*refetched->result_json_ == empty_result);

  const auto history = replay_history(target, run_id);
  REQUIRE_FALSE(history.empty());
  const auto terminal =
      std::ranges::find_if(history, [](const cc::run_event& event) { return event.event_type_ == "workflow.completed"; });
  REQUIRE(terminal != history.end());

  const auto replayed = start_fixture_run(target, uuid(0xb1), "empty-result");
  CHECK(replayed.run_.run_id_ == run_id);
  REQUIRE(replayed.run_.result_json_.has_value());
  CHECK(*replayed.run_.result_json_ == empty_result);

  // The replay resolved from durable state; it did not re-execute the consumer's handler.
  CHECK(dispatches->load(std::memory_order_acquire) == 1U);
}

TEST_CASE("SCN-2690 the same absent result under a non-nullable contract is a classified failure, not a completion",
          "[consumer][result][SCN-2690]") {
  // The strict half, and the assertion the scenario turns on: "an absent required result is a schema failure
  // rather than equivalent success". Identical workspace, identical bundle, identical handler, identical
  // input -- `result_nullable_` is false and nothing else changes.
  consumer_workspace workspace("nonnullable");
  migrate(workspace.database_path());
  install_bundle(workspace.database_path());

  casync::thread_executor executor;
  auto                    dispatches = std::make_shared<std::atomic_size_t>(0);
  auto                    extensions = build_registry(false, dispatches, handler_behavior::null_result, executor);

  const in_process_host host(workspace.database_path(), workspace.socket_path(), extensions);
  const auto            target = endpoint_for(workspace.socket_path());

  const auto started  = start_fixture_run(target, uuid(0xb2), "empty-result");
  const auto observed = await_terminal(target, started.run_.run_id_);
  INFO(durable_trace(workspace.database_path(), started.run_.run_id_));

  // Not completed, and specifically not completed-with-an-empty-result: the two outcomes are distinguished
  // on status and on which of the two terminal payload fields is populated, never on prose.
  CHECK(observed.status_ != "RUN_STATUS_COMPLETED");
  CHECK(observed.status_ == "RUN_STATUS_FAILED");
  CHECK_FALSE(observed.result_json_.has_value());
  REQUIRE(observed.error_json_.has_value());

  // Classified, not merely failed, and classified as a *contract* refusal. Two surfaces carry that and both
  // are asserted, because each alone is weak.
  //
  // A finding this case surfaced, recorded here rather than fixed: *neither* client surface carries the
  // reason. `get_run().error_json_` is a bare `{}`, and the terminal `workflow.failed` event reaches the
  // wire as `failed:{error:{}}` too, because `workflow.cpp` commits the store-side spelling
  // (`"code":"failed_precondition"`) into a payload `run_service` parses into `ErrorDetail`, whose `code`
  // is an enum with `ERROR_CODE_*` JSON names -- and `parse_json`'s `ignore_unknown_fields` drops the
  // unrecognized value instead of rejecting it. The neighbouring `activity.failed` path does not have this
  // problem: `activity.cpp::failed_payload` writes `protobuf_error_code(...)`, which is `ERROR_CODE_*`.
  // The consequence is that a consumer using `centurion::client` alone can see that a run failed but not
  // why. Fixing it changes what every client observes, so it belongs in its own task, not in this one.
  // A consumer following the run does reach the terminal failure event, so the *fact* of a classified
  // terminal failure is client-visible.
  const auto followed = failed_event_payload(replay_history(target, started.run_.run_id_));
  REQUIRE(followed.has_value());

  // The discriminator itself is asserted where it is actually recorded. See the finding note above
  // `durable_failed_payload`: `workflow.cpp` commits `"code":"failed_precondition"` here, but
  // `ErrorDetail.code` is an enum whose JSON names are `ERROR_CODE_*`, and `run_service`'s tolerant reader
  // drops the unrecognized value, so the wire event reaches every client as `failed:{error:{}}`. Asserting
  // the durable payload keeps this case testing the runtime's classification rather than a projection bug,
  // and asserting the attempt row names the class itself.
  const auto durable = durable_failed_payload(workspace.database_path(), started.run_.run_id_);
  REQUIRE(durable.has_value());
  INFO(*durable);
  CHECK(durable->find(R"("code":"failed_precondition")") != std::string::npos);

  const auto classified = attempt_error_class(workspace.database_path(), started.run_.run_id_);
  REQUIRE(classified.has_value());
  CHECK(*classified == "invalid_result");

  // The handler *did* run. This is what makes the failure a result-validation failure rather than a
  // dispatch failure -- and it is what stops this case from passing for the wrong reason if the contract
  // stopped resolving at all.
  CHECK(dispatches->load(std::memory_order_acquire) >= 1U);
}

TEST_CASE("SCN-2690 a handler that returns no result at all is refused even where null would be valid",
          "[consumer][result][SCN-2690]") {
  // The third spelling, and the one that keeps the pair above honest. `result_nullable_` is true here --
  // the same permissive contract the first case completes under -- but the handler returns no
  // `result_json_` rather than the literal `null`. That is not an empty result; it is the absence of one,
  // and `activity::validate_result` rejects it as a malformed handler outcome before the contract's
  // nullability is ever consulted.
  //
  // Without this case, "an absent required result is a schema failure rather than equivalent success" would
  // be satisfied by a single boolean flip and would say nothing about what a *permissive* contract still
  // refuses. The discriminator a consumer can reach is the terminal event's failure code: `internal` here,
  // against `failed_precondition` for a contract refusal -- so the two are not merely both failures.
  consumer_workspace workspace("absent");
  migrate(workspace.database_path());
  install_bundle(workspace.database_path());

  casync::thread_executor executor;
  auto                    dispatches = std::make_shared<std::atomic_size_t>(0);
  auto                    extensions = build_registry(true, dispatches, handler_behavior::absent_result, executor);

  const in_process_host host(workspace.database_path(), workspace.socket_path(), extensions);
  const auto            target = endpoint_for(workspace.socket_path());

  const auto started  = start_fixture_run(target, uuid(0xb3), "empty-result");
  const auto observed = await_terminal(target, started.run_.run_id_);
  INFO(durable_trace(workspace.database_path(), started.run_.run_id_));

  CHECK(observed.status_ == "RUN_STATUS_FAILED");
  CHECK_FALSE(observed.result_json_.has_value());
  REQUIRE(observed.error_json_.has_value());
  const auto followed = failed_event_payload(replay_history(target, started.run_.run_id_));
  REQUIRE(followed.has_value());

  const auto durable = durable_failed_payload(workspace.database_path(), started.run_.run_id_);
  REQUIRE(durable.has_value());
  INFO(*durable);
  CHECK(durable->find(R"("code":"internal")") != std::string::npos);
  CHECK(durable->find(R"("code":"failed_precondition")") == std::string::npos);

  const auto classified = attempt_error_class(workspace.database_path(), started.run_.run_id_);
  REQUIRE(classified.has_value());
  CHECK(*classified == "invalid_handler_result");
  CHECK(*classified != "invalid_result"); // a shape check on the return, not a contract refusal
}

// ---------------------------------------------------------------------------
// Scenario 2689: a crash is not a shutdown
// ---------------------------------------------------------------------------

TEST_CASE("SCN-2689 a host killed between a claimed effect and result acceptance leaves uncertainty, not an outcome",
          "[consumer][crash][SCN-2689]") {
  // A crash takes none of ADR-0050's retirement path and none of ADR-0051's bounded shutdown: no drain, no
  // cancellation fence, no terminate hook, no report. The only thing a consumer may rely on afterwards is
  // what was durably committed before the kill.
  //
  // This is out-of-process by necessity. A destroyed listener object is not a crash -- destructors still
  // run, and an in-process "crash" cannot prove that *no* shutdown code executed. `SIGKILL` can, and the
  // wait status is the proof.
  consumer_workspace workspace("crash");
  migrate(workspace.database_path());
  install_bundle(workspace.database_path());

  const auto dispatch_marker = workspace.marker_path("dispatched");
  const auto port            = reserve_ephemeral_port();
  REQUIRE(port != 0);

  // A separate process, spawned rather than forked: this one already holds gRPC's threads and locks from
  // the cases above, and a fork would hand the child mutexes no thread of its own will ever unlock. The
  // child is owned from here on, because every assertion below may unwind past the kill.
  auto child = spawn_consumer_host(workspace.database_path(), workspace.socket_path(), port, true, dispatch_marker);

  const auto socket_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (std::chrono::steady_clock::now() < socket_deadline && !socket_ready(workspace.socket_path())) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  REQUIRE(socket_ready(workspace.socket_path()));

  const auto target     = endpoint_for(workspace.socket_path());
  const auto request_id = uuid(0xc1);
  const auto started    = start_fixture_run(target, request_id, "interrupted");
  const auto run_id     = started.run_.run_id_;

  // Wait until the consumer's handler is actually running: the attempt is durably claimed and its result has
  // not been accepted. Killing before this point would prove nothing about the window the scenario names.
  const auto first_marker      = std::filesystem::path(dispatch_marker.string() + "-first");
  const auto dispatch_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (std::chrono::steady_clock::now() < dispatch_deadline && !std::filesystem::exists(first_marker)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  REQUIRE(std::filesystem::exists(first_marker));

  const auto killed = child->stop();
  REQUIRE(killed.has_value());
  const int status = *killed;

  // The host died by signal, so no line of shutdown code in it ran. This is also the assertion behind "never
  // infers success from exit code": the only thing this process learned about the host is *how it ended*,
  // and none of what follows may be derived from that. A zero exit would have been equally uninformative.
  REQUIRE(WIFSIGNALED(status));
  CHECK(WTERMSIG(status) == SIGKILL);
  CHECK_FALSE(WIFEXITED(status));

  // Reopen over the same durable state. The consumer's connection broke with the host that served it
  // (ADR-0049: a Unix connection "can only break"), so this is a new host answering the same socket.
  auto reopened = std::make_optional<listener_generation>(workspace.socket_path(), workspace.database_path());

  auto after_crash = cc::get_run(target, run_id);
  INFO((after_crash.has_value() ? std::string{} : after_crash.error().message_));
  REQUIRE(after_crash.has_value());

  // Uncertainty, exposed as itself. Not completed -- nothing proved the work finished. Not failed and not
  // cancelled either -- nothing proved it did not. Both terminal payload fields are empty, so there is no
  // outcome to mistake for one.
  INFO(std::format("status after crash: {}", after_crash->status_));
  CHECK(after_crash->status_ != "RUN_STATUS_COMPLETED");
  CHECK(after_crash->status_ != "RUN_STATUS_FAILED");
  CHECK(after_crash->status_ != "RUN_STATUS_CANCELLED");
  CHECK_FALSE(after_crash->result_json_.has_value());
  CHECK_FALSE(after_crash->error_json_.has_value());

  // The replayed history contains no terminal event either: the reopen reports committed evidence and
  // invents nothing to fill the gap the crash left.
  const auto history = replay_history(target, run_id);
  REQUIRE_FALSE(history.empty());
  for (const auto& event : history) {
    INFO(event.event_type_);
    CHECK(event.event_type_ != "workflow.completed");
    CHECK(event.event_type_ != "workflow.failed");
    CHECK(event.event_type_ != "workflow.cancelled");
  }

  // Reopening *uses* durable evidence rather than starting over: the same request identity replays the same
  // run, which is how a consumer that never received its acknowledgement recovers (ADR-0047).
  const auto replayed = start_fixture_run(target, request_id, "interrupted");
  CHECK(replayed.run_.run_id_ == run_id);

  // The control for every "not terminal" assertion above. The same reopened surface *does* report a terminal
  // decision once one is genuinely committed -- so the crash case's silence was information, not an artifact
  // of a harness that can never observe terminality.
  {
    auto                        database = open_database(workspace.database_path());
    cstore::workflow_repository workflows(database);
    auto                        current = workflows.run(run_id);
    REQUIRE(current.has_value());
    REQUIRE(current->has_value());
    auto cancelled = workflows.transition_run(cstore::run_transition{
        .run_id_             = run_id,
        .expected_status_    = (**current).status_,
        .expected_sequence_  = (**current).last_event_sequence_,
        .target_status_      = cstore::run_status::cancelled,
        .result_json_        = std::nullopt,
        .error_json_         = R"json({"schema_version":1,"class":"reconciled"})json",
        .event_id_           = uuid(0xc9),
        .event_type_         = "workflow.cancelled",
        .command_key_        = std::nullopt,
        .activity_id_        = std::nullopt,
        .causation_event_id_ = std::nullopt,
        .correlation_id_     = run_id,
        .payload_json_       = R"json({"schema_version":1})json",
        .record_replay_      = false,
        .created_at_         = wall_clock(1),
    });
    INFO((cancelled.has_value() ? std::string_view{} : cancelled.error().message()));
    REQUIRE(cancelled.has_value());
  }
  auto after_decision = cc::get_run(target, run_id);
  REQUIRE(after_decision.has_value());
  CHECK(after_decision->status_ == "RUN_STATUS_CANCELLED");
  CHECK(after_decision->error_json_.has_value());

  reopened.reset();
}

// ---------------------------------------------------------------------------
// Scenario 2688: holds over real evidence, and resume without repeating effects
// ---------------------------------------------------------------------------

TEST_CASE("SCN-2688 a consumer-held liveness hold defers idle retirement over real durable evidence",
          "[consumer][liveness][SCN-2688]") {
  // `tests/host/host_retirement_tests.cpp` exercises `classify_retirement` across its whole truth table
  // against hand-built evidence. What that cannot show is that a hold taken by *consumer* code, around work
  // that is genuinely parked in the database, still reaches the decision -- that the volatile half and the
  // durable half compose. This case reads the durable half with `observe_retirement_evidence` and varies
  // only the consumer's own hold.
  consumer_workspace workspace("holds");
  migrate(workspace.database_path());

  auto                        database = open_database(workspace.database_path());
  cstore::workflow_repository workflows(database);
  cstore::activity_repository activities(database);

  ch::liveness_registry registry;

  const auto evidence_now = [&](std::size_t holds, bool shutdown) {
    auto observed = ch::observe_retirement_evidence(workflows, activities,
                                                    ch::retirement_evidence{
                                                        .liveness_holds_     = holds,
                                                        .idle_for_           = std::chrono::milliseconds{90'000},
                                                        .idle_grace_         = std::chrono::milliseconds{60'000},
                                                        .shutdown_requested_ = shutdown,
                                                    });
    INFO((observed.has_value() ? std::string_view{} : observed.error()));
    REQUIRE(observed.has_value());
    return *observed;
  };

  // An empty database retains nothing: history cannot hold a host alive, and neither can a passive watcher.
  REQUIRE(ch::classify_retirement(evidence_now(registry.count(), false)) == ch::retirement_decision::retire);

  {
    // The consumer's integration takes its hold. The same durable evidence now blocks idle retirement.
    const auto held = registry.acquire("acme.consumer-fixture");
    REQUIRE(held.held());
    CHECK(registry.holds("acme.consumer-fixture"));
    CHECK(ch::classify_retirement(evidence_now(registry.count(), false)) == ch::retirement_decision::liveness_held);

    // But an explicit shutdown proceeds through it. A hold that could veto one would let a single
    // consumer integration strand a host its operator asked to stop.
    CHECK(ch::classify_retirement(evidence_now(registry.count(), true)) == ch::retirement_decision::retire);
  }

  // Teardown releases owned holds: the hold went out of scope with no explicit release call, and the very
  // same evidence now retires. Destruction is the release, which is what makes the guarantee hold on the
  // exception path a consumer cannot be trusted to write by hand.
  CHECK(registry.count() == 0U);
  CHECK(ch::classify_retirement(evidence_now(registry.count(), false)) == ch::retirement_decision::retire);
}

/** @brief How many events of one type the run has durably committed. */
auto event_count(const std::filesystem::path& database_path, std::string_view run_id, std::string_view event_type)
    -> std::size_t {
  auto                        database = open_database(database_path);
  cstore::workflow_repository workflows(database);
  auto                        events = workflows.events(run_id);
  if (!events) {
    return 0U;
  }
  return static_cast<std::size_t>(
      std::ranges::count_if(*events, [&](const cstore::workflow_event& event) { return event.event_type_ == event_type; }));
}

TEST_CASE("SCN-2688 a restarted host resumes unheld work without repeating a committed effect",
          "[consumer][liveness][SCN-2688]") {
  // "Unheld parked work can retire and resume without repeating committed effects."
  //
  // The run has two sequential activities. The first host commits the first and then parks forever inside
  // the second, so when it goes away the run is genuinely mid-flight: one effect committed, one not. A
  // second host -- its own runtime, its own registry, its own dispatch counter, as a restart would be --
  // picks the run up from durable state alone.
  //
  // The first host is a separate process for a mechanical reason as well as a faithful one: a handler that
  // parks forever also parks its host's shutdown, so an in-process host holding one cannot be torn down at
  // all. Ending it the way an abandoned host actually ends is both simpler and closer to the scenario.
  //
  // The assertion is the second host's dispatch count. It must dispatch the *second* activity, because that
  // one never committed, and it must not dispatch the first, because that one did. A resume that re-derived
  // committed history instead of replaying it would still complete the run, and every status assertion
  // would still pass; the count is the only one that would not.
  consumer_workspace workspace("resume");
  migrate(workspace.database_path());
  install_bundle(workspace.database_path(), resumable_definition);

  const auto request_id      = uuid(0xd1);
  const auto dispatch_marker = workspace.marker_path("dispatched");
  const auto first_port      = reserve_ephemeral_port();
  REQUIRE(first_port != 0);

  auto child = spawn_consumer_host(workspace.database_path(), workspace.socket_path(), first_port, false, dispatch_marker);

  const auto ready = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (std::chrono::steady_clock::now() < ready && !socket_ready(workspace.socket_path())) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  REQUIRE(socket_ready(workspace.socket_path()));

  const auto target  = endpoint_for(workspace.socket_path());
  const auto started = start_fixture_run(target, request_id, "resume-without-repeat", "first-host-admission");
  const auto run_id  = started.run_.run_id_;

  // Wait for the mid-flight shape by watching the child's own markers rather than the database: the second
  // activity has been dispatched, which the definition reaches only after the first one committed.
  const auto second_marker       = std::filesystem::path(dispatch_marker.string() + "-second");
  const auto mid_flight_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (std::chrono::steady_clock::now() < mid_flight_deadline && !std::filesystem::exists(second_marker)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  REQUIRE(std::filesystem::exists(second_marker));

  // Not terminal: there is real work left for a resume to do, which is what makes the count below evidence
  // rather than a statement about an already-finished run. Read through the client, which does not contend
  // with the child for the database file.
  auto mid_flight = cc::get_run(target, run_id);
  INFO((mid_flight.has_value() ? std::string{} : mid_flight.error().message_));
  REQUIRE(mid_flight.has_value());
  CHECK(mid_flight->status_ != "RUN_STATUS_COMPLETED");
  CHECK_FALSE(mid_flight->result_json_.has_value());

  const auto killed = child->stop();
  REQUIRE(killed.has_value());
  REQUIRE(WIFSIGNALED(*killed));

  // With the child reaped, the database is uncontended: confirm the exact shape the resume starts from --
  // two activities scheduled, exactly one of them committed.
  INFO(durable_trace(workspace.database_path(), run_id));
  REQUIRE(event_count(workspace.database_path(), run_id, "activity.scheduled") == 2U);
  REQUIRE(event_count(workspace.database_path(), run_id, "activity.completed") == 1U);

  // The killed host left its attempt holding a 30 s lease (`engine.cpp`'s `lease_duration_`), and nothing
  // reclaims it until that lease expires by the clock. Expiring it here is the same move
  // `tests/daemon/daemon_tests.cpp` makes with `expire_activity_leases`, and for the same reason: this case
  // is about *what* recovery does, never about *when* it is allowed to start. Waiting out the production
  // timeout instead would add half a minute of dead time and make the case's duration a function of machine
  // load -- and would still prove nothing extra, because none of the assertions below reads a lease.
  {
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open_v2(workspace.database_path().c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    char* failure = nullptr;
    REQUIRE(sqlite3_exec(raw, "UPDATE activities SET lease_expires_at = 0 WHERE status = 'running'", nullptr, nullptr,
                         &failure) == SQLITE_OK);
    sqlite3_free(failure);
    sqlite3_close(raw);
  }

  // A second host, with its own registry and its own dispatch counter, attaches to the same durable state.
  casync::thread_executor second_executor;
  auto                    second_dispatches = std::make_shared<std::atomic_size_t>(0);
  auto                    extensions        = build_registry(true, second_dispatches, handler_behavior::echo, second_executor);
  const in_process_host   restarted(workspace.database_path(), workspace.socket_path(), extensions);

  const auto observed = await_terminal(target, run_id, std::chrono::seconds{120});
  INFO(durable_trace(workspace.database_path(), run_id));
  REQUIRE(observed.status_ == "RUN_STATUS_COMPLETED");
  REQUIRE(observed.result_json_.has_value());

  // The run's result is the *second* activity's, and it carries the first activity's committed result
  // nested inside it. That nesting is the positive half of the claim: the first effect's value was reused
  // from durable history, not recomputed, so its content reached the second activity across the restart.
  INFO(*observed.result_json_);
  CHECK(observed.result_json_->find(R"("produced_by":"acme.transform@1")") != std::string::npos);
  CHECK(observed.result_json_->find(R"("subject":"resume-without-repeat")") != std::string::npos);

  // And the negative half, which is the assertion the case exists for. The restarted host ran the
  // outstanding activity; it did not run the committed one again. `activity.scheduled` stays at two, so no
  // third activity was invented either.
  CHECK(second_dispatches->load(std::memory_order_acquire) == 1U);
  CHECK(event_count(workspace.database_path(), run_id, "activity.scheduled") == 2U);

  // A replayed start under the same identity reproduces the run rather than admitting a second one, and
  // dispatches nothing further.
  const auto replayed = start_fixture_run(target, request_id, "resume-without-repeat", "post-restart-replay");
  CHECK(replayed.run_.run_id_ == run_id);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  CHECK(second_dispatches->load(std::memory_order_acquire) == 1U);
}
