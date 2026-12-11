/// @file
/// @brief `centurion actor list|add|grant|revoke` (ADR-0101 section 5): the commands over `centuriond`'s
/// `centurion.actor.*` operations.
///
/// Through a daemon (`--daemon auto`, the default, or `join` while one serves the database) each command is one call of
/// the operation, as the invocation's principal. With `--local` or `--daemon never`, refused while a daemon serves the
/// database, it runs the same handler in this process over a store it opens as the other writers do (ADR-0094 section 0),
/// so the same checks apply: only a person holding `manage` changes actors.
module centurion.cmd.centurion.application;

import std;
import centurion.daemon;
import centurion.engine.cli;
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

/// One actor on one line: name, kind, what it maps from, and its grants.
auto actor_line(json::value const& actor) -> std::string {
  auto const kind   = text_of(actor, "kind");
  auto const person = kind == "person";
  return std::format("{}  {}  {} {}  grants {}", display(text_of(actor, "name")), kind, person ? "principal" : "bundle",
                     display(text_of(actor, person ? "principal" : "bundle")), list_of(actor, "grants"));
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
auto run_operation(engine::cli::arguments const& args, engine::commands::context& invocation, std::string_view operation,
                   json::writer& request) -> exit_code {
  auto const reads = daemon::actor_operation_reads(operation);
  if (!reads) {
    request.key("request_key").value(args.value("key").value_or(engine::crypto::random_hex_token()));
  }
  request.end_object();
  auto const args_json = request.finish().value_or("{}");
  auto const local     = args.flag("local");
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
  auto opened = open_store_writer(invocation.options_.database_.path_, store_write::action);
  if (!opened) {
    invocation.err_ << "error: " << display(opened.error().message()) << '\n';
    return store_exit_code(opened.error());
  }
  auto result = daemon::actor_operation(*opened, invocation.principal_, operation, args_json);
  if (!result) {
    invocation.err_ << std::format("error: {}: {}\n", engine::wire::to_string(result.error().code_),
                                   display(result.error().message_));
    return result.error().code_ == engine::wire::status::invalid ? exit_code::usage : exit_code::failure;
  }
  return print(invocation, operation, *result);
}

} // namespace

auto actor_list(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code {
  auto request = json::writer{};
  request.begin_object();
  return run_operation(args, invocation, daemon::actor_list_operation, request);
}

auto actor_add(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code {
  auto const kind = store::parse_actor_kind(args.value("kind").value_or(""));
  if (!kind) {
    invocation.err_ << "error: the kind is person or workflow\n";
    return exit_code::usage;
  }
  auto const person    = *kind == store::actor_kind::person;
  auto const principal = args.value("for-principal");
  auto const bundle    = args.value("bundle");
  if (person ? (!principal || bundle) : (!bundle || principal)) {
    invocation.err_ << (person ? "error: a person needs --for-principal and has no --bundle\n"
                               : "error: a workflow needs --bundle and has no --for-principal\n");
    return exit_code::usage;
  }
  auto request = json::writer{};
  request.begin_object().key("kind").value(store::to_string(*kind)).key("name").value(*args.value("name"));
  request.key(person ? "principal" : "bundle").value(person ? *principal : *bundle);
  return run_operation(args, invocation, daemon::actor_add_operation, request);
}

namespace {

auto change_actions(engine::cli::arguments const& args, engine::commands::context& invocation, std::string_view operation)
    -> exit_code {
  auto const actions = split_actions(args.value("actions").value_or(""));
  if (actions.empty()) {
    invocation.err_ << "error: name at least one action, such as comment,ready\n";
    return exit_code::usage;
  }
  auto request = json::writer{};
  request.begin_object().key("name").value(*args.value("name"));
  if (auto const kind = args.value("kind")) {
    request.key("kind").value(*kind);
  }
  request.key("actions").begin_array();
  for (auto const& action : actions) {
    request.value(action);
  }
  request.end_array();
  return run_operation(args, invocation, operation, request);
}

} // namespace

auto actor_grant(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code {
  return change_actions(args, invocation, daemon::actor_grant_operation);
}

auto actor_revoke(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code {
  return change_actions(args, invocation, daemon::actor_revoke_operation);
}

} // namespace centurion::cmd::centurion
