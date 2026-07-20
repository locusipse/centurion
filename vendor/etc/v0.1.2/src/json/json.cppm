export module etc.json;

import etc.error;
import std;

// ---------------------------------------------------------------------------
// JSON facade over simdjson's dom API
//
// This module wraps the dom API only. dom parses into an owned tape whose
// element handles are small, trivially copyable values that remain valid for
// the parser's lifetime — exactly the shape a facade can hold opaquely. The
// ondemand API cannot be safely facaded the same way: its values are cursors
// over a forward-only iteration whose validity depends on access order, so
// hiding them behind value semantics would turn misuse the simdjson API makes
// loud into silent tape corruption.
//
// The interface embeds simdjson handles in fixed-size opaque storage
// (`detail::handle_storage`) so <simdjson.h> never appears in a module
// interface. The implementation unit static_asserts that every wrapped handle
// fits the storage exactly (size, alignment, trivial copy/destroy); if a
// simdjson upgrade ever grows a handle past the storage, the build fails there
// rather than corrupting memory, and the documented fallback is to include
// the header in this interface's global module fragment instead. Either way
// the hard line holds: no heap allocation per element — only `document`
// (parser + tape) and the writer's buffer own memory.
//
// Lifetime contract: `value`, `object`, `array`, iterators, and every
// `std::string_view` produced by them borrow the owning `document` and are
// valid only for its lifetime.
// ---------------------------------------------------------------------------

namespace etc::json {

/**
 * @brief Stable classification of JSON facade failures.
 */
export enum class error_code {
  parse_failed,       ///< The input text is not valid JSON.
  not_found,          ///< A JSON pointer named no existing location.
  wrong_type,         ///< The value exists but not as the requested type.
  non_finite_number,  ///< A written double was NaN or infinite.
  malformed_document  ///< Writer misuse: unbalanced, key-less, or root-less output.
};

/** @brief The JSON domain's classified error carrier. */
export using error = etc::basic_error<error_code>;

/**
 * @brief The type a JSON value holds, as the parser classified it.
 *
 * Integer classification follows the parser: a number token is a signed
 * 64-bit integer when representable, an unsigned 64-bit integer when only
 * unsignedly representable, a big integer beyond that, and floating when
 * fractional or exponent-formed.
 */
export enum class value_type {
  object,           ///< A JSON object.
  array,            ///< A JSON array.
  string,           ///< A JSON string.
  signed_integer,   ///< An integer representable as std::int64_t.
  unsigned_integer, ///< An integer representable only as std::uint64_t.
  big_integer,      ///< An integer beyond 64-bit range.
  floating,         ///< A floating-point number.
  boolean,          ///< true or false.
  null              ///< null.
};

namespace detail {

/** @brief Size of the opaque storage embedding one simdjson dom handle. */
inline constexpr std::size_t handle_size = 16;
/** @brief Alignment of the opaque storage embedding one simdjson dom handle. */
inline constexpr std::size_t handle_alignment = 8;

/** @brief Fixed-size opaque storage for one simdjson dom handle. */
struct handle_storage {
  alignas(handle_alignment) std::array<std::byte, handle_size> bytes_{};
};

// Defined in the implementation unit; the one place that converts between
// facade types and the simdjson handles inside their opaque storage.
struct access;

struct document_impl;

} // namespace detail

export class object;
export class array;

/**
 * @brief One JSON value inside a parsed document.
 *
 * A trivially copyable handle borrowing the owning @ref document; it holds no
 * resources and allocates nothing. Obtain values from a document or by
 * iterating containers — a value is never default-constructed.
 */
export class value {
  friend struct detail::access;

  /** @brief Opaque embedded simdjson element handle. */
  detail::handle_storage _handle{};

  value() = default;

public:
  /**
   * @brief The type this value holds.
   * @return The parser's classification of the value.
   */
  [[nodiscard]] auto type() const -> value_type;

  /**
   * @brief Read this value as @p value_t.
   *
   * Supported types: `bool`, `std::int64_t`, `std::uint64_t`, `double`,
   * `std::string_view` (borrowing the document), and `std::string` (an owned
   * copy). A `double` read also accepts integer-classified values, mirroring
   * the parser's numeric model.
   *
   * @tparam value_t Requested scalar type.
   * @return The value, or @ref error_code::wrong_type with the parser's
   *         diagnostic text preserved.
   */
  template <typename value_t>
  [[nodiscard]] auto get() const -> std::expected<value_t, error>;

  /**
   * @brief Read this value as an object.
   * @return The object facade, or @ref error_code::wrong_type.
   */
  [[nodiscard]] auto get_object() const -> std::expected<object, error>;

  /**
   * @brief Read this value as an array.
   * @return The array facade, or @ref error_code::wrong_type.
   */
  [[nodiscard]] auto get_array() const -> std::expected<array, error>;

  /**
   * @brief Resolve an RFC 6901 JSON pointer relative to this value.
   * @param pointer The pointer text, e.g. `/daemon/port`; empty names this value.
   * @return The referenced value, or @ref error_code::not_found /
   *         @ref error_code::wrong_type with the parser's diagnostic preserved.
   */
  [[nodiscard]] auto at_pointer(std::string_view pointer) const -> std::expected<value, error>;

  /**
   * @brief Read a big integer's raw digit string.
   *
   * Only a value classified @ref value_type::big_integer holds one — which
   * requires parsing with @ref parse_options `big_integers_`; the strict
   * default parse fails on out-of-64-bit integers instead. The digits (with a
   * leading `-` when negative) borrow the document; convert with the
   * arbitrary-precision machinery of your choice, and re-emit through
   * @ref writer::number.
   *
   * @return The digit string, or @ref error_code::wrong_type.
   */
  [[nodiscard]] auto get_big_integer() const -> std::expected<std::string_view, error>;
};

template <> auto value::get<bool>() const -> std::expected<bool, error>;
template <> auto value::get<std::int64_t>() const -> std::expected<std::int64_t, error>;
template <> auto value::get<std::uint64_t>() const -> std::expected<std::uint64_t, error>;
template <> auto value::get<double>() const -> std::expected<double, error>;
template <> auto value::get<std::string_view>() const -> std::expected<std::string_view, error>;
template <> auto value::get<std::string>() const -> std::expected<std::string, error>;

/**
 * @brief One key/value member observed while iterating an object.
 */
export struct member {
  /** @brief The member key; borrows the owning document. */
  std::string_view key_;
  /** @brief The member value. */
  value value_;
};

/**
 * @brief A JSON object inside a parsed document; iterable as members.
 */
class object {
  friend struct detail::access;

  /** @brief Opaque embedded simdjson object handle. */
  detail::handle_storage _handle{};

  object() = default;

public:
  /**
   * @brief Forward iterator over an object's members.
   */
  class iterator {
    friend struct detail::access;

    /** @brief Opaque embedded simdjson object iterator. */
    detail::handle_storage _handle{};

    iterator() = default;

  public:
    /**
     * @brief The member at the current position.
     * @return Key and value; both borrow the owning document.
     */
    [[nodiscard]] auto operator*() const -> member;

    /**
     * @brief Advance to the next member.
     * @return This iterator.
     */
    auto operator++() -> iterator&;

    /**
     * @brief Compare two positions within the same object.
     * @return True when both reference the same member slot.
     */
    [[nodiscard]] auto operator==(iterator const& other) const -> bool;
  };

  /**
   * @brief The number of members.
   * @return The member count.
   */
  [[nodiscard]] auto size() const -> std::size_t;

  /**
   * @brief The first member position.
   * @return An iterator at the first member.
   */
  [[nodiscard]] auto begin() const -> iterator;

  /**
   * @brief The past-the-end position.
   * @return An iterator past the last member.
   */
  [[nodiscard]] auto end() const -> iterator;
};

/**
 * @brief A JSON array inside a parsed document; iterable as values.
 */
class array {
  friend struct detail::access;

  /** @brief Opaque embedded simdjson array handle. */
  detail::handle_storage _handle{};

  array() = default;

public:
  /**
   * @brief Forward iterator over an array's elements.
   */
  class iterator {
    friend struct detail::access;

    /** @brief Opaque embedded simdjson array iterator. */
    detail::handle_storage _handle{};

    iterator() = default;

  public:
    /**
     * @brief The element at the current position.
     * @return The element value; borrows the owning document.
     */
    [[nodiscard]] auto operator*() const -> value;

    /**
     * @brief Advance to the next element.
     * @return This iterator.
     */
    auto operator++() -> iterator&;

    /**
     * @brief Compare two positions within the same array.
     * @return True when both reference the same element slot.
     */
    [[nodiscard]] auto operator==(iterator const& other) const -> bool;
  };

  /**
   * @brief The number of elements.
   * @return The element count.
   */
  [[nodiscard]] auto size() const -> std::size_t;

  /**
   * @brief The first element position.
   * @return An iterator at the first element.
   */
  [[nodiscard]] auto begin() const -> iterator;

  /**
   * @brief The past-the-end position.
   * @return An iterator past the last element.
   */
  [[nodiscard]] auto end() const -> iterator;
};

/**
 * @brief Parse-time behavior switches for @ref document::parse.
 */
export struct parse_options {
  /**
   * @brief Accept integers beyond 64-bit range as @ref value_type::big_integer.
   *
   * Off (the default), an out-of-range integer fails the whole parse — the
   * strict posture. On, such a number lands as a big-integer value whose raw
   * digits @ref value::get_big_integer exposes; in-range numbers keep their
   * ordinary typing either way.
   *
   * Upstream boundary quirk (simdjson 4.6.4): a *positive* overflow of
   * exactly 20 digits (2^64 through 99999999999999999999) is classified a
   * plain number error, not a big integer, and still fails the parse;
   * positives of 21+ digits and negatives of 20+ digits classify correctly.
   */
  bool big_integers_{false};
};

/**
 * @brief One parsed JSON document owning its parser and tape.
 *
 * The document is the single owner: every @ref value, container, iterator,
 * and borrowed string view obtained from it is valid only for its lifetime.
 * Move-only; moving preserves the borrowing values' validity because the
 * underlying tape ownership moves with the implementation.
 */
export class document {
  friend struct detail::access;

  /** @brief Owned parser, input copy, and root handle. */
  std::unique_ptr<detail::document_impl> _impl;

  explicit document(std::unique_ptr<detail::document_impl> impl);

public:
  document(document const&) = delete;
  auto operator=(document const&) -> document& = delete;
  /** @brief Transfer ownership of the parsed tape. */
  document(document&&) noexcept;
  /** @brief Transfer ownership of the parsed tape. @return This document. */
  auto operator=(document&&) noexcept -> document&;
  ~document();

  /**
   * @brief Parse JSON text into an owned document.
   * @param text The JSON input; copied, so the caller's buffer may go away.
   * @return The parsed document, or @ref error_code::parse_failed carrying the
   *         parser's diagnostic text.
   */
  [[nodiscard]] static auto parse(std::string_view text) -> std::expected<document, error>;

  /**
   * @brief Parse JSON text with explicit behavior switches.
   * @param text The JSON input; copied, so the caller's buffer may go away.
   * @param options Parse-time switches, e.g. big-integer acceptance.
   * @return The parsed document, or @ref error_code::parse_failed carrying the
   *         parser's diagnostic text.
   */
  [[nodiscard]] static auto parse(std::string_view text, parse_options options)
      -> std::expected<document, error>;

  /**
   * @brief The document's root value.
   * @return The root; borrows this document.
   */
  [[nodiscard]] auto root() const -> value;

  /**
   * @brief Resolve an RFC 6901 JSON pointer from the root.
   * @param pointer The pointer text, e.g. `/daemon/port`; empty names the root.
   * @return The referenced value, or @ref error_code::not_found /
   *         @ref error_code::wrong_type with the parser's diagnostic preserved.
   */
  [[nodiscard]] auto at_pointer(std::string_view pointer) const -> std::expected<value, error>;
};

/**
 * @brief An append-only JSON text builder with a sticky first error.
 *
 * Structure is driven by begin/end calls; commas and colons are inserted
 * automatically. Strings are escaped per RFC 8259: quote, backslash, and the
 * C0 control range (with the conventional two-character escapes where they
 * exist, `\uXXXX` otherwise); all other bytes pass through untouched, so
 * UTF-8 input stays UTF-8 output. Non-finite doubles are rejected — JSON has
 * no representation for them, and emitting `null` instead would silently
 * change the data.
 *
 * Misuse (a key outside an object, a member value without a key, unbalanced
 * begin/end, more than one root) and non-finite doubles set the first error;
 * later calls are ignored and @ref finish reports it, so a build chain needs
 * exactly one check.
 */
export class writer {
  /** @brief One open container's state. */
  struct frame {
    /** @brief True for an object frame, false for an array frame. */
    bool object_{};
    /** @brief Number of members or elements written so far. */
    std::size_t count_{};
    /** @brief True when a key was written and its value is pending. */
    bool key_pending_{};
  };

  /** @brief The JSON text produced so far. */
  std::string _buffer;
  /** @brief Open containers, innermost last. */
  std::vector<frame> _stack;
  /** @brief The first recorded misuse or value error. */
  std::optional<error> _error;
  /** @brief Whether a complete root value has been written. */
  bool _root_written{false};
  /** @brief Whether @ref finish already surrendered the document. */
  bool _finished{false};

  [[nodiscard]] auto ready_for_value() -> bool;
  auto separate() -> void;

public:
  /** @brief Open an object. @return This writer. */
  auto begin_object() -> writer&;
  /** @brief Close the innermost object. @return This writer. */
  auto end_object() -> writer&;
  /** @brief Open an array. @return This writer. */
  auto begin_array() -> writer&;
  /** @brief Close the innermost array. @return This writer. */
  auto end_array() -> writer&;

  /**
   * @brief Write the key of the next object member.
   * @param key Member key; escaped like any string.
   * @return This writer.
   */
  auto key(std::string_view key) -> writer&;

  /** @brief Write a string value, escaped. @param text The value. @return This writer. */
  auto value(std::string_view text) -> writer&;
  /** @brief Write a string literal value, escaped. @param text The value. @return This writer. */
  auto value(char const* text) -> writer&;
  /** @brief Write a boolean value. @param flag The value. @return This writer. */
  auto value(bool flag) -> writer&;
  /** @brief Write a signed integer value. @param number The value. @return This writer. */
  auto value(std::int64_t number) -> writer&;
  /** @brief Write an unsigned integer value. @param number The value. @return This writer. */
  auto value(std::uint64_t number) -> writer&;
  /** @brief Write an `int` value as a signed integer. @param number The value. @return This writer. */
  auto value(int number) -> writer&;
  /**
   * @brief Write a finite floating-point value.
   * @param number The value; NaN and infinities record
   *        @ref error_code::non_finite_number.
   * @return This writer.
   */
  auto value(double number) -> writer&;
  /** @brief Write a null value. @return This writer. */
  auto null() -> writer&;

  /**
   * @brief Re-emit a parsed value — any type, containers recursively.
   *
   * Composes with @ref key and the begin/end calls like every other value
   * overload, so a parsed subtree can be embedded mid-document under a key or
   * inside an array. Strings are re-escaped by this writer's own escaping,
   * integers and big integers re-emit their exact digits, and structure is
   * preserved member-for-member. Floating-point members re-emit through the
   * writer's shortest-round-trip float policy: the value is identical, but the
   * text may not be byte-identical to the source spelling (`1e2` re-emits as
   * `100`); structure, strings, and integers round-trip byte-identically.
   *
   * @param element The parsed value; borrows its document only for this call.
   * @return This writer.
   */
  auto value(etc::json::value const& element) -> writer&;

  /**
   * @brief Write a raw integer token from its digit string.
   *
   * The round-trip partner of @ref value::get_big_integer, and the escape
   * hatch for any integer wider than the typed overloads: @p digits is
   * emitted verbatim after validation against the JSON integer grammar
   * (optional `-`, then `0` or a non-zero-led digit run). Anything else —
   * empty, signs alone, leading zeros, fractions, exponents — records
   * @ref error_code::malformed_document.
   *
   * @param digits The integer's decimal text, e.g. `"18446744073709551616"`.
   * @return This writer.
   */
  auto number(std::string_view digits) -> writer&;

  /**
   * @brief Complete the document and take its text.
   *
   * One-shot: a successful finish surrenders the buffer, and every later call
   * on this writer — including a second finish — reports
   * @ref error_code::malformed_document rather than fabricating an empty
   * document. Build the next document with a fresh writer.
   *
   * @return The JSON text, or the first recorded error; a still-open container
   *         or a missing root reports @ref error_code::malformed_document.
   */
  [[nodiscard]] auto finish() -> std::expected<std::string, error>;
};

/**
 * @brief Render a parsed value as minified JSON text.
 *
 * The one-call form of re-emission: a fresh @ref writer, one
 * @ref writer::value(etc::json::value const&) call, and @ref writer::finish.
 * The float policy and escaping are the writer's (see that overload for the
 * byte-identity contract).
 *
 * @param element The parsed value to render; typically a document root or a
 *        validated subtree.
 * @return The minified JSON text, or the writer's first recorded error.
 */
export [[nodiscard]] auto minify(value const& element) -> std::expected<std::string, error>;

} // namespace etc::json
