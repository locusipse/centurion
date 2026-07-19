export module centurion.config:loader;

import :error;
import :schema;

import std;

namespace centurion::config {

/**
 * @brief An effective configuration value: one of the four supported types, with owned strings.
 *
 * The runtime counterpart of the compile-time `value`: string values are
 * `std::string` because overrides originate from files, the environment, or
 * parsed arguments, whose storage the configuration must own.
 */
export using runtime_value = std::variant<bool, std::int64_t, double, std::string>;

/**
 * @brief The kind of the active alternative held by a runtime value.
 * @param candidate Value to inspect.
 * @return Discriminator matching the active alternative.
 */
export [[nodiscard]] constexpr auto kind_of(const runtime_value& candidate) -> value_kind {
  return static_cast<value_kind>(candidate.index());
}

/** @brief Where an effective configuration value came from, in ascending precedence. */
export enum class source {
  built_in,    /**< The schema default; no override was applied. */
  file,        /**< A JSON configuration file (`apply_json` / `apply_json_file`). */
  environment, /**< An environment variable (`apply_environment`). */
  invocation,  /**< An explicit `set`/`set_text` call, e.g. from caller-parsed CLI arguments. */
};

/**
 * @brief Environment lookup used by `builder::apply_environment`.
 *
 * Maps a fully derived variable name (prefix included) to its value, or
 * `std::nullopt` when the variable is unset. An empty (default-constructed)
 * lookup reads the real process environment via `std::getenv`; tests inject a
 * fake instead.
 */
export using environment_lookup = std::function<auto(const std::string&)->std::optional<std::string>>;

// Parse JSON text into flat dotted-key override pairs; nested objects join
// their path segments with '.'. Defined in loader.cpp (simdjson stays an
// implementation detail). `context` prefixes every diagnostic.
auto parse_json_overrides(std::string_view json_text, std::string_view context)
    -> std::expected<std::vector<std::pair<std::string, runtime_value>>, error>;

// Human-readable name for a value kind, for diagnostics.
[[nodiscard]] constexpr auto kind_name(value_kind kind) -> std::string_view {
  switch (kind) {
  case value_kind::boolean:
    return "boolean";
  case value_kind::integer:
    return "integer";
  case value_kind::floating:
    return "floating-point";
  case value_kind::string:
    return "string";
  }
  return "unknown";
}

// Promote a schema default (string_view-backed) to an owned runtime value.
[[nodiscard]] auto promote(const value& schema_default) -> runtime_value {
  return std::visit(
      [](const auto& alternative) -> runtime_value {
        if constexpr (std::same_as<std::remove_cvref_t<decltype(alternative)>, std::string_view>) {
          return std::string(alternative);
        } else {
          return alternative;
        }
      },
      schema_default);
}

// Borrow a runtime value as the schema value type, so entry validators can run
// against overrides. The result must not outlive `candidate`.
[[nodiscard]] auto as_schema_value(const runtime_value& candidate) -> value {
  return std::visit(
      [](const auto& alternative) -> value {
        if constexpr (std::same_as<std::remove_cvref_t<decltype(alternative)>, std::string>) {
          return std::string_view(alternative);
        } else {
          return alternative;
        }
      },
      candidate);
}

// Parse override text (environment variables, CLI argument text) as the given
// kind. Booleans accept exactly "true"/"false"; numbers must consume the whole
// text. Returns nullopt when the text does not parse.
[[nodiscard]] auto parse_text(value_kind kind, std::string_view text) -> std::optional<runtime_value> {
  switch (kind) {
  case value_kind::boolean:
    if (text == "true") {
      return runtime_value{true};
    }
    if (text == "false") {
      return runtime_value{false};
    }
    return std::nullopt;
  case value_kind::integer: {
    std::int64_t parsed{};
    const auto*  end              = text.data() + text.size();
    const auto [ptr, parse_error] = std::from_chars(text.data(), end, parsed);
    if (parse_error != std::errc{} || ptr != end) {
      return std::nullopt;
    }
    return runtime_value{parsed};
  }
  case value_kind::floating: {
    double      parsed{};
    const auto* end               = text.data() + text.size();
    const auto [ptr, parse_error] = std::from_chars(text.data(), end, parsed);
    if (parse_error != std::errc{} || ptr != end) {
      return std::nullopt;
    }
    return runtime_value{parsed};
  }
  case value_kind::string:
    return runtime_value{std::string(text)};
  }
  return std::nullopt;
}

// Derive an environment variable name from a dotted key: the prefix is
// prepended verbatim, dots become underscores, letters are uppercased
// ("CENTURION_" + "daemon.port" -> "CENTURION_DAEMON_PORT").
[[nodiscard]] auto environment_name(std::string_view prefix, std::string_view key) -> std::string {
  std::string name;
  name.reserve(prefix.size() + key.size());
  name.append(prefix);
  for (const char character : key) {
    if (character == '.') {
      name.push_back('_');
    } else if (character >= 'a' && character <= 'z') {
      name.push_back(static_cast<char>(character - 'a' + 'A'));
    } else {
      name.push_back(character);
    }
  }
  return name;
}

export template <const auto& source_schema>
  requires schema_type<decltype(source_schema)>
class builder;

/**
 * @brief Immutable effective configuration: schema defaults plus applied overrides.
 *
 * Produced exclusively by `builder::freeze`. After construction no mutation
 * path exists, so a view is freely shareable across threads without
 * synchronization, and the `std::string_view`s returned for string entries
 * remain valid for the view's whole lifetime.
 *
 * @tparam source_schema Reference to a `constexpr` `schema` with static storage duration.
 */
export template <const auto& source_schema>
  requires schema_type<decltype(source_schema)>
class view {
  static_assert(source_schema.is_valid(), "configuration schema is not valid");

  std::array<runtime_value, source_schema.size()> _values;
  std::array<source, source_schema.size()>        _origins;

  view(std::array<runtime_value, source_schema.size()> values, std::array<source, source_schema.size()> origins)
      : _values(std::move(values)), _origins(origins) {
  }

  friend class builder<source_schema>;

public:
  /**
   * @brief Number of configuration entries.
   * @return Entry count of the underlying schema.
   */
  [[nodiscard]] static constexpr auto size() -> std::size_t {
    return source_schema.size();
  }

  /**
   * @brief The effective value of the entry named by `key`, typed by its schema kind.
   *
   * The key is resolved at compile time: an unknown key fails the build, and
   * the return type is the entry's concrete type (`bool`, `std::int64_t`,
   * `double`, or `std::string_view`) — never a variant.
   *
   * @tparam key Dotted configuration key, e.g. `get<"daemon.port">()`.
   * @return The effective value; for string entries, a view into storage owned by this object, valid for its lifetime.
   */
  template <fixed_string key>
  [[nodiscard]] auto get() const {
    constexpr auto index = source_schema.index_of(key.view());
    static_assert(index.has_value(), "unknown configuration key");
    constexpr auto kind = kind_of(source_schema.entries_[*index].default_);
    if constexpr (kind == value_kind::boolean) {
      return std::get<bool>(_values[*index]);
    } else if constexpr (kind == value_kind::integer) {
      return std::get<std::int64_t>(_values[*index]);
    } else if constexpr (kind == value_kind::floating) {
      return std::get<double>(_values[*index]);
    } else {
      return std::string_view(std::get<std::string>(_values[*index]));
    }
  }

  /**
   * @brief Which source supplied the effective value of the entry named by `key`.
   * @tparam key Dotted configuration key; unknown keys fail the build.
   * @return The winning source, or `source::built_in` when no override was applied.
   */
  template <fixed_string key>
  [[nodiscard]] auto origin() const -> source {
    constexpr auto index = source_schema.index_of(key.view());
    static_assert(index.has_value(), "unknown configuration key");
    return _origins[*index];
  }
};

/**
 * @brief The only mutable phase of configuration: applies overrides, then freezes.
 *
 * Starts from the schema defaults and layers override sources in the order the
 * application chooses to apply them — later writes to the same key win, so
 * callers should apply sources in ascending precedence (typically file, then
 * environment, then invocation). The builder never parses command-line
 * arguments; the application parses them itself and pushes results in through
 * `set`/`set_text`. Every override is validated on entry (key exists, kind
 * matches, validator accepts), so a frozen `view` is total and valid by
 * construction.
 *
 * @tparam source_schema Reference to a `constexpr` `schema` with static storage duration.
 */
export template <const auto& source_schema>
  requires schema_type<decltype(source_schema)>
class builder {
  static_assert(source_schema.is_valid(), "configuration schema is not valid");

  std::array<std::optional<runtime_value>, source_schema.size()> _overrides{};
  std::array<source, source_schema.size()>                       _origins{};

public:
  /** @brief Start from the schema defaults, with no overrides applied. */
  builder() = default;

  /**
   * @brief Apply one typed override.
   *
   * An integer value is accepted for a floating-point entry and widened;
   * every other kind mismatch is an error.
   *
   * @param key Dotted configuration key.
   * @param candidate New value; must hold the entry's kind.
   * @param origin Source recorded for provenance; defaults to `source::invocation`.
   * @return Success, or `invalid_configuration` for an unknown key, a kind mismatch, or a validator rejection.
   */
  [[nodiscard]] auto set(std::string_view key, runtime_value candidate, source origin = source::invocation)
      -> std::expected<void, error> {
    const auto index = source_schema.index_of(key);
    if (!index) {
      return std::unexpected(error(error_code::invalid_configuration, std::format("unknown configuration key \"{}\"", key)));
    }
    const entry& matched       = source_schema.entries_[*index];
    const auto   expected_kind = kind_of(matched.default_);
    auto         actual_kind   = kind_of(candidate);
    if (expected_kind == value_kind::floating && actual_kind == value_kind::integer) {
      candidate   = runtime_value{static_cast<double>(std::get<std::int64_t>(candidate))};
      actual_kind = value_kind::floating;
    }
    if (actual_kind != expected_kind) {
      return std::unexpected(
          error(error_code::invalid_configuration,
                std::format("\"{}\" expects a {} value, got {}", key, kind_name(expected_kind), kind_name(actual_kind))));
    }
    if (matched.validator_ != nullptr && !matched.validator_(as_schema_value(candidate))) {
      return std::unexpected(
          error(error_code::invalid_configuration, std::format("value for \"{}\" was rejected by its validator", key)));
    }
    _overrides[*index] = std::move(candidate);
    _origins[*index]   = origin;
    return {};
  }

  /**
   * @brief Parse override text as the entry's kind, then apply it.
   *
   * Booleans accept exactly `true`/`false`; numbers must consume the whole
   * text; string entries take the text verbatim.
   *
   * @param key Dotted configuration key.
   * @param text Textual value, e.g. from an environment variable or a caller-parsed argument.
   * @param origin Source recorded for provenance; defaults to `source::invocation`.
   * @return Success, or `invalid_configuration` for an unknown key, unparsable text, or a validator rejection.
   */
  [[nodiscard]] auto set_text(std::string_view key, std::string_view text, source origin = source::invocation)
      -> std::expected<void, error> {
    const auto index = source_schema.index_of(key);
    if (!index) {
      return std::unexpected(error(error_code::invalid_configuration, std::format("unknown configuration key \"{}\"", key)));
    }
    const auto kind   = kind_of(source_schema.entries_[*index].default_);
    auto       parsed = parse_text(kind, text);
    if (!parsed) {
      return std::unexpected(
          error(error_code::invalid_configuration, std::format("\"{}\": cannot parse \"{}\" as {}", key, text, kind_name(kind))));
    }
    return set(key, std::move(*parsed), origin);
  }

  /**
   * @brief Apply overrides from JSON text with `source::file` provenance.
   *
   * The root must be a JSON object; nested objects address dotted keys by
   * joining their path segments (`{"daemon": {"port": 1}}` overrides
   * `daemon.port`). A JSON integer is accepted for a floating-point entry;
   * arrays and null are not configuration values. Unknown keys are hard
   * errors — a malformed file never falls back silently.
   *
   * @param json_text JSON document text.
   * @param context Label prefixed to diagnostics, typically the file path.
   * @return Success, or `invalid_configuration` describing the first offending key or parse failure.
   */
  [[nodiscard]] auto apply_json(std::string_view json_text, std::string_view context = "inline configuration")
      -> std::expected<void, error> {
    auto overrides = parse_json_overrides(json_text, context);
    if (!overrides) {
      return std::unexpected(std::move(overrides).error());
    }
    for (auto& [key, override_value] : *overrides) {
      if (auto applied = set(key, std::move(override_value), source::file); !applied) {
        return std::unexpected(error(applied.error().code(), std::format("{}: {}", context, applied.error().message())));
      }
    }
    return {};
  }

  /**
   * @brief Apply overrides from a JSON file with `source::file` provenance.
   *
   * An absent file is success with no overrides — built-in defaults apply in
   * full. An unreadable or malformed file is an error.
   *
   * @param path Path to the JSON configuration file.
   * @return Success, or a classified `io`/`invalid_configuration` error.
   */
  [[nodiscard]] auto apply_json_file(const std::filesystem::path& path) -> std::expected<void, error> {
    std::error_code file_error;
    const bool      file_exists = std::filesystem::exists(path, file_error);
    if (file_error) {
      return std::unexpected(error(error_code::io, std::format("failed to stat {}: {}", path.string(), file_error.message())));
    }
    if (!file_exists) {
      return {};
    }
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
      return std::unexpected(error(error_code::io, std::format("failed to open {}", path.string())));
    }
    const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    return apply_json(text, path.string());
  }

  /**
   * @brief Apply overrides from environment variables with `source::environment` provenance.
   *
   * Each entry's variable name is derived from its key: `prefix` prepended
   * verbatim, dots turned into underscores, letters uppercased — with prefix
   * `"CENTURION_"`, `daemon.port` reads `CENTURION_DAEMON_PORT`. Unset
   * variables leave their entries untouched; a set-but-invalid value is a hard
   * error.
   *
   * @param prefix Variable-name prefix, prepended verbatim (include any trailing underscore, e.g. `"CENTURION_"`).
   * @param lookup Environment accessor; the default (empty) lookup reads the process environment via `std::getenv`.
   * @return Success, or `invalid_configuration` naming the offending variable.
   * @note Keys whose underscores and dots collapse to the same variable name (e.g. `a.b_c` and `a_b.c`) would collide; schema authors should avoid that.
   */
  [[nodiscard]] auto apply_environment(std::string_view prefix, const environment_lookup& lookup = {})
      -> std::expected<void, error> {
    for (const entry& candidate : source_schema) {
      const auto                 name = environment_name(prefix, candidate.key_);
      std::optional<std::string> text;
      if (lookup) {
        text = lookup(name);
      } else if (const char* raw = std::getenv(name.c_str()); raw != nullptr) {
        text = std::string(raw);
      }
      if (!text) {
        continue;
      }
      if (auto applied = set_text(candidate.key_, *text, source::environment); !applied) {
        return std::unexpected(error(applied.error().code(), std::format("{}: {}", name, applied.error().message())));
      }
    }
    return {};
  }

  /**
   * @brief Consume the builder and produce the immutable effective configuration.
   *
   * Entries without an override are promoted from their schema defaults
   * (string defaults are copied into owned storage).
   *
   * @return The frozen view; the builder is left moved-from.
   */
  [[nodiscard]] auto freeze() && -> view<source_schema> {
    std::array<runtime_value, source_schema.size()> values{};
    for (std::size_t i = 0; i < source_schema.size(); ++i) {
      values[i] = _overrides[i] ? std::move(*_overrides[i]) : promote(source_schema.entries_[i].default_);
    }
    return view<source_schema>(std::move(values), _origins);
  }
};

} // namespace centurion::config
