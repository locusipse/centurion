/// @file
/// @brief The `clock` capability.
module centurion.process.clock;

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.process.grants;

namespace centurion::process::clock {
namespace {

namespace async = engine::async;
namespace cap   = engine::capability;
namespace json  = engine::json;

auto fail(std::string code, std::string message) -> cap::call_outcome {
  return std::unexpected(cap::capability_failure{.code_ = std::move(code), .message_ = std::move(message), .retryable_ = false});
}

class clock_capability final : public cap::capability {
  cap::capability_descriptor _descriptor{.name_                = std::string{grants::clock_name},
                                         .version_             = 1,
                                         .input_schema_digest_ = engine::crypto::sha256_hex("clock:v1:input {}"),
                                         .output_schema_digest_ =
                                             engine::crypto::sha256_hex("clock:v1:output wall_ms,monotonic_ms"),
                                         .limits_schema_digest_ = engine::crypto::sha256_hex("clock:v1:limits {}"),
                                         .default_              = cap::call_default::run_again,
                                         .implementation_       = "real"};

public:
  auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }

  auto call(cap::capability_context /*context*/, json::value input, json::value limits)
      -> async::task<cap::call_outcome> override {
    if (auto const checked = grants::validate_clock_limits(limits); !checked) {
      co_return fail("invalid_grant", checked.error());
    }
    auto const object = input.get_object();
    if (!object || object->size() != 0) {
      co_return fail("invalid_input", "the input of clock must be {}");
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
      co_return fail("clock_error", "could not write the reading");
    }
    auto value    = json::document::parse(*text);
    auto recorded = json::document::parse(*text);
    if (!value || !recorded) {
      co_return fail("clock_error", "could not write the reading");
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
  }
};

} // namespace

auto make_capability() -> std::shared_ptr<engine::capability::capability> {
  return std::make_shared<clock_capability>();
}

} // namespace centurion::process::clock
