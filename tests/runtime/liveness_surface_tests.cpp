/**
 * @file
 * @brief Controls for the integration-facing half of the liveness surface (task 6738).
 *
 * This translation unit is deliberately compiled into a target that links `centurion::runtime` and
 * `centurion::extension` and **nothing else from the host side**, with
 * `centurion_assert_link_closure_excludes` in `tests/runtime/CMakeLists.txt` failing configuration
 * if `centurion::host` ever appears in this target's link closure. That pairing is the whole point:
 * the code below is what a registered integration is allowed to write, and the CMake guard is what
 * makes "without linking `centurion::host`" a checked fact rather than an observation about today's
 * link line. Neither half is evidence alone -- compiling here would keep working the day the
 * runtime started linking the host library, and the guard alone would not show the surface is
 * usable.
 *
 * The registry driven here is a double with `host::liveness_registry`'s shape, because a target
 * that may not link the host library cannot construct the real one. Everything that depends on the
 * *real* registry's semantics -- counting, name ordering, thread safety, and the retirement
 * decision reading the count -- is proven against the real type in `liveness_composition_tests.cpp`
 * instead. What is proven here is the surface's own behaviour: key composition, label validation,
 * erasure, and what a status report says.
 *
 * @see tests/runtime/liveness_composition_tests.cpp
 */
#include <catch2/catch_test_macros.hpp>

import centurion.daemon;
import std;

namespace cd = centurion::daemon;

namespace {

constexpr std::string_view first_run  = "019d0000-0000-7000-8000-00000000a001";
constexpr std::string_view second_run = "019d0000-0000-7000-8000-00000000a002";

/**
 * @brief A counted hold registry with `host::liveness_registry`'s shape and nothing else.
 *
 * The duck-typed constructor of `liveness_holds` binds to this exactly as it binds to the real
 * registry, so the surface under test is the production one and only its backing differs.
 */
class registry_double {
public:
  /** @brief An RAII claim against one name, released by destruction. */
  class hold {
    registry_double* _registry{};
    std::string      _name;

  public:
    hold() = default;
    hold(registry_double& registry, std::string name) : _registry(&registry), _name(std::move(name)) {
    }
    hold(const hold&)                    = delete;
    auto operator=(const hold&) -> hold& = delete;
    hold(hold&& other) noexcept : _registry(std::exchange(other._registry, nullptr)), _name(std::move(other._name)) {
    }
    auto operator=(hold&& other) noexcept -> hold& {
      if (this != &other) {
        release();
        _registry = std::exchange(other._registry, nullptr);
        _name     = std::move(other._name);
      }
      return *this;
    }
    ~hold() {
      release();
    }
    void release() {
      if (auto* registry = std::exchange(_registry, nullptr); registry != nullptr) {
        registry->drop(_name);
      }
    }
  };

  [[nodiscard]] auto acquire(std::string name) -> hold {
    ++_holds[name];
    ++_acquisitions;
    return hold(*this, std::move(name));
  }

  [[nodiscard]] auto count() const -> std::size_t {
    std::size_t total = 0;
    for (const auto& [name, held] : _holds) {
      total += held;
    }
    return total;
  }

  [[nodiscard]] auto held_names() const -> std::vector<std::string> {
    std::vector<std::string> names;
    for (const auto& [name, held] : _holds) {
      names.push_back(name);
    }
    return names;
  }

  /** @brief How many times `acquire` ran, so a refused label can be shown to reach no registry. */
  [[nodiscard]] auto acquisitions() const -> std::size_t {
    return _acquisitions;
  }

  void drop(const std::string& name) {
    if (const auto entry = _holds.find(name); entry != _holds.end() && --entry->second == 0) {
      _holds.erase(entry);
    }
  }

private:
  std::map<std::string, std::size_t> _holds;
  std::size_t                        _acquisitions{};
};

} // namespace

TEST_CASE("an empty registry reports zero holds and no names through the public surface", "[runtime][liveness][SCN-2906]") {
  // Scenario 2906: zero holds is a positive answer that permits retirement, not an error and not a
  // reason to defer. The count and the name set are reported separately so "nothing is held" is
  // legible without inferring it from an empty list.
  auto               registry = std::make_shared<registry_double>();
  cd::liveness_holds surface(registry);

  REQUIRE(surface.bound());
  const auto empty = surface.status();
  CHECK(empty.holds_ == 0);
  CHECK(empty.held_.empty());
  CHECK_FALSE(surface.held(first_run, "coordinator"));

  auto held = surface.acquire(first_run, "coordinator");
  REQUIRE(held.has_value());
  const auto occupied = surface.status();
  CHECK(occupied.holds_ == 1);
  REQUIRE(occupied.held_.size() == 1);
  CHECK(occupied.held_.front().run_id_ == first_run);
  CHECK(occupied.held_.front().label_ == "coordinator");

  held->release();
  CHECK(surface.status().holds_ == 0);
  CHECK(surface.status().held_.empty());
}

TEST_CASE("an unbound surface holds nothing and says so", "[runtime][liveness][SCN-2906]") {
  // The stock composition leaves `runtime_configuration::liveness_holds_` unset. A surface that is
  // never bound must refuse rather than silently appear to hold, and must still report the quiet
  // zero rather than throwing.
  cd::liveness_holds unbound;
  CHECK_FALSE(unbound.bound());
  CHECK(unbound.status().holds_ == 0);
  CHECK(unbound.status().held_.empty());

  const auto refused = unbound.acquire(first_run, "coordinator");
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error() == "liveness hold surface is not bound to a registry");

  // A null share is the same quiet state rather than a crash at the composition site.
  cd::liveness_holds null_bound(std::shared_ptr<registry_double>{});
  CHECK_FALSE(null_bound.bound());
  CHECK_FALSE(null_bound.acquire(first_run, "coordinator").has_value());
}

TEST_CASE("two runs sharing one caller label hold distinctly", "[runtime][liveness][SCN-2908]") {
  // Scenario 2908 and Planar decision 1097: the key is run id *plus* label. Two runs using one
  // label are two registry names, so one run's release can never drop the other's claim.
  auto               registry = std::make_shared<registry_double>();
  cd::liveness_holds surface(registry);

  auto first  = surface.acquire(first_run, "coordinator");
  auto second = surface.acquire(second_run, "coordinator");
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());

  CHECK(surface.status().holds_ == 2);
  CHECK(surface.status().held_.size() == 2);
  CHECK(surface.held(first_run, "coordinator"));
  CHECK(surface.held(second_run, "coordinator"));

  first->release();
  CHECK_FALSE(surface.held(first_run, "coordinator"));
  CHECK(surface.held(second_run, "coordinator"));
  CHECK(surface.status().holds_ == 1);

  second->release();
  CHECK(surface.status().holds_ == 0);
}

TEST_CASE("a release of a hold never taken does not corrupt the count", "[runtime][liveness][SCN-2907]") {
  // Scenario 2907: double release and a moved-from hold must both be no-ops, and neither may
  // decrement an unrelated run's claim. The erasure is what buys this -- releasing drops a
  // reference, and a reference can only be dropped once.
  auto               registry = std::make_shared<registry_double>();
  cd::liveness_holds surface(registry);

  auto concurrent = surface.acquire(second_run, "watcher");
  auto subject    = surface.acquire(first_run, "coordinator");
  REQUIRE(concurrent.has_value());
  REQUIRE(subject.has_value());
  CHECK(surface.status().holds_ == 2);

  subject->release();
  CHECK(surface.status().holds_ == 1);
  subject->release();
  CHECK(surface.status().holds_ == 1);
  CHECK_FALSE(subject->held());
  CHECK(surface.held(second_run, "watcher"));

  // A hold moved out of a factory releases once, when the survivor dies -- not twice.
  {
    auto moved = std::move(*concurrent);
    CHECK(moved.held());
    CHECK_FALSE(concurrent->held()); // NOLINT(bugprone-use-after-move) -- the moved-from state is the assertion
    concurrent->release();
    CHECK(surface.status().holds_ == 1);
  }
  CHECK(surface.status().holds_ == 0);

  // Releasing a default-constructed hold touches nothing at all.
  cd::liveness_hold never_taken;
  never_taken.release();
  CHECK(surface.status().holds_ == 0);
}

TEST_CASE("a hostile caller label is refused at acquisition", "[runtime][liveness][SCN-2925]") {
  // Scenario 2925: an over-long or ill-formed label is refused with a specific diagnostic rather
  // than truncated silently, and the refusal happens *before* the registry is touched -- so a
  // rejected label never reaches the registry name, the status report or a log line.
  auto               registry = std::make_shared<registry_double>();
  cd::liveness_holds surface(registry);

  struct hostile_case {
    std::string_view label;
    std::string_view why;
  };
  const auto hostile = std::vector<hostile_case>{
      {"quote\"injected", "a double quote could terminate a quoted field"},
      {"back\\slash", "a backslash could escape a following delimiter"},
      {"new\nline", "a newline could forge a second log record"},
      {std::string_view("nul\0byte", 8), "a NUL could truncate a C-string renderer"},
      {"bell\x07", "a control byte could reach a terminal"},
      {"caf\xc3\xa9", "non-ASCII is outside the permitted charset"},
      {"has space", "whitespace could split a space-delimited field"},
      {"run/label", "the key separator could forge a second key component"},
      {"", "an empty label names nothing"},
  };

  for (const auto& [label, why] : hostile) {
    INFO(why);
    const auto refused = surface.acquire(first_run, label);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().starts_with("liveness hold label"));
    // The diagnostic must not carry the bytes it just refused.
    if (!label.empty()) {
      CHECK(refused.error().find(label) == std::string::npos);
    }
  }

  const auto over_long = std::string(cd::max_liveness_label_bytes + 1, 'a');
  const auto refused   = surface.acquire(first_run, over_long);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error() ==
        std::format("liveness hold label is {} bytes; the limit is {}", over_long.size(), cd::max_liveness_label_bytes));

  // A refused acquisition reaches no registry at all, so nothing hostile is counted, named or
  // reported. This is the assertion that separates "refused" from "refused after the fact".
  CHECK(registry->acquisitions() == 0);
  CHECK(surface.status().holds_ == 0);
  CHECK(surface.status().held_.empty());

  // A label at the bound, using every permitted class of byte, is accepted and round-trips whole.
  const auto accepted_label =
      std::string("acme.integration:worker_7-v2") +
      std::string(cd::max_liveness_label_bytes - std::string_view("acme.integration:worker_7-v2").size(), 'z');
  REQUIRE(accepted_label.size() == cd::max_liveness_label_bytes);
  auto accepted = surface.acquire(first_run, accepted_label);
  REQUIRE(accepted.has_value());
  const auto report = surface.status();
  REQUIRE(report.held_.size() == 1);
  CHECK(report.held_.front().run_id_ == first_run);
  CHECK(report.held_.front().label_ == accepted_label);
  CHECK(surface.held(first_run, accepted_label));
}

TEST_CASE("a hostile run id is refused on the same terms as a label", "[runtime][liveness][SCN-2925]") {
  // The run id is the other half of the key and reaches the same renderers, so it is bounded and
  // charset-checked identically. A run id carrying the separator would otherwise let a caller forge
  // another run's key.
  auto               registry = std::make_shared<registry_double>();
  cd::liveness_holds surface(registry);

  const auto forged = surface.acquire("019d0000/coordinator", "x");
  REQUIRE_FALSE(forged.has_value());
  CHECK(forged.error().starts_with("liveness hold run id"));

  const auto empty = surface.acquire("", "coordinator");
  REQUIRE_FALSE(empty.has_value());
  CHECK(empty.error() == "liveness hold run id is empty");

  CHECK(registry->acquisitions() == 0);
}

TEST_CASE("a composed key parses back to exactly the pair it was built from", "[runtime][liveness][SCN-2908]") {
  // A composed key carries a marker byte the charset excludes, then the pair. The status report
  // reconstructs the pair only from a key that carries that marker *and* whose components pass the
  // same validation they passed on the way in.
  const auto key = cd::liveness_hold_key(first_run, "acme.worker:1");
  REQUIRE(key.has_value());
  CHECK(*key == std::format("{}{}{}{}", cd::liveness_composed_prefix, first_run, cd::liveness_key_separator, "acme.worker:1"));

  const auto parsed = cd::parse_liveness_hold_key(*key);
  CHECK(parsed.run_id_ == first_run);
  CHECK(parsed.label_ == "acme.worker:1");

  // A registry name this surface did not compose -- the required-holds barrier counts plain
  // integration names -- is reported whole rather than dropped, so the status report cannot hide a
  // hold that is retaining the host.
  const auto foreign = cd::parse_liveness_hold_key("required-fixture");
  CHECK(foreign.run_id_.empty());
  CHECK(foreign.label_ == "required-fixture");
}

TEST_CASE("a foreign required-hold name cannot forge a run attribution", "[runtime][liveness][SCN-2908]") {
  // Task 6751. `admission_gate`'s required-holds barrier counts plain names that never pass this
  // surface's validation -- they are handed to the gate by whoever builds it. While a composed key
  // was recognised by searching for the first separator, a required hold named `acme/worker` parsed
  // as run `acme`, label `worker`, and the status report named a run id that does not exist and
  // that nobody asked for.
  //
  // Reverting `parse_liveness_hold_key` to a separator search makes this case fail: `run_id_`
  // becomes "acme" and `label_` becomes "worker".
  const auto forged = cd::parse_liveness_hold_key("acme/worker");
  CHECK(forged.run_id_.empty());
  CHECK(forged.label_ == "acme/worker");

  // The marker alone is not enough either: a foreign name that happens to begin with it, or one
  // whose components would never have been accepted, is still not this surface's.
  const auto marked = cd::parse_liveness_hold_key(std::format("{}acme/wor ker", cd::liveness_composed_prefix));
  CHECK(marked.run_id_.empty());
  CHECK(marked.label_ == std::format("{}acme/wor ker", cd::liveness_composed_prefix));

  const auto unseparated = cd::parse_liveness_hold_key(std::format("{}acme", cd::liveness_composed_prefix));
  CHECK(unseparated.run_id_.empty());
  CHECK(unseparated.label_ == std::format("{}acme", cd::liveness_composed_prefix));

  // And the marker byte itself is outside the permitted charset, so no run id and no label can
  // introduce one: a composed key is the only key that can carry it in the leading position.
  CHECK_FALSE(cd::is_permitted_liveness_byte(cd::liveness_composed_prefix));
  CHECK_FALSE(cd::liveness_hold_key(first_run, std::format("{}worker", cd::liveness_composed_prefix)).has_value());
}

TEST_CASE("the surface a runtime was configured with is the one it hands back", "[runtime][liveness][SCN-2906]") {
  // The accessor identity, and the stock composition's absence of one. This case does not
  // initialize, so it says nothing about the configuration being consumed -- that claim needs a
  // real engine and is asserted in `liveness_composition_tests.cpp` instead.
  auto registry = std::make_shared<registry_double>();
  auto surface  = std::make_shared<cd::liveness_holds>(registry);

  cd::runtime_configuration configuration;
  configuration.database_path_  = "unused.sqlite";
  configuration.liveness_holds_ = surface;

  const cd::runtime instance(std::move(configuration));
  REQUIRE(instance.liveness() != nullptr);
  CHECK(instance.liveness().get() == surface.get());

  auto held = instance.liveness()->acquire(first_run, "coordinator");
  REQUIRE(held.has_value());
  CHECK(surface->status().holds_ == 1);

  cd::runtime_configuration stock;
  stock.database_path_ = "unused.sqlite";
  const cd::runtime stock_instance(std::move(stock));
  CHECK(stock_instance.liveness() == nullptr);
}
