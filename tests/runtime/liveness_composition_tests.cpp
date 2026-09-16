/**
 * @file
 * @brief Controls for binding the built `host::liveness_registry` to the runtime surface (task 6738).
 *
 * `liveness_surface_tests.cpp` proves the surface behaves, from a target that may not link
 * `centurion::host` at all. This file proves the other half, and it is the half that would make the
 * first half a lie if it were wrong: that the surface drives the **already built** registry
 * (Planar decision 1093) rather than a second implementation of one, that the ownership is a
 * *share* of the registry the composition root owns (Planar decision 1094), and that the count the
 * surface reports is the count `host::classify_retirement` reads.
 *
 * The composition performed here is deliberately the minimum: construct a `host::liveness_registry`,
 * wrap it, hand the wrapper to `runtime_configuration`. It is *not* the daemon's retirement loop --
 * which target composes the gate, the watchdog and that loop is ADR-0053's question and task 6740's
 * work, and nothing below assumes either answer.
 *
 * @see tests/runtime/liveness_surface_tests.cpp
 * @see docs/adr/0050-host-retirement-and-admission-drain-serialization.md
 */
#include <catch2/catch_test_macros.hpp>

import centurion.daemon;
import centurion.host;
import std;

namespace cd = centurion::daemon;
namespace ch = centurion::host;

namespace {

/** @brief Owner-scoped temporary directory for one case's database. */
class liveness_workspace {
  std::filesystem::path _path;

public:
  liveness_workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-liveness-composition-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~liveness_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  liveness_workspace(const liveness_workspace&)                    = delete;
  auto operator=(const liveness_workspace&) -> liveness_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr std::string_view first_run  = "019d0000-0000-7000-8000-00000000b001";
constexpr std::string_view second_run = "019d0000-0000-7000-8000-00000000b002";

/** @brief Evidence for a host that is safely idle and past its grace, so only holds can defer it. */
auto idle_evidence(std::size_t holds) -> ch::retirement_evidence {
  return ch::retirement_evidence{
      .runnable_work_          = false,
      .reconciliation_pending_ = false,
      .armed_timer_            = false,
      .parked_interactions_    = false,
      .liveness_holds_         = holds,
      .idle_for_               = std::chrono::milliseconds{120'000},
      .idle_grace_             = ch::default_idle_retirement,
      .shutdown_requested_     = false,
  };
}

} // namespace

TEST_CASE("a hold taken through the surface is counted by the built host registry", "[runtime][liveness][host][SCN-2904]") {
  // The registry is the one ADR-0050 built and M4 proved. The surface is an edge onto it, so a hold
  // taken through the public composition surface must appear in the registry's own `count()` and
  // `held_names()` -- not in a parallel tally the surface keeps for itself. A surface that had
  // rebuilt the registry would pass its own status assertions and fail every line below.
  auto               registry = std::make_shared<ch::liveness_registry>();
  cd::liveness_holds surface(registry);

  CHECK(registry->count() == 0);

  auto held = surface.acquire(first_run, "coordinator");
  REQUIRE(held.has_value());

  const auto composed =
      std::format("{}{}{}{}", cd::liveness_composed_prefix, first_run, cd::liveness_key_separator, "coordinator");
  CHECK(registry->count() == 1);
  CHECK(registry->holds(composed));
  CHECK(registry->held_names() == std::vector<std::string>{composed});
  CHECK(surface.status().holds_ == 1);
  CHECK(surface.held(first_run, "coordinator"));

  held->release();
  CHECK(registry->count() == 0);
  CHECK(registry->held_names().empty());
  CHECK(surface.status().held_.empty());
}

TEST_CASE("a held hold defers the idle-retirement decision and releasing it permits retirement",
          "[runtime][liveness][host][SCN-2904][SCN-2905]") {
  // Scenarios 2904 and 2905 at the decision level: while an integration holds through the public
  // surface, the decision taken over the real registry's count answers `liveness_held`; once the
  // last hold is released it answers `retire`. The process-level half of those scenarios -- that a
  // composed daemon stays up, then completes its shutdown sequence in order -- belongs to the gate
  // composition (task 6740), which is why this asserts the decision rather than an exit.
  auto               registry = std::make_shared<ch::liveness_registry>();
  cd::liveness_holds surface(registry);

  CHECK(ch::classify_retirement(idle_evidence(surface.status().holds_)) == ch::retirement_decision::retire);

  auto held = surface.acquire(first_run, "coordinator");
  REQUIRE(held.has_value());
  CHECK(ch::classify_retirement(idle_evidence(surface.status().holds_)) == ch::retirement_decision::liveness_held);

  // A hold defers *idle* retirement only. An operator's explicit shutdown proceeds through it, so
  // one integration can never strand a host that was asked to stop.
  auto shutting_down                = idle_evidence(surface.status().holds_);
  shutting_down.shutdown_requested_ = true;
  CHECK(ch::classify_retirement(shutting_down) == ch::retirement_decision::retire);

  held->release();
  CHECK(ch::classify_retirement(idle_evidence(surface.status().holds_)) == ch::retirement_decision::retire);
}

TEST_CASE("two runs sharing one caller label hold the real registry distinctly", "[runtime][liveness][host][SCN-2908]") {
  // Scenario 2908 against the built registry: because the key is run id plus label, one label used
  // by two runs is two registry names. Releasing one leaves the host held by the other and the
  // decision still answers `liveness_held`; only after both release does it answer `retire`.
  auto               registry = std::make_shared<ch::liveness_registry>();
  cd::liveness_holds surface(registry);

  auto first  = surface.acquire(first_run, "coordinator");
  auto second = surface.acquire(second_run, "coordinator");
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());

  CHECK(registry->count() == 2);
  CHECK(registry->held_names().size() == 2);
  CHECK(ch::classify_retirement(idle_evidence(surface.status().holds_)) == ch::retirement_decision::liveness_held);

  first->release();
  CHECK(registry->count() == 1);
  CHECK_FALSE(surface.held(first_run, "coordinator"));
  CHECK(surface.held(second_run, "coordinator"));
  CHECK(ch::classify_retirement(idle_evidence(surface.status().holds_)) == ch::retirement_decision::liveness_held);

  second->release();
  CHECK(registry->count() == 0);
  CHECK(ch::classify_retirement(idle_evidence(surface.status().holds_)) == ch::retirement_decision::retire);
}

TEST_CASE("a double release through the surface never drops another run's claim", "[runtime][liveness][host][SCN-2907]") {
  // Scenario 2907 against the built registry. M4 proved the registry type holds this; what is at
  // stake here is that the exposed surface does not lose it -- a surface that released by name
  // rather than by dropping its own erased claim would decrement the survivor on the second call.
  auto               registry = std::make_shared<ch::liveness_registry>();
  cd::liveness_holds surface(registry);

  auto survivor = surface.acquire(second_run, "coordinator");
  auto subject  = surface.acquire(first_run, "coordinator");
  REQUIRE(survivor.has_value());
  REQUIRE(subject.has_value());

  subject->release();
  subject->release();
  subject->release();
  CHECK(registry->count() == 1);
  CHECK(surface.held(second_run, "coordinator"));
  CHECK(ch::classify_retirement(idle_evidence(surface.status().holds_)) == ch::retirement_decision::liveness_held);

  // A moved-from hold releases nothing, so releasing it cannot enable retirement either.
  auto moved = std::move(*survivor);
  survivor->release(); // NOLINT(bugprone-use-after-move) -- releasing the moved-from hold is the assertion
  CHECK(registry->count() == 1);
  CHECK(ch::classify_retirement(idle_evidence(surface.status().holds_)) == ch::retirement_decision::liveness_held);

  moved.release();
  CHECK(registry->count() == 0);
}

TEST_CASE("concurrent acquire and release leave a count consistent with the operations performed",
          "[runtime][liveness][host][SCN-2908]") {
  // The registry is documented as safe to use from several threads; the surface adds erasure and a
  // key composition on top of it, and neither may introduce a race of its own. Every thread takes
  // and drops its own run's hold, then one hold per thread is retained, so the final count is
  // exactly the number of threads whatever interleaving occurred.
  auto               registry = std::make_shared<ch::liveness_registry>();
  cd::liveness_holds surface(registry);

  constexpr std::size_t threads    = 8;
  constexpr std::size_t iterations = 200;

  std::vector<std::jthread>      workers;
  std::mutex                     retained_mutex;
  std::vector<cd::liveness_hold> retained;
  std::atomic<std::size_t>       refusals{0};
  workers.reserve(threads);
  for (std::size_t worker = 0; worker < threads; ++worker) {
    workers.emplace_back([&, worker] {
      const auto run = std::format("019d0000-0000-7000-8000-0000000c{:04x}", worker);
      for (std::size_t iteration = 0; iteration < iterations; ++iteration) {
        auto transient = surface.acquire(run, "coordinator");
        if (!transient) {
          refusals.fetch_add(1);
          return;
        }
        transient->release();
      }
      auto kept = surface.acquire(run, "coordinator");
      if (!kept) {
        refusals.fetch_add(1);
        return;
      }
      const std::lock_guard lock(retained_mutex);
      retained.push_back(std::move(*kept));
    });
  }
  workers.clear();

  CHECK(refusals.load() == 0);
  CHECK(retained.size() == threads);
  CHECK(registry->count() == threads);
  CHECK(surface.status().held_.size() == threads);

  retained.clear();
  CHECK(registry->count() == 0);
  CHECK(ch::classify_retirement(idle_evidence(surface.status().holds_)) == ch::retirement_decision::retire);
}

TEST_CASE("the status report names holds the surface did not compose", "[runtime][liveness][host][SCN-2906]") {
  // `admission_gate::open` counts plain integration names for its required-holds barrier, so a
  // registry can legitimately carry a name this surface never composed. Reporting it whole, with an
  // empty run id, keeps the status report from hiding something that is genuinely retaining the
  // host.
  auto               registry = std::make_shared<ch::liveness_registry>();
  cd::liveness_holds surface(registry);

  auto required = registry->acquire("required-fixture");
  auto keyed    = surface.acquire(first_run, "coordinator");
  REQUIRE(keyed.has_value());

  const auto report = surface.status();
  CHECK(report.holds_ == 2);
  REQUIRE(report.held_.size() == 2);
  const auto names =
      std::vector<cd::liveness_hold_name>{cd::liveness_hold_name{.run_id_ = {}, .label_ = "required-fixture"},
                                          cd::liveness_hold_name{.run_id_ = std::string(first_run), .label_ = "coordinator"}};
  for (const auto& wanted : names) {
    CHECK(std::ranges::find(report.held_, wanted) != report.held_.end());
  }

  // A required hold is re-established by name, and the gate that enforces it reads the same
  // registry the surface shares, so the barrier is not weakened by the surface existing.
  ch::admission_gate gate(std::vector<std::string>{"required-fixture"});
  CHECK(gate.open(*registry).has_value());
  CHECK(gate.state() == ch::lifecycle_state::accepting);
}

TEST_CASE("the composition root keeps ownership and the runtime keeps only a share", "[runtime][liveness][host][SCN-2904]") {
  // Planar decision 1094: the lifecycle objects are owned by the composition site and reach the
  // runtime as shared ownership, exactly as ADR-0052 established for `extension::registry`. The
  // consequence that matters is lifetime -- a hold, and the surface behind it, stay valid after the
  // composition root drops its own named reference.
  auto                registry = std::make_shared<ch::liveness_registry>();
  auto                surface  = std::make_shared<cd::liveness_holds>(registry);
  const std::weak_ptr observer = registry;

  cd::runtime_configuration configuration;
  configuration.database_path_  = "unused.sqlite";
  configuration.liveness_holds_ = surface;
  const cd::runtime instance(std::move(configuration));

  auto held = instance.liveness()->acquire(first_run, "coordinator");
  REQUIRE(held.has_value());
  CHECK(registry->count() == 1);

  registry.reset();
  surface.reset();
  CHECK_FALSE(observer.expired());
  CHECK(instance.liveness()->status().holds_ == 1);

  held->release();
  CHECK(instance.liveness()->status().holds_ == 0);
}

TEST_CASE("the surface survives the configuration being consumed by initialize", "[runtime][liveness][host][SCN-2906]") {
  // `initialize()` moves `runtime_configuration` into the engine composition, so a surface read
  // back out of the stored configuration afterwards would be a moved-from husk and an integration
  // reaching for it would find nothing. The share therefore has to be taken at construction. This
  // is the only case that actually consumes the configuration, which is what makes it the evidence
  // for that claim rather than the accessor-identity case next door.
  liveness_workspace workspace;
  REQUIRE(cd::migrate_database(workspace.database_path(), CENTURION_MIGRATIONS).has_value());

  auto registry = std::make_shared<ch::liveness_registry>();
  auto surface  = std::make_shared<cd::liveness_holds>(registry);

  cd::runtime instance(cd::runtime_configuration{
      .database_path_            = workspace.database_path(),
      .liveness_holds_           = surface,
      .mode_                     = cd::run_mode::once,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
      .workflow_poll_interval_   = std::chrono::milliseconds(1),
  });

  auto before = instance.liveness();
  REQUIRE(before != nullptr);

  const auto initialized = instance.initialize();
  INFO((initialized.has_value() ? std::string{} : initialized.error()));
  REQUIRE(initialized.has_value());

  REQUIRE(instance.liveness() != nullptr);
  CHECK(instance.liveness().get() == surface.get());

  auto held = instance.liveness()->acquire(first_run, "coordinator");
  REQUIRE(held.has_value());
  CHECK(registry->count() == 1);

  REQUIRE(instance.shutdown().has_value());
  CHECK(instance.liveness().get() == surface.get());
  CHECK(registry->count() == 1);
  held->release();
  CHECK(registry->count() == 0);
}

TEST_CASE("a hold released after every other share is gone releases against a live registry",
          "[runtime][liveness][host][SCN-2907]") {
  // Regression control for the defect review iteration 1 found. `host::liveness_hold` stores a raw
  // `liveness_registry*` and releases against it from its destructor. When the erased token owned
  // only the hold, the registry's sole share lived in the surface's own lambda captures, so
  // destroying the surface with a hold outstanding left the release dereferencing freed memory --
  // it aborts on the destroyed `std::mutex` ("mutex lock failed: Invalid argument") and ASan
  // reports the use-after-free.
  //
  // This is the ordering a *consumer* can produce without doing anything unusual:
  // `runtime::liveness()` hands out the surface and `acquire` hands back a move-only value, so the
  // hold routinely outlives the scope that took it with no tether back to the surface. The
  // assertion is therefore that this runs at all; revert the anchoring in `engine-liveness.cppm`
  // and this case aborts rather than failing.
  cd::liveness_hold held;
  {
    auto registry = std::make_shared<ch::liveness_registry>();
    auto surface  = std::make_shared<cd::liveness_holds>(registry);
    auto taken    = surface->acquire(first_run, "coordinator");
    REQUIRE(taken.has_value());
    CHECK(registry->count() == 1);
    held = std::move(*taken);
    CHECK(held.held());
  }

  // Every named share of both the surface and the registry is gone; only the hold's own anchor
  // remains. Reading the name proves the hold is still a coherent object, and releasing it proves
  // the registry it releases against is still alive.
  CHECK(held.name().run_id_ == first_run);
  CHECK(held.name().label_ == "coordinator");
  held.release();
  CHECK_FALSE(held.held());

  // Releasing again, with the registry now genuinely gone, must still be a no-op rather than a
  // second decrement into a freed object.
  held.release();
  CHECK_FALSE(held.held());
}

TEST_CASE("a hold destroyed after every other share is gone unwinds cleanly", "[runtime][liveness][host][SCN-2907]") {
  // The same ownership question asked of the destructor rather than of `release()`, because
  // destruction is the path an integration reaches by doing nothing at all -- letting a hold go out
  // of scope during its own teardown, after the composition root has already dropped the surface.
  std::optional<cd::liveness_hold>     held;
  std::weak_ptr<ch::liveness_registry> observer;
  {
    auto registry = std::make_shared<ch::liveness_registry>();
    observer      = registry;
    auto surface  = std::make_shared<cd::liveness_holds>(registry);
    auto taken    = surface->acquire(second_run, "watcher");
    REQUIRE(taken.has_value());
    held.emplace(std::move(*taken));
  }

  // The hold is the only thing keeping the registry alive now, which is precisely the guarantee.
  CHECK_FALSE(observer.expired());
  held.reset();
  CHECK(observer.expired());
}
