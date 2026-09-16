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
