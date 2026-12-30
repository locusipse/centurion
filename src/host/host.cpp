/// @file
/// @brief Centurion's activity registry and runtime options.
module centurion.host;

import std;
import centurion.capability;
import centurion.config;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.capabilities.agent_capability;
import centurion.capabilities.agent_contract;
import centurion.capabilities.agent_run;
import centurion.capabilities.anthropic_turn;
import centurion.host.grant_list;
import centurion.host.recording;
import centurion.host.workflow_folders;
import centurion.host.replay;
import centurion.capabilities.git_publish;
import centurion.capabilities.store_capability;
import centurion.capabilities.store_read_capability;
import centurion.capabilities.spec_annotations;
import centurion.capabilities.spec_capability;
import centurion.capabilities.workspace_capability;
import centurion.capabilities.workspace_take;
import centurion.capabilities.workspace_changes;
import centurion.capabilities.workspace_read;
import centurion.capabilities.turn_capability;
import centurion.capabilities.turn_contract;
import centurion.store;

namespace centurion::host {

namespace {

// The name the workflow library is required by.
constexpr auto workflow_module = std::string_view{"centurion.workflow"};

// The name the eval workflow is required by.
constexpr auto eval_module = std::string_view{"centurion.eval"};

// The eval workflow's source, generated from lua/eval.lua.
extern "C" char const          centurion_host_eval_lua[];
extern "C" unsigned long const centurion_host_eval_lua_size;

// The workflow library's source, generated from lua/workflow.lua.
extern "C" char const          centurion_host_workflow_lua[];
extern "C" unsigned long const centurion_host_workflow_lua_size;

// The agent activity's code: one once call of the capability that fails, rather than parks, when its outcome is unclear.
constexpr auto agent_source = std::string_view{R"lua(return capability.call("agent.run", input, { unclear = "fail" }))lua"};

// Version 2's code: the same call, with `contract = 2` added, which tells the capability to apply version 2's rules.
// Version 1's closed input never carries the key.
constexpr auto agent_v2_source = std::string_view{R"lua(local call = {}
for key, value in pairs(input) do
  call[key] = value
end
call.contract = 2
return capability.call("agent.run", call, { unclear = "fail" }))lua"};

// Version 3's code: the same call with `contract = 3`, whose input may ask for a worktree of the call's own.
constexpr auto agent_v3_source = std::string_view{R"lua(local call = {}
for key, value in pairs(input) do
  call[key] = value
end
call.contract = 3
return capability.call("agent.run", call, { unclear = "fail" }))lua"};

// The workspace activity's code: one call of the read-only capability. A read repeats safely, so it keeps the default.
constexpr auto workspace_source = std::string_view{R"lua(return capability.call("workspace.changes", input))lua"};
// The take activity's code: one call of the capability. The same take again finds the work already in the worktree, so the
// default (run again) is safe.
constexpr auto take_source = std::string_view{R"lua(return capability.call("workspace.take", input))lua"};

// The store activity's code: one call of the capability. It writes before it returns, and a repeat finds the record, so the
// default (run again) is safe.
constexpr auto store_source = std::string_view{R"lua(return capability.call("store.put", input))lua"};
// The spec activity's code: one call of the capability. It writes a version before it returns, and the same version again is a
// no-op, so it keeps the default (run again).
constexpr auto store_document_source = std::string_view{R"lua(return capability.call("store.document", input))lua"};

// The store-read activity's code: one call of the read-only capability. A read repeats safely, so it keeps the default.
constexpr auto store_read_source = std::string_view{R"lua(return capability.call("store.read", input))lua"};

// `centurion.read_file@1`: the read is safe to repeat, so the capability's default rule stands.
// `centurion.turn@1`: at most once, like the agent activity: a turn whose outcome is unclear fails and
// is never launched again.
constexpr auto turn_source = std::string_view{R"lua(return capability.call("turn.call", input, { unclear = "fail" }))lua"};

constexpr auto read_file_source = std::string_view{R"lua(return capability.call("workspace.read", input))lua"};

// The publish activities' code: one capability, two operations. The capability's default (run again) is safe: a repeated
// prepare finds its publication, and a repeated publish reads the remote and GitHub before it does anything.
constexpr auto publish_prepare_source = std::string_view{R"lua(local call = {}
for key, value in pairs(input) do
  call[key] = value
end
call.operation = "prepare"
return capability.call("git.publish", call))lua"};
constexpr auto publish_source         = std::string_view{R"lua(local call = {}
for key, value in pairs(input) do
  call[key] = value
end
call.operation = "publish"
return capability.call("git.publish", call))lua"};

} // namespace

auto make_extensions(engine::async::executor& /*on*/)
    -> std::expected<std::shared_ptr<engine::extension::registry>, engine::extension::error> {
  // The registry starts empty; the `add_*_activity` functions add each activity to it.
  return std::make_shared<engine::extension::registry>();
}

auto add_agent_activity(engine::extension::registry& registry) -> std::expected<void, engine::extension::error> {
  // The three versions over the one capability. Version 1's and version 2's descriptors and code are unchanged.
  struct version {
    std::uint32_t    contract_;
    std::string      input_digest_;
    std::string      result_digest_;
    std::string_view source_;
  };
  auto const versions = std::array<version, 3>{version{1, capabilities::agent_contract::input_schema_sha256(),
                                                       capabilities::agent_contract::result_schema_sha256(), agent_source},
                                               version{2, capabilities::agent_contract::input_schema_v2_sha256(),
                                                       capabilities::agent_contract::result_schema_v2_sha256(), agent_v2_source},
                                               version{3, capabilities::agent_contract::input_schema_v3_sha256(),
                                                       capabilities::agent_contract::result_schema_v3_sha256(), agent_v3_source}};
  for (auto const& each : versions) {
    auto const descriptor = engine::extension::activity_descriptor{
        .namespace_               = "centurion",
        .name_                    = "agent",
        .contract_version_        = each.contract_,
        .input_schema_digest_     = each.input_digest_,
        .result_schema_digest_    = each.result_digest_,
        .result_nullable_         = false,
        .effect_                  = engine::store::activity_effect::idempotent,
        .required_capabilities_   = {std::string{capabilities::agent_contract::capability_name}},
        .max_concurrent_attempts_ = 4};
    if (auto registered = registry.register_lua_activity(
            descriptor,
            engine::extension::lua_activity_source{.surface_ = "lua-5.5-activity-v1", .source_ = std::string{each.source_}});
        !registered) {
      return registered;
    }
    if (auto authorized =
            registry.authorize(descriptor.qualified_name(), {std::string{capabilities::agent_contract::capability_name}});
        !authorized) {
      return authorized;
    }
  }
  return {};
}

auto add_workspace_activity(engine::extension::registry& registry) -> std::expected<void, engine::extension::error> {
  auto const descriptor = engine::extension::activity_descriptor{
      .namespace_               = "centurion",
      .name_                    = "workspace",
      .contract_version_        = 1,
      .input_schema_digest_     = capabilities::workspace_changes::input_schema_sha256(),
      .result_schema_digest_    = capabilities::workspace_changes::result_schema_sha256(),
      .result_nullable_         = false,
      .effect_                  = engine::store::activity_effect::idempotent,
      .required_capabilities_   = {std::string{capabilities::workspace_changes::capability_name}},
      .max_concurrent_attempts_ = 2};
  if (auto registered = registry.register_lua_activity(
          descriptor,
          engine::extension::lua_activity_source{.surface_ = "lua-5.5-activity-v1", .source_ = std::string{workspace_source}});
      !registered) {
    return registered;
  }
  return registry.authorize(descriptor.qualified_name(), {std::string{capabilities::workspace_changes::capability_name}});
}

auto add_take_activity(engine::extension::registry& registry) -> std::expected<void, engine::extension::error> {
  auto const descriptor = engine::extension::activity_descriptor{
      .namespace_               = "centurion",
      .name_                    = "take",
      .contract_version_        = 1,
      .input_schema_digest_     = capabilities::workspace_take::input_schema_sha256(),
      .result_schema_digest_    = capabilities::workspace_take::result_schema_sha256(),
      .result_nullable_         = false,
      .effect_                  = engine::store::activity_effect::idempotent,
      .required_capabilities_   = {std::string{capabilities::workspace_take::capability_name}},
      .max_concurrent_attempts_ = 2};
  if (auto registered =
          registry.register_lua_activity(descriptor, engine::extension::lua_activity_source{.surface_ = "lua-5.5-activity-v1",
                                                                                            .source_ = std::string{take_source}});
      !registered) {
    return registered;
  }
  return registry.authorize(descriptor.qualified_name(), {std::string{capabilities::workspace_take::capability_name}});
}

auto add_store_activity(engine::extension::registry& registry) -> std::expected<void, engine::extension::error> {
  auto const descriptor = engine::extension::activity_descriptor{
      .namespace_               = "centurion",
      .name_                    = "store",
      .contract_version_        = 1,
      .input_schema_digest_     = capabilities::store_capability::input_schema_sha256(),
      .result_schema_digest_    = capabilities::store_capability::result_schema_sha256(),
      .result_nullable_         = false,
      .effect_                  = engine::store::activity_effect::idempotent,
      .required_capabilities_   = {std::string{capabilities::store_capability::capability_name}},
      .max_concurrent_attempts_ = 2};
  if (auto registered = registry.register_lua_activity(
          descriptor,
          engine::extension::lua_activity_source{.surface_ = "lua-5.5-activity-v1", .source_ = std::string{store_source}});
      !registered) {
    return registered;
  }
  return registry.authorize(descriptor.qualified_name(), {std::string{capabilities::store_capability::capability_name}});
}

auto add_publish_activity(engine::extension::registry& registry) -> std::expected<void, engine::extension::error> {
  for (auto const& [name, source] : {std::pair{std::string_view{"publish-prepare"}, publish_prepare_source},
                                     std::pair{std::string_view{"publish"}, publish_source}}) {
    auto const descriptor = engine::extension::activity_descriptor{
        .namespace_               = "centurion",
        .name_                    = std::string{name},
        .contract_version_        = 1,
        .input_schema_digest_     = capabilities::git_publish::input_schema_sha256(),
        .result_schema_digest_    = capabilities::git_publish::result_schema_sha256(),
        .result_nullable_         = false,
        .effect_                  = engine::store::activity_effect::idempotent,
        .required_capabilities_   = {std::string{capabilities::git_publish::capability_name}},
        .max_concurrent_attempts_ = 2};
    if (auto registered =
            registry.register_lua_activity(descriptor, engine::extension::lua_activity_source{.surface_ = "lua-5.5-activity-v1",
                                                                                              .source_  = std::string{source}});
        !registered) {
      return registered;
    }
    if (auto authorized =
            registry.authorize(descriptor.qualified_name(), {std::string{capabilities::git_publish::capability_name}});
        !authorized) {
      return authorized;
    }
  }
  return {};
}

auto add_store_read_activity(engine::extension::registry& registry) -> std::expected<void, engine::extension::error> {
  auto const descriptor = engine::extension::activity_descriptor{
      .namespace_               = "centurion",
      .name_                    = "store-read",
      .contract_version_        = 1,
      .input_schema_digest_     = capabilities::store_read_capability::input_schema_sha256(),
      .result_schema_digest_    = capabilities::store_read_capability::result_schema_sha256(),
      .result_nullable_         = false,
      .effect_                  = engine::store::activity_effect::idempotent,
      .required_capabilities_   = {std::string{capabilities::store_read_capability::capability_name}},
      .max_concurrent_attempts_ = 2};
  if (auto registered = registry.register_lua_activity(
          descriptor,
          engine::extension::lua_activity_source{.surface_ = "lua-5.5-activity-v1", .source_ = std::string{store_read_source}});
      !registered) {
    return registered;
  }
  return registry.authorize(descriptor.qualified_name(), {std::string{capabilities::store_read_capability::capability_name}});
}

auto add_store_document_activity(engine::extension::registry& registry) -> std::expected<void, engine::extension::error> {
  auto const descriptor = engine::extension::activity_descriptor{
      .namespace_               = "centurion",
      .name_                    = "store-document",
      .contract_version_        = 1,
      .input_schema_digest_     = capabilities::spec_annotations::input_schema_sha256(),
      .result_schema_digest_    = capabilities::spec_annotations::result_schema_sha256(),
      .result_nullable_         = false,
      .effect_                  = engine::store::activity_effect::idempotent,
      .required_capabilities_   = {std::string{capabilities::spec_annotations::capability_name}},
      .max_concurrent_attempts_ = 2};
  if (auto registered = registry.register_lua_activity(
          descriptor, engine::extension::lua_activity_source{.surface_ = "lua-5.5-activity-v1",
                                                             .source_  = std::string{store_document_source}});
      !registered) {
    return registered;
  }
  return registry.authorize(descriptor.qualified_name(), {std::string{capabilities::spec_annotations::capability_name}});
}

auto add_read_file_activity(engine::extension::registry& registry) -> std::expected<void, engine::extension::error> {
  auto const descriptor = engine::extension::activity_descriptor{
      .namespace_               = "centurion",
      .name_                    = "read_file",
      .contract_version_        = 1,
      .input_schema_digest_     = capabilities::workspace_read::input_schema_sha256(),
      .result_schema_digest_    = capabilities::workspace_read::result_schema_sha256(),
      .result_nullable_         = false,
      .effect_                  = engine::store::activity_effect::idempotent,
      .required_capabilities_   = {std::string{capabilities::workspace_read::capability_name}},
      .max_concurrent_attempts_ = 4};
  if (auto registered = registry.register_lua_activity(
          descriptor,
          engine::extension::lua_activity_source{.surface_ = "lua-5.5-activity-v1", .source_ = std::string{read_file_source}});
      !registered) {
    return registered;
  }
  return registry.authorize(descriptor.qualified_name(), {std::string{capabilities::workspace_read::capability_name}});
}

auto add_turn_activity(engine::extension::registry& registry) -> std::expected<void, engine::extension::error> {
  auto const descriptor = engine::extension::activity_descriptor{
      .namespace_               = "centurion",
      .name_                    = "turn",
      .contract_version_        = 1,
      .input_schema_digest_     = capabilities::turn_contract::input_schema_sha256(),
      .result_schema_digest_    = capabilities::turn_contract::result_schema_sha256(),
      .result_nullable_         = false,
      .effect_                  = engine::store::activity_effect::idempotent,
      .required_capabilities_   = {std::string{capabilities::turn_contract::capability_name}},
      .max_concurrent_attempts_ = 4};
  if (auto registered =
          registry.register_lua_activity(descriptor, engine::extension::lua_activity_source{.surface_ = "lua-5.5-activity-v1",
                                                                                            .source_ = std::string{turn_source}});
      !registered) {
    return registered;
  }
  return registry.authorize(descriptor.qualified_name(), {std::string{capabilities::turn_contract::capability_name}});
}

auto worktree_resolver(capabilities::agent_run::options agent)
    -> std::function<std::optional<std::filesystem::path>(std::string_view)> {
  return [agent = std::move(agent)](std::string_view root_run_id) {
    return capabilities::agent_run::worktree_path(root_run_id, agent);
  };
}

auto migrate_store(std::filesystem::path const& database, capabilities::store_capability::options store)
    -> std::expected<void, std::string> {
  if (!store.file_) {
    store.file_ = centurion::store::environment_location(database);
  }
  if (!store.file_) {
    return {};
  }
  auto identity = store.identity_.empty() ? centurion::store::identity_of(database) : store.identity_;
  auto opened   = centurion::store::open_writer(*store.file_, identity);
  if (!opened) {
    return std::unexpected(std::string{opened.error().message()});
  }
  return {};
}

namespace {

// A capability a bundle's own step may not call today, whatever its run holds: a loop of model calls, or a publication, inside
// one step would show as one step of the run.
class outside_steps final : public ::centurion::capability::forwarding {
public:
  explicit outside_steps(std::shared_ptr<::centurion::capability::declared_capability> inner) : forwarding(std::move(inner)) {
  }

  auto call(engine::capability::capability_context context, engine::json::value input, engine::json::value limits)
      -> engine::async::task<engine::capability::call_outcome> override {
    if (context.activity_type_.starts_with("bundle_step@")) {
      co_return ::centurion::capability::refuse(
          "not_in_bundle_step", std::format("{} can't be called from a bundle's own step today", descriptor().name_));
    }
    co_return co_await inner()->call(std::move(context), input, limits);
  }
};

auto keep_out_of_steps(std::shared_ptr<capability::declared_capability> inner)
    -> std::shared_ptr<capability::declared_capability> {
  return std::make_shared<outside_steps>(std::move(inner));
}

// The store sits beside the engine's database unless a file is given. The capability is built from
// the path the caller passes, so a fixture and the binary, which pre-resolves `--database`, name the same file.
auto resolved_store(std::filesystem::path const& database, capabilities::store_capability::options store)
    -> capabilities::store_capability::options {
  if (!store.file_) {
    store.file_ = centurion::store::environment_location(database);
  }
  if (store.identity_.empty()) {
    store.identity_ = centurion::store::identity_of(database);
  }
  return store;
}

} // namespace

auto runtime_options(std::filesystem::path const& database, std::shared_ptr<engine::extension::registry> extensions,
                     capabilities::agent_run::options agent, capabilities::store_capability::options store,
                     capabilities::anthropic_turn::settings anthropic) -> engine::runtime::runtime_options {
  store        = resolved_store(database, std::move(store));
  auto options = engine::runtime::runtime_options{
      .database_    = {.path_ = database.string()},
      .extensions_  = std::move(extensions),
      .worker_id_   = std::string(worker_id),
      .lua_modules_ = {
          engine::runtime::lua_module{.name_   = std::string{workflow_module},
                                      .source_ = std::string(centurion_host_workflow_lua, centurion_host_workflow_lua_size)},
          engine::runtime::lua_module{.name_   = std::string{eval_module},
                                      .source_ = std::string(centurion_host_eval_lua, centurion_host_eval_lua_size)}}};
  options.convert_command_ = std::string{workflow_folders::convert_command};
  // A bundle's own Lua activities run: they reach no more than the run's grants, which a person has seen.
  options.runs_bundle_activities_ = true;
  // A start whose bundle needs a folder or program that is not listed waits for a person. Every runtime built here holds
  // such a start, an eval's too: `centurion eval` asks before its first case.
  options.start_check_ = grant_list::start_check(config::home() / config::file_name,
                                                 store.file_.value_or(std::filesystem::path{}), store.identity_, database);
  // Each capability brings its own check of the grants a start asks for, so the policy is a loop over these. `session.run`
  // has no capability in a runtime of this kind: only the session workflow's own runtime grants it.
  capability::install(options,
                      {keep_out_of_steps(capabilities::agent_capability::make(agent, store)),
                       capabilities::workspace_capability::make(agent, store), capabilities::spec_capability::make(agent, store),
                       capabilities::store_capability::make(store), capabilities::store_read_capability::make(store),
                       capabilities::workspace_read::make(),
                       keep_out_of_steps(capabilities::git_publish::make(
                           {.file_ = store.file_, .identity_ = store.identity_, .probe_ = nullptr})),
                       capabilities::workspace_take::make(agent, store),
                       keep_out_of_steps(capabilities::turn_capability::make(agent, std::move(store), std::move(anthropic)))},
                      {.order_    = capability::check_order::after,
                       .reserved_ = {{"session.run", "session.run is reserved for the Centurion session workflow"}}});
  return options;
}

auto replay_runtime_options(std::filesystem::path const& database, std::shared_ptr<engine::extension::registry> extensions,
                            std::shared_ptr<recording::file const> recordings, capabilities::agent_run::options agent,
                            capabilities::store_capability::options store) -> engine::runtime::runtime_options {
  store        = resolved_store(database, std::move(store));
  auto options = runtime_options(database, std::move(extensions), std::move(agent), store);
  // The real capabilities that start a CLI or make a connection leave the runtime: `turn.call`, and `agent.run`, which is
  // refused instead. The registry has no other of those names.
  std::erase_if(options.capabilities_, [](auto const& each) {
    auto const& name = each->descriptor().name_;
    return name == capabilities::turn_contract::capability_name || name == capabilities::agent_contract::capability_name;
  });
  // What is refused to a bundle's step when live is refused to it here.
  options.capabilities_.push_back(keep_out_of_steps(replay::make_turn(std::move(recordings), std::move(store))));
  for (auto& refusal : replay::make_refusals()) {
    options.capabilities_.push_back(keep_out_of_steps(std::move(refusal)));
  }
  // `session.run` is reserved for the session workflow in a live runtime; here its substitute only refuses, so a grant of it
  // is allowed and its call fails `not_replayable`.
  options.grant_policy_ = [inner = std::move(options.grant_policy_)](
                              std::string_view                                 principal,
                              std::span<const engine::store::capability_grant> grants) -> std::expected<void, std::string> {
    auto kept = std::vector<engine::store::capability_grant>{};
    std::ranges::copy_if(grants, std::back_inserter(kept), [](auto const& grant) { return grant.capability_ != "session.run"; });
    return inner(principal, kept);
  };
  return options;
}

} // namespace centurion::host
