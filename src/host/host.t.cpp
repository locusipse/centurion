// Centurion's composition runs a Lua workflow through an activity registered on its registry: the registry
// `make_extensions` builds accepts an activity, the runtime opened with `runtime_options` serves it, and a bundle
// that calls it completes with its result (ADR-0058's exit criterion).
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.host;

namespace {

namespace engine = centurion::engine;

constexpr std::string_view echo_activity = "test.echo@1";
constexpr std::string_view echo_schema   = R"({"type":"object","required":["text"],"properties":{"text":{"type":"string"}}})";

// A stand-in for a Centurion activity: returns its input's `text`.
class echo_handler final : public engine::extension::activity_handler {
public:
  auto execute(engine::async::task_scope& /*owned_work*/, engine::activity::activity_context context)
      -> engine::async::task<engine::activity::execution_result> override {
    auto const input = engine::json::document::parse(context.claim_.activity_.input_json_);
    auto       text  = std::string{};
    if (input) {
      if (auto found = input->at_key("text").and_then([](engine::json::value value) { return value.get<std::string>(); })) {
        text = std::move(*found);
      }
    }
    auto reply = engine::json::writer{}.begin_object().key("text").value(text).end_object().finish();
    co_return engine::activity::execution_result{.status_        = engine::activity::execution_status::succeeded,
                                                 .result_json_   = reply ? std::optional{std::move(*reply)} : std::nullopt,
                                                 .error_class_   = {},
                                                 .error_message_ = {},
                                                 .error_json_    = std::nullopt,
                                                 .retry_after_   = std::nullopt};
  }
};

// Registers and authorizes `test.echo@1` on @p registry.
auto add_echo(engine::extension::registry& registry, engine::async::executor& on) -> void {
  auto const descriptor = engine::extension::activity_descriptor{.namespace_            = "test",
                                                                 .name_                 = "echo",
                                                                 .contract_version_     = 1,
                                                                 .input_schema_digest_  = engine::crypto::sha256_hex(echo_schema),
                                                                 .result_schema_digest_ = engine::crypto::sha256_hex(echo_schema),
                                                                 .result_nullable_      = false,
                                                                 .effect_               = engine::store::activity_effect::pure,
                                                                 .required_capabilities_   = {},
                                                                 .max_concurrent_attempts_ = 1};
  REQUIRE(registry.register_extension(descriptor, [] { return std::make_unique<echo_handler>(); }, on).has_value());
  REQUIRE(registry.authorize(descriptor.qualified_name(), {}).has_value());
  REQUIRE(descriptor.qualified_name() == echo_activity);
}

} // namespace

TEST_CASE("a Lua workflow calls an activity on Centurion's registry and completes with its result", "[host]") {
  auto executor   = engine::async::thread_executor{};
  auto extensions = centurion::host::make_extensions(executor);
  REQUIRE(extensions.has_value());
  add_echo(**extensions, executor);

  auto host = engine::runtime::runtime::open(centurion::host::runtime_options(":memory:", *extensions));
  REQUIRE(host.has_value());
  REQUIRE(host->recover().has_value());
  REQUIRE(
      engine::runtime::install_bundles(
          host->bundles(), CENTURION_HOST_TEST_BUNDLES, [&host] { return host->new_identifier(); }, engine::runtime::utc_now())
          .has_value());

  auto run = engine::runtime::start_bundle_run(*host, engine::runtime::bundle_start{.name_        = "echo",
                                                                                    .input_json_  = R"({"text":"hello"})",
                                                                                    .principal_   = "local",
                                                                                    .request_key_ = host->new_identifier()});
  REQUIRE(run.has_value());
  auto const waited = host->run_until_settled(run->id_, std::chrono::seconds{30});
  REQUIRE(waited.has_value());
  REQUIRE(waited->outcome_ == engine::scheduler::wait_outcome::settled);
  REQUIRE(waited->run_.has_value());
  CHECK(waited->run_->status_ == engine::store::run_status::completed);
  CHECK(waited->run_->result_json_ == R"({"echoed":"hello"})");
}

TEST_CASE("the runtime options carry the database, the registry and Centurion's worker identity", "[host]") {
  auto executor   = engine::async::thread_executor{};
  auto extensions = centurion::host::make_extensions(executor);
  REQUIRE(extensions.has_value());
  auto const options = centurion::host::runtime_options("centurion.db", *extensions);
  CHECK(options.database_.path_ == "centurion.db");
  CHECK(options.extensions_ == *extensions);
  CHECK(options.worker_id_ == centurion::host::worker_id);
}

TEST_CASE("the regular Centurion runtime denies the reserved session grant", "[host]") {
  auto const options  = centurion::host::runtime_options(":memory:", nullptr);
  auto const reserved = std::array{engine::store::capability_grant{.capability_ = "session.run", .limits_json_ = "{}"}};
  auto const ordinary = std::array{engine::store::capability_grant{.capability_ = "test.echo", .limits_json_ = "{}"}};
  REQUIRE(options.grant_policy_);
  CHECK_FALSE(options.grant_policy_("local", reserved).has_value());
  CHECK(options.grant_policy_("local", ordinary).has_value());
}
