# etc.json

JSON facade over [simdjson](https://github.com/simdjson/simdjson)'s dom API,
plus a strict text writer. The simdjson header never appears in a module
interface, and there is no heap allocation per element — only `document`
(parser + tape) and the writer's buffer own memory.

## Import

```cpp
import etc.json;
```

CMake target: `etc::json`. Links `etc::error` (`PUBLIC`, errors are
`etc::basic_error`) and simdjson (`PRIVATE`).

## Reading

```cpp
import etc.json;
import std;

auto document = etc::json::document::parse(R"({
  "daemon": {"port": 48100, "replay": false},
  "tags": ["a", "b"]
})");
if (!document) { /* document.error().code() == error_code::parse_failed */ }

// RFC 6901 pointers from the document or any value:
auto port = document->at_pointer("/daemon/port");     // expected<value, error>
std::int64_t p = port->get<std::int64_t>().value();   // typed access

// Type inspection and iteration:
auto root = document->root().get_object().value();
for (auto const [key, element] : root) {
  switch (element.type()) {
  case etc::json::value_type::object: /* recurse */ break;
  case etc::json::value_type::string: use(element.get<std::string_view>().value()); break;
  default: break;
  }
}

auto tags = document->at_pointer("/tags")->get_array().value();
for (auto const element : tags) { /* element.get<...>() */ }
```

`get<T>` supports `bool`, `std::int64_t`, `std::uint64_t`, `double`,
`std::string_view` (borrowed), and `std::string` (owned copy). A `double`
read also accepts integer-classified values.

### Looking up by key

`at_key` is the direct counterpart to `at_pointer`, and the right choice when
the key is a runtime value:

```cpp
auto port = document->at_key("daemon");        // no "/" + key to build
auto odd  = document->at_key("a/b");           // literal key, no RFC 6901 escaping
```

Two reasons to prefer it over composing a pointer. It allocates nothing —
`at_pointer` needs a pointer *string*, so a runtime key means building
`"/" + key` on what is often the hottest path in a service. And it is
literal — a JSON pointer treats `/` as a separator and `~` as an escape
introducer, so `at_pointer("/a/b")` does **not** find the key `a/b`; it looks
for `b` inside `a`, silently. `at_key` takes the key exactly as given.

### Reusing a parser

`document::parse` builds a fresh parser per call, so each document allocates a
new tape. For a loop that parses many documents — one per streaming event —
reuse one parser instead:

```cpp
etc::json::parser parser;
for (auto const event : events) {
  auto document = parser.parse(event);          // reuses the tape
  if (!document) { continue; }
  auto id = document->at_key("id")->get<std::int64_t>().value();
  auto text = document->at_key("delta")->get<std::string>().value();  // copied out
}
```

> **Lifetime.** A document from a `parser` **borrows that parser's tape** — that
> is what makes the reuse possible. It is invalidated by the parser's next
> `parse` and by the parser's destruction, so only one document per parser is
> usable at a time, and anything that must outlive the next parse has to be
> copied (`get<std::string>`, not `get<std::string_view>`). `document::parse`
> is unchanged and remains the safe default: it owns its tape outright, with no
> relationship to any other document. Mix the two freely; reach for `parser`
> only where the per-document allocation has been measured to matter.

### Big integers

The strict default fails the parse on integers beyond 64-bit range. Opt in to
accept them as raw digit strings, and re-emit them with the writer's raw
integer token:

```cpp
auto document = etc::json::document::parse(text, etc::json::parse_options{.big_integers_ = true});
auto huge = document->at_pointer("/huge");        // type() == value_type::big_integer
std::string_view digits = huge->get_big_integer().value();

etc::json::writer writer;
writer.begin_object().key("huge").number(digits).end_object();  // round-trips
```

(Upstream quirk in simdjson 4.6.4, documented on `parse_options`: a positive
overflow of exactly 20 digits still fails; 21+ digit positives and 20+ digit
negatives classify correctly.)

## Writing

```cpp
etc::json::writer writer;
writer.begin_object()
    .key("name").value("demo")
    .key("items").begin_array().value(1).value("two").null().end_array()
    .end_object();
auto text = writer.finish();  // expected<std::string, error>
// {"name":"demo","items":[1,"two",null]}
```

Commas and colons are automatic. Strings are escaped per RFC 8259 (quote,
backslash, C0 controls; UTF-8 passes through). Two decisions that always bite
later are fixed here: **non-finite doubles are rejected**
(`error_code::non_finite_number` — JSON has no representation and emitting
`null` would silently change data), and **misuse is a sticky error** (key
outside an object, member value without a key, unbalanced begin/end, more
than one root → `error_code::malformed_document` at `finish()`), so a build
chain needs exactly one check.

Integers of any width write without a cast — `size_t`, `uint32_t`, `int16_t`
and friends all select the right path by signedness, and `bool` still renders
as `true`/`false` rather than `1`/`0`.

### Splicing serialized JSON

`raw_fragment` splices an already-serialized document in as one value, for
composing a response out of sub-documents that are already text (a cached
payload, a stored column, a nested result another function rendered):

```cpp
writer.begin_object()
    .key("meta").value("v1")
    .key("payload").raw_fragment(cached_json)   // appended verbatim
    .end_object();
```

The fragment is **caller-asserted, not parsed** — avoiding the round-trip is
the whole point. The writer does apply a cheap structural check (non-empty,
brackets and braces balanced and correctly nested outside string literals, so
`{"a":"}"}` passes) and records the sticky `malformed_document` error on
failure, so a truncated fragment fails at `finish()` instead of emitting
invalid JSON. Everything else inside the fragment — escaping, number syntax,
colons between keys and values — remains yours to get right. When the source is
a parsed `value`, pair it with `minify` and there is nothing to assert.

### Re-emitting parsed values

`writer::value` also accepts a parsed `json::value` — any type, containers
recursively — and composes with `key()`/`begin_*` like every other overload,
so a validated subtree embeds mid-document. `minify` is the one-call form
(fresh writer, `value()`, `finish()`):

```cpp
auto doc     = etc::json::document::parse(reply_text);
auto result  = doc->at_pointer("/result");            // validate, then re-emit

etc::json::writer writer;
writer.begin_object()
    .key("agent").value("worker-1")
    .key("result").value(*result)                     // embedded subtree
    .end_object();

auto compact = etc::json::minify(doc->root());        // expected<std::string, error>
```

Structure, strings, and integers (big integers included, via the digit path)
re-emit byte-identically; floating-point members re-emit through the writer's
shortest-round-trip policy — the value is identical, the spelling may not be
(`1e2` → `100`). A sticky writer error suppresses the walk like any other
value call.

## Key surface

| Name | Description |
|------|-------------|
| `document` | Owns its tape (or borrows a `parser`'s); move-only. `parse`, `root`, `at_pointer`, `at_key`. |
| `parser` | Reusable parser that keeps its buffers across documents; returns borrowing documents. |
| `value` | Trivially copyable handle. `type`, `get<T>`, `get_object`, `get_array`, `at_pointer`, `at_key`. |
| `object` / `array` | Iterable facades; `size`, `begin`, `end`. Object iteration yields `member{key_, value_}`. |
| `writer` | Append-only builder; `begin_/end_object`, `begin_/end_array`, `key`, `value(...)` (any integer width, scalars, and parsed `json::value` subtrees), `number(digits)`, `raw_fragment(json)`, `null`, `finish` (one-shot). |
| `minify(value)` | Render a parsed value (root or subtree) as minified text in one call. |
| `parse_options` | Parse switches: `big_integers_` opt-in. |
| `error_code` | `parse_failed, not_found, wrong_type, non_finite_number, malformed_document`. |
| `value_type` | `object, array, string, signed_integer, unsigned_integer, big_integer, floating, boolean, null`. |

Errors preserve simdjson's own diagnostic text in `message()`.

## Notes

- **Lifetime:** every `value`, container, iterator, and borrowed
  `std::string_view` is valid only for the owning `document`'s lifetime.
  Parsing copies the input text, so the caller's buffer may go away.
- **Why dom only:** dom parses into an owned tape whose handles are small
  trivially copyable values — exactly what a facade can hold. ondemand's
  values are cursors over a forward-only iteration whose validity depends on
  access order; hiding them behind value semantics would turn loud misuse
  into silent tape corruption, so it is deliberately not wrapped.
- **Opaque handles:** facade types embed simdjson handles in fixed 16-byte
  storage; the implementation unit `static_assert`s size, alignment, and
  trivial copy/destroy for every wrapped handle, so a simdjson upgrade that
  grows a handle fails the build at the contract rather than corrupting
  memory.

## Files

- `json.cppm` — module interface.
- `json.cpp` — implementation unit; the only file that includes `<simdjson.h>`.
