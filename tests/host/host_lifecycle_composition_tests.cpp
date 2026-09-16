/**
 * @file
 * @brief Controls for the composed host lifecycle: the production edge onto `centurion::host`
 *        (ADR-0053, task 6740).
 *
 * `tests/host`'s other three suites prove the *mechanisms* -- the gate, the drain, the holds, the
 * watchdog, the retirement decision. Nothing proved that anything composed them, and because an
 * empty `std::function` probe permits everything by definition, the shipped daemon was uniformly
 * ungated rather than visibly broken. Every case below asserts a property of the **composition**,
 * and each names the change that makes it fail.
 *
 * These cases run under `ctest --preset asan -R host` and `-R liveness` because the target's test
 * prefix contains `host` by construction, not by the coincidence task 6789 recorded -- the suite is
 * about the host lifecycle and is named for it.
 *
 * @see src/cmd/daemon/lifecycle.cppm
 * @see docs/adr/0053-daemon-composed-host-lifecycle.md
 */
#include <catch2/catch_test_macros.hpp>

import centurion.config;
import centurion.daemon;
import centurion.daemon.lifecycle;
import centurion.host;
import centurion.store;
import centurion.workflow;
import std;

namespace cd  = centurion::daemon;
namespace ch  = centurion::host;
namespace cfg = centurion::config;

namespace {

/** @brief Owner-scoped temporary layout: a runtime directory for the lock and record, plus a database. */
class lifecycle_workspace {
  std::filesystem::path _root;

public:
  lifecycle_workspace()
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-host-lifecycle-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_root / "runtime");
  }

  ~lifecycle_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }

  lifecycle_workspace(const lifecycle_workspace&)                    = delete;
  auto operator=(const lifecycle_workspace&) -> lifecycle_workspace& = delete;

  [[nodiscard]] auto layout() const -> cfg::paths {
    return cfg::paths{.home_          = _root,
                      .config_        = _root / "config",
                      .token_         = _root / "token",
                      .service_plane_ = _root / "service-plane.json",
                      .runtime_       = _root / "runtime",
                      .client_        = _root / "client.json"};
  }

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _root / "centurion.db";
  }

  [[nodiscard]] auto socket_path() const -> std::filesystem::path {
    return _root / "runtime" / "centuriond-v1.sock";
  }
};

/** @brief A launcher that starts nothing and reports no idle-policy override. */
auto quiet_launcher(const lifecycle_workspace& workspace) -> ch::host_launcher {
  return [target = std::format("unix:{}", workspace.socket_path().string())](
             std::chrono::milliseconds) -> std::expected<ch::host_launch, std::string> {
    return ch::host_launch{.socket_target_ = target, .catalog_digest_ = ch::catalog_digest({}), .idle_retirement_ms_ = {}};
  };
}

auto base_options(const lifecycle_workspace& workspace) -> cd::lifecycle_options {
  return cd::lifecycle_options{.layout_              = workspace.layout(),
                               .database_path_       = workspace.database_path(),
                               .socket_path_         = workspace.socket_path(),
                               .profile_fingerprint_ = "fingerprint-under-test",
                               .required_holds_      = {},
                               .idle_grace_          = std::chrono::milliseconds(2'000),
                               .graceful_            = std::chrono::milliseconds(200),
                               .force_grace_         = std::chrono::milliseconds(200),
                               .poll_interval_       = std::chrono::milliseconds(10),
                               .readiness_deadline_  = std::chrono::milliseconds(2'000)};
}

constexpr std::string_view first_run = "019d0000-0000-7000-8000-00000000c001";

} // namespace

TEST_CASE("the published idle policy is the policy the host applies", "[host][lifecycle][liveness][SCN-2912]") {
  // The trap this closes: `bootstrap_options::idle_retirement_ms_` was read by nothing, and
  // `acquire_host` published `host_launch::idle_retirement_ms_` instead -- a launcher default. A
  // caller that configured 2000ms published 60000ms and nothing in the process applied either
  // number, because nothing composed the decision at all.
  //
  // The two values are asserted **at the record**, which is the file on disk, not inferred from the
  // call that produced it. Reverting `acquire_host` to `launched->idle_retirement_ms_` -- or
  // reverting `host_launch::idle_retirement_ms_` to a defaulted `std::int64_t`, which is what made
  // the two indistinguishable -- fails the first CHECK below.
  lifecycle_workspace workspace;
  auto                options = base_options(workspace);
  options.idle_grace_         = std::chrono::milliseconds(2'000);

  auto composed = cd::host_lifecycle::create(options);
  REQUIRE(composed.has_value());
  auto& lifecycle = **composed;

  const auto acquired = lifecycle.acquire(quiet_launcher(workspace));
  REQUIRE(acquired.has_value());
  REQUIRE(lifecycle.role() == ch::bootstrap_role::owner);

  CHECK(lifecycle.record().idle_retirement_ms_ == 2'000);
  CHECK(lifecycle.applied_idle_grace() == std::chrono::milliseconds(2'000));

  // Re-read from disk rather than from the in-memory copy: the record a *joiner* reads is the
  // evidence, and an in-memory field that agreed with nothing on disk would satisfy the check above.
  const auto paths = ch::resolve_host_paths(
      workspace.layout(), ch::host_identity{.protocol_version_    = std::string(ch::canonical_protocol_version),
                                            .state_digest_        = ch::canonical_state_digest(workspace.database_path()),
                                            .profile_fingerprint_ = "fingerprint-under-test"});
  const auto published = ch::read_endpoint_record(paths.endpoint_);
  REQUIRE(published.has_value());
  REQUIRE(published->has_value());
  CHECK((*published)->idle_retirement_ms_ == 2'000);
  CHECK((*published)->idle_retirement_ms_ == lifecycle.applied_idle_grace().count());
}

TEST_CASE("a launcher that resolves a different policy publishes the one it applies", "[host][lifecycle][SCN-2912]") {
  // The other half of the same rule, and the reason the field is an option rather than a number: a
  // launcher that genuinely applies something else says so, and *that* is published. Without the
  // option the two cases are indistinguishable and one of them has to be silently wrong.
  lifecycle_workspace workspace;
  auto                options = base_options(workspace);
  options.idle_grace_         = std::chrono::milliseconds(2'000);

  auto composed = cd::host_lifecycle::create(options);
  REQUIRE(composed.has_value());
  auto& lifecycle = **composed;

  const auto acquired = lifecycle.acquire([target = std::format("unix:{}", workspace.socket_path().string())](
                                              std::chrono::milliseconds) -> std::expected<ch::host_launch, std::string> {
    return ch::host_launch{.socket_target_ = target, .catalog_digest_ = ch::catalog_digest({}), .idle_retirement_ms_ = 7'500};
  });
  REQUIRE(acquired.has_value());
  CHECK(lifecycle.record().idle_retirement_ms_ == 7'500);
  CHECK(lifecycle.applied_idle_grace() == std::chrono::milliseconds(7'500));
}

TEST_CASE("admission stays shut until every required hold is re-established", "[host][lifecycle][liveness][SCN-2926][SCN-2928]") {
  // The barrier is `admission_gate::open`'s, already proven in `host_retirement_tests`. What is new
  // is that the *composition* honours it: a host that cannot re-establish a required hold does not
  // reach `accepting`, and the probe the transports hold therefore refuses every submission rather
  // than opening in a degraded mode. Deleting the `open_admission` failure branch from the daemon's
  // startup path fails the second CHECK block.
  lifecycle_workspace workspace;
  auto                options = base_options(workspace);
  options.required_holds_     = {"acme-coordinator"};

  auto composed = cd::host_lifecycle::create(options);
  REQUIRE(composed.has_value());
  auto& lifecycle = **composed;

  const auto admission  = lifecycle.admission();
  const auto quiescence = lifecycle.quiescence();
  REQUIRE(static_cast<bool>(admission));
  REQUIRE(static_cast<bool>(quiescence));

  const auto refused = lifecycle.open_admission();
  CHECK_FALSE(refused.has_value());
  CHECK(refused.error().find("acme-coordinator") != std::string::npos);
  CHECK(lifecycle.state_now() == ch::lifecycle_state::starting);
  // Observed through the seam a transport holds, not only at the gate: a submission arriving in
  // this window gets no lease, which is a transient refusal rather than an acceptance.
  CHECK(admission() == nullptr);
  CHECK(quiescence() == nullptr);

  auto held = lifecycle.acquire_required("acme-coordinator");
  REQUIRE(held.has_value());
  REQUIRE(lifecycle.open_admission().has_value());
  CHECK(lifecycle.state_now() == ch::lifecycle_state::accepting);
  CHECK(admission() != nullptr);
  CHECK(quiescence() != nullptr);
}

TEST_CASE("a required-hold name cannot carry the composed-key separator", "[host][lifecycle][liveness][SCN-2908]") {
  // Task 6751, refused where it is configured. A required hold is a plain integration name that
  // never passes the liveness surface's validation, so without this the gate would happily wait on
  // `acme/worker` and the status report would attribute it to a run id that does not exist.
  lifecycle_workspace workspace;
  auto                options = base_options(workspace);
  options.required_holds_     = {"acme/worker"};

  const auto refused = cd::host_lifecycle::create(options);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().find("required hold") != std::string::npos);

  options.required_holds_ = {"acme worker"};
  CHECK_FALSE(cd::host_lifecycle::create(options).has_value());

  options.required_holds_ = {"acme-worker"};
  CHECK(cd::host_lifecycle::create(options).has_value());
}

TEST_CASE("a shutdown that cannot drain is forced and the watchdog outlives the composition",
          "[host][lifecycle][SCN-2910][SCN-2911]") {
  // Two claims in one case because they are one mechanism. A lease taken through the probe and
  // never released makes the bounded drain time out, so the outcome is `forced` and no retirement
  // sequence is claimed. The watchdog is then the only thing left that will end the process -- and
  // `~force_deadline_watchdog` disarms and joins, so *destroying the composition would cancel it*.
  //
  // The force action here sets a flag instead of calling `_exit`, so the deadline is observable.
  // Removing the retained-static in `host_lifecycle::shutdown` fails the final CHECK: the flag is
  // never set, because unwinding this scope disarmed the deadline that was about to fire.
  lifecycle_workspace workspace;
  auto                options = base_options(workspace);
  options.graceful_           = std::chrono::milliseconds(50);
  options.force_grace_        = std::chrono::milliseconds(50);

  auto forced_at = std::make_shared<std::atomic<bool>>(false);

  ch::shutdown_report report;
  {
    auto composed = cd::host_lifecycle::create(options);
    REQUIRE(composed.has_value());
    auto& lifecycle = **composed;
    REQUIRE(lifecycle.acquire(quiet_launcher(workspace)).has_value());
    REQUIRE(lifecycle.open_admission().has_value());

    // Held for the whole case: this is the submission the drain cannot wait out.
    const auto stuck = lifecycle.admission()();
    REQUIRE(stuck != nullptr);

    report = lifecycle.shutdown(ch::shutdown_hooks{
        .request_stop_       = [] {},
        .stop_serving_       = [] { FAIL("a forced shutdown must not close the listener"); },
        .terminate_          = [] { FAIL("a forced shutdown must not run the graceful terminator"); },
        .force_terminate_    = [forced_at] { forced_at->store(true); },
        .observe_unresolved_ = {},
    });

    CHECK(report.outcome_ == ch::shutdown_outcome::forced);
    CHECK(report.watchdog_armed_);
    CHECK(report.retracted_);
    // Nothing is claimed that did not happen: the ordered retirement never ran.
    CHECK(report.retirement_.steps_.empty());
    CHECK_FALSE(report.retirement_.terminated_);
  }

  // The composition is gone. The deadline is not.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!forced_at->load() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(forced_at->load());
}

TEST_CASE("an explicit shutdown drains through a held hold", "[host][lifecycle][liveness][SCN-2909]") {
  // A hold defers *idle* retirement and never an operator's stop. `classify_retirement` puts
  // `shutdown_requested_` ahead of holds, and the shutdown sequence consults no hold at all, so
  // this asserts the composition inherits that rather than adding a wait of its own.
  lifecycle_workspace workspace;
  auto                composed = cd::host_lifecycle::create(base_options(workspace));
  REQUIRE(composed.has_value());
  auto& lifecycle = **composed;
  REQUIRE(lifecycle.acquire(quiet_launcher(workspace)).has_value());
  REQUIRE(lifecycle.open_admission().has_value());

  auto held = lifecycle.acquire_required("acme-coordinator");
  REQUIRE(held.has_value());

  bool       stopped_serving = false;
  bool       terminated      = false;
  const auto report          = lifecycle.shutdown(ch::shutdown_hooks{
      .request_stop_       = [] {},
      .stop_serving_       = [&] { stopped_serving = true; },
      .terminate_          = [&] { terminated = true; },
      .force_terminate_    = [] { FAIL("a drained shutdown must not force"); },
      .observe_unresolved_ = {},
  });

  CHECK(report.outcome_ == ch::shutdown_outcome::drained);
  CHECK(stopped_serving);
  CHECK(terminated);
  CHECK(report.retirement_.steps_ ==
        std::vector<ch::retirement_step>{ch::retirement_step::drained, ch::retirement_step::retracted,
                                         ch::retirement_step::stopped_serving, ch::retirement_step::released_ownership,
                                         ch::retirement_step::terminated});
  // The watchdog is disarmed on the drained path, so a successful shutdown leaves no thread behind.
  CHECK_FALSE(report.watchdog_armed_);
  // And the identity is free: the record is gone, so the next caller starts a host rather than
  // joining a dead one.
  const auto paths = ch::resolve_host_paths(
      workspace.layout(), ch::host_identity{.protocol_version_    = std::string(ch::canonical_protocol_version),
                                            .state_digest_        = ch::canonical_state_digest(workspace.database_path()),
                                            .profile_fingerprint_ = "fingerprint-under-test"});
  const auto after = ch::read_endpoint_record(paths.endpoint_);
  REQUIRE(after.has_value());
  CHECK_FALSE(after->has_value());
}

TEST_CASE("the retirement decision is taken over the composed registry and real durable evidence",
          "[host][lifecycle][liveness][SCN-2904][SCN-2905]") {
  // The scenario's own words: the decision is taken over `host::observe_retirement_evidence` fed by
  // the real registry rather than a constructed struct. So this case runs a real runtime, takes the
  // hold through the *public* composition surface the runtime hands out, and reads the answer back
  // through `classify`.
  //
  // Replacing `host_lifecycle::classify`'s registry count with a literal zero fails the
  // `liveness_held` CHECK; replacing `observe_retirement_evidence` with a default-constructed
  // struct passes it and fails nothing here -- which is why the following case exists.
  lifecycle_workspace workspace;
  REQUIRE(cd::migrate_database(workspace.database_path(), CENTURION_MIGRATIONS).has_value());

  auto options        = base_options(workspace);
  options.idle_grace_ = std::chrono::milliseconds::zero();
  auto composed       = cd::host_lifecycle::create(options);
  REQUIRE(composed.has_value());
  auto& lifecycle = **composed;

  cd::runtime instance(cd::runtime_configuration{
      .database_path_            = workspace.database_path(),
      .liveness_holds_           = lifecycle.holds(),
      .admission_probe_          = lifecycle.admission(),
      .quiescence_probe_         = lifecycle.quiescence(),
      .mode_                     = cd::run_mode::once,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
      .workflow_poll_interval_   = std::chrono::milliseconds(1),
  });
  const auto  initialized = instance.initialize();
  INFO((initialized.has_value() ? std::string{} : initialized.error()));
  REQUIRE(initialized.has_value());

  const auto now = std::chrono::steady_clock::now();

  // Nothing runnable, nothing held, zero grace: safely idle, so it retires.
  auto idle = lifecycle.classify(instance, now);
  REQUIRE(idle.has_value());
  CHECK(*idle == ch::retirement_decision::retire);

  // A hold taken through the surface a registered integration actually uses.
  auto held = instance.liveness()->acquire(first_run, "coordinator");
  REQUIRE(held.has_value());
  auto deferred = lifecycle.classify(instance, now + std::chrono::seconds(60));
  REQUIRE(deferred.has_value());
  CHECK(*deferred == ch::retirement_decision::liveness_held);

  // The held name reaches the status report while it is held.
  const auto status = instance.liveness()->status();
  CHECK(status.holds_ == 1);
  REQUIRE(status.held_.size() == 1);
  CHECK(status.held_.front().run_id_ == first_run);
  CHECK(status.held_.front().label_ == "coordinator");

  // Releasing the last hold moves the decision to `retire`.
  held->release();
  auto released = lifecycle.classify(instance, now + std::chrono::seconds(120));
  REQUIRE(released.has_value());
  CHECK(*released == ch::retirement_decision::retire);

  REQUIRE(instance.shutdown().has_value());
}

TEST_CASE("the idle clock measures continuous safe idle rather than uptime", "[host][lifecycle][liveness][SCN-2913][SCN-2914]") {
  // The grace is the *last* conjunct, and it is measured from the moment the host became safely
  // idle -- not from startup. Anything that retains the host restarts the clock. Replacing
  // `classify`'s grace-erased probe with a one-shot "set once at startup" timestamp passes the
  // first two CHECKs and fails the last: the clock would never have restarted.
  lifecycle_workspace workspace;
  REQUIRE(cd::migrate_database(workspace.database_path(), CENTURION_MIGRATIONS).has_value());

  auto options        = base_options(workspace);
  options.idle_grace_ = std::chrono::milliseconds(2'000);
  auto composed       = cd::host_lifecycle::create(options);
  REQUIRE(composed.has_value());
  auto& lifecycle = **composed;

  cd::runtime instance(cd::runtime_configuration{
      .database_path_            = workspace.database_path(),
      .liveness_holds_           = lifecycle.holds(),
      .mode_                     = cd::run_mode::once,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
      .workflow_poll_interval_   = std::chrono::milliseconds(1),
  });
  REQUIRE(instance.initialize().has_value());

  const auto start = std::chrono::steady_clock::now();

  // Safely idle, but inside the grace.
  auto early = lifecycle.classify(instance, start);
  REQUIRE(early.has_value());
  CHECK(*early == ch::retirement_decision::within_grace);

  // Past the grace, still idle: it retires. The grace is honoured, not ignored.
  auto late = lifecycle.classify(instance, start + std::chrono::milliseconds(2'500));
  REQUIRE(late.has_value());
  CHECK(*late == ch::retirement_decision::retire);

  // A hold retains the host, which restarts the clock. The very next poll after release is
  // therefore inside the grace again, even though the process has been up far longer than it.
  auto held = instance.liveness()->acquire(first_run, "coordinator");
  REQUIRE(held.has_value());
  auto during = lifecycle.classify(instance, start + std::chrono::milliseconds(3'000));
  REQUIRE(during.has_value());
  CHECK(*during == ch::retirement_decision::liveness_held);

  held->release();
  auto resumed = lifecycle.classify(instance, start + std::chrono::milliseconds(3'100));
  REQUIRE(resumed.has_value());
  CHECK(*resumed == ch::retirement_decision::within_grace);

  REQUIRE(instance.shutdown().has_value());
}

TEST_CASE("the configured socket and poll cadence are what the composition uses", "[host][lifecycle][SCN-2937]") {
  // Both fields were configured, validated, and read by nothing in iteration 1 -- a fresh instance
  // of the exact defect `bootstrap_options::idle_retirement_ms_` is, introduced in the diff that
  // fixes the original. The target is derived here rather than composed at the call site so the
  // published record and this option cannot name two different sockets, and the cadence is what the
  // lifecycle loop waits on. `tests/daemon`'s process case asserts the other end: the record a real
  // `centuriond` publishes carries the target derived from its own socket path.
  lifecycle_workspace workspace;
  auto                options = base_options(workspace);
  options.poll_interval_      = std::chrono::milliseconds(250);
  auto composed               = cd::host_lifecycle::create(options);
  REQUIRE(composed.has_value());

  CHECK((*composed)->socket_target() == std::format("unix:{}", workspace.socket_path().string()));
  CHECK((*composed)->poll_interval() == std::chrono::milliseconds(250));

  // An unconfigured socket yields no target rather than the string `unix:`, which a record reader
  // would accept and then fail to connect to.
  options.socket_path_ = std::filesystem::path{};
  auto unsocketed      = cd::host_lifecycle::create(options);
  REQUIRE(unsocketed.has_value());
  CHECK((*unsocketed)->socket_target().empty());
}

TEST_CASE("a composition that sets no probe permits everything, exactly as before", "[host][lifecycle][SCN-2933]") {
  // The empty-probe contract is what every embedded, test and CLI composition relies on, and this
  // milestone must not disturb it. Asserted on the seam itself: the stock `runtime_configuration`
  // carries no probe, and an empty probe is the value the listeners read as "no host lifecycle".
  const cd::runtime_configuration stock;
  CHECK_FALSE(static_cast<bool>(stock.admission_probe_));
  CHECK_FALSE(static_cast<bool>(stock.quiescence_probe_));
  CHECK(stock.liveness_holds_ == nullptr);

  // And an unbound liveness surface stays quiet rather than refusing to exist.
  const cd::liveness_holds unbound;
  CHECK_FALSE(unbound.bound());
  CHECK(unbound.status().holds_ == 0);
  CHECK(unbound.status().held_.empty());
}

TEST_CASE("durable evidence is refused rather than fabricated when the runtime has none", "[host][lifecycle][SCN-2904]") {
  // `runtime::observe_durable` refuses when either repository is absent, which is not hypothetical:
  // `activity_repository` is built in a later initialization phase than `workflow_repository`, and
  // binding a reference to the missing one is undefined behaviour (task 6791 records exactly that
  // bug on a neighbouring path). A refusal reports *unknown*, so no retirement decision is taken.
  lifecycle_workspace workspace;
  auto                composed = cd::host_lifecycle::create(base_options(workspace));
  REQUIRE(composed.has_value());

  const cd::runtime uninitialized(cd::runtime_configuration{.database_path_ = workspace.database_path()});
  CHECK_FALSE(uninitialized.observe_durable([](const auto&, const auto&) { FAIL("no repositories exist to visit"); }));

  const auto decision = (*composed)->classify(uninitialized, std::chrono::steady_clock::now());
  CHECK_FALSE(decision.has_value());

  const auto unresolved = cd::host_lifecycle::observe_unresolved(uninitialized);
  CHECK_FALSE(unresolved.has_value());
}

// ------------------------------------------------------------------------------------------------
// Recovery ordering for journaled Lua liveness holds (task 6739, ADR-0054).
//
// `tests/runtime/liveness_journal_tests.cpp` proves what the scan derives. This case proves the one
// thing that can only be proved here: that the shipped `open_admission(runtime)` re-establishes
// those holds **before** admission opens, and that the window between process start and admission
// opening genuinely refuses submissions rather than being merely asserted to have existed.
// ------------------------------------------------------------------------------------------------

namespace {

/** @brief Seed a parked run whose committed history already records one liveness hold. */
auto seed_held_run(const std::filesystem::path& database_path, std::string_view run_id) -> void {
  // Written and closed before the runtime opens the database, which is what makes this a *previous
  // process's* history rather than state this one created.
  auto database = centurion::store::database::open(centurion::store::options{.path_ = database_path});
  REQUIRE(database.has_value());
  centurion::store::workflow_repository repository(*database);
  const auto                            definition_id = "019d0000-0000-7000-8000-00000000d001";
  REQUIRE(repository
              .insert_definition(centurion::store::workflow_definition{
                  .id_                    = definition_id,
                  .name_                  = "lua-hold-recovery",
                  .version_               = 1,
                  .source_                = R"lua(workflow.hold("worker")
return workflow.complete("{}"))lua",
                  .source_sha256_         = std::string(64, 'f'),
                  .lua_version_           = "5.5",
                  .engine_version_        = "lua-5.5-v4",
                  .capabilities_json_     = "{}",
                  .default_policy_json_   = "{}",
                  .origin_                = centurion::store::workflow_origin::builtin,
                  .created_by_session_id_ = std::nullopt,
                  .created_at_            = centurion::store::timestamp(std::chrono::milliseconds(1'790'000'000'000)),
              })
              .has_value());
  auto created = repository.create_run(centurion::store::new_workflow_run{
      .id_                    = std::string(run_id),
      .definition_id_         = definition_id,
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = false,
      .event_id_              = "019d0000-0000-7000-8000-00000000d002",
      .correlation_id_        = std::string(run_id),
      .started_payload_json_  = "{}",
      .created_at_            = centurion::store::timestamp(std::chrono::milliseconds(1'790'000'000'001)),
  });
  INFO((created.has_value() ? std::string_view{} : created.error().message()));
  REQUIRE(created.has_value());
  // Parked on an operator, which is deliberately *not* a retention (scenario 2672): a parked run
  // alone leaves this host retirable, so whatever defers retirement below is the hold rather than
  // the run. Seeding a `pending` run instead would have made `classify` answer `active_work` and the
  // hold assertion would have passed for the wrong reason.
  auto       parked = created->last_event_sequence_;
  const auto step   = [&](centurion::store::run_status from, centurion::store::run_status to, std::string_view event_id) {
    auto moved = repository.transition_run(centurion::store::run_transition{
        .run_id_             = std::string(run_id),
        .expected_status_    = from,
        .expected_sequence_  = parked,
        .target_status_      = to,
        .result_json_        = std::nullopt,
        .error_json_         = std::nullopt,
        .event_id_           = std::string(event_id),
        .event_type_         = "workflow.status_changed",
        .command_key_        = std::nullopt,
        .activity_id_        = std::nullopt,
        .causation_event_id_ = std::nullopt,
        .correlation_id_     = std::string(run_id),
        .payload_json_       = "{}",
        .created_at_         = centurion::store::timestamp(std::chrono::milliseconds(1'790'000'000'002)),
    });
    INFO((moved.has_value() ? std::string_view{} : moved.error().message()));
    REQUIRE(moved.has_value());
    parked = moved->last_event_sequence_;
  };
  step(centurion::store::run_status::pending, centurion::store::run_status::runnable, "019d0000-0000-7000-8000-00000000d005");
  step(centurion::store::run_status::runnable, centurion::store::run_status::running, "019d0000-0000-7000-8000-00000000d006");
  step(centurion::store::run_status::running, centurion::store::run_status::waiting_user, "019d0000-0000-7000-8000-00000000d007");

  // The journal event itself, appended through the same public seam the worker uses.
  REQUIRE(repository
              .append_run_event(centurion::store::run_event_append{
                  .run_id_            = std::string(run_id),
                  .expected_status_   = centurion::store::run_status::waiting_user,
                  .expected_sequence_ = parked,
                  .event_id_          = "019d0000-0000-7000-8000-00000000d003",
                  .event_type_        = std::string(centurion::workflow::liveness_journal_event_type),
                  .correlation_id_    = std::string(run_id),
                  .payload_json_      = R"json({"decisions":[{"acquire":true,"label":"worker"}],"schema_version":1})json",
                  .created_at_        = centurion::store::timestamp(std::chrono::milliseconds(1'790'000'000'002)),
              })
              .has_value());
}

} // namespace

TEST_CASE("recovery re-establishes a journaled Lua liveness hold before admission opens",
          "[host][lifecycle][liveness][recovery][SCN-2926]") {
  // Scenario 2926. The ordering is what is under test, so it is *observed* rather than asserted to
  // have happened: the admission probe is read in the window before `open_admission`, and it must
  // refuse. A composition that opened admission first would pass every hold assertion below and fail
  // this one.
  lifecycle_workspace workspace;
  REQUIRE(cd::migrate_database(workspace.database_path(), CENTURION_MIGRATIONS).has_value());
  constexpr std::string_view held_run = "019d0000-0000-7000-8000-00000000d010";
  seed_held_run(workspace.database_path(), held_run);

  auto options        = base_options(workspace);
  options.idle_grace_ = std::chrono::milliseconds::zero();
  auto composed       = cd::host_lifecycle::create(options);
  REQUIRE(composed.has_value());
  auto& lifecycle = **composed;

  cd::runtime instance(cd::runtime_configuration{
      .database_path_            = workspace.database_path(),
      .liveness_holds_           = lifecycle.holds(),
      .admission_probe_          = lifecycle.admission(),
      .quiescence_probe_         = lifecycle.quiescence(),
      .mode_                     = cd::run_mode::once,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
      .workflow_poll_interval_   = std::chrono::milliseconds(1),
  });
  const auto  initialized = instance.initialize();
  INFO((initialized.has_value() ? std::string{} : initialized.error()));
  REQUIRE(initialized.has_value());

  // The window. The gate has not opened, so the probe every listener consults refuses -- transiently,
  // by handing back no lease at all rather than by throwing.
  CHECK(lifecycle.state_now() == ch::lifecycle_state::starting);
  CHECK(lifecycle.admission()() == nullptr);
  CHECK(lifecycle.derived_holds(held_run).empty());
  CHECK(instance.liveness()->status().holds_ == 0);

  REQUIRE(lifecycle.open_admission(instance).has_value());

  // The hold is established and admission is open, in that order, by the one call.
  CHECK(lifecycle.derived_holds(held_run) == std::vector<std::string>{"worker"});
  CHECK(instance.liveness()->status().holds_ == 1);
  const auto report = instance.liveness()->status();
  REQUIRE(report.held_.size() == 1);
  CHECK(report.held_.front().run_id_ == held_run);
  CHECK(report.held_.front().label_ == "worker");
  CHECK(lifecycle.state_now() == ch::lifecycle_state::accepting);
  CHECK(lifecycle.admission()() != nullptr);

  // And the re-established hold actually defers retirement, over the composed decision rather than a
  // constructed struct: with a zero grace this host would otherwise retire immediately.
  auto deferred = lifecycle.classify(instance, std::chrono::steady_clock::now());
  REQUIRE(deferred.has_value());
  CHECK(*deferred == ch::retirement_decision::liveness_held);

  // Derived, never required (Planar decision 1098): the hold was re-established without being added
  // to the required-holds barrier, which is why admission opened at all. A host configured with this
  // as a *required* hold would still be in `starting`, and that asymmetry is the whole point.
  CHECK(options.required_holds_.empty());
}

TEST_CASE("recovery re-establishes no Lua liveness hold for a terminated run",
          "[host][lifecycle][liveness][recovery][SCN-2927]") {
  // The inverse, asserted explicitly rather than assumed (Planar decision 1098). A stale journal row
  // belonging to a run that has since terminated must not wedge this daemon into never retiring.
  lifecycle_workspace workspace;
  REQUIRE(cd::migrate_database(workspace.database_path(), CENTURION_MIGRATIONS).has_value());
  constexpr std::string_view held_run = "019d0000-0000-7000-8000-00000000d011";
  seed_held_run(workspace.database_path(), held_run);
  {
    auto database = centurion::store::database::open(centurion::store::options{.path_ = workspace.database_path()});
    REQUIRE(database.has_value());
    centurion::store::workflow_repository repository(*database);
    auto                                  current = repository.run(held_run);
    REQUIRE(current.has_value());
    REQUIRE(current->has_value());
    REQUIRE(repository
                .transition_run(centurion::store::run_transition{
                    .run_id_             = std::string(held_run),
                    .expected_status_    = centurion::store::run_status::waiting_user,
                    .expected_sequence_  = (**current).last_event_sequence_,
                    .target_status_      = centurion::store::run_status::cancelled,
                    .result_json_        = std::nullopt,
                    .error_json_         = R"json({"code":"cancelled","message":"terminal","retryable":false})json",
                    .event_id_           = "019d0000-0000-7000-8000-00000000d004",
                    .event_type_         = "workflow.cancelled",
                    .command_key_        = std::nullopt,
                    .activity_id_        = std::nullopt,
                    .causation_event_id_ = std::nullopt,
                    .correlation_id_     = std::string(held_run),
                    .payload_json_       = "{}",
                    .created_at_         = centurion::store::timestamp(std::chrono::milliseconds(1'790'000'000'003)),
                })
                .has_value());
  }

  auto options        = base_options(workspace);
  options.idle_grace_ = std::chrono::milliseconds::zero();
  auto composed       = cd::host_lifecycle::create(options);
  REQUIRE(composed.has_value());
  auto& lifecycle = **composed;

  cd::runtime instance(cd::runtime_configuration{
      .database_path_            = workspace.database_path(),
      .liveness_holds_           = lifecycle.holds(),
      .admission_probe_          = lifecycle.admission(),
      .quiescence_probe_         = lifecycle.quiescence(),
      .mode_                     = cd::run_mode::once,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
      .workflow_poll_interval_   = std::chrono::milliseconds(1),
  });
  REQUIRE(instance.initialize().has_value());
  REQUIRE(lifecycle.open_admission(instance).has_value());

  CHECK(lifecycle.derived_holds(held_run).empty());
  CHECK(instance.liveness()->status().holds_ == 0);
  auto idle = lifecycle.classify(instance, std::chrono::steady_clock::now());
  REQUIRE(idle.has_value());
  CHECK(*idle == ch::retirement_decision::retire);
}
