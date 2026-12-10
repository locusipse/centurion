// The one call that registers the process capabilities and the check activity: what it adds, what it keeps, and the
// digests that make a schema change a new activity version.
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.process.install;

namespace {

namespace cap  = centurion::engine::capability;
namespace ext  = centurion::engine::extension;
namespace json = centurion::engine::json;
namespace rt   = centurion::engine::runtime;
namespace st   = centurion::engine::store;

using grants_view = std::span<const st::capability_grant>;

/// A capability another feature already put in the options.
class other_capability final : public cap::capability {
  cap::capability_descriptor _descriptor{.name_                 = "other.thing",
                                         .version_              = 1,
                                         .input_schema_digest_  = "in",
                                         .output_schema_digest_ = "out",
                                         .limits_schema_digest_ = "limits",
                                         .default_              = cap::call_default::run_again,
                                         .implementation_       = "fake"};

public:
  auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context, json::value, json::value) -> centurion::engine::async::task<cap::call_outcome> override {
    co_return std::unexpected(cap::capability_failure{.code_ = "unused", .message_ = "", .retryable_ = false});
  }
};

auto names_of(rt::runtime_options const& options) -> std::vector<std::string> {
  auto names = std::vector<std::string>{};
  for (auto const& capability : options.capabilities_) {
    names.push_back(capability->descriptor().name_);
  }
  return names;
}

auto exec_grant(std::string limits) -> st::capability_grant {
  return {.capability_ = "process.exec", .limits_json_ = std::move(limits)};
}

} // namespace

TEST_CASE("install registers and authorizes the check activity", "[process][install]") {
  auto registry = std::make_shared<ext::registry>();
  auto options  = rt::runtime_options{.extensions_ = registry};
  REQUIRE(centurion::process::install(*registry, options).has_value());

  CHECK(registry->is_authorized("centurion.check@1"));
  CHECK(registry->is_authorized("centurion.commit@1"));
  CHECK(centurion::process::check_activity == "centurion.check@1");
  CHECK(centurion::process::commit_activity == "centurion.commit@1");
  CHECK(registry->lua_activity_slots() == 5); // the check's 4 and the commit's 1
  CHECK(names_of(options) == std::vector<std::string>{"process.exec", "clock"});
  CHECK(static_cast<bool>(options.grant_policy_));
}

TEST_CASE("install again is refused as a duplicate", "[process][install]") {
  auto registry = std::make_shared<ext::registry>();
  auto options  = rt::runtime_options{.extensions_ = registry};
  REQUIRE(centurion::process::install(*registry, options).has_value());
  auto const again = centurion::process::install(*registry, options);
  REQUIRE_FALSE(again.has_value());
  CHECK(again.error().code() == ext::error_code::duplicate_descriptor);
  CHECK(options.capabilities_.size() == 2);
}

TEST_CASE("install keeps the capabilities and the policy the options already hold", "[process][install]") {
  auto registry = std::make_shared<ext::registry>();
  auto asked    = std::vector<std::string>{};
  auto options  = rt::runtime_options{
      .extensions_   = registry,
      .capabilities_ = {std::make_shared<other_capability>()},
      .grant_policy_ = [&asked](std::string_view principal, grants_view grants) -> std::expected<void, std::string> {
        asked.emplace_back(principal);
        for (auto const& grant : grants) {
          if (grant.capability_ == "session.run") {
            return std::unexpected("session.run is reserved");
          }
        }
        return {};
      }};
  REQUIRE(centurion::process::install(*registry, options).has_value());

  CHECK(names_of(options) == std::vector<std::string>{"other.thing", "process.exec", "clock"});

  auto const unrelated = std::array{st::capability_grant{.capability_ = "other.thing", .limits_json_ = "{}"}};
  CHECK(options.grant_policy_("local", unrelated).has_value());
  CHECK(asked == std::vector<std::string>{"local"});
}

TEST_CASE("a refusal from the earlier policy still wins", "[process][install]") {
  auto registry = std::make_shared<ext::registry>();
  auto options  = rt::runtime_options{
      .extensions_ = registry, .grant_policy_ = [](std::string_view, grants_view grants) -> std::expected<void, std::string> {
        for (auto const& grant : grants) {
          if (grant.capability_ == "session.run") {
            return std::unexpected("session.run is reserved");
          }
        }
        return {};
      }};
  REQUIRE(centurion::process::install(*registry, options).has_value());

  auto const reserved = std::array{st::capability_grant{.capability_ = "session.run", .limits_json_ = "{}"}};
  auto const refused  = options.grant_policy_("local", reserved);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error() == "session.run is reserved");
}

TEST_CASE("the installed policy checks the process grants", "[process][install]") {
  auto registry = std::make_shared<ext::registry>();
  auto options  = rt::runtime_options{.extensions_ = registry};
  REQUIRE(centurion::process::install(*registry, options).has_value());

  auto const malformed = std::array{exec_grant("{}")};
  auto const refused   = options.grant_policy_("local", malformed);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().starts_with("process.exec: "));

  auto const clock_ok  = std::array{st::capability_grant{.capability_ = "clock", .limits_json_ = "{}"}};
  auto const clock_bad = std::array{st::capability_grant{.capability_ = "clock", .limits_json_ = R"({"x":1})"}};
  CHECK(options.grant_policy_("local", clock_ok).has_value());
  CHECK_FALSE(options.grant_policy_("local", clock_bad).has_value());
}

TEST_CASE("the installed policy admits the root-run worktree form without a static path", "[process][install]") {
  auto registry = std::make_shared<ext::registry>();
  auto options  = rt::runtime_options{.extensions_ = registry};
  REQUIRE(centurion::process::install(*registry, options).has_value());

  auto const base = std::filesystem::canonical(std::filesystem::temp_directory_path());
  auto const repo = base / std::format("centurion-install-policy-{}", ::getpid());
  std::filesystem::create_directories(repo / ".git");
  auto const grant = [&](std::string_view worktree) {
    return exec_grant(
        std::format(R"({{"worktree":{},"programs":["/bin/sh"],"max_deadline_ms":1000,"max_output_bytes":1024}})", worktree));
  };
  auto const object = std::format(R"({{"root_run":true,"repository":"{}"}})", repo.string());

  // The worktree of a root run does not exist when the run starts, and the policy does not ask for it.
  auto const accepted = std::array{grant(object)};
  CHECK(options.grant_policy_("local", accepted).has_value());
  auto const unknown = std::array{grant(std::format(R"({{"root_run":true,"repository":"{}","path":"/tmp"}})", repo.string()))};
  auto const refused = options.grant_policy_("local", unknown);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().contains("unknown key 'path'"));
  auto const absent = std::array{grant(R"({"root_run":true,"repository":"/no/such/repository"})")};
  CHECK_FALSE(options.grant_policy_("local", absent).has_value());
  auto const no_repository = std::array{grant(R"({"root_run":true})")};
  CHECK_FALSE(options.grant_policy_("local", no_repository).has_value());
  std::filesystem::remove_all(repo);
}

TEST_CASE("the schemas of centurion.check@1 are pinned", "[process][install]") {
  // A change to either digest is a new activity version (ADR-0087 section 1).
  CHECK(centurion::process::check_input_schema_digest() == "3188da7f182a280b29bbd3768566c6aaa573367d93551086810db8b12c6c5c4d");
  CHECK(centurion::process::check_result_schema_digest() == "8f85bab3bc77b15a353081caee0acafe0540a7c8bb16232ccaf187bb4834c171");
}

TEST_CASE("the schemas of centurion.commit@1 are pinned", "[process][install]") {
  // A change to either digest is a new activity version (ADR-0091 section 3).
  CHECK(centurion::process::commit_input_schema_digest() == "05cc9f7798961c54b2aeea3e0ed407ecbe863188c6a620844b8a86e263f0f089");
  CHECK(centurion::process::commit_result_schema_digest() == "4843d5a7da720bc5882c13554d0938c5fcb72630b33ea8d6740b7653c319913e");
}
