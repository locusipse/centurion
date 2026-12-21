// The base of the capabilities: admission as a required declaration, the check of a grant's limits, refusals, the lazily
// started pool and the registration of start-time grant checks.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.capability;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;

namespace {

namespace base  = centurion::capability;
namespace async = centurion::engine::async;
namespace cap   = centurion::engine::capability;
namespace json  = centurion::engine::json;
namespace st    = centurion::engine::store;

struct counted_limits {
  std::uint64_t count_{};
};

auto parse_count(std::string_view text) -> std::expected<counted_limits, std::string> {
  auto const document = json::document::parse(text);
  if (!document) {
    return std::unexpected("count is required");
  }
  auto const count = document->root().at_key("count").and_then([](json::value v) { return v.get<std::uint64_t>(); });
  if (!count) {
    return std::unexpected("count is required");
  }
  return counted_limits{.count_ = *count};
}

auto descriptor_named(std::string name) -> cap::capability_descriptor {
  return {.name_                 = std::move(name),
          .version_              = 1,
          .input_schema_digest_  = "in",
          .output_schema_digest_ = "out",
          .limits_schema_digest_ = "limits",
          .default_              = cap::call_default::run_again,
          .implementation_       = "test"};
}

auto answer(std::string_view text) -> cap::call_outcome {
  auto value    = json::document::parse(text);
  auto recorded = json::document::parse(text);
  REQUIRE(value.has_value());
  REQUIRE(recorded.has_value());
  return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
}

/// Installed bundles only, with a pool, reading its limits from text.
struct gated {
  static constexpr auto admission_policy = base::admission::installed_bundles_only("gated_refused", "only an installed bundle");
  static constexpr auto pool             = base::pool_size{2, 4};
  using limits                           = counted_limits;
  static auto parse_limits(std::string_view text) -> std::expected<limits, std::string> {
    return parse_count(text);
  }
  cap::capability_descriptor _descriptor{descriptor_named("test.gated")};
  [[nodiscard]] auto         descriptor() const -> cap::capability_descriptor const& {
    return _descriptor;
  }
  int  calls_{};
  auto run(cap::capability_context /*context*/, json::value /*input*/, limits const& granted, base::lazy_pool& /*pool*/)
      -> async::task<cap::call_outcome> {
    ++calls_;
    co_return answer(std::format(R"({{"count":{}}})", granted.count_));
  }
};

/// Open, reading its limits from the grant's value, with the parser's text as the refusal of a bad grant.
struct welcoming {
  static constexpr auto admission_policy = base::admission::open("a test capability that anyone may call");
  using limits                           = counted_limits;
  static auto parse_limits(json::value value) -> std::expected<limits, std::string> {
    if (!value.get_object() || value.get_object()->size() != 0) {
      return std::unexpected("the limits must be {}");
    }
    return counted_limits{};
  }
  cap::capability_descriptor _descriptor{descriptor_named("test.welcoming")};
  [[nodiscard]] auto         descriptor() const -> cap::capability_descriptor const& {
    return _descriptor;
  }
  auto run(cap::capability_context /*context*/, json::value /*input*/, limits const& /*granted*/)
      -> async::task<cap::call_outcome> {
    co_return answer("{}");
  }
};

/// A definition that checks something before admission, names its own refusal of a bad grant and its own start-time check.
struct particular {
  static constexpr auto admission_policy  = base::admission::installed_bundles_only("particular_refused", "not yours");
  static constexpr auto bad_grant_message = std::string_view{"the grant takes no limits"};
  using limits                            = counted_limits;
  static auto parse_limits(std::string_view text) -> std::expected<limits, std::string> {
    return parse_count(text);
  }
  static auto check_grant(std::string_view limits_json) -> std::expected<void, std::string> {
    return limits_json == "{}" ? std::expected<void, std::string>{} : std::unexpected("particular: only {}");
  }
  static auto before_admission(cap::capability_context const& context) -> std::optional<cap::capability_failure> {
    if (context.cancellation_.stop_requested()) {
      return base::failure("cancelled", "stopped first");
    }
    return std::nullopt;
  }
  cap::capability_descriptor _descriptor{descriptor_named("test.particular")};
  [[nodiscard]] auto         descriptor() const -> cap::capability_descriptor const& {
    return _descriptor;
  }
  auto run(cap::capability_context /*context*/, json::value /*input*/, limits const& /*granted*/)
      -> async::task<cap::call_outcome> {
    co_return answer("{}");
  }
};

/// Installed bundles only, with its own code for a bad grant, so that a bad grant is not an admission refusal.
struct own_code {
  static constexpr auto admission_policy = base::admission::installed_bundles_only("own_code_refused", "not yours");
  static constexpr auto bad_grant_code   = std::string_view{"invalid_grant"};
  using limits                           = counted_limits;
  static auto parse_limits(std::string_view text) -> std::expected<limits, std::string> {
    return parse_count(text);
  }
  cap::capability_descriptor _descriptor{descriptor_named("test.own_code")};
  [[nodiscard]] auto         descriptor() const -> cap::capability_descriptor const& {
    return _descriptor;
  }
  auto run(cap::capability_context /*context*/, json::value /*input*/, limits const& /*granted*/)
      -> async::task<cap::call_outcome> {
    co_return answer("{}");
  }
};

/// A definition that says nothing about who may call it.
struct silent {
  using limits = counted_limits;
  static auto parse_limits(std::string_view text) -> std::expected<limits, std::string> {
    return parse_count(text);
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& {
    static auto const each = descriptor_named("test.silent");
    return each;
  }
  auto run(cap::capability_context /*context*/, json::value /*input*/, limits const& /*granted*/)
      -> async::task<cap::call_outcome> {
    co_return answer("{}");
  }
};

/// A definition whose run needs its pool and declares none.
struct poolless_run {
  static constexpr auto admission_policy = base::admission::open("a test definition without a pool");
  using limits                           = counted_limits;
  static auto parse_limits(std::string_view text) -> std::expected<limits, std::string> {
    return parse_count(text);
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& {
    static auto const each = descriptor_named("test.poolless");
    return each;
  }
  auto run(cap::capability_context /*context*/, json::value /*input*/, limits const& /*granted*/, base::lazy_pool& /*pool*/)
      -> async::task<cap::call_outcome> {
    co_return answer("{}");
  }
};

static_assert(base::definition<gated>);
static_assert(base::definition<welcoming>);
static_assert(base::definition<particular>);
// A capability that says nothing about its admission does not compile as one.
static_assert(!base::definition<silent>);
// A run that takes a pool the definition does not declare is not a definition either.
static_assert(!base::definition<poolless_run>);

auto context_of(st::workflow_origin caller, st::workflow_origin granted) -> cap::capability_context {
  auto context                = cap::capability_context{};
  context.run_id_             = "run";
  context.root_run_id_        = "run";
  context.caller_.origin_     = caller;
  context.granted_by_.origin_ = granted;
  return context;
}

/// Calls @p capability once.
auto invoke(cap::capability& capability, cap::capability_context context, std::string_view limits = R"({"count":3})")
    -> cap::call_outcome {
  auto const input   = json::document::parse("{}");
  auto const granted = json::document::parse(limits);
  REQUIRE(input.has_value());
  REQUIRE(granted.has_value());
  auto executor = async::thread_executor{};
  auto scope    = async::task_scope{executor};
  auto result   = std::optional<cap::call_outcome>{};
  auto consume  = [&]() -> async::task<void> {
    result = co_await capability.call(std::move(context), input->root(), granted->root());
  };
  REQUIRE(scope.spawn(consume()));
  REQUIRE(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

constexpr auto file      = st::workflow_origin::file;
constexpr auto generated = st::workflow_origin::generated;

} // namespace

TEST_CASE("an installed-bundles-only capability admits a run only when its code and its grants are both an installed bundle's",
          "[capability][admission]") {
  auto const capability = base::make<gated>();
  REQUIRE(invoke(*capability, context_of(file, file)).has_value());
  for (auto const& [caller, granted] :
       {std::pair{generated, file}, std::pair{file, generated}, std::pair{generated, generated}}) {
    auto const refused = invoke(*capability, context_of(caller, granted));
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code_ == "gated_refused");
    CHECK(refused.error().message_ == "only an installed bundle");
    CHECK_FALSE(refused.error().retryable_);
  }
  CHECK(capability->get().calls_ == 1);
  CHECK_FALSE(capability->admission_policy().is_open());
  CHECK(capability->admission_policy().code() == "gated_refused");
}

TEST_CASE("an open capability admits every origin and records why", "[capability][admission]") {
  auto const capability = base::make<welcoming>();
  for (auto const origin : {file, generated, st::workflow_origin::builtin, st::workflow_origin::imported}) {
    CHECK(invoke(*capability, context_of(origin, origin), "{}").has_value());
  }
  CHECK(capability->admission_policy().is_open());
  CHECK(capability->admission_policy().reason() == "a test capability that anyone may call");
  CHECK(capability->admission_policy().code().empty());
}

TEST_CASE("admission is checked before the grant, and a bad grant is refused as the definition says", "[capability][limits]") {
  auto const gated_one = base::make<gated>();
  // A generated run with a bad grant is refused for admission first.
  CHECK(invoke(*gated_one, context_of(generated, generated), "{}").error().code_ == "gated_refused");
  // An installed run with a bad grant: the admission code and "the <name> grant is not valid".
  auto const bad = invoke(*gated_one, context_of(file, file), R"({"count":"three"})");
  REQUIRE_FALSE(bad.has_value());
  CHECK(bad.error().code_ == "gated_refused");
  CHECK(bad.error().message_ == "the test.gated grant is not valid");
  CHECK(gated_one->get().calls_ == 0);

  // An open capability has no admission code: the grant's refusal is `invalid_grant` with the parser's text.
  auto const open_one = base::make<welcoming>();
  auto const open_bad = invoke(*open_one, context_of(generated, generated), R"({"a":1})");
  REQUIRE_FALSE(open_bad.has_value());
  CHECK(open_bad.error().code_ == "invalid_grant");
  CHECK(open_bad.error().message_ == "the limits must be {}");

  // A definition's own message replaces the default.
  auto const own = invoke(*base::make<particular>(), context_of(file, file), R"({"count":"x"})");
  REQUIRE_FALSE(own.has_value());
  CHECK(own.error().code_ == "particular_refused");
  CHECK(own.error().message_ == "the grant takes no limits");

  // A definition's own code keeps admission and the grant apart: a generated run is still refused for admission, a bad
  // grant is the code the definition names, with the parser's text.
  auto const coded = base::make<own_code>();
  CHECK(invoke(*coded, context_of(generated, generated), "{}").error().code_ == "own_code_refused");
  auto const coded_bad = invoke(*coded, context_of(file, file), R"({"count":"x"})");
  REQUIRE_FALSE(coded_bad.has_value());
  CHECK(coded_bad.error().code_ == "invalid_grant");
  CHECK(coded_bad.error().message_ != "the test.own_code grant is not valid");
}

TEST_CASE("a refusal that comes before admission keeps its place", "[capability][admission]") {
  auto const capability = base::make<particular>();
  auto       stop       = std::stop_source{};
  stop.request_stop();
  auto context          = context_of(generated, generated);
  context.cancellation_ = stop.get_token();
  auto const stopped    = invoke(*capability, context);
  REQUIRE_FALSE(stopped.has_value());
  CHECK(stopped.error().code_ == "cancelled");
  CHECK(invoke(*capability, context_of(generated, generated)).error().code_ == "particular_refused");
}

TEST_CASE("the start-time check of a grant is the definition's, else its limits parser's", "[capability][grants]") {
  CHECK(base::make<gated>()->check_grant(R"({"count":1})").has_value());
  auto const refused = base::make<gated>()->check_grant("{}");
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error() == "test.gated limits refused: count is required");
  auto const value_form = base::make<welcoming>()->check_grant(R"({"a":1})");
  REQUIRE_FALSE(value_form.has_value());
  CHECK(value_form.error() == "test.welcoming limits refused: the limits must be {}");
  CHECK(base::make<welcoming>()->check_grant("not json").error() == "test.welcoming limits refused: the limits are not JSON");
  CHECK(base::make<particular>()->check_grant("{}").has_value());
  CHECK(base::make<particular>()->check_grant(R"({"count":1})").error() == "particular: only {}");
}

TEST_CASE("the pool is made on the first use, once", "[capability][pool]") {
  auto  pool  = base::lazy_pool{{.workers_ = 1, .capacity_ = 2}};
  auto* first = &pool.get();
  CHECK(first == &pool.get());
}

TEST_CASE("an adapted capability keeps its descriptor and the declared admission", "[capability][admission]") {
  auto const inner   = base::make<welcoming>();
  auto const adapted = base::declare(inner, base::admission::open("a double for a test"));
  CHECK(adapted->descriptor().name_ == "test.welcoming");
  CHECK(adapted->admission_policy().reason() == "a double for a test");
  CHECK(adapted->check_grant("{}").has_value());
  CHECK(invoke(*adapted, context_of(generated, generated), "{}").has_value());
  CHECK(base::as_declared(adapted) == adapted);
  CHECK(base::as_declared(nullptr) == nullptr);
}

TEST_CASE("installed groups check a start's grants in the order the groups stand in, then the grants' order",
          "[capability][grants]") {
  struct wrapper final : base::forwarding {
    explicit wrapper(std::shared_ptr<base::declared_capability> inner) : forwarding(std::move(inner)) {
    }
    auto call(cap::capability_context context, json::value input, json::value limits) -> async::task<cap::call_outcome> override {
      co_return co_await inner()->call(std::move(context), input, limits);
    }
  };

  auto options = centurion::engine::runtime::runtime_options{};
  base::install(options, {base::make<gated>()},
                {.order_ = base::check_order::after, .reserved_ = {{"test.reserved", "reserved here"}}});
  base::install(options, {base::make<welcoming>()}, {.order_ = base::check_order::after, .reserved_ = {}});
  base::install(options, {base::make<particular>()}, {.order_ = base::check_order::before, .reserved_ = {}});
  REQUIRE(options.capabilities_.size() == 3);
  REQUIRE(options.grant_policy_);

  auto const grant = [](std::string name, std::string limits) {
    return st::capability_grant{.capability_ = std::move(name), .limits_json_ = std::move(limits)};
  };
  auto const ask = [&](std::vector<st::capability_grant> const& grants) { return options.grant_policy_("local", grants); };

  CHECK(ask({}).has_value());
  CHECK(ask({grant("test.gated", R"({"count":1})"), grant("test.welcoming", "{}"), grant("test.particular", "{}")}).has_value());
  // The group installed `before` is checked first, whatever the order of the grants.
  CHECK(ask({grant("test.gated", "{}"), grant("test.particular", R"({"count":1})")}).error() == "particular: only {}");
  // Then the groups in the order they were installed, and in each the grants in the order listed.
  CHECK(ask({grant("test.welcoming", R"({"a":1})"), grant("test.gated", "{}")}).error() ==
        "test.gated limits refused: count is required");
  CHECK(ask({grant("test.welcoming", R"({"a":1})")}).error() == "test.welcoming limits refused: the limits must be {}");
  // A name no group knows is not refused, and a reserved one is refused whole.
  CHECK(ask({grant("other.capability", "{}")}).has_value());
  CHECK(ask({grant("test.reserved", "{}"), grant("test.gated", R"({"count":1})")}).error() == "reserved here");

  // A wrapper answers for what it wraps.
  auto const wrapped = std::make_shared<wrapper>(base::make<gated>());
  CHECK(wrapped->descriptor().name_ == "test.gated");
  CHECK(wrapped->admission_policy().code() == "gated_refused");
  CHECK(wrapped->check_grant("{}").error() == "test.gated limits refused: count is required");
  CHECK(invoke(*wrapped, context_of(generated, file)).error().code_ == "gated_refused");
}
