module;

#include <simdjson.h>

module etc.json;

import std;

namespace etc::json {
namespace detail {

// The interface embeds these handles in fixed-size opaque storage so
// <simdjson.h> never reaches a module interface. These asserts are the
// contract: every wrapped handle must fit the storage and be trivially
// copyable and destructible, or wrapping is memory corruption. If a simdjson
// upgrade grows a handle past `handle_size`, this is the intended failure
// point — either raise the storage constants or fall back to including the
// header in the interface's global module fragment.
template <typename handle_t>
concept embeddable_handle =
    sizeof(handle_t) <= handle_size && alignof(handle_t) <= handle_alignment &&
    std::is_trivially_copyable_v<handle_t> && std::is_trivially_destructible_v<handle_t>;

static_assert(embeddable_handle<simdjson::dom::element>,
              "simdjson::dom::element no longer fits the opaque handle storage");
static_assert(embeddable_handle<simdjson::dom::object>,
              "simdjson::dom::object no longer fits the opaque handle storage");
static_assert(embeddable_handle<simdjson::dom::array>,
              "simdjson::dom::array no longer fits the opaque handle storage");
static_assert(embeddable_handle<simdjson::dom::object::iterator>,
              "simdjson::dom::object::iterator no longer fits the opaque handle storage");
static_assert(embeddable_handle<simdjson::dom::array::iterator>,
              "simdjson::dom::array::iterator no longer fits the opaque handle storage");

/** @brief Owned parser state behind one document: parser, tape, and root. */
struct document_impl {
  /** @brief The parser owning the tape and string buffer. */
  simdjson::dom::parser parser_;
  /** @brief The parsed root element; borrows @ref parser_. */
  simdjson::dom::element root_;
};

/** @brief The reusable parser behind @ref parser: buffers outlive each document. */
struct parser_impl {
  /** @brief The parser whose tape and string buffer are reused across parses. */
  simdjson::dom::parser parser_;
};

// The single conversion point between facade types and the simdjson handles
// inside their opaque storage.
struct access {
  template <typename facade_t, typename handle_t>
    requires embeddable_handle<handle_t>
  static auto wrap(handle_t const& handle) -> facade_t {
    facade_t wrapped;
    std::memcpy(wrapped._handle.bytes_.data(), &handle, sizeof(handle));
    return wrapped;
  }

  template <typename handle_t, typename facade_t>
    requires embeddable_handle<handle_t>
  static auto unwrap(facade_t const& wrapped) -> handle_t {
    handle_t handle;
    std::memcpy(&handle, wrapped._handle.bytes_.data(), sizeof(handle));
    return handle;
  }

  // Pack a raw handle without going through a facade type, for the root element
  // a `document` stores directly.
  template <typename handle_t>
    requires embeddable_handle<handle_t>
  static auto pack(handle_t const& handle) -> handle_storage {
    handle_storage storage;
    std::memcpy(storage.bytes_.data(), &handle, sizeof(handle));
    return storage;
  }

  template <typename handle_t>
    requires embeddable_handle<handle_t>
  static auto unpack(handle_storage const& storage) -> handle_t {
    handle_t handle;
    std::memcpy(&handle, storage.bytes_.data(), sizeof(handle));
    return handle;
  }

  // A document that owns its tape: the impl keeps the parser alive.
  static auto make_document(std::unique_ptr<document_impl> impl) -> document {
    auto root = pack(impl->root_);
    return document{std::move(impl), root};
  }

  // A document that borrows a `parser`'s tape; it owns no impl, so the caller
  // is responsible for the lifetime rule documented on `parser`.
  static auto borrow_document(simdjson::dom::element const& root) -> document {
    return document{nullptr, pack(root)};
  }

  static auto root_of(document const& owner) -> simdjson::dom::element {
    return unpack<simdjson::dom::element>(owner._root);
  }
};

namespace {

// Map a simdjson failure to the facade classification, preserving simdjson's
// own diagnostic text.
auto classify(simdjson::error_code raw, error_code fallback) -> error_code {
  switch (raw) {
  case simdjson::NO_SUCH_FIELD:
  case simdjson::INDEX_OUT_OF_BOUNDS:
  case simdjson::INVALID_JSON_POINTER:
    return error_code::not_found;
  case simdjson::INCORRECT_TYPE:
  case simdjson::NUMBER_OUT_OF_RANGE:
    return error_code::wrong_type;
  default:
    return fallback;
  }
}

auto to_error(simdjson::error_code raw, error_code fallback) -> error {
  return error{classify(raw, fallback), std::string{simdjson::error_message(raw)}};
}

template <typename scalar_t>
auto get_scalar(value const& wrapped) -> std::expected<scalar_t, error> {
  scalar_t scalar{};
  if (auto const raw = access::unwrap<simdjson::dom::element>(wrapped).get(scalar); raw) {
    return std::unexpected(to_error(raw, error_code::wrong_type));
  }
  return scalar;
}

auto resolve_pointer(simdjson::dom::element element, std::string_view pointer)
    -> std::expected<value, error> {
  simdjson::dom::element resolved;
  if (auto const raw = element.at_pointer(pointer).get(resolved); raw) {
    return std::unexpected(to_error(raw, error_code::not_found));
  }
  return access::wrap<value>(resolved);
}

auto resolve_key(simdjson::dom::element element, std::string_view key)
    -> std::expected<value, error> {
  simdjson::dom::element resolved;
  // at_key matches the member name literally: no pointer syntax, so no `/` or
  // `~` escaping, and no composed lookup string to allocate.
  if (auto const raw = element.at_key(key).get(resolved); raw) {
    return std::unexpected(to_error(raw, error_code::not_found));
  }
  return access::wrap<value>(resolved);
}

} // namespace
} // namespace detail

// ---------------------------------------------------------------------------
// value
// ---------------------------------------------------------------------------

auto value::type() const -> value_type {
  switch (detail::access::unwrap<simdjson::dom::element>(*this).type()) {
  case simdjson::dom::element_type::OBJECT:
    return value_type::object;
  case simdjson::dom::element_type::ARRAY:
    return value_type::array;
  case simdjson::dom::element_type::STRING:
    return value_type::string;
  case simdjson::dom::element_type::INT64:
    return value_type::signed_integer;
  case simdjson::dom::element_type::UINT64:
    return value_type::unsigned_integer;
  case simdjson::dom::element_type::BIGINT:
    return value_type::big_integer;
  case simdjson::dom::element_type::DOUBLE:
    return value_type::floating;
  case simdjson::dom::element_type::BOOL:
    return value_type::boolean;
  case simdjson::dom::element_type::NULL_VALUE:
    return value_type::null;
  }
  return value_type::null;
}

template <> auto value::get<bool>() const -> std::expected<bool, error> {
  return detail::get_scalar<bool>(*this);
}
template <> auto value::get<std::int64_t>() const -> std::expected<std::int64_t, error> {
  return detail::get_scalar<std::int64_t>(*this);
}
template <> auto value::get<std::uint64_t>() const -> std::expected<std::uint64_t, error> {
  return detail::get_scalar<std::uint64_t>(*this);
}
template <> auto value::get<double>() const -> std::expected<double, error> {
  return detail::get_scalar<double>(*this);
}
template <> auto value::get<std::string_view>() const -> std::expected<std::string_view, error> {
  return detail::get_scalar<std::string_view>(*this);
}
template <> auto value::get<std::string>() const -> std::expected<std::string, error> {
  return get<std::string_view>().transform([](std::string_view text) { return std::string{text}; });
}

auto value::get_object() const -> std::expected<object, error> {
  simdjson::dom::object raw_object;
  if (auto const raw = detail::access::unwrap<simdjson::dom::element>(*this).get(raw_object); raw) {
    return std::unexpected(detail::to_error(raw, error_code::wrong_type));
  }
  return detail::access::wrap<object>(raw_object);
}

auto value::get_array() const -> std::expected<array, error> {
  simdjson::dom::array raw_array;
  if (auto const raw = detail::access::unwrap<simdjson::dom::element>(*this).get(raw_array); raw) {
    return std::unexpected(detail::to_error(raw, error_code::wrong_type));
  }
  return detail::access::wrap<array>(raw_array);
}

auto value::at_pointer(std::string_view pointer) const -> std::expected<value, error> {
  return detail::resolve_pointer(detail::access::unwrap<simdjson::dom::element>(*this), pointer);
}

auto value::at_key(std::string_view key) const -> std::expected<value, error> {
  return detail::resolve_key(detail::access::unwrap<simdjson::dom::element>(*this), key);
}

auto value::get_big_integer() const -> std::expected<std::string_view, error> {
  std::string_view digits;
  if (auto const raw =
          detail::access::unwrap<simdjson::dom::element>(*this).get_bigint().get(digits);
      raw) {
    return std::unexpected(detail::to_error(raw, error_code::wrong_type));
  }
  return digits;
}

// ---------------------------------------------------------------------------
// object
// ---------------------------------------------------------------------------

auto object::iterator::operator*() const -> member {
  auto const raw = detail::access::unwrap<simdjson::dom::object::iterator>(*this);
  return member{.key_ = raw.key(), .value_ = detail::access::wrap<value>(raw.value())};
}

auto object::iterator::operator++() -> iterator& {
  auto raw = detail::access::unwrap<simdjson::dom::object::iterator>(*this);
  ++raw;
  *this = detail::access::wrap<iterator>(raw);
  return *this;
}

auto object::iterator::operator==(iterator const& other) const -> bool {
  return detail::access::unwrap<simdjson::dom::object::iterator>(*this) ==
         detail::access::unwrap<simdjson::dom::object::iterator>(other);
}

auto object::size() const -> std::size_t {
  return detail::access::unwrap<simdjson::dom::object>(*this).size();
}

auto object::begin() const -> iterator {
  return detail::access::wrap<iterator>(detail::access::unwrap<simdjson::dom::object>(*this).begin());
}

auto object::end() const -> iterator {
  return detail::access::wrap<iterator>(detail::access::unwrap<simdjson::dom::object>(*this).end());
}

// ---------------------------------------------------------------------------
// array
// ---------------------------------------------------------------------------

auto array::iterator::operator*() const -> value {
  return detail::access::wrap<value>(*detail::access::unwrap<simdjson::dom::array::iterator>(*this));
}

auto array::iterator::operator++() -> iterator& {
  auto raw = detail::access::unwrap<simdjson::dom::array::iterator>(*this);
  ++raw;
  *this = detail::access::wrap<iterator>(raw);
  return *this;
}

auto array::iterator::operator==(iterator const& other) const -> bool {
  return detail::access::unwrap<simdjson::dom::array::iterator>(*this) ==
         detail::access::unwrap<simdjson::dom::array::iterator>(other);
}

auto array::size() const -> std::size_t {
  return detail::access::unwrap<simdjson::dom::array>(*this).size();
}

auto array::begin() const -> iterator {
  return detail::access::wrap<iterator>(detail::access::unwrap<simdjson::dom::array>(*this).begin());
}

auto array::end() const -> iterator {
  return detail::access::wrap<iterator>(detail::access::unwrap<simdjson::dom::array>(*this).end());
}

// ---------------------------------------------------------------------------
// document
// ---------------------------------------------------------------------------

document::document(std::unique_ptr<detail::document_impl> owned, detail::handle_storage root)
    : _owned{std::move(owned)}, _root{root} {
}
document::document(document&&) noexcept = default;
auto document::operator=(document&&) noexcept -> document& = default;
document::~document() = default;

auto document::parse(std::string_view text) -> std::expected<document, error> {
  return parse(text, parse_options{});
}

auto document::parse(std::string_view text, parse_options options)
    -> std::expected<document, error> {
  auto impl = std::make_unique<detail::document_impl>();
  impl->parser_.number_as_string(options.big_integers_);
  // A default-constructed string_view has a null data(); simdjson memcpys the
  // input unconditionally, so substitute a non-null empty buffer to keep the
  // (still failing) empty parse off the null-pointer path.
  char const* const data = text.data() != nullptr ? text.data() : "";
  if (auto const raw = impl->parser_.parse(data, text.size()).get(impl->root_); raw) {
    return std::unexpected(detail::to_error(raw, error_code::parse_failed));
  }
  return detail::access::make_document(std::move(impl));
}

auto document::root() const -> value {
  return detail::access::wrap<value>(detail::access::root_of(*this));
}

auto document::at_pointer(std::string_view pointer) const -> std::expected<value, error> {
  return detail::resolve_pointer(detail::access::root_of(*this), pointer);
}

auto document::at_key(std::string_view key) const -> std::expected<value, error> {
  return detail::resolve_key(detail::access::root_of(*this), key);
}

// ---------------------------------------------------------------------------
// parser
// ---------------------------------------------------------------------------

parser::parser() : _impl{std::make_unique<detail::parser_impl>()} {
}
parser::parser(parser&&) noexcept = default;
auto parser::operator=(parser&&) noexcept -> parser& = default;
parser::~parser() = default;

auto parser::parse(std::string_view text) -> std::expected<document, error> {
  return parse(text, parse_options{});
}

auto parser::parse(std::string_view text, parse_options options)
    -> std::expected<document, error> {
  _impl->parser_.number_as_string(options.big_integers_);
  // Same null-data guard as document::parse: simdjson memcpys the input
  // unconditionally, so an empty view needs a non-null buffer.
  char const* const data = text.data() != nullptr ? text.data() : "";
  simdjson::dom::element root;
  if (auto const raw = _impl->parser_.parse(data, text.size()).get(root); raw) {
    return std::unexpected(detail::to_error(raw, error_code::parse_failed));
  }
  // The document borrows this parser's tape; the next parse invalidates it.
  return detail::access::borrow_document(root);
}

// ---------------------------------------------------------------------------
// writer
// ---------------------------------------------------------------------------

namespace detail {
namespace {

auto append_escaped(std::string& buffer, std::string_view text) -> void {
  buffer.push_back('"');
  for (char const character : text) {
    switch (character) {
    case '"':
      buffer += "\\\"";
      break;
    case '\\':
      buffer += "\\\\";
      break;
    case '\b':
      buffer += "\\b";
      break;
    case '\f':
      buffer += "\\f";
      break;
    case '\n':
      buffer += "\\n";
      break;
    case '\r':
      buffer += "\\r";
      break;
    case '\t':
      buffer += "\\t";
      break;
    default:
      if (static_cast<unsigned char>(character) < 0x20U) {
        std::format_to(std::back_inserter(buffer), "\\u{:04x}",
                       static_cast<unsigned>(static_cast<unsigned char>(character)));
      } else {
        buffer.push_back(character);
      }
    }
  }
  buffer.push_back('"');
}

} // namespace
} // namespace detail

auto writer::ready_for_value() -> bool {
  if (_error) {
    return false;
  }
  if (_finished) {
    _error = error{error_code::malformed_document, "the writer already finished its document"};
    return false;
  }
  if (_stack.empty()) {
    if (_root_written) {
      _error = error{error_code::malformed_document, "a document holds exactly one root value"};
      return false;
    }
    _root_written = true;
    return true;
  }
  frame& innermost = _stack.back();
  if (innermost.object_ && !innermost.key_pending_) {
    _error = error{error_code::malformed_document, "an object member value requires a key first"};
    return false;
  }
  return true;
}

auto writer::separate() -> void {
  if (_stack.empty()) {
    return;
  }
  frame& innermost = _stack.back();
  if (innermost.object_) {
    innermost.key_pending_ = false;
  } else if (innermost.count_ != 0) {
    _buffer.push_back(',');
  }
  ++innermost.count_;
}

auto writer::begin_object() -> writer& {
  if (ready_for_value()) {
    separate();
    _buffer.push_back('{');
    _stack.push_back(frame{.object_ = true});
  }
  return *this;
}

auto writer::end_object() -> writer& {
  if (_error) {
    return *this;
  }
  if (_stack.empty() || !_stack.back().object_ || _stack.back().key_pending_) {
    _error = error{error_code::malformed_document, "end_object without a matching open object"};
    return *this;
  }
  _stack.pop_back();
  _buffer.push_back('}');
  return *this;
}

auto writer::begin_array() -> writer& {
  if (ready_for_value()) {
    separate();
    _buffer.push_back('[');
    _stack.push_back(frame{.object_ = false});
  }
  return *this;
}

auto writer::end_array() -> writer& {
  if (_error) {
    return *this;
  }
  if (_stack.empty() || _stack.back().object_) {
    _error = error{error_code::malformed_document, "end_array without a matching open array"};
    return *this;
  }
  _stack.pop_back();
  _buffer.push_back(']');
  return *this;
}

auto writer::key(std::string_view key) -> writer& {
  if (_error) {
    return *this;
  }
  if (_stack.empty() || !_stack.back().object_ || _stack.back().key_pending_) {
    _error = error{error_code::malformed_document, "a key belongs inside an object, before its value"};
    return *this;
  }
  if (_stack.back().count_ != 0) {
    _buffer.push_back(',');
  }
  detail::append_escaped(_buffer, key);
  _buffer.push_back(':');
  _stack.back().key_pending_ = true;
  return *this;
}

auto writer::value(std::string_view text) -> writer& {
  if (ready_for_value()) {
    separate();
    detail::append_escaped(_buffer, text);
  }
  return *this;
}

auto writer::value(char const* text) -> writer& {
  // A null pointer is caller misuse; every other misuse degrades to the
  // sticky error instead of crashing, so this one does too.
  if (text == nullptr) {
    if (!_error) {
      _error = error{error_code::malformed_document, "a null string pointer is not a value"};
    }
    return *this;
  }
  return value(std::string_view{text});
}

auto writer::value(bool flag) -> writer& {
  if (ready_for_value()) {
    separate();
    _buffer += flag ? "true" : "false";
  }
  return *this;
}

auto writer::value(std::int64_t number) -> writer& {
  if (ready_for_value()) {
    separate();
    std::format_to(std::back_inserter(_buffer), "{}", number);
  }
  return *this;
}

auto writer::value(std::uint64_t number) -> writer& {
  if (ready_for_value()) {
    separate();
    std::format_to(std::back_inserter(_buffer), "{}", number);
  }
  return *this;
}

auto writer::value(double number) -> writer& {
  if (!std::isfinite(number)) {
    if (!_error) {
      _error = error{error_code::non_finite_number, "JSON cannot represent NaN or infinity"};
    }
    return *this;
  }
  if (ready_for_value()) {
    separate();
    std::format_to(std::back_inserter(_buffer), "{}", number);
  }
  return *this;
}

auto writer::null() -> writer& {
  if (ready_for_value()) {
    separate();
    _buffer += "null";
  }
  return *this;
}

namespace detail {
namespace {

// Walk one parsed element and replay it through the writer's own public
// surface, so structure tracking, escaping, and the float policy are exactly
// the hand-written ones. The switch runs on the raw simdjson element (one
// unwrap at the subtree root, then simdjson's own handles throughout), so
// there is no facade re-read whose classification could drift mid-walk; the
// per-type gets after the switch cannot fail on a parsed tape. Recursion depth
// is bounded by the parser's own nesting limit.
auto emit_element(writer& destination, simdjson::dom::element element) -> void {
  switch (element.type()) {
  case simdjson::dom::element_type::OBJECT: {
    simdjson::dom::object object_value;
    (void)element.get(object_value);
    destination.begin_object();
    for (auto const member : object_value) {
      destination.key(member.key);
      emit_element(destination, member.value);
    }
    destination.end_object();
    break;
  }
  case simdjson::dom::element_type::ARRAY: {
    simdjson::dom::array array_value;
    (void)element.get(array_value);
    destination.begin_array();
    for (auto const entry : array_value) {
      emit_element(destination, entry);
    }
    destination.end_array();
    break;
  }
  case simdjson::dom::element_type::STRING: {
    std::string_view text;
    (void)element.get(text);
    destination.value(text);
    break;
  }
  case simdjson::dom::element_type::INT64: {
    std::int64_t number{};
    (void)element.get(number);
    destination.value(number);
    break;
  }
  case simdjson::dom::element_type::UINT64: {
    std::uint64_t number{};
    (void)element.get(number);
    destination.value(number);
    break;
  }
  case simdjson::dom::element_type::BIGINT: {
    std::string_view digits;
    (void)element.get_bigint().get(digits);
    destination.number(digits);
    break;
  }
  case simdjson::dom::element_type::DOUBLE: {
    double number{};
    (void)element.get(number);
    destination.value(number);
    break;
  }
  case simdjson::dom::element_type::BOOL: {
    bool flag{};
    (void)element.get(flag);
    destination.value(flag);
    break;
  }
  case simdjson::dom::element_type::NULL_VALUE:
    destination.null();
    break;
  }
}

} // namespace
} // namespace detail

auto writer::value(etc::json::value const& element) -> writer& {
  // A sticky error would silence every emitted piece anyway; skip the walk.
  if (_error) {
    return *this;
  }
  detail::emit_element(*this, detail::access::unwrap<simdjson::dom::element>(element));
  return *this;
}

auto minify(etc::json::value const& element) -> std::expected<std::string, error> {
  writer destination;
  destination.value(element);
  return destination.finish();
}

auto writer::number(std::string_view digits) -> writer& {
  // JSON integer grammar: optional '-', then "0" or a non-zero-led digit run.
  auto const magnitude = digits.starts_with('-') ? digits.substr(1) : digits;
  bool const well_formed =
      !magnitude.empty() && (magnitude == "0" || magnitude.front() != '0') &&
      std::ranges::all_of(magnitude, [](char digit) { return digit >= '0' && digit <= '9'; });
  if (!well_formed) {
    if (!_error) {
      _error = error{error_code::malformed_document,
                     std::format("\"{}\" is not a JSON integer", digits)};
    }
    return *this;
  }
  if (ready_for_value()) {
    separate();
    _buffer.append(digits);
  }
  return *this;
}

namespace detail {
namespace {

// Structural pre-check for a caller-asserted fragment: non-empty, and every
// bracket/brace balanced and correctly nested outside string literals.
//
// Deliberately NOT a parse — avoiding the round-trip is why raw_fragment
// exists. This catches the failure that would otherwise be silent (a truncated
// or mis-nested fragment producing invalid output that only breaks in the
// consumer) while staying a single linear scan with no allocation beyond the
// nesting stack.
[[nodiscard]] auto fragment_is_structural(std::string_view json) -> bool {
  std::vector<char> open;
  bool in_string = false;
  bool escaped = false;
  bool has_content = false;

  for (char const character : json) {
    if (in_string) {
      if (escaped) {
        escaped = false;
      } else if (character == '\\') {
        escaped = true;
      } else if (character == '"') {
        in_string = false;
      }
      continue;
    }
    switch (character) {
    case '"':
      in_string = true;
      has_content = true;
      break;
    case '{':
    case '[':
      open.push_back(character);
      has_content = true;
      break;
    case '}':
      if (open.empty() || open.back() != '{') {
        return false;
      }
      open.pop_back();
      break;
    case ']':
      if (open.empty() || open.back() != '[') {
        return false;
      }
      open.pop_back();
      break;
    case ' ':
    case '\t':
    case '\n':
    case '\r':
      break;
    default:
      // A bare scalar (number, true/false/null) is a legitimate fragment.
      has_content = true;
      break;
    }
  }
  // An unterminated string, an unclosed container, or nothing but whitespace
  // would each emit output that cannot be parsed back.
  return !in_string && open.empty() && has_content;
}

} // namespace
} // namespace detail

auto writer::raw_fragment(std::string_view json) -> writer& {
  if (!detail::fragment_is_structural(json)) {
    if (!_error) {
      // The fragment is not embedded in the message: it is caller-supplied and
      // may be arbitrarily large.
      _error = error{error_code::malformed_document,
                     "the spliced fragment is not structurally well-formed JSON"};
    }
    return *this;
  }
  if (ready_for_value()) {
    separate();
    _buffer.append(json);
  }
  return *this;
}

auto writer::finish() -> std::expected<std::string, error> {
  if (_error) {
    return std::unexpected(*_error);
  }
  if (_finished) {
    return std::unexpected(
        error{error_code::malformed_document, "the writer already finished its document"});
  }
  if (!_stack.empty()) {
    return std::unexpected(
        error{error_code::malformed_document, "finish with a container still open"});
  }
  if (!_root_written) {
    return std::unexpected(error{error_code::malformed_document, "finish with no root value"});
  }
  _finished = true;
  return std::move(_buffer);
}

} // namespace etc::json
