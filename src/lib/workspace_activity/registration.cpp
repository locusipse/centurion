/**
 * @file
 * @brief Implements `workspace.register` / `workspace.unregister` over the workspace service.
 * @see centurion.workspace_activity
 */
module;

#include "registry_bridge.hpp"

module centurion.workspace_activity;

import centurion.activity;
import centurion.async;
import centurion.crypto;
import centurion.extension;
import centurion.recorded_launch;
import centurion.store;
import etc.json;
import std;

namespace centurion::workspace_activity {
namespace {

constexpr std::string_view register_input_schema = R"json({"root":"string","display_name":"string?","read_only":"boolean?"})json";
constexpr std::string_view unregister_input_schema = R"json({"workspace":"string"})json";
constexpr std::string_view registry_result_schema = R"json({"workspace":"string","revision":"integer","replayed":"boolean"})json";

auto refusal(std::string error_class, std::string message) -> activity::execution_result {
  return activity::execution_result{
      .status_        = activity::execution_status::failed,
      .result_json_   = std::nullopt,
      .error_class_   = error_class,
      .error_message_ = std::move(message),
      .error_json_    = std::format(R"json({{"code":"{}","retryable":false}})json", error_class),
      .retry_after_   = std::nullopt,
  };
}

auto bridge_refusal(std::string_view verb, const bridge::registry_failure& failure) -> activity::execution_result {
  return refusal(std::format("workspace.{}.{}", verb, failure.code), failure.message);
}

auto bridged(const bridge::registry_result& result) -> activity::execution_result {
  return activity::execution_result{
      .status_        = activity::execution_status::succeeded,
      .result_json_   = std::format(R"json({{"workspace":"{}","revision":{},"replayed":{}}})json", result.workspace_id,
                                    result.revision, result.replayed ? "true" : "false"),
      .error_class_   = {},
      .error_message_ = {},
      .error_json_    = std::nullopt,
      .retry_after_   = std::nullopt,
  };
}

/**
 * @brief A closed input's typed fields, read while their document is alive.
 *
 * `etc::json` values are handles into their document, so nothing here
 * returns one: each field is copied out before the document goes away.
 */
struct closed_fields {
  std::map<std::string, std::string, std::less<>> strings; /**< String-valued members. */
  std::map<std::string, bool, std::less<>>        flags;   /**< Boolean-valued members. */
};

auto closed_input(std::string_view input_json, std::span<const std::string_view> keys, std::string_view contract)
    -> std::expected<closed_fields, std::string> {
  auto document = etc::json::document::parse(input_json);
  if (!document) {
    return std::unexpected(std::format("{} input is not valid JSON", contract));
  }
  auto object = document->root().get_object();
  if (!object) {
    return std::unexpected(std::format("{} input must be a JSON object", contract));
  }
  closed_fields fields;
  for (const auto& member : *object) {
    if (std::ranges::find(keys, member.key_) == keys.end()) {
      return std::unexpected(std::format("unknown key '{}' in {} input", member.key_, contract));
    }
    if (auto text = member.value_.get<std::string>(); text) {
      fields.strings.emplace(std::string(member.key_), std::move(*text));
    } else if (auto flag = member.value_.get<bool>(); flag) {
      fields.flags.emplace(std::string(member.key_), *flag);
    } else {
      return std::unexpected(std::format("{} '{}' has the wrong type", contract, member.key_));
    }
  }
  return fields;
}

/** @brief The run's owning principal, or the refusal to return instead. */
auto owner_or_refusal(store::database& database, std::string_view run_id, std::string_view verb)
    -> std::expected<std::string, activity::execution_result> {
  auto owner = recorded_launch::run_owner(database, run_id);
  if (!owner) {
    return std::unexpected(refusal(std::format("workspace.{}.ledger_unavailable", verb), owner.error()));
  }
  if (!*owner) {
    return std::unexpected(refusal(std::format("workspace.{}.unowned_run", verb),
                                   "a workspace can be registered only for a run a principal admitted"));
  }
  return std::move(**owner);
}

class register_handler final : public extension::activity_handler {
  std::shared_ptr<const registry_settings> _settings;

public:
  explicit register_handler(std::shared_ptr<const registry_settings> settings) : _settings(std::move(settings)) {
  }

  auto execute(async::task_scope& /*owned_work*/, activity::activity_context context)
      -> async::task<activity::execution_result> override {
    constexpr std::array<std::string_view, 3> keys{"root", "display_name", "read_only"};
    auto fields = closed_input(context.claim_.activity_.input_json_, keys, "workspace.register");
    if (!fields) {
      co_return refusal("workspace.register.invalid_input", fields.error());
    }
    const auto root = fields->strings.find("root");
    if (root == fields->strings.end() || root->second.empty() || fields->flags.contains("root")) {
      co_return refusal("workspace.register.invalid_input", "workspace.register requires a non-empty string 'root'");
    }
    if (fields->strings.contains("read_only") || fields->flags.contains("display_name")) {
      co_return refusal("workspace.register.invalid_input",
                        "workspace.register 'read_only' is a boolean, 'display_name' a string");
    }
    const auto read_only = fields->flags.contains("read_only") && fields->flags.at("read_only");

    auto database = store::database::open(_settings->database_);
    if (!database) {
      co_return refusal("workspace.register.ledger_unavailable", std::string(database.error().message()));
    }
    auto owner = owner_or_refusal(*database, context.claim_.activity_.run_id_, "register");
    if (!owner) {
      co_return std::move(owner.error());
    }

    // The activity's own id is the request id: a retried attempt of this
    // activity replays the registration it already made.
    std::optional<std::string> name;
    if (const auto found = fields->strings.find("display_name"); found != fields->strings.end() && !found->second.empty()) {
      name = found->second;
    }
    auto registered =
        bridge::register_root(_settings->database_.path_, *owner, context.claim_.activity_.id_, root->second, name, read_only);
    if (!registered) {
      co_return bridge_refusal("register", registered.error());
    }
    co_return bridged(*registered);
  }
};

class unregister_handler final : public extension::activity_handler {
  std::shared_ptr<const registry_settings> _settings;

public:
  explicit unregister_handler(std::shared_ptr<const registry_settings> settings) : _settings(std::move(settings)) {
  }

  auto execute(async::task_scope& /*owned_work*/, activity::activity_context context)
      -> async::task<activity::execution_result> override {
    constexpr std::array<std::string_view, 1> keys{"workspace"};
    auto fields = closed_input(context.claim_.activity_.input_json_, keys, "workspace.unregister");
    if (!fields) {
      co_return refusal("workspace.unregister.invalid_input", fields.error());
    }
    const auto found        = fields->strings.find("workspace");
    const auto workspace_id = found == fields->strings.end() ? std::string{} : found->second;
    if (workspace_id.empty()) {
      co_return refusal("workspace.unregister.invalid_input", "workspace.unregister requires a non-empty string 'workspace'");
    }

    auto database = store::database::open(_settings->database_);
    if (!database) {
      co_return refusal("workspace.unregister.ledger_unavailable", std::string(database.error().message()));
    }
    auto owner = owner_or_refusal(*database, context.claim_.activity_.run_id_, "unregister");
    if (!owner) {
      co_return std::move(owner.error());
    }
    // Read as the owner: another principal's workspace is not found, and the
    // answer is the one a missing id gets.
    store::workspace_repository workspaces(*database);
    auto                        current = workspaces.get(*owner, workspace_id);
    if (!current || !*current) {
      co_return refusal("workspace.unregister.unknown_workspace",
                        "the workspace is not registered and owned by this run's principal");
    }

    auto released = bridge::unregister_root(_settings->database_.path_, *owner, context.claim_.activity_.id_, workspace_id,
                                            (*current)->revision_);
    if (!released) {
      co_return bridge_refusal("unregister", released.error());
    }
    co_return bridged(*released);
  }
};

auto registry_descriptor(std::string name, std::string_view input_schema) -> extension::activity_descriptor {
  return extension::activity_descriptor{
      .namespace_               = "workspace",
      .name_                    = std::move(name),
      .contract_version_        = 1,
      .input_schema_digest_     = crypto::sha256_hex(input_schema),
      .result_schema_digest_    = crypto::sha256_hex(registry_result_schema),
      .result_nullable_         = false,
      .effect_                  = store::activity_effect::idempotent,
      .required_capabilities_   = {std::string(register_capability)},
      .max_concurrent_attempts_ = 4,
  };
}

} // namespace

auto register_descriptor() -> extension::activity_descriptor {
  return registry_descriptor("register", register_input_schema);
}

auto unregister_descriptor() -> extension::activity_descriptor {
  return registry_descriptor("unregister", unregister_input_schema);
}

auto register_factory(registry_settings settings) -> extension::activity_factory {
  auto shared = std::make_shared<const registry_settings>(std::move(settings));
  return [shared]() -> std::unique_ptr<extension::activity_handler> { return std::make_unique<register_handler>(shared); };
}

auto unregister_factory(registry_settings settings) -> extension::activity_factory {
  auto shared = std::make_shared<const registry_settings>(std::move(settings));
  return [shared]() -> std::unique_ptr<extension::activity_handler> { return std::make_unique<unregister_handler>(shared); };
}

} // namespace centurion::workspace_activity
