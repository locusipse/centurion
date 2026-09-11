/**
 * @file
 * @brief Consumer acceptance for reconnect and follow cancellation, driven through `centurion::client` (task 6478).
 *
 * These cases own the clause task 6477 deliberately left open in scenario 2687 -- "a valid result survives
 * reconnect" -- and the observation half of scenario 2689's "cancellation fences late results".
 *
 * Why these are in-tree rather than in `tests/source_consumer/`: the out-of-tree acceptance scenario costs a
 * second full Centurion build (~375 s locally, a 1800 s ctest timeout), and what is under test here is a
 * property of `centurion::client`'s *cursor arithmetic and cancellation scoping* against a real owner-only
 * Unix listener. Neither needs a second build to be true, and a regression guard on a client library must not
 * depend on one. `docs/library-consumption.md` already names this two-tier split as the pattern
 * (`tests/runtime/extension_composition_tests.cpp` is its first instance); the out-of-tree fixture keeps
 * exactly the claim only it can make -- that a consumer building against public targets alone, with the
 * staged Centurion source deleted, links and runs.
 *
 * The durable state here is seeded through `centurion::store` on the *harness* side, never through the
 * client: that is what lets a case place the stream break at an exact sequence instead of racing a live
 * producer. The complementary claim -- that a result is *validly produced* by a consumer-registered handler
 * rather than merely written -- belongs to `consumer_recovery_tests.cpp`, which drives a real runtime.
 * @see consumer_recovery_tests.cpp
 * @see docs/adr/0042-consumer-boundary-for-library-consumption.md
 * @see docs/library-consumption.md
 */
#include "console_engine.hpp"
#include "unix_listener.hpp"

import centurion.async;
import centurion.client;
import centurion.identity;
import centurion.store;

#include "consumer_harness.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <sqlite3.h>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

namespace cc     = centurion::client;
namespace cstore = centurion::store;

constexpr std::string_view bundle_name = "acme.consumer-reconnect";

/** @brief The exact bytes a completed run's result must still carry after the stream broke and resumed. */
constexpr std::string_view terminal_result = R"json({"produced_by":"acme.transform@1","subject":"survives-reconnect"})json";

/**
 * @brief Assert that a JSON blob carries both fields of `terminal_result`, without depending on key order.
 *
 * Every JSON result a consumer can read through this client -- the run projection's `result_json_` and the
 * terminal event's payload alike -- is re-serialized from a `google.protobuf.Struct` on the way out, and a
 * Protobuf map has no defined JSON key order. Two reads of one unchanged durable value therefore may differ
 * in key order; this suite observed both surfaces doing it. A byte comparison against a literal is a flake
 * waiting for a rebuild, so "the result survived" is asserted as a statement about the value.
 */
void carries_terminal_result(std::string_view json) {
  INFO(json);
  CHECK(json.find(R"("produced_by":"acme.transform@1")") != std::string_view::npos);
  CHECK(json.find(R"("subject":"survives-reconnect")") != std::string_view::npos);
}

using namespace consumer_fixture; // NOLINT(google-build-using-namespace) -- test-local fixture namespace

/** @brief Install and publish the fixture bundle. Installation is a host capability, never an RPC (ADR-0047). */
void install_bundle(const std::filesystem::path& database_path) {
  auto                      database = open_database(database_path);
  cstore::bundle_repository bundles(database);
  const auto                at        = wall_clock();
  auto                      installed = bundles.install(cstore::install_workflow_bundle_request{
      .id_ = uuid(0x01),
      .identity_ =
          cstore::workflow_bundle_identity{
              .name_    = std::string(bundle_name),
              .version_ = 1,
              .input_contract_json_ =
                  R"json({"schema_version":1,"required":{"subject":"string"},"additional_properties":false})json",
              .input_contract_sha256_ = std::string(64, 'c'),
              .authorized_principals_ = {std::string(host_principal)}},
      .definition_ =
          cstore::workflow_definition{
              .id_                    = uuid(0x02),
              .name_                  = std::string(bundle_name),
              .version_               = 1,
              .source_                = "return true\n",
              .source_sha256_         = std::string(64, 'd'),
              .lua_version_           = "5.5",
              .engine_version_        = "1",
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

/**
 * @brief Commit one durable run transition, appending exactly one event.
 * @return The sequence the appended event committed at.
 */
auto advance(const std::filesystem::path& database_path, std::string_view run_id, cstore::run_status expected,
             std::uint64_t expected_sequence, cstore::run_status target, std::string_view event_type, std::uint64_t event_seed,
             std::optional<std::string> result = std::nullopt) -> std::uint64_t {
  // The committed event payload is built exactly as `workflow.cpp` builds it, because the terminal event's
  // `result` field is where a follower sees the result on the wire: `run_service` parses the event payload
  // into `RunCompletedEvent.result`, and a payload without that key reaches the consumer as `completed: {}`.
  // Seeding the projection alone would leave this suite asserting a shape production never writes.
  const auto                  payload  = result ? std::format(R"json({{"result":{},"schema_version":1}})json", *result)
                                                : std::string(R"json({"schema_version":1})json");
  auto                        database = open_database(database_path);
  cstore::workflow_repository workflows(database);
  auto                        moved = workflows.transition_run(cstore::run_transition{
      .run_id_             = std::string(run_id),
      .expected_status_    = expected,
      .expected_sequence_  = expected_sequence,
      .target_status_      = target,
      .result_json_        = std::move(result),
      .error_json_         = std::nullopt,
      .event_id_           = uuid(event_seed),
      .event_type_         = std::string(event_type),
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = std::string(run_id),
      .payload_json_       = payload,
      .record_replay_      = false,
      .created_at_         = wall_clock(static_cast<std::int64_t>(event_seed)),
  });
  INFO((moved.has_value() ? std::string_view{} : moved.error().message()));
  REQUIRE(moved.has_value());
  return moved->last_event_sequence_;
}

/**
 * @brief Link a run to an open console session owned by this principal.
 *
 * Written directly, as `tests/client/client_tests.cpp` does: `CancelRun` resolves its authority through
 * selected-console lineage, and nothing in the public client or the owner-only listener creates such a
 * session. That is also why the case below cancels a `start_run` run rather than a bundle-admitted one --
 * a schema trigger makes a bundle admission and a console link mutually exclusive in both directions, and
 * `docs/library-consumption.md` records that a bundle-admitted run consequently "cannot be cancelled or
 * answered through any transport today". Cancelling one is not this task's to close: the same document
 * files widening that authority as an open question needing its own decision record.
 */
void link_console_session(const std::filesystem::path& path, std::string_view console_id, std::string_view run_id) {
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  const auto sql     = std::format(R"sql(
insert into console_sessions (id, owner_principal, status, created_at, updated_at)
values ('{0}', '{1}', 'open', 1, 1);
insert into console_entries (id, console_session_id, sequence, kind, content_json, created_at)
values ('019d2000-0000-7000-8000-0000000000c1', '{0}', 1, 'command_request', '{{}}', 1);
insert into console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
values ('{0}', '{2}', '019d2000-0000-7000-8000-0000000000c1', 'workflow_command', 1);
)sql",
                                   console_id, host_principal, run_id);
  char*      failure = nullptr;
  INFO(sql);
  REQUIRE(sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, &failure) == SQLITE_OK);
  sqlite3_free(failure);
  sqlite3_close(raw);
}

auto endpoint_for(const std::filesystem::path& socket, std::chrono::milliseconds deadline) -> cc::endpoint {
  return cc::endpoint{.target_ = std::format("unix:{}", socket.string()), .deadline_ = deadline};
}

auto start_fixture_run(const cc::endpoint& target, std::string_view request_id) -> cc::start_bundle_run_outcome {
  auto started = cc::start_bundle_run(target, cc::start_bundle_run_input{
                                                  .bundle_name_           = std::string(bundle_name),
                                                  .bundle_version_        = 0,
                                                  .use_published_version_ = true,
                                                  .input_json_            = R"json({"subject":"survives-reconnect"})json",
                                                  .request_id_            = std::string(request_id),
                                              });
  INFO((started.has_value() ? std::string{} : started.error().message_));
  REQUIRE(started.has_value());
  return std::move(*started);
}

/** @brief Everything one follow observed, recorded under a lock because the sink runs on the watcher thread. */
struct follow_record {
  std::mutex                 mutex_;
  std::vector<std::uint64_t> sequences_;
  std::vector<std::string>   types_;
  std::optional<std::string> terminal_payload_;

  void accept(const cc::run_event& event) {
    const std::lock_guard guard(mutex_);
    sequences_.push_back(event.sequence_);
    types_.push_back(event.event_type_);
    if (event.event_type_ == "workflow.completed") {
      terminal_payload_ = event.payload_json_;
    }
  }

  [[nodiscard]] auto count() -> std::size_t {
    const std::lock_guard guard(mutex_);
    return sequences_.size();
  }

  [[nodiscard]] auto sequences() -> std::vector<std::uint64_t> {
    const std::lock_guard guard(mutex_);
    return sequences_;
  }

  [[nodiscard]] auto terminal() -> std::optional<std::string> {
    const std::lock_guard guard(mutex_);
    return terminal_payload_;
  }
};

} // namespace

// ---------------------------------------------------------------------------
// Scenario 2687, the clause task 6477 left open: "a valid result survives reconnect"
// ---------------------------------------------------------------------------

TEST_CASE("SCN-2687 a consumer resumes strictly after its last accepted cursor and the result survives the break",
          "[consumer][reconnect][SCN-2687]") {
  // This is the *caller-driven* half of the durable-cursor contract, and it is deterministic: it depends on
  // no classification of how a broken stream ends. A consumer that has accepted sequences up to N reopens
  // with `after_sequence = N` and must receive exactly N+1.. once each, in order, terminal event included.
  //
  // The stronger claim -- that `watch_run` performs that resume *internally* across a host that went away
  // and came back -- is the next case. Both are kept, because they fail for different reasons: this one
  // fails if the cursor contract is broken, and that one fails if the client's retry classification is.
  //
  // What this case does and does not pin, established by reverting the behaviour rather than assumed: the
  // client enforces its cursor in two places -- it sends `after_sequence` on the request, and it drops any
  // event at or below its cursor before the sink. Reverting either one alone leaves this case *passing*,
  // because the other is a complete backstop; reverting both makes it fail. So this asserts the contract a
  // consumer actually depends on -- nothing re-delivered, nothing skipped -- and deliberately does not claim
  // to pin either mechanism individually. A case that claimed otherwise would be claiming a guard it does
  // not have.
  consumer_workspace workspace("cursor");
  migrate(workspace.database_path());
  install_bundle(workspace.database_path());

  auto       generation = std::make_optional<listener_generation>(workspace.socket_path(), workspace.database_path());
  const auto target     = endpoint_for(workspace.socket_path(), std::chrono::seconds{5});

  const auto started = start_fixture_run(target, uuid(0xa1));
  const auto run_id  = started.run_.run_id_;
  REQUIRE(started.run_.last_event_sequence_ == 1U); // `workflow.started`

  // A partial history the consumer accepts before it disconnects.
  REQUIRE(advance(workspace.database_path(), run_id, cstore::run_status::pending, 1U, cstore::run_status::runnable,
                  "workflow.status_changed", 0x11) == 2U);
  REQUIRE(advance(workspace.database_path(), run_id, cstore::run_status::runnable, 2U, cstore::run_status::running,
                  "workflow.status_changed", 0x12) == 3U);

  follow_record first;
  {
    std::stop_source stop;
    auto             followed = cc::watch_run(
        target, run_id, 0U,
        [&](const cc::run_event& event) -> std::expected<void, cc::error> {
          first.accept(event);
          if (event.sequence_ >= 3U) {
            stop.request_stop();
          }
          return {};
        },
        stop.get_token());
    INFO((followed.has_value() ? std::string{} : followed.error().message_));
    REQUIRE(followed.has_value());
  }
  REQUIRE(first.sequences() == std::vector<std::uint64_t>{1U, 2U, 3U});

  // The consumer is gone; the run keeps progressing and reaches a terminal result while nobody is watching.
  REQUIRE(advance(workspace.database_path(), run_id, cstore::run_status::running, 3U, cstore::run_status::waiting_activity,
                  "workflow.status_changed", 0x13) == 4U);
  REQUIRE(advance(workspace.database_path(), run_id, cstore::run_status::waiting_activity, 4U, cstore::run_status::runnable,
                  "workflow.status_changed", 0x14) == 5U);
  REQUIRE(advance(workspace.database_path(), run_id, cstore::run_status::runnable, 5U, cstore::run_status::running,
                  "workflow.status_changed", 0x15) == 6U);
  REQUIRE(advance(workspace.database_path(), run_id, cstore::run_status::running, 6U, cstore::run_status::completed,
                  "workflow.completed", 0x16, std::string(terminal_result)) == 7U);

  // It also reconnects to a *different* listener generation over the same durable state, which is the only
  // shape ADR-0049 permits: a Unix connection is bound to an inode and "cannot be silently redirected to a
  // different instance -- it can only break".
  generation.reset();
  generation.emplace(workspace.socket_path(), workspace.database_path());

  follow_record resumed;
  {
    std::stop_source stop;
    auto             followed = cc::watch_run(
        target, run_id, 3U,
        [&](const cc::run_event& event) -> std::expected<void, cc::error> {
          resumed.accept(event);
          if (event.event_type_ == "workflow.completed") {
            stop.request_stop();
          }
          return {};
        },
        stop.get_token());
    INFO((followed.has_value() ? std::string{} : followed.error().message_));
    REQUIRE(followed.has_value());
  }

  // Strictly after the cursor: nothing already accepted is re-delivered, and nothing committed is skipped.
  // Asserting the exact vector rather than "contains 6" is what makes a duplicate and a gap both failures.
  CHECK(resumed.sequences() == std::vector<std::uint64_t>{4U, 5U, 6U, 7U});

  // The result is *valid*, not merely present: the terminal event delivered after the break carries the
  // value the run committed before it, and `get_run` agrees with the stream. A client that reported
  // completion without the payload, or that delivered a terminal event carrying someone else's result,
  // fails on content here rather than passing on status.
  const auto terminal = resumed.terminal();
  REQUIRE(terminal.has_value());
  carries_terminal_result(*terminal);

  auto fetched = cc::get_run(target, run_id);
  INFO((fetched.has_value() ? std::string{} : fetched.error().message_));
  REQUIRE(fetched.has_value());
  CHECK(fetched->status_ == "RUN_STATUS_COMPLETED");
  REQUIRE(fetched->result_json_.has_value());
  CHECK(fetched->last_event_sequence_ == 7U);

  carries_terminal_result(*fetched->result_json_);

  // And it is not one lucky read: reading it again after the reconnect yields the same value.
  //
  // See `carries_terminal_result` for why this is a field comparison rather than a byte comparison.
  auto reread = cc::get_run(target, run_id);
  REQUIRE(reread.has_value());
  REQUIRE(reread->result_json_.has_value());
  carries_terminal_result(*reread->result_json_);
  CHECK(reread->result_json_->size() == fetched->result_json_->size());
}

TEST_CASE("SCN-2687 watch_run itself resumes across a host that went away and came back", "[consumer][reconnect][SCN-2687]") {
  // The client-internal half. A follow is live when its listener generation is destroyed mid-stream; a new
  // generation binds the same socket path while the client is inside its bounded backoff. The consumer's
  // single `watch_run` call must span the break and deliver the events committed while it was disconnected
  // -- once each, strictly after the cursor it had reached.
  //
  // This is what fails if `watch_run` classifies a vanished host as a terminal rather than a transient
  // failure: the call returns an error instead of spanning the break, and the sequences below are short.
  consumer_workspace workspace("autoresume");
  migrate(workspace.database_path());
  install_bundle(workspace.database_path());

  auto       generation = std::make_optional<listener_generation>(workspace.socket_path(), workspace.database_path());
  const auto target     = endpoint_for(workspace.socket_path(), std::chrono::seconds{5});

  const auto started = start_fixture_run(target, uuid(0xa2));
  const auto run_id  = started.run_.run_id_;
  REQUIRE(advance(workspace.database_path(), run_id, cstore::run_status::pending, 1U, cstore::run_status::runnable,
                  "workflow.status_changed", 0x21) == 2U);

  follow_record           record;
  std::mutex              gate;
  std::condition_variable reached;
  bool                    at_break = false;

  std::stop_source stop;
  std::jthread     watcher([&] {
    auto followed = cc::watch_run(
        target, run_id, 0U,
        [&](const cc::run_event& event) -> std::expected<void, cc::error> {
          record.accept(event);
          if (event.sequence_ == 2U) {
            {
              const std::lock_guard guard(gate);
              at_break = true;
            }
            reached.notify_all();
          }
          if (event.event_type_ == "workflow.completed") {
            stop.request_stop();
          }
          return {};
        },
        stop.get_token());
    if (!followed) {
      // Recorded rather than asserted here: Catch2's assertion macros are not thread-safe, and the
      // consumer-visible consequence (a short sequence vector) is asserted on the main thread below.
      const std::lock_guard guard(record.mutex_);
      record.terminal_payload_ = std::format("watch_run failed: {}", followed.error().message_);
    }
  });

  {
    std::unique_lock waiting(gate);
    REQUIRE(reached.wait_for(waiting, std::chrono::seconds{10}, [&] { return at_break; }));
  }

  // Break the stream by destroying the host that was serving it, then commit the terminal result while no
  // host is listening, then bring a new generation up on the same socket. The client's bounded backoff
  // (six no-progress attempts, ~1.6 s of sleeps) is the window this must land inside.
  generation.reset();
  REQUIRE(advance(workspace.database_path(), run_id, cstore::run_status::runnable, 2U, cstore::run_status::running,
                  "workflow.status_changed", 0x22) == 3U);
  REQUIRE(advance(workspace.database_path(), run_id, cstore::run_status::running, 3U, cstore::run_status::completed,
                  "workflow.completed", 0x23, std::string(terminal_result)) == 4U);
  generation.emplace(workspace.socket_path(), workspace.database_path());

  watcher.join();

  INFO(record.terminal().value_or("<no terminal event and no recorded failure>"));
  CHECK(record.sequences() == std::vector<std::uint64_t>{1U, 2U, 3U, 4U});
  const auto terminal = record.terminal();
  REQUIRE(terminal.has_value());
  carries_terminal_result(*terminal);
}

// ---------------------------------------------------------------------------
// Scenario 2689, observation half: "disconnect cancels observation only"
// ---------------------------------------------------------------------------

TEST_CASE("SCN-2689 stopping a follow cancels the observation promptly and never the run", "[consumer][cancellation][SCN-2689]") {
  // Two separate claims, and the second is the one that needs a *timing* assertion to mean anything.
  //
  //  1. Stopping the follow does not touch the run. `docs/tech-spec` is explicit: "Disconnect cancels
  //     observation only". A consumer that lost its connection must not find its work cancelled.
  //  2. The stop takes effect promptly, which is the only externally visible consequence of the
  //     `cancellation_source`/`cancellation_registration` seam task 6477 introduced. The seam's whole job is
  //     to arm a callback that calls `ClientContext::TryCancel` on the in-flight stream. With it armed, a
  //     follow parked on a run with no live producer returns within milliseconds of the stop. With it
  //     disarmed -- delete the `on_stop` registration in `client_bridge.cpp::watch_run` and the code still
  //     compiles and still returns success -- the blocked `Read` runs to the endpoint deadline first, and
  //     only the outer loop's `stop_requested()` check ends the call. The deadline below is an order of
  //     magnitude longer than the bound asserted, so the two outcomes cannot be confused.
  consumer_workspace workspace("observe");
  migrate(workspace.database_path());
  install_bundle(workspace.database_path());

  const listener_generation generation(workspace.socket_path(), workspace.database_path());
  const auto                target = endpoint_for(workspace.socket_path(), std::chrono::seconds{30});

  const auto started = start_fixture_run(target, uuid(0xa3));
  const auto run_id  = started.run_.run_id_;

  std::atomic_size_t delivered{0};
  std::stop_source   stop;
  std::jthread       stopper([&stop] {
    std::this_thread::sleep_for(std::chrono::milliseconds{250});
    stop.request_stop();
  });

  const auto began    = std::chrono::steady_clock::now();
  auto       followed = cc::watch_run(
      target, run_id, 0U,
      [&](const cc::run_event&) -> std::expected<void, cc::error> {
        delivered.fetch_add(1, std::memory_order_acq_rel);
        return {};
      },
      stop.get_token());
  const auto elapsed = std::chrono::steady_clock::now() - began;
  stopper.join();

  // A stopped follow is a clean end, not a failure: the caller asked to stop observing.
  INFO((followed.has_value() ? std::string{} : followed.error().message_));
  REQUIRE(followed.has_value());
  CHECK(delivered.load(std::memory_order_acquire) == 1U); // `workflow.started`, then parked

  INFO(std::format("follow returned after {} ms against a 30000 ms endpoint deadline",
                   std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()));
  CHECK(elapsed < std::chrono::seconds{5});

  // And the run itself is untouched: same status, same durable head, and specifically not cancelled.
  auto fetched = cc::get_run(target, run_id);
  INFO((fetched.has_value() ? std::string{} : fetched.error().message_));
  REQUIRE(fetched.has_value());
  CHECK(fetched->status_ == "RUN_STATUS_PENDING");
  CHECK(fetched->last_event_sequence_ == 1U);
  CHECK_FALSE(fetched->result_json_.has_value());
  CHECK_FALSE(fetched->error_json_.has_value());
}

TEST_CASE("SCN-2689 a cancellation registration is scoped to its own reconnect attempt", "[consumer][cancellation][SCN-2689]") {
  // The seam's scoping rule, stated in `client_types.hpp`: one registration per reconnect attempt, disarmed
  // when that attempt's `ClientContext` goes out of scope. A registration that outlived its attempt would
  // hold a dangling `&context` and call `TryCancel` on a destroyed object when the stop finally arrives.
  //
  // This case creates several attempts against one long-lived `stop_source` -- the host is absent, so every
  // attempt fails and the client retries -- and only then requests the stop. A stale registration is a
  // use-after-free, so the detector for it is ASan, not an assertion: run this suite as
  // `ctest --preset asan -R centurion.consumer` (the `asan` gate's usual `-R host` filter does not reach
  // it). Under the plain preset the case still pins the observable contract -- that a stop arriving
  // mid-retry ends the follow cleanly rather than as a failure -- which is what the assertions below check.
  consumer_workspace workspace("scope");
  migrate(workspace.database_path());
  install_bundle(workspace.database_path());

  std::string run_id;
  {
    const listener_generation generation(workspace.socket_path(), workspace.database_path());
    const auto                warm = endpoint_for(workspace.socket_path(), std::chrono::seconds{5});
    run_id                         = start_fixture_run(warm, uuid(0xa4)).run_.run_id_;
  }
  // No listener now owns the socket, so every attempt below fails transiently and is retried.
  const auto target = endpoint_for(workspace.socket_path(), std::chrono::seconds{5});

  std::stop_source stop;
  std::jthread     stopper([&stop] {
    // Long enough for several attempts (sleeps of 25, 50, 100, 200 ms) to arm and disarm a registration.
    std::this_thread::sleep_for(std::chrono::milliseconds{400});
    stop.request_stop();
  });

  bool sink_called = false;
  auto followed    = cc::watch_run(
      target, run_id, 0U,
      [&](const cc::run_event&) -> std::expected<void, cc::error> {
        sink_called = true;
        return {};
      },
      stop.get_token());
  stopper.join();

  // A stop that lands between attempts ends the follow cleanly; one that lands during an attempt is carried
  // by that attempt's own registration. Either way the call returns success and invents no event.
  INFO((followed.has_value() ? std::string{} : followed.error().message_));
  CHECK(followed.has_value());
  CHECK_FALSE(sink_called);
}

TEST_CASE("SCN-2689 cancellation through the public client fences a late result and keeps the empty outcome",
          "[consumer][cancellation][SCN-2689]") {
  // The other half of scenario 2689's cancellation clause, and the half that is about the *run* rather than
  // about the observation: "cancellation fences late results". ADR-0051 is precise about what carries that
  // guarantee -- not the publication fence, which still admits evidence of what already ran, but the
  // acceptance fence: "it refuses the proof whoever presents it, and the cancelled run keeps its terminal
  // outcome and its empty result. Proving what happened never changes what the run may do."
  //
  // This case asserts that from the consumer's side of the wire: what a client can still see after
  // cancelling, and what it must never see afterwards however the work ends.
  consumer_workspace workspace("fence");
  migrate(workspace.database_path());
  {
    auto                        database = open_database(workspace.database_path());
    cstore::workflow_repository workflows(database);
    auto                        inserted = workflows.insert_definition(cstore::workflow_definition{
        .id_                    = std::string(centurion::identity::builtin_workflow_definition_id),
        .name_                  = "acme.consumer-fence",
        .version_               = 1,
        .source_                = "return workflow.complete({ ok = true })\n",
        .source_sha256_         = std::string(64, 'b'),
        .lua_version_           = "5.5",
        .engine_version_        = "1",
        .capabilities_json_     = "{}",
        .default_policy_json_   = "{}",
        .origin_                = cstore::workflow_origin::file,
        .created_by_session_id_ = std::nullopt,
        .created_at_            = wall_clock(),
    });
    INFO((inserted.has_value() ? std::string_view{} : inserted.error().message()));
    REQUIRE(inserted.has_value());
  }

  const listener_generation generation(workspace.socket_path(), workspace.database_path());
  const auto                target = endpoint_for(workspace.socket_path(), std::chrono::seconds{5});

  auto started = cc::start_run(target, cc::start_run_input{.input_json_ = "{}"});
  INFO((started.has_value() ? std::string{} : started.error().message_));
  REQUIRE(started.has_value());
  const auto run_id = started->run_id_;

  const auto console_id = uuid(0x40);
  link_console_session(workspace.database_path(), console_id, run_id);

  auto cancelled = cc::cancel_run(
      target, cc::cancel_run_input{.console_session_id_ = console_id, .run_id_ = run_id, .expected_event_sequence_ = 1U});
  INFO((cancelled.has_value() ? std::string{} : cancelled.error().message_));
  REQUIRE(cancelled.has_value());
  CHECK(cancelled->run_.status_ == "RUN_STATUS_CANCELLED");
  // The empty result is part of the guarantee, not an incidental detail: a cancelled run reports its
  // outcome rather than assuming interruption meant success.
  CHECK_FALSE(cancelled->run_.result_json_.has_value());

  // A late result. This is the only thing that could resurrect the run, and it must not: a terminal run
  // refuses a further transition, so the fence holds at the durable boundary rather than by convention.
  {
    auto                        database = open_database(workspace.database_path());
    cstore::workflow_repository workflows(database);
    auto                        late = workflows.transition_run(cstore::run_transition{
        .run_id_             = run_id,
        .expected_status_    = cstore::run_status::cancelled,
        .expected_sequence_  = cancelled->run_.last_event_sequence_,
        .target_status_      = cstore::run_status::completed,
        .result_json_        = std::string(terminal_result),
        .error_json_         = std::nullopt,
        .event_id_           = uuid(0x41),
        .event_type_         = "workflow.completed",
        .command_key_        = std::nullopt,
        .activity_id_        = std::nullopt,
        .causation_event_id_ = std::nullopt,
        .correlation_id_     = run_id,
        .payload_json_       = std::format(R"json({{"result":{},"schema_version":1}})json", terminal_result),
        .record_replay_      = false,
        .created_at_         = wall_clock(1),
    });
    REQUIRE_FALSE(late.has_value());
  }

  // And the consumer still sees the cancellation, with no result and no completion event anywhere in the
  // history it can replay. The event assertion is what would catch a fence that refused the *projection*
  // update while still committing an event -- the shape a reader would then see as a completed run.
  auto after = cc::get_run(target, run_id);
  INFO((after.has_value() ? std::string{} : after.error().message_));
  REQUIRE(after.has_value());
  CHECK(after->status_ == "RUN_STATUS_CANCELLED");
  CHECK_FALSE(after->result_json_.has_value());
  CHECK(after->last_event_sequence_ == cancelled->run_.last_event_sequence_);

  follow_record replayed;
  {
    std::stop_source stop;
    std::jthread     stopper([&stop] {
      std::this_thread::sleep_for(std::chrono::milliseconds{300});
      stop.request_stop();
    });
    auto             followed = cc::watch_run(
        target, run_id, 0U,
        [&](const cc::run_event& event) -> std::expected<void, cc::error> {
          replayed.accept(event);
          return {};
        },
        stop.get_token());
    stopper.join();
    REQUIRE(followed.has_value());
  }
  const std::lock_guard guard(replayed.mutex_);
  REQUIRE_FALSE(replayed.types_.empty());
  CHECK(std::ranges::find(replayed.types_, "workflow.completed") == replayed.types_.end());
  CHECK(std::ranges::find(replayed.types_, "workflow.cancelled") != replayed.types_.end());
}
