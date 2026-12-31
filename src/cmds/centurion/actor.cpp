/// @file
/// @brief `centurion actor list|add|grant|revoke`: the commands over `centuriond`'s
/// `centurion.actor.*` operations.
///
/// Through a daemon (`--daemon auto`, the default, or `join` while one serves the database) each command is one call of
/// the operation, as the invocation's principal. With `--local` or `--daemon never`, refused while a daemon serves the
/// database, it runs the same handler in this process over a store it opens as the other writers do,
/// so the same checks apply: only a person holding `manage` changes actors.
module centurion.cmd.centurion.application;

import std;
import centurion.daemon;
import centurion.engine.commands;
import centurion.engine.commands.handlers.shared;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.wire;
import centurion.store;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
namespace handlers = engine::commands::handlers;
namespace json     = engine::json;

/// The actions a comma-separated list names, such as `comment,ready`.
auto split_actions(std::string_view text) -> std::vector<std::string> {
  auto actions = std::vector<std::string>{};
  for (auto const part : std::views::split(text, ',')) {
    auto word = std::string_view{part.begin(), part.end()};
    while (!word.empty() && word.front() == ' ') {
      word.remove_prefix(1);
    }
    while (!word.empty() && word.back() == ' ') {
      word.remove_suffix(1);
    }
    if (!word.empty()) {
      actions.emplace_back(word);
    }
  }
  return actions;
}

auto text_of(json::value const& root, std::string_view key) -> std::string {
  return root.at_key(key).and_then([](json::value found) { return found.get<std::string>(); }).value_or("");
}

auto list_of(json::value const& root, std::string_view key) -> std::string {
  auto words = std::vector<std::string>{};
  if (auto found = root.at_key(key).and_then([](json::value value) { return value.get_array(); })) {
    for (auto const item : *found) {
      words.push_back(item.get<std::string>().value_or("?"));
    }
  }
  return words.empty() ? std::string{"-"} : std::ranges::to<std::string>(words | std::views::join_with(','));
}

/// One actor on one line: name, kind, what it maps from, whom it acts for when it is delegated, and its grants.
auto actor_line(json::value const& actor) -> std::string {
  auto const kind      = text_of(actor, "kind");
  auto const person    = kind == "person";
  auto const acts_for  = text_of(actor, "acts_for");
  auto const delegated = acts_for.empty() ? std::string{} : std::format("  acts for {}", display(acts_for));
  return std::format("{}  {}  {} {}{}  grants {}", display(text_of(actor, "name")), kind, person ? "principal" : "bundle",
                     display(text_of(actor, person ? "principal" : "bundle")), delegated, list_of(actor, "grants"));
}

auto print(engine::commands::context& invocation, std::string_view operation, std::string_view result) -> exit_code {
  if (invocation.json_) {
    invocation.out_ << result << '\n';
    return exit_code::ok;
  }
  auto document = json::document::parse(result);
  if (!document) {
    invocation.err_ << "error: the result is not JSON\n";
    return exit_code::failure;
  }
  auto const& root = document->root();
  if (operation == daemon::actor_list_operation) {
    if (auto actors = root.at_key("actors").and_then([](json::value value) { return value.get_array(); })) {
      for (auto const actor : *actors) {
        invocation.out_ << actor_line(actor) << '\n';
      }
    }
    return exit_code::ok;
  }
  auto const actor = root.at_key("actor");
  if (!actor) {
    invocation.err_ << "error: the result names no actor\n";
    return exit_code::failure;
  }
  if (operation == daemon::actor_add_operation) {
    auto const added = root.at_key("added").and_then([](json::value value) { return value.get<bool>(); }).value_or(false);
    invocation.out_ << (added ? "added " : "already there: ") << actor_line(*actor) << '\n';
  } else if (operation == daemon::actor_grant_operation) {
    invocation.out_ << "granted " << list_of(root, "granted") << ": " << actor_line(*actor) << '\n';
  } else if (operation == daemon::actor_revoke_operation) {
    invocation.out_ << "revoked " << list_of(root, "revoked") << ": " << actor_line(*actor) << '\n';
  } else {
    invocation.out_ << actor_line(*actor) << '\n';
  }
  return exit_code::ok;
}

/// Runs one actor operation through the daemon or, with `--local` or `--daemon never`, in this process.
auto run_operation(engine::commands::context& invocation, std::optional<std::string_view> key, bool local,
                   std::string_view operation, json::writer& request) -> exit_code {
  auto const reads = daemon::actor_operation_reads(operation);
  if (!reads) {
    request.key("request_key").value(key ? std::string{*key} : engine::crypto::random_hex_token());
  }
  request.end_object();
  auto const args_json = request.finish().value_or("{}");
  if (auto refused = handlers::refuse_local(invocation, local)) {
    return *refused;
  }
  if (handlers::through_daemon(invocation, local)) {
    auto sent = handlers::mutate_through_daemon(invocation, operation, args_json);
    if (!sent) {
      return sent.error();
    }
    if (*sent) {
      return print(invocation, operation, **sent);
    }
    // Under `join` the daemon went away: go ahead in this process, as the engine's commands do.
  }
  auto const answer = [&](store::database& target) {
    auto result = daemon::actor_operation(target, invocation.principal_, operation, args_json);
    if (!result) {
      invocation.err_ << std::format("error: {}: {}\n", engine::wire::to_string(result.error().code_),
                                     display(result.error().message_));
      return result.error().code_ == engine::wire::status::invalid ? exit_code::usage : exit_code::failure;
    }
    return print(invocation, operation, *result);
  };
  // Listing reads the store as it is: only a store that is not there yet is made.
  auto const database = invocation.options_.database_.path_;
  if (auto const where = store::environment_location(database); where && operation == daemon::actor_list_operation) {
    auto opened = store::open_reader(*where, store::identity_of(database));
    if (!opened) {
      invocation.err_ << "error: " << display(opened.error().message()) << '\n';
      return store_exit_code(opened.error());
    }
    if (*opened) {
      return answer((*opened)->connection_);
    }
  }
  auto opened = open_store_writer(database, store_write::action);
  if (!opened) {
    invocation.err_ << "error: " << display(opened.error().message()) << '\n';
    return store_exit_code(opened.error());
  }
  return answer(*opened);
}

} // namespace

auto actor_list(engine::commands::context& invocation, actor_list_arguments const& args) -> engine::commands::exit_code {
  auto request = json::writer{};
  request.begin_object();
  return run_operation(invocation, std::nullopt, args.local_, daemon::actor_list_operation, request);
}

auto actor_add(engine::commands::context& invocation, actor_add_arguments const& args) -> engine::commands::exit_code {
  auto const kind = store::parse_actor_kind(args.kind_);
  if (!kind) {
    invocation.err_ << "error: the kind is person or workflow\n";
    return exit_code::usage;
  }
  auto const person    = *kind == store::actor_kind::person;
  auto const principal = args.for_principal_;
  auto const bundle    = args.bundle_;
  if (person ? (!principal || bundle) : (!bundle || principal)) {
    invocation.err_ << (person ? "error: a person needs --for-principal and has no --bundle\n"
                               : "error: a workflow needs --bundle and has no --for-principal\n");
    return exit_code::usage;
  }
  auto request = json::writer{};
  request.begin_object().key("kind").value(store::to_string(*kind)).key("name").value(args.name_);
  if (args.acts_for_ && !person) {
    invocation.err_ << "error: only a person is delegated: --acts-for takes no workflow\n";
    return exit_code::usage;
  }
  request.key(person ? "principal" : "bundle").value(person ? *principal : *bundle);
  if (args.acts_for_) {
    request.key("acts_for").value(*args.acts_for_);
  }
  return run_operation(invocation, args.key_, args.local_, daemon::actor_add_operation, request);
}

namespace {

auto change_actions(engine::commands::context& invocation, actor_change_arguments const& args, std::string_view operation)
    -> exit_code {
  auto const actions = split_actions(args.actions_);
  if (actions.empty()) {
    invocation.err_ << "error: name at least one action, such as comment,ready\n";
    return exit_code::usage;
  }
  auto request = json::writer{};
  request.begin_object().key("name").value(args.name_);
  if (args.kind_) {
    request.key("kind").value(*args.kind_);
  }
  request.key("actions").begin_array();
  for (auto const& action : actions) {
    request.value(action);
  }
  request.end_array();
  return run_operation(invocation, args.key_, args.local_, operation, request);
}

} // namespace

auto actor_grant(engine::commands::context& invocation, actor_change_arguments const& args) -> engine::commands::exit_code {
  return change_actions(invocation, args, daemon::actor_grant_operation);
}

auto actor_revoke(engine::commands::context& invocation, actor_change_arguments const& args) -> engine::commands::exit_code {
  return change_actions(invocation, args, daemon::actor_revoke_operation);
}

} // namespace centurion::cmd::centurion
