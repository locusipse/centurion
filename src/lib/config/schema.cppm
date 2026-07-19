export module centurion.config:schema;

import std;

namespace centurion::config {

/**
 * @brief Compile-time character string usable as a non-type template parameter.
 *
 * Carries a configuration key literal into templates, e.g. a typed accessor
 * spelled `get<"daemon.port">()`. Structural by design — the character storage
 * is a public raw array — so values of this type can appear as template
 * arguments.
 *
 * @tparam n Number of characters, excluding the trailing NUL.
 */
export template <std::size_t n>
struct fixed_string {
  char chars_[n + 1]{}; /**< Characters plus a trailing NUL terminator. */

  /**
   * @brief Construct from a string literal.
   * @param literal Literal whose length, excluding the trailing NUL, is exactly `n`.
   */
  constexpr fixed_string(const char (&literal)[n + 1]) {
    for (std::size_t i = 0; i <= n; ++i) {
      chars_[i] = literal[i];
    }
  }

  /**
   * @brief Compare two fixed strings of equal length character-wise.
   * @return `true` when all characters match.
   */
  constexpr auto operator==(const fixed_string&) const -> bool = default;

  /**
   * @brief The number of characters, excluding the trailing NUL.
   * @return Character count `n`.
   */
  [[nodiscard]] static constexpr auto size() -> std::size_t {
    return n;
  }

  /**
   * @brief View of the stored characters.
   * @return View excluding the trailing NUL; valid for this value's lifetime.
   */
  [[nodiscard]] constexpr auto view() const -> std::string_view {
    return {chars_, n};
  }
};

// Deduce the character count from a string literal, excluding its trailing NUL.
template <std::size_t n>
fixed_string(const char (&)[n]) -> fixed_string<n - 1>;

/**
 * @brief A schema value: one of the four supported configuration value types.
 *
 * String values are `std::string_view` so a schema and its defaults can be
 * compile-time constants — constexpr allocations cannot escape constant
 * evaluation, ruling out `std::string` here. String defaults must therefore
 * point at static storage (string literals).
 */
export using value = std::variant<bool, std::int64_t, double, std::string_view>;

/** @brief Discriminator naming the active alternative of a `value`. */
export enum class value_kind {
  boolean,  /**< Holds `bool`. */
  integer,  /**< Holds `std::int64_t`. */
  floating, /**< Holds `double`. */
  string,   /**< Holds `std::string_view`. */
};

/**
 * @brief The kind of the active alternative held by a value.
 * @param candidate Value to inspect.
 * @return Discriminator matching the active alternative.
 */
export [[nodiscard]] constexpr auto kind_of(const value& candidate) -> value_kind {
  return static_cast<value_kind>(candidate.index());
}

/**
 * @brief Validation predicate applied to a candidate value for one entry.
 *
 * A plain function pointer so the same validator runs during constant
 * evaluation (checking a schema's own defaults via `schema::is_valid`) and at
 * runtime (checking overrides). A validator may assume the candidate already
 * holds its entry's kind.
 */
export using validator = auto (*)(const value&)->bool;

// A well-formed key is non-empty, contains only [a-z0-9_] segment characters,
// and separates non-empty segments with single interior dots ("daemon.port").
[[nodiscard]] constexpr auto is_well_formed_key(std::string_view key) -> bool {
  if (key.empty() || key.front() == '.' || key.back() == '.') {
    return false;
  }
  char previous = '\0';
  for (const char character : key) {
    const bool segment_character =
        (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9') || character == '_';
    if (!segment_character && character != '.') {
      return false;
    }
    if (character == '.' && previous == '.') {
      return false;
    }
    previous = character;
  }
  return true;
}

/**
 * @brief One configuration setting: key, typed built-in default, and metadata.
 *
 * The default's active alternative fixes the entry's kind for good; overrides
 * from any source must hold the same alternative.
 */
export struct entry {
  std::string_view key_;                   /**< Dotted lower-case key, e.g. `"daemon.port"`. */
  value            default_;               /**< Built-in default; also fixes the entry's `value_kind`. */
  std::string_view description_ = {};      /**< Optional one-line purpose, for introspection/dump output. */
  validator        validator_   = nullptr; /**< Optional acceptance predicate; `nullptr` accepts any value of the entry's kind. */
};

/**
 * @brief Immutable compile-time set of configuration entries — the built-in defaults tier.
 *
 * An aggregate over a fixed-size entry array, intended to be declared
 * `constexpr` and checked once at its definition with
 * `static_assert(my_schema.is_valid())`.
 *
 * @tparam n Number of entries.
 */
export template <std::size_t n>
struct schema {
  std::array<entry, n> entries_; /**< The entries, in declaration order. */

  /**
   * @brief Number of entries.
   * @return Entry count `n`.
   */
  [[nodiscard]] static constexpr auto size() -> std::size_t {
    return n;
  }

  /**
   * @brief Iteration over entries in declaration order.
   * @return Pointer to the first entry.
   */
  [[nodiscard]] constexpr auto begin() const -> const entry* {
    return entries_.data();
  }

  /**
   * @brief Past-the-end iterator for entry iteration.
   * @return Pointer one past the last entry.
   */
  [[nodiscard]] constexpr auto end() const -> const entry* {
    return entries_.data() + n;
  }

  /**
   * @brief Position of the entry with the given key.
   * @param key Key to look up.
   * @return Index into the entries, or `std::nullopt` when no entry has `key`.
   */
  [[nodiscard]] constexpr auto index_of(std::string_view key) const -> std::optional<std::size_t> {
    for (std::size_t i = 0; i < n; ++i) {
      if (entries_[i].key_ == key) {
        return i;
      }
    }
    return std::nullopt;
  }

  /**
   * @brief The entry with the given key.
   * @param key Key to look up.
   * @return Pointer to the entry, or `nullptr` when no entry has `key`; valid for this schema's lifetime.
   */
  [[nodiscard]] constexpr auto find(std::string_view key) const -> const entry* {
    const auto index = index_of(key);
    return index ? &entries_[*index] : nullptr;
  }

  /**
   * @brief Whether the schema is well-formed.
   *
   * Checks that every key is a well-formed dotted key, that keys are unique,
   * and that every entry's default satisfies its own validator.
   *
   * @return `true` when all invariants hold.
   */
  [[nodiscard]] constexpr auto is_valid() const -> bool {
    for (std::size_t i = 0; i < n; ++i) {
      const entry& candidate = entries_[i];
      if (!is_well_formed_key(candidate.key_)) {
        return false;
      }
      if (candidate.validator_ != nullptr && !candidate.validator_(candidate.default_)) {
        return false;
      }
      for (std::size_t j = i + 1; j < n; ++j) {
        if (entries_[j].key_ == candidate.key_) {
          return false;
        }
      }
    }
    return true;
  }
};

// Deduce the entry count from aggregate initialization: `schema{e0, e1, ...}`.
template <class... entries_t>
schema(entries_t...) -> schema<sizeof...(entries_t)>;

// Detection trait behind the schema_type concept.
template <class candidate>
constexpr bool is_schema = false;
template <std::size_t n>
constexpr bool is_schema<schema<n>> = true;

/**
 * @brief Satisfied by (possibly cv-ref-qualified) `schema` specializations.
 * @tparam candidate Type to test.
 */
export template <class candidate>
concept schema_type = is_schema<std::remove_cvref_t<candidate>>;

} // namespace centurion::config
