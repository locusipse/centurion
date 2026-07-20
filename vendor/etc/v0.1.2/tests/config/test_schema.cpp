#include <catch2/catch_test_macros.hpp>

import etc.config;
import std;

namespace cfg = etc::config;

namespace {

// A representative schema exercising every value kind and a validator.
constexpr auto test_schema = cfg::schema{
    cfg::entry{.key_         = "daemon.port",
               .default_     = cfg::value{std::int64_t{47932}},
               .description_ = "Loopback TCP port.",
               .validator_   = [](const cfg::value& candidate) -> bool {
                 const auto port = std::get<std::int64_t>(candidate);
                 return port > 0 && port <= 65535;
               }},
    cfg::entry{.key_ = "daemon.log_level", .default_ = cfg::value{std::string_view{"info"}}, .description_ = "Log threshold."},
    cfg::entry{.key_ = "daemon.replay", .default_ = cfg::value{true}, .description_ = "Replay durable history on start."},
    cfg::entry{.key_ = "model.temperature", .default_ = cfg::value{0.7}, .description_ = "Sampling temperature."},
};

// The schema itself is a compile-time constant with compile-time-checked invariants.
static_assert(test_schema.is_valid());
static_assert(test_schema.size() == 4);
static_assert(test_schema.index_of("daemon.port") == 0);
static_assert(test_schema.index_of("model.temperature") == 3);
static_assert(!test_schema.index_of("daemon.absent").has_value());
static_assert(test_schema.find("daemon.replay") != nullptr);
static_assert(test_schema.find("daemon.absent") == nullptr);

// kind_of maps each variant alternative to its discriminator.
static_assert(cfg::kind_of(cfg::value{true}) == cfg::value_kind::boolean);
static_assert(cfg::kind_of(cfg::value{std::int64_t{1}}) == cfg::value_kind::integer);
static_assert(cfg::kind_of(cfg::value{1.0}) == cfg::value_kind::floating);
static_assert(cfg::kind_of(cfg::value{std::string_view{"s"}}) == cfg::value_kind::string);

// fixed_string is constructible from a literal, sized without its NUL, and viewable.
constexpr cfg::fixed_string port_key{"daemon.port"};
static_assert(port_key.size() == 11);
static_assert(port_key.view() == "daemon.port");
static_assert(cfg::fixed_string{"a"} == cfg::fixed_string{"a"});
static_assert(cfg::fixed_string{"a"} != cfg::fixed_string{"b"});

// fixed_string works as a non-type template parameter — the property the typed
// accessor get<"key">() will rely on.
template <cfg::fixed_string key>
constexpr auto lookup() -> std::optional<std::size_t> {
  return test_schema.index_of(key.view());
}

static_assert(lookup<"daemon.port">() == 0);
static_assert(!lookup<"daemon.absent">().has_value());

// schema_type is NOT satisfied by non-schema types.
static_assert(!cfg::schema_type<int>);
static_assert(!cfg::schema_type<double>);
static_assert(!cfg::schema_type<std::string>);
static_assert(cfg::schema_type<decltype(test_schema)>);

} // namespace

TEST_CASE("schema find returns the entry for a present key and nullptr otherwise", "[config][schema]") {
  const auto* found = test_schema.find("daemon.log_level");
  REQUIRE(found != nullptr);
  CHECK(found->key_ == "daemon.log_level");
  CHECK(cfg::kind_of(found->default_) == cfg::value_kind::string);
  CHECK(std::get<std::string_view>(found->default_) == "info");

  CHECK(test_schema.find("no.such.key") == nullptr);
}

TEST_CASE("schema iterates entries in declaration order", "[config][schema]") {
  std::vector<std::string_view> keys;
  for (const auto& entry : test_schema) {
    keys.push_back(entry.key_);
  }
  const std::vector<std::string_view> expected{"daemon.port", "daemon.log_level", "daemon.replay", "model.temperature"};
  CHECK(keys == expected);
}

TEST_CASE("is_valid rejects duplicate keys", "[config][schema]") {
  const auto duplicated = cfg::schema{
      cfg::entry{.key_ = "daemon.port", .default_ = cfg::value{std::int64_t{1}}},
      cfg::entry{.key_ = "daemon.port", .default_ = cfg::value{std::int64_t{2}}},
  };
  CHECK_FALSE(duplicated.is_valid());
}

TEST_CASE("is_valid rejects malformed keys", "[config][schema]") {
  const auto uppercase   = cfg::schema{cfg::entry{.key_ = "Daemon.Port", .default_ = cfg::value{true}}};
  const auto empty       = cfg::schema{cfg::entry{.key_ = "", .default_ = cfg::value{true}}};
  const auto leading_dot = cfg::schema{cfg::entry{.key_ = ".daemon", .default_ = cfg::value{true}}};
  const auto trailing    = cfg::schema{cfg::entry{.key_ = "daemon.", .default_ = cfg::value{true}}};
  const auto doubled     = cfg::schema{cfg::entry{.key_ = "daemon..port", .default_ = cfg::value{true}}};
  const auto space       = cfg::schema{cfg::entry{.key_ = "daemon port", .default_ = cfg::value{true}}};

  CHECK_FALSE(uppercase.is_valid());
  CHECK_FALSE(empty.is_valid());
  CHECK_FALSE(leading_dot.is_valid());
  CHECK_FALSE(trailing.is_valid());
  CHECK_FALSE(doubled.is_valid());
  CHECK_FALSE(space.is_valid());
}

TEST_CASE("is_valid rejects a default that fails its own validator", "[config][schema]") {
  const auto rejecting = cfg::schema{
      cfg::entry{.key_       = "daemon.port",
                 .default_   = cfg::value{std::int64_t{0}},
                 .validator_ = [](const cfg::value& candidate) -> bool { return std::get<std::int64_t>(candidate) > 0; }},
  };
  CHECK_FALSE(rejecting.is_valid());
}

// ---------------------------------------------------------------------------
// item 23: trivial coverage — view::size, kind_of(runtime_value), schema_type
// ---------------------------------------------------------------------------

TEST_CASE("view size reports the schema entry count", "[config][schema]") {
  using test_view = cfg::view<test_schema>;
  // view::size() is a static constexpr member; it must equal the schema size.
  CHECK(test_view::size() == 4);
  static_assert(test_view::size() == 4);
}

TEST_CASE("kind_of works on runtime_value for all four kinds", "[config][schema]") {
  // runtime_value = variant<bool, int64_t, double, string>
  // index: 0=bool=boolean, 1=int64=integer, 2=double=floating, 3=string=string
  const cfg::runtime_value bool_rv{true};
  CHECK(cfg::kind_of(bool_rv) == cfg::value_kind::boolean);

  const cfg::runtime_value int_rv{std::int64_t{42}};
  CHECK(cfg::kind_of(int_rv) == cfg::value_kind::integer);

  const cfg::runtime_value dbl_rv{3.14};
  CHECK(cfg::kind_of(dbl_rv) == cfg::value_kind::floating);

  const cfg::runtime_value str_rv{std::string{"hello"}};
  CHECK(cfg::kind_of(str_rv) == cfg::value_kind::string);
}
