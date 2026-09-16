/**
 * @file
 * @brief Declares the integration liveness-hold surface a consumer reaches through
 *        `runtime_configuration` (task 6738).
 *
 * The mechanism this exposes is not new. `centurion::host`'s `:retirement` partition already owns a
 * counted, thread-safe `liveness_registry`, an RAII `liveness_hold`, and an `admission_gate` that
 * refuses to leave `starting` until required holds are re-established (ADR-0050). What was missing
 * was an edge: nothing outside `tests/` could reach any of it, and a registered integration that
 * wanted to say "do not retire yet" had no way to say it.
 *
 * Three properties decide the shape below, and each of them rules out a simpler design.
 *
 * **The surface carries no host type, by construction.** `liveness_holds` stores two
 * `std::function`s and every hold is a `std::shared_ptr<void>`, the same erasure
 * `host::admission_lease` already uses so `run_service` can hold a lease without depending on the
 * host library. A registered integration therefore acquires and releases through this type while
 * naming nothing from `centurion::host`, and `centurion::runtime` gains no link edge to
 * `centurion::host`. That last point is load-bearing rather than tidy: ADR-0053 has still to choose
 * whether the lifecycle is composed in `src/cmd/daemon` or in `src/lib/runtime`, and the two sites
 * differ precisely in which target acquires that edge. A surface that forced the edge here would
 * have answered half of that question on the way past.
 *
 * **A hold is keyed by run id *and* caller label** (Planar decision 1097). The registry counts per
 * name, so the key is a composed name -- `<run id>/<label>` -- and two runs sharing one label are
 * two distinct registry names rather than one name counted twice. A release then drops exactly what
 * its own run took. Keying by label alone would make one run's release observable to another; that
 * is product-visible behaviour, not an implementation detail, so the composition is enforced here
 * rather than left to each caller to remember.
 *
 * **The label is attacker-influenced, so it is validated at acquisition rather than sanitized
 * later.** It propagates into the registry name, the status report, and any log line that renders
 * one, so it is bounded in length and restricted to a charset that cannot terminate a quoted field,
 * start a new line, or smuggle a separator. Refusal names the offending offset and the byte in hex;
 * the rejected bytes are never echoed raw, so the diagnostic cannot carry the injection the
 * validation just refused.
 *
 * @see docs/adr/0052-host-composed-extension-runtime.md
 * @see docs/adr/0050-host-retirement-and-admission-drain-serialization.md
 * @see docs/library-consumption.md
 */
export module centurion.daemon:liveness;

import std;

namespace centurion::daemon {

/**
 * @brief Erased drain-aware admission probe, identical to `service::admission_probe`.
 *
 * It lives in this partition, beside the liveness surface, because the two are halves of one thing:
 * everything a composition root hands the runtime so the runtime can take part in a host lifecycle
 * it does not own. The partition's defining property is what makes it the right home -- it imports
 * `std` alone, so every type on this seam is spelled in `std` terms and `centurion::runtime`
 * acquires no link edge from carrying them.
 *
 * Spelled here rather than imported from `src/lib/daemon_service/admission.hpp` because that header
 * is private to `centurion::daemon_service`, which `centurion::runtime` links privately -- a public
 * configuration field may not name it. The two aliases are the same type, and `engine.cpp`
 * static-asserts that rather than trusting this comment, so a change to either shape fails the
 * build at the one place that converts between them instead of quietly becoming a second seam.
 *
 * **An empty probe admits everything.** That is the contract every embedded, test and CLI
 * composition relies on, not an accident of `std::function`'s empty state: a composition owning no
 * host lifecycle has no transition to be gated for.
 */
export using admission_probe = std::function<std::shared_ptr<void>()>;

/**
 * @brief Erased drain-aware durable-write probe, identical to `service::quiescence_probe`.
 *
 * Same erased type and same empty-is-permissive contract as `admission_probe`, for a different
 * question: an admission lease is a *decision*, taken at the durable boundary under the mutex that
 * moves the lifecycle state, while this is a *wait*, taken anywhere that strictly encloses the
 * write (ADR-0051).
 */
export using quiescence_probe = std::function<std::shared_ptr<void>()>;

/** @brief Byte ceiling on a caller-supplied liveness label. */
export inline constexpr std::size_t max_liveness_label_bytes = 64;

/** @brief Byte ceiling on the run id a liveness hold is keyed by. */
export inline constexpr std::size_t max_liveness_run_id_bytes = 64;

/**
 * @brief Character separating the run id from the caller label in a composed registry name.
 *
 * Excluded from the permitted charset of both components, so the first occurrence in a composed key
 * is unambiguously the separator and a key parses back to exactly the pair it was built from.
 */
export inline constexpr char liveness_key_separator = '/';

/**
 * @brief Marker byte every composed registry name begins with.
 *
 * Excluded from `is_permitted_liveness_byte`'s charset, so no run id and no caller label can
 * produce it and no *composed* key can be mistaken for a plain one. It exists for the converse
 * hazard, which the separator alone could not close (task 6751): `admission_gate`'s required-holds
 * barrier counts plain integration names that never pass this surface's validation, so a required
 * hold named `acme/worker` used to split on its first `/` and be reported as run `acme` -- a run id
 * that does not exist and that nobody asked for. Marking composed keys *structurally* rather than
 * searching for a separator makes that attribution impossible to forge: a name is composed only
 * when this surface composed it.
 */
export inline constexpr char liveness_composed_prefix = '@';

/**
 * @brief Whether one byte may appear in a run id or a caller label.
 *
 * Deliberately narrow: ASCII alphanumerics plus `.`, `:`, `_` and `-`. That admits UUIDv7 run ids
 * and ordinary integration names while excluding every byte that could break a containing
 * serialization -- quotes, backslashes, whitespace, newlines, control bytes, the key separator, and
 * all of non-ASCII. Everything a hostile caller might reach for is therefore refused at acquisition
 * instead of being escaped correctly by every downstream renderer forever.
 *
 * @param byte Candidate byte.
 * @return `true` when the byte is permitted.
 */
export [[nodiscard]] constexpr auto is_permitted_liveness_byte(char byte) -> bool {
  return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || byte == '.' ||
         byte == ':' || byte == '_' || byte == '-';
}

/**
 * @brief Check one key component against its length bound and charset.
 * @param value Component to check.
 * @param component Component name used in the diagnostic (`run id` or `label`).
 * @param limit Byte ceiling for this component.
 * @return Success, or a diagnostic that names the offending offset and byte without echoing it.
 */
export [[nodiscard]] inline auto validate_liveness_component(std::string_view value, std::string_view component,
                                                             std::size_t limit) -> std::expected<void, std::string> {
  if (value.empty()) {
    return std::unexpected(std::format("liveness hold {} is empty", component));
  }
  if (value.size() > limit) {
    return std::unexpected(std::format("liveness hold {} is {} bytes; the limit is {}", component, value.size(), limit));
  }
  for (std::size_t offset = 0; offset < value.size(); ++offset) {
    if (!is_permitted_liveness_byte(value[offset])) {
      // The offending byte is rendered as hex rather than echoed. A diagnostic that quoted the
      // input would reintroduce, one layer out, exactly the injection this refusal exists to stop.
      return std::unexpected(std::format("liveness hold {} has a forbidden byte 0x{:02x} at offset {}; permitted bytes are "
                                         "A-Z a-z 0-9 . : _ -",
                                         component, static_cast<unsigned>(static_cast<unsigned char>(value[offset])), offset));
    }
  }
  return {};
}

/**
 * @brief Compose the registry name one run's hold under one label is counted against.
 * @param run_id Run the hold belongs to.
 * @param label Caller-supplied integration label.
 * @return The composed name, or the first component diagnostic.
 */
export [[nodiscard]] inline auto liveness_hold_key(std::string_view run_id, std::string_view label)
    -> std::expected<std::string, std::string> {
  if (auto checked = validate_liveness_component(run_id, "run id", max_liveness_run_id_bytes); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (auto checked = validate_liveness_component(label, "label", max_liveness_label_bytes); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  return std::format("{}{}{}{}", liveness_composed_prefix, run_id, liveness_key_separator, label);
}

/**
 * @brief One name currently holding the host alive, as the status report renders it.
 *
 * `run_id_` is empty for a registry name this surface did not compose -- the required-holds barrier
 * (`admission_gate::open`) counts plain integration names, and a status report that silently
 * dropped them would under-report what is retaining the host. Such a name is reported whole in
 * `label_`.
 */
export struct liveness_hold_name {
  std::string run_id_; /**< Run the hold was taken for, or empty for a name this surface did not compose. */
  std::string label_;  /**< Caller label, or the whole registry name when `run_id_` is empty. */

  /**
   * @brief Compare both components.
   * @param other Name compared against this one.
   * @return `true` when both components match.
   */
  [[nodiscard]] auto operator==(const liveness_hold_name& other) const -> bool = default;

  /**
   * @brief Order by run id, then label.
   * @param other Name compared against this one.
   * @return The component-wise ordering.
   */
  [[nodiscard]] auto operator<=>(const liveness_hold_name& other) const = default;
};

/**
 * @brief What the liveness surface reports about the holds currently taken.
 *
 * `holds_` is the registry's own total across every name, so a name held twice contributes two.
 * `held_` is the distinct set of names, which is what a status report shows. The two differ
 * whenever one name is held more than once, and reporting both is what keeps "zero holds" a
 * positive answer rather than an inference from an empty list.
 */
export struct liveness_status {
  std::size_t                     holds_{}; /**< Total holds across every name. */
  std::vector<liveness_hold_name> held_{};  /**< Distinct names currently holding, in registry order. */
};

/**
 * @brief Parse a composed registry name back into its run id and label.
 * @param key Registry name to parse.
 * @return The pair, or a name with an empty `run_id_` when `key` was not composed by this surface.
 */
export [[nodiscard]] inline auto parse_liveness_hold_key(std::string_view key) -> liveness_hold_name {
  // Reported whole, with an empty `run_id_`, unless this surface can prove it composed the name.
  // The proof is three conjuncts and every one of them is needed: the marker byte, which no
  // component can contain; exactly one separator, which no component can contain either; and both
  // components passing the very validation `liveness_hold_key` applied on the way in. A name that
  // fails any of them is a foreign registry name -- a required hold, most likely -- and attributing
  // it to a run would invent a run id (task 6751).
  const auto uncomposed = [key] { return liveness_hold_name{.run_id_ = {}, .label_ = std::string(key)}; };
  if (key.empty() || key.front() != liveness_composed_prefix) {
    return uncomposed();
  }
  const auto body      = key.substr(1);
  const auto separator = body.find(liveness_key_separator);
  if (separator == std::string_view::npos) {
    return uncomposed();
  }
  const auto run_id = body.substr(0, separator);
  const auto label  = body.substr(separator + 1);
  if (!validate_liveness_component(run_id, "run id", max_liveness_run_id_bytes) ||
      !validate_liveness_component(label, "label", max_liveness_label_bytes)) {
    return uncomposed();
  }
  return liveness_hold_name{.run_id_ = std::string(run_id), .label_ = std::string(label)};
}

/**
 * @brief A registered integration's RAII claim that the host must stay alive.
 *
 * Move-only, and released by destruction or `release()`. The claim itself is a
 * `std::shared_ptr<void>` over the `host::liveness_hold` the registry issued, so this type releases
 * by dropping a reference and never needs to know what it is holding. Two consequences follow
 * directly from that and are asserted rather than assumed: releasing twice is a no-op, because the
 * second `reset()` has nothing to drop; and a moved-from hold releases nothing, because the
 * reference moved with it.
 *
 * A hold defers *idle* retirement only. `host::classify_retirement` consults holds strictly after
 * an explicit shutdown request, so a hold can never strand a host an operator asked to stop.
 */
export class liveness_hold {
  std::shared_ptr<void> _token;
  liveness_hold_name    _name;

public:
  /** @brief Construct an unheld claim. */
  liveness_hold() = default;

  /**
   * @brief Adopt a claim the registry has already counted.
   * @param token Erased registry hold whose destruction releases the claim.
   * @param name Run id and label the claim was taken under.
   */
  liveness_hold(std::shared_ptr<void> token, liveness_hold_name name) : _token(std::move(token)), _name(std::move(name)) {
  }

  ~liveness_hold() = default;

  liveness_hold(const liveness_hold&)                    = delete;
  auto operator=(const liveness_hold&) -> liveness_hold& = delete;

  /**
   * @brief Transfer a held claim.
   * @param other Hold to move from; left unheld.
   */
  liveness_hold(liveness_hold&& other) noexcept : _token(std::move(other._token)), _name(std::move(other._name)) {
    other._token.reset();
    other._name = {};
  }

  /**
   * @brief Transfer a held claim, releasing whatever this hold carried.
   * @param other Hold to move from; left unheld.
   * @return This hold.
   */
  auto operator=(liveness_hold&& other) noexcept -> liveness_hold& {
    if (this != &other) {
      _token = std::move(other._token);
      _name  = std::move(other._name);
      other._token.reset();
      other._name = {};
    }
    return *this;
  }

  /** @brief Whether this object still holds its claim. @return `true` while held. */
  [[nodiscard]] auto held() const -> bool {
    return _token != nullptr;
  }

  /** @brief Run id and label this claim was taken under. @return The name, empty when unheld. */
  [[nodiscard]] auto name() const -> const liveness_hold_name& {
    return _name;
  }

  /** @brief Release the claim. Releasing an unheld or already-released hold is a no-op. */
  void release() {
    _token.reset();
    _name = {};
  }
};

/**
 * @brief The composition surface a registered integration acquires and releases holds through.
 *
 * Built by whichever target composes the host lifecycle and handed to the runtime as **shared**
 * ownership through `runtime_configuration::liveness_holds_`, exactly as ADR-0052 established for
 * `extension::registry` (Planar decision 1094). The registry itself stays where it was built and
 * this object holds a share of it.
 *
 * An issued hold holds its own share too, and that is a stronger statement than it sounds: the hold
 * -- not merely the surface -- keeps the registry alive, so a `liveness_hold` released after the
 * surface and every other share have been destroyed releases against a registry its own token is
 * still keeping alive. It has to be the hold, because the hold is the object a *consumer* ends up
 * owning: `runtime::liveness()` hands out the surface, `acquire` hands back a move-only value, and
 * nothing tethers that value to the surface afterwards. A library may not assume its consumer
 * destroys things in the convenient order.
 *
 * Binding is duck-typed on purpose. The template constructor accepts any registry offering
 * `acquire(std::string)`, `count()` and `held_names()` -- which `host::liveness_registry` does --
 * and captures a `std::shared_ptr` to it. That is what lets this type live in `centurion::runtime`
 * without a link edge to `centurion::host` while still driving the *built* registry rather than a
 * second implementation of one (Planar decision 1093). A registry of the wrong shape is a compile
 * error at the composition site, not a runtime surprise.
 *
 * An unbound surface -- default-constructed, or bound to a null registry -- is a valid, quiet
 * state: `acquire` refuses with a diagnostic and `status` reports zero holds and no names.
 */
export class liveness_holds {
public:
  /** @brief How the surface takes one counted hold: erased hold for a composed registry name. */
  using acquire_function = std::function<std::shared_ptr<void>(const std::string&)>;

  /** @brief How the surface reads the registry: total hold count and the distinct names held. */
  using observe_function = std::function<std::pair<std::size_t, std::vector<std::string>>()>;

private:
  acquire_function _acquire;
  observe_function _observe;

public:
  /** @brief Construct an unbound surface that holds nothing and reports nothing. */
  liveness_holds() = default;

  /**
   * @brief Bind the surface to an arbitrary registry through two erased operations.
   * @param acquire Takes one counted hold for a composed name and returns it erased.
   * @param observe Reads the total hold count and the distinct names currently held.
   */
  liveness_holds(acquire_function acquire, observe_function observe)
      : _acquire(std::move(acquire)), _observe(std::move(observe)) {
  }

  /**
   * @brief Bind the surface to a shared counted hold registry.
   * @tparam Registry Registry type; `host::liveness_registry` is the one production supplies.
   * @param registry Registry to share ownership of; a null share leaves the surface unbound.
   */
  template <class Registry>
    requires requires(Registry& registry, const Registry& observed, std::string name) {
      { registry.acquire(name) };
      { observed.count() } -> std::convertible_to<std::size_t>;
      { observed.held_names() } -> std::convertible_to<std::vector<std::string>>;
    }
  explicit liveness_holds(std::shared_ptr<Registry> registry) {
    if (!registry) {
      return;
    }
    _acquire = [registry](const std::string& key) -> std::shared_ptr<void> {
      // The erased token owns *both* the registry hold and a share of the registry, and the order
      // of those two members is the whole point. A `host::liveness_hold` stores a raw
      // `liveness_registry*` and releases against it from its destructor, so erasing the hold alone
      // would keep the hold alive while nothing kept the registry alive: an integration holding a
      // `liveness_hold` after the surface that issued it was destroyed would release into freed
      // memory. Anchoring the share here makes the hold transitively own what it releases against,
      // and reverse-declaration-order destruction runs the release first and drops the share
      // second. This is a guarantee about ownership rather than an argument about who outlives
      // whom, which matters because the party holding the hold is a *consumer* -- `runtime::liveness()`
      // hands out the surface and the hold is a move-only value with no tether back to it.
      //
      // Erasing into a shared_ptr is also what makes double release a no-op: release drops a
      // reference, and a reference can only be dropped once.
      struct anchored {
        std::shared_ptr<Registry>        registry_;
        decltype(registry->acquire(key)) hold_;
      };
      return std::make_shared<anchored>(registry, registry->acquire(key));
    };
    _observe = [registry] { return std::pair<std::size_t, std::vector<std::string>>{registry->count(), registry->held_names()}; };
  }

  /** @brief Whether this surface is bound to a registry. @return `true` once bound. */
  [[nodiscard]] auto bound() const -> bool {
    return static_cast<bool>(_acquire) && static_cast<bool>(_observe);
  }

  /**
   * @brief Take a hold keyed by run id and caller label.
   *
   * `const` because taking a hold mutates the *registry*, which this surface only shares, and never
   * this object. That is what makes the surface safe to call concurrently from several integrations
   * through one shared handle -- the thread safety it inherits is the registry's own.
   *
   * @param run_id Run the hold belongs to.
   * @param label Caller-supplied integration label.
   * @return An RAII hold whose release drops exactly this run's claim, or a refusal diagnostic.
   */
  [[nodiscard]] auto acquire(std::string_view run_id, std::string_view label) const -> std::expected<liveness_hold, std::string> {
    auto key = liveness_hold_key(run_id, label);
    if (!key) {
      return std::unexpected(std::move(key.error()));
    }
    if (!_acquire) {
      return std::unexpected("liveness hold surface is not bound to a registry");
    }
    auto token = _acquire(*key);
    if (!token) {
      return std::unexpected(std::format("liveness hold {} was refused by the registry", *key));
    }
    return liveness_hold(std::move(token), liveness_hold_name{.run_id_ = std::string(run_id), .label_ = std::string(label)});
  }

  /**
   * @brief Whether one run currently holds under one label.
   * @param run_id Run to test.
   * @param label Caller label to test.
   * @return `true` when at least one hold is taken under that exact pair.
   */
  [[nodiscard]] auto held(std::string_view run_id, std::string_view label) const -> bool {
    const auto wanted = liveness_hold_name{.run_id_ = std::string(run_id), .label_ = std::string(label)};
    const auto report = status();
    return std::ranges::find(report.held_, wanted) != report.held_.end();
  }

  /**
   * @brief Report the holds currently deferring idle retirement.
   * @return The total count and the distinct names held; empty and zero when unbound.
   */
  [[nodiscard]] auto status() const -> liveness_status {
    if (!_observe) {
      return {};
    }
    auto [count, names] = _observe();
    liveness_status report{.holds_ = count, .held_ = {}};
    report.held_.reserve(names.size());
    for (const auto& name : names) {
      report.held_.push_back(parse_liveness_hold_key(name));
    }
    return report;
  }
};

/**
 * @brief One journaled liveness-hold decision as it is read back from durable history.
 *
 * Spelled here, in `std` terms, rather than shared with `workflow::liveness_decision`: this
 * partition imports `std` alone so that carrying it costs `centurion::runtime` no link edge, and the
 * two types are deliberately separate views of the same fact -- what the workflow layer *writes*
 * and what this layer *derives from*. `engine.cpp` converts between them at the one site that can
 * see both.
 */
export struct liveness_journal_entry {
  std::string label_;     /**< Caller-supplied label the decision names. */
  bool        acquire_{}; /**< `true` for an acquire, `false` for a release. */

  /**
   * @brief Compare both fields.
   * @param other Entry compared against this one.
   * @return `true` when label and kind both match.
   */
  [[nodiscard]] auto operator==(const liveness_journal_entry& other) const -> bool = default;
};

/**
 * @brief Derive the labels one run still holds under, by folding its journal in commit order.
 *
 * A pure fold over durable history with no live state consulted, which is what makes the steady
 * state and recovery after a restart *the same computation*. A released label is removed rather than
 * marked, so a run that took and gave back a hold derives nothing -- which is the property scenario
 * 2927 turns into "a stale journal entry cannot wedge a daemon into never retiring".
 *
 * @param journal Recorded decisions in the order history committed them.
 * @return The labels still held, in first-acquisition order and without duplicates.
 */
export [[nodiscard]] inline auto derive_liveness_labels(std::span<const liveness_journal_entry> journal)
    -> std::vector<std::string> {
  std::vector<std::string> labels;
  for (const auto& entry : journal) {
    const auto found = std::ranges::find(labels, entry.label_);
    if (entry.acquire_) {
      if (found == labels.end()) {
        labels.push_back(entry.label_);
      }
      continue;
    }
    if (found != labels.end()) {
      labels.erase(found);
    }
  }
  return labels;
}

/**
 * @brief The holds one host currently derives from durable history, keyed by run and label.
 *
 * This is the object that makes a Lua hold safe to re-derive on every retirement decision. The
 * registry counts rather than deduplicates, so a reconciler that simply re-acquired what history
 * says is held would add one count per pass and the host would never retire -- the same
 * unbounded-leak failure a plain host function would have caused per replay, moved one layer out.
 * The table holds exactly one `liveness_hold` per (run, label) and reconciles by *difference*:
 * acquire only what is missing, release only what is gone.
 *
 * Membership is answered from this table's own map, never from `liveness_holds::held`, which builds
 * and parses the whole name vector under the registry mutex on every call (task 6752). A reconcile
 * on the lifecycle poll cadence would make that cost recur forever.
 *
 * Releasing is what a *terminal* run gets: `retain_only` drops every run outside the supplied
 * non-terminal set, so a run that completed, failed, was cancelled, or went nondeterministic
 * releases its holds by leaving the set -- by any path, without the workflow having executed a
 * release statement, and without this type knowing which path it was. A crashed host releases them
 * even more simply: the registry died with the process, and recovery re-derives only what survives.
 */
export class liveness_hold_table {
  std::shared_ptr<liveness_holds>                                          _surface;
  std::map<std::string, std::map<std::string, liveness_hold>, std::less<>> _runs;

public:
  /**
   * @brief Bind the table to the surface it acquires through.
   * @param surface Liveness surface; an empty or unbound share makes every reconcile a refusal.
   */
  explicit liveness_hold_table(std::shared_ptr<liveness_holds> surface) : _surface(std::move(surface)) {
  }

  /**
   * @brief Bring one run's holds into line with the labels its history derives.
   * @param run_id Run whose holds are reconciled.
   * @param labels Labels this run should hold under, from `derive_liveness_labels`.
   * @return The number of holds newly acquired, or the first refusal diagnostic.
   */
  auto reconcile(std::string_view run_id, std::span<const std::string> labels) -> std::expected<std::size_t, std::string> {
    if (labels.empty()) {
      _runs.erase(std::string(run_id));
      return 0U;
    }
    if (!_surface || !_surface->bound()) {
      return std::unexpected("liveness hold surface is not bound to a registry");
    }
    auto& held = _runs[std::string(run_id)];
    for (auto entry = held.begin(); entry != held.end();) {
      entry = std::ranges::find(labels, entry->first) == labels.end() ? held.erase(entry) : std::next(entry);
    }
    std::size_t acquired{};
    for (const auto& label : labels) {
      if (held.contains(label)) {
        continue;
      }
      auto hold = _surface->acquire(run_id, label);
      if (!hold) {
        return std::unexpected(std::move(hold.error()));
      }
      held.emplace(label, std::move(*hold));
      ++acquired;
    }
    return acquired;
  }

  /**
   * @brief Release every hold whose run is not in the supplied set.
   * @param run_ids Runs still entitled to hold; typically the non-terminal set.
   * @return The number of runs whose holds were released.
   */
  auto retain_only(const std::set<std::string, std::less<>>& run_ids) -> std::size_t {
    std::size_t released{};
    for (auto entry = _runs.begin(); entry != _runs.end();) {
      if (run_ids.contains(entry->first)) {
        entry = std::next(entry);
        continue;
      }
      entry = _runs.erase(entry);
      ++released;
    }
    return released;
  }

  /** @brief Total holds this table currently owns. @return The count across every run. */
  [[nodiscard]] auto size() const -> std::size_t {
    std::size_t total{};
    for (const auto& [run_id, held] : _runs) {
      total += held.size();
    }
    return total;
  }

  /**
   * @brief The labels this table holds for one run.
   * @param run_id Run to report on.
   * @return The labels, in sorted order; empty when the run holds nothing.
   */
  [[nodiscard]] auto labels(std::string_view run_id) const -> std::vector<std::string> {
    const auto found = _runs.find(run_id);
    if (found == _runs.end()) {
      return {};
    }
    std::vector<std::string> names;
    names.reserve(found->second.size());
    for (const auto& [label, hold] : found->second) {
      names.push_back(label);
    }
    return names;
  }
};

} // namespace centurion::daemon
