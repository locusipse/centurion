/// @file
/// @brief The `clock` capability.
module centurion.process.clock;

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.store;
import centurion.capability;
import centurion.process.grants;

namespace centurion::process::clock {
namespace {

namespace async = engine::async;
namespace cap   = engine::capability;
namespace json  = engine::json;

/// The clock takes no limits: a grant of it is `{}`.
struct no_limits {};

struct clock_reading {
  static constexpr auto admission_policy = capability::admission::open(
      "the clock only reads the time: it changes nothing, reads no file and is not secret, so there is nothing to protect");
  using limits = no_limits;

  static auto parse_limits(json::value limits) -> std::expected<no_limits, std::string> {
    return grants::validate_clock_limits(limits).transform([] { return no_limits{}; });
  }

  static auto check_grant(std::string_view limits_json) -> std::expected<void, std::string> {
    return grants::check_grants(std::array{engine::store::capability_grant{.capability_  = std::string{grants::clock_name},
                                                                           .limits_json_ = std::string{limits_json}}});
  }

  cap::capability_descriptor _descriptor{.name_                = std::string{grants::clock_name},
                                         .version_             = 1,
                                         .input_schema_digest_ = engine::crypto::sha256_hex("clock:v1:input {}"),
                                         .output_schema_digest_ =
                                             engine::crypto::sha256_hex("clock:v1:output wall_ms,monotonic_ms"),
                                         .limits_schema_digest_ = engine::crypto::sha256_hex("clock:v1:limits {}"),
                                         .default_              = cap::call_default::run_again,
                                         .implementation_       = "real"};

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& {
    return _descriptor;
  }

  auto run(cap::capability_context /*context*/, json::value input, no_limits const& /*granted*/)
      -> async::task<cap::call_outcome> {
    auto const object = input.get_object();
    if (!object || object->size() != 0) {
      co_return capability::refuse("invalid_input", "the input of clock must be {}");
    }
    auto const wall = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch());
    auto const monotonic =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch());
    auto text = json::writer{}
                    .begin_object()
                    .key("wall_ms")
                    .value(static_cast<std::int64_t>(wall.count()))
                    .key("monotonic_ms")
                    .value(static_cast<std::int64_t>(monotonic.count()))
                    .end_object()
                    .finish();
    if (!text) {
      co_return capability::refuse("clock_error", "could not write the reading");
    }
    auto value    = json::document::parse(*text);
    auto recorded = json::document::parse(*text);
    if (!value || !recorded) {
      co_return capability::refuse("clock_error", "could not write the reading");
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
  }
};

} // namespace

auto make_capability() -> std::shared_ptr<capability::declared_capability> {
  return capability::make<clock_reading>();
}

} // namespace centurion::process::clock
