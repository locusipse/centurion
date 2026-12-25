/// @file
/// @brief Centurion's actor operations on `centuriond`: who the caller is, the list of actors, and adding
/// actors and granting or revoking actions, which only a person holding `manage` may do.
module centurion.daemon;

import std;
import centurion.engine.json;
import centurion.engine.transport;
import centurion.engine.wire;
import centurion.store;

namespace centurion::daemon {

namespace {

namespace json = engine::json;
namespace wire = engine::wire;

auto refusal(wire::status code, std::string message, std::string_view reason = {}) -> std::unexpected<wire::failure> {
  auto details = std::string{"{}"};
  if (!reason.empty()) {
    auto out = json::writer{};
    out.begin_object().key("reason").value(reason).end_object();
    details = out.finish().value_or("{}");
  }
  return std::unexpected(wire::failure{.code_ = code, .message_ = std::move(message), .details_json_ = std::move(details)});
}

/// The protocol's answer to a store failure.
auto refusal_of(store::error const& failure) -> std::unexpected<wire::failure> {
  auto message = std::string{failure.message()};
  switch (failure.code()) {
  case store::error_code::actor_not_found:
    return refusal(wire::status::not_found, std::move(message), "actor_not_found");
  case store::error_code::not_granted:
    return refusal(wire::status::invalid, std::format("not_granted: {}", message), "not_granted");
  case store::error_code::invalid_input:
    return refusal(wire::status::invalid, std::move(message), "invalid_input");
  case store::error_code::record_conflict:
    return refusal(wire::status::conflict, std::move(message), "record_conflict");
  case store::error_code::store_unavailable:
  case store::error_code::version_skew:
  case store::error_code::store_mismatch:
  case store::error_code::migration_required:
    return refusal(wire::status::unavailable, std::move(message), "store_unavailable");
  default:
    return refusal(wire::status::internal, std::move(message));
  }
}

auto write_actor(json::writer& out, store::actor const& value) -> void {
  out.begin_object();
  out.key("actor_id").value(value.actor_id_);
  out.key("kind").value(store::to_string(value.kind_));
  out.key("name").value(value.name_);
  out.key("principal");
  value.principal_ ? out.value(*value.principal_) : out.null();
  out.key("bundle");
  value.bundle_ ? out.value(*value.bundle_) : out.null();
  out.key("created_at_ms").value(value.created_at_ms_);
  if (value.acts_for_) {
    out.key("acts_for").value(*value.acts_for_);
  }
  out.key("grants").begin_array();
  for (auto const& action : value.grants_) {
    out.value(action);
  }
  out.end_array();
  out.end_object();
}

auto write_list(json::writer& out, std::vector<std::string> const& list) -> void {
  out.begin_array();
  for (auto const& each : list) {
    out.value(each);
  }
  out.end_array();
}

auto finished(json::writer& out) -> std::expected<std::string, wire::failure> {
  auto text = out.finish();
  if (!text) {
    return refusal(wire::status::internal, "the result could not be written");
  }
  return std::move(*text);
}

/// The args, an object whose keys are all in @p allowed (plus `request_key`).
auto args_of(std::string_view args_json, std::span<std::string_view const> allowed)
    -> std::expected<json::document, wire::failure> {
  auto document = json::document::parse(args_json);
  if (!document) {
    return refusal(wire::status::invalid, "args are not JSON");
  }
  auto members = document->root().get_object();
  if (!members) {
    return refusal(wire::status::invalid, "args are not an object");
  }
  for (auto const member : *members) {
    if (member.key_ != "request_key" && !std::ranges::contains(allowed, member.key_)) {
      return refusal(wire::status::invalid, std::format("unknown arg {:?}", member.key_.substr(0, 64)));
    }
  }
  return std::move(*document);
}

auto text_arg(json::document const& args, std::string_view key) -> std::expected<std::optional<std::string>, wire::failure> {
  auto found = args.root().at_key(key);
  if (!found) {
    return std::optional<std::string>{};
  }
  auto text = found->get<std::string>();
  if (!text) {
    return refusal(wire::status::invalid, std::format("{} is not a string", key));
  }
  return std::optional{std::move(*text)};
}

auto required_text(json::document const& args, std::string_view key) -> std::expected<std::string, wire::failure> {
  auto text = text_arg(args, key);
  if (!text) {
    return std::unexpected(std::move(text.error()));
  }
  if (!*text) {
    return refusal(wire::status::invalid, std::format("{} is required", key));
  }
  return std::move(**text);
}

auto actions_arg(json::document const& args) -> std::expected<std::vector<std::string>, wire::failure> {
  auto found = args.root().at_key("actions");
  if (!found) {
    return refusal(wire::status::invalid, "actions is required");
  }
  auto list = found->get_array();
  if (!list) {
    return refusal(wire::status::invalid, "actions is not an array");
  }
  auto actions = std::vector<std::string>{};
  for (auto const item : *list) {
    auto text = item.get<std::string>();
    if (!text) {
      return refusal(wire::status::invalid, "an action is not a string");
    }
    actions.push_back(std::move(*text));
  }
  return actions;
}

auto kind_arg(json::document const& args) -> std::expected<std::optional<store::actor_kind>, wire::failure> {
  auto text = text_arg(args, "kind");
  if (!text) {
    return std::unexpected(std::move(text.error()));
  }
  if (!*text) {
    return std::optional<store::actor_kind>{};
  }
  auto kind = store::parse_actor_kind(**text);
  if (!kind) {
    return refusal(wire::status::invalid, "kind is not person or workflow");
  }
  return std::optional{*kind};
}

/// The person @p principal maps to; `not_found` when none does.
auto caller_of(store::database& target, std::string_view principal) -> std::expected<store::actor, wire::failure> {
  auto found = store::actor_for_principal(target, principal);
  if (!found) {
    return refusal_of(found.error());
  }
  if (!*found) {
    return refusal(wire::status::not_found, std::format("no actor maps from the principal {:?}", principal.substr(0, 64)),
                   "actor_not_found");
  }
  note_actor(**found);
  return std::move(**found);
}

/// The person @p principal maps to, when it holds `manage`.
auto manager_of(store::database& target, std::string_view principal) -> std::expected<store::actor, wire::failure> {
  note_grant("manage");
  auto authorized = store::authorize_person(target, principal, "manage");
  if (authorized) {
    note_actor(*authorized);
  }
  if (!authorized) {
    return refusal_of(authorized.error());
  }
  return std::move(*authorized);
}

/// The actor a grant or a revoke names: by `name`, and by `kind` when both a person and a workflow have the name.
auto named_actor(store::database& target, json::document const& args) -> std::expected<store::actor, wire::failure> {
  auto name = required_text(args, "name");
  if (!name) {
    return std::unexpected(std::move(name.error()));
  }
  auto kind = kind_arg(args);
  if (!kind) {
    return std::unexpected(std::move(kind.error()));
  }
  auto matches = std::vector<store::actor>{};
  for (auto const each : {store::actor_kind::person, store::actor_kind::workflow}) {
    if (*kind && **kind != each) {
      continue;
    }
    auto found = store::find_actor(target, each, *name);
    if (!found) {
      return refusal_of(found.error());
    }
    if (*found) {
      matches.push_back(std::move(**found));
    }
  }
  if (matches.empty()) {
    return refusal(wire::status::not_found, std::format("no actor named {:?}", std::string_view{*name}.substr(0, 64)),
                   "actor_not_found");
  }
  if (matches.size() > 1) {
    return refusal(wire::status::invalid,
                   std::format("a person and a workflow are both named {:?}: name the kind", std::string_view{*name}),
                   "ambiguous_actor");
  }
  return std::move(matches.front());
}

auto reload(store::database& target, store::actor const& value) -> std::expected<store::actor, wire::failure> {
  auto found = store::find_actor(target, value.kind_, value.name_);
  if (!found) {
    return refusal_of(found.error());
  }
  if (!*found) {
    return refusal(wire::status::internal, "the actor went away");
  }
  return std::move(**found);
}

auto grants(store::database& target, std::string_view principal, std::string_view args_json)
    -> std::expected<std::string, wire::failure> {
  if (auto args = args_of(args_json, {}); !args) {
    return std::unexpected(std::move(args.error()));
  }
  auto caller = caller_of(target, principal);
  if (!caller) {
    return std::unexpected(std::move(caller.error()));
  }
  auto out = json::writer{};
  out.begin_object().key("actor");
  write_actor(out, *caller);
  out.end_object();
  return finished(out);
}

auto list(store::database& target, std::string_view principal, std::string_view args_json)
    -> std::expected<std::string, wire::failure> {
  if (auto args = args_of(args_json, {}); !args) {
    return std::unexpected(std::move(args.error()));
  }
  if (auto caller = caller_of(target, principal); !caller) {
    return std::unexpected(std::move(caller.error()));
  }
  auto actors = store::list_actors(target);
  if (!actors) {
    return refusal_of(actors.error());
  }
  auto out = json::writer{};
  out.begin_object().key("actors").begin_array();
  for (auto const& each : *actors) {
    write_actor(out, each);
  }
  out.end_array().end_object();
  return finished(out);
}

auto add(store::database& target, std::string_view principal, std::string_view args_json)
    -> std::expected<std::string, wire::failure> {
  static constexpr auto allowed = std::array<std::string_view, 5>{"kind", "name", "principal", "bundle", "acts_for"};
  auto                  args    = args_of(args_json, allowed);
  if (!args) {
    return std::unexpected(std::move(args.error()));
  }
  if (auto manager = manager_of(target, principal); !manager) {
    return std::unexpected(std::move(manager.error()));
  }
  auto kind = kind_arg(*args);
  if (!kind) {
    return std::unexpected(std::move(kind.error()));
  }
  if (!*kind) {
    return refusal(wire::status::invalid, "kind is required");
  }
  auto name = required_text(*args, "name");
  if (!name) {
    return std::unexpected(std::move(name.error()));
  }
  auto const person = **kind == store::actor_kind::person;
  auto const key    = person ? std::string_view{"principal"} : std::string_view{"bundle"};
  auto const other  = person ? std::string_view{"bundle"} : std::string_view{"principal"};
  if (args->root().at_key(other)) {
    return refusal(wire::status::invalid, std::format("a {} has no {}", store::to_string(**kind), other));
  }
  auto mapped = required_text(*args, key);
  if (!mapped) {
    return std::unexpected(std::move(mapped.error()));
  }
  auto acts_for = text_arg(*args, "acts_for");
  if (!acts_for) {
    return std::unexpected(std::move(acts_for.error()));
  }
  auto added =
      store::add_actor(target, **kind, *name, *mapped, *acts_for ? std::optional<std::string_view>{**acts_for} : std::nullopt);
  if (!added) {
    return refusal_of(added.error());
  }
  auto out = json::writer{};
  out.begin_object().key("actor");
  write_actor(out, added->first);
  out.key("added").value(added->second).end_object();
  return finished(out);
}

auto change(store::database& target, std::string_view principal, std::string_view args_json, bool granting)
    -> std::expected<std::string, wire::failure> {
  static constexpr auto allowed = std::array<std::string_view, 3>{"name", "kind", "actions"};
  auto                  args    = args_of(args_json, allowed);
  if (!args) {
    return std::unexpected(std::move(args.error()));
  }
  auto manager = manager_of(target, principal);
  if (!manager) {
    return std::unexpected(std::move(manager.error()));
  }
  auto named = named_actor(target, *args);
  if (!named) {
    return std::unexpected(std::move(named.error()));
  }
  auto actions = actions_arg(*args);
  if (!actions) {
    return std::unexpected(std::move(actions.error()));
  }
  auto changed = granting ? store::grant_actions(target, named->actor_id_, *actions, manager->actor_id_)
                          : store::revoke_actions(target, named->actor_id_, *actions);
  if (!changed) {
    return refusal_of(changed.error());
  }
  auto now = reload(target, *named);
  if (!now) {
    return std::unexpected(std::move(now.error()));
  }
  auto out = json::writer{};
  out.begin_object().key("actor");
  write_actor(out, *now);
  out.key(granting ? "granted" : "revoked");
  write_list(out, *changed);
  out.end_object();
  return finished(out);
}

} // namespace

auto actor_operation_reads(std::string_view operation) -> bool {
  return operation == actor_grants_operation || operation == actor_list_operation;
}

auto actor_operation(store::database& target, std::string_view principal, std::string_view operation, std::string_view args_json)
    -> std::expected<std::string, engine::wire::failure> {
  if (operation == actor_grants_operation) {
    return grants(target, principal, args_json);
  }
  if (operation == actor_list_operation) {
    return list(target, principal, args_json);
  }
  if (operation == actor_add_operation) {
    return add(target, principal, args_json);
  }
  if (operation == actor_grant_operation || operation == actor_revoke_operation) {
    return change(target, principal, args_json, operation == actor_grant_operation);
  }
  return refusal(wire::status::unsupported, std::format("no actor operation {:?}", operation.substr(0, 64)));
}

auto open_call_store(std::filesystem::path const& database, bool reads) -> std::expected<store::database, engine::wire::failure> {
  auto const where = store::environment_location(database);
  if (!where) {
    return refusal(wire::status::unavailable, "no store is configured: the database is in memory and CENTURION_STORE is not set",
                   "store_unavailable");
  }
  auto const identity = store::identity_of(database);
  if (reads) {
    auto opened = store::open_reader(*where, identity);
    if (!opened) {
      return refusal_of(opened.error());
    }
    if (!*opened) {
      return refusal(wire::status::unavailable, "the store does not exist yet", "store_unavailable");
    }
    return std::move((*opened)->connection_);
  }
  auto opened = store::open_writer(*where, identity, store::migration_mode::require);
  if (!opened) {
    return refusal_of(opened.error());
  }
  return std::move(*opened);
}

auto operations(std::filesystem::path const& database) -> std::vector<engine::transport::consumer_operation> {
  auto served = std::vector<engine::transport::consumer_operation>{};
  for (auto const name :
       {actor_grants_operation, actor_list_operation, actor_add_operation, actor_grant_operation, actor_revoke_operation}) {
    auto const reads = actor_operation_reads(name);
    served.push_back(engine::transport::consumer_operation{
        .name_    = std::string{name},
        .kind_    = reads ? engine::transport::operation_kind::read : engine::transport::operation_kind::mutation,
        .handler_ = [database, name, reads](engine::transport::operation_context const& context,
                                            std::string_view args_json) -> std::expected<std::string, wire::failure> {
          auto opened = open_call_store(database, reads);
          if (!opened) {
            return std::unexpected(std::move(opened.error()));
          }
          return actor_operation(*opened, context.principal(), name, args_json);
        },
        .stream_ = {}});
  }
  for (auto& each : write_operations(database)) {
    served.push_back(std::move(each));
  }
  for (auto& each : run_operations(database)) {
    served.push_back(std::move(each));
  }
  for (auto& each : workspace_operations(database)) {
    served.push_back(std::move(each));
  }
  return observe_operations(std::move(served));
}

} // namespace centurion::daemon
