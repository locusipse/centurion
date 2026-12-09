/// @file
/// @brief The gate and steering commands (ADR-0089): `gate list`, `gate approve`, `gate reject` and `steer`.
///
/// A gate is one engine `question` interaction whose prompt is `[gate <name>] <summary>`. A gate is answered by its
/// interaction id, so an answer settles only the gate it names. The commands list and answer through the daemon when one
/// serves the database (`engine::client`) and in-process otherwise. Steering is always in-process, through
/// `runtime::signal`, as `run signal` does: the engine has no `run.signal` operation on the wire.
///
/// `by` in an answer or a note is the acting principal and nothing else: there is no `--by` flag. It is a copy that the
/// workflow reads as `by_claimed`, and not an authority, until the daemon stamps actors.
module centurion.cmd.centurion.application;

import std;
import centurion.engine.cli;
import centurion.engine.client;
import centurion.engine.commands;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.transport;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
using engine::json::value;

// The signal `wf.steering()` reads (ADR-0089 section 4); lua/workflow.lua exports the same name as `wf.STEER_SIGNAL`.
constexpr std::string_view steer_signal = "centurion.steer";

constexpr std::string_view gate_prefix   = "[gate ";
constexpr std::size_t      gate_name_max = 64;
// The longest steering note: well inside the engine's 64 KiB payload bound, even with every character escaped.
constexpr std::size_t note_max = 8 * 1024;
// The most levels walked from a run to a named ancestor: a corrupt parent chain ends the walk.
constexpr std::size_t tree_depth_max = 256;

// One pending interaction.
struct row {
  std::string id_;
  std::string run_id_;
  std::string type_;
  std::string prompt_;
};

// A run the principal owns.
struct run_info {
  std::string parent_; ///< The parent run, or empty for a root.
};

struct failure {
  std::string message_;
  exit_code   code_{exit_code::failure};
};

template <typename T> using result = std::expected<T, failure>;

// What an answer did.
struct answered {
  std::string id_;
  std::string run_id_;
  bool        replayed_{};
  bool        achieved_{}; ///< The same answer was already there: this request settled nothing.
  bool        released_{}; ///< The run became runnable.
};

// Where gates are listed and answered: a daemon over its socket, or the runtime in this process.
class source {
public:
  virtual ~source()                                                                                         = default;
  virtual auto pending() -> result<std::vector<row>>                                                        = 0;
  virtual auto run(std::string_view id) -> result<std::optional<run_info>>                                  = 0;
  virtual auto answer(std::string_view id, std::string_view text, std::string_view key) -> result<answered> = 0;
};

auto failed(std::string message, exit_code code = exit_code::failure) -> failure {
  return failure{.message_ = std::move(message), .code_ = code};
}

auto field(value object, std::string_view key) -> std::string {
  return object.at_key(key).and_then([](value item) { return item.get<std::string>(); }).value_or("");
}

auto type_name(engine::store::interaction_type type) -> std::string {
  switch (type) {
  case engine::store::interaction_type::question:
    return "question";
  case engine::store::interaction_type::approval:
    return "approval";
  case engine::store::interaction_type::choice:
    return "choice";
  }
  return "unknown";
}

// The runtime in this process: the database file is opened directly.
class local_source final : public source {
  engine::runtime::runtime _host;
  std::string              _principal;

public:
  local_source(engine::runtime::runtime host, std::string principal) : _host(std::move(host)), _principal(std::move(principal)) {
  }

  auto pending() -> result<std::vector<row>> override {
    constexpr std::size_t page_size = 100;
    auto                  found     = std::vector<row>{};
    auto                  after     = std::optional<engine::store::interaction_cursor>{};
    while (true) {
      auto page =
          _host.interactions().page(engine::store::interaction_page_request{.principal_   = _principal,
                                                                            .lineage_ref_ = std::nullopt,
                                                                            .status_ = engine::store::interaction_status::pending,
                                                                            .after_  = after,
                                                                            .limit_  = page_size});
      if (!page) {
        return std::unexpected(failed(std::string{page.error().message()}));
      }
      auto const full = page->size() == page_size;
      if (!page->empty()) {
        after = engine::store::interaction_cursor{.requested_at_ = page->back().requested_at_, .id_ = page->back().id_};
      }
      for (auto& item : *page) {
        found.push_back({std::move(item.id_), std::move(item.run_id_), type_name(item.type_), std::move(item.prompt_)});
      }
      if (!full) {
        return found;
      }
    }
  }

  auto run(std::string_view id) -> result<std::optional<run_info>> override {
    auto read = _host.workflows().run(id);
    if (!read) {
      return std::unexpected(failed(std::string{read.error().message()}));
    }
    if (!*read) {
      return std::optional<run_info>{};
    }
    auto owners = _host.workflows().run_principals(id);
    if (!owners) {
      return std::unexpected(failed(std::string{owners.error().message()}));
    }
    // A run the principal does not own is absent, as the engine treats it everywhere.
    if (!std::ranges::contains(*owners, _principal)) {
      return std::optional<run_info>{};
    }
    return std::optional{run_info{.parent_ = (**read).parent_run_id_.value_or("")}};
  }

  auto answer(std::string_view id, std::string_view text, std::string_view key) -> result<answered> override {
    auto response = engine::json::writer{}.value(text).finish();
    if (!response) {
      return std::unexpected(
          failed(std::format("the answer cannot be encoded: {}", response.error().message()), exit_code::usage));
    }
    auto const digest = engine::crypto::sha256_hex(*response);
    auto       reply  = _host.interactions().answer(engine::store::interaction_answer_request{
        .lineage_ref_           = std::nullopt,
        .interaction_id_        = std::string{id},
        .response_json_         = *response,
        .response_sha256_       = digest,
        .expected_run_sequence_ = std::nullopt,
        .event_id_              = _host.new_identifier(),
        .correlation_id_        = std::string{id},
        .answered_at_           = engine::runtime::utc_now(),
        .request_ = engine::store::request_identity{.scope_ = _principal,
                                                    .key_   = key.empty() ? _host.new_identifier() : std::string{key},
                                                    .operation_digest_ =
                                                        engine::crypto::sha256_hex(std::format("answer\n{}\n\n{}", id, digest))},
    });
    if (!reply) {
      auto const& cause = reply.error();
      return std::unexpected(failed(std::string{cause.message()}, cause.code() == engine::store::error_code::invalid_data
                                                                      ? exit_code::usage
                                                                      : exit_code::failure));
    }
    return answered{.id_       = reply->value_.id_,
                    .run_id_   = reply->value_.run_id_,
                    .replayed_ = reply->replayed_,
                    .achieved_ = reply->achieved_state_,
                    .released_ = reply->released_};
  }
};

auto client_failure(engine::client::error const& cause) -> failure {
  return failed(std::string{cause.message()},
                cause.code() == engine::client::error_code::invalid ? exit_code::usage : exit_code::failure);
}

// The daemon that serves the database, over its socket, as the invocation's principal.
class daemon_source final : public source {
  engine::client::connection _daemon;

public:
  explicit daemon_source(engine::client::connection daemon) : _daemon(std::move(daemon)) {
  }

  auto pending() -> result<std::vector<row>> override {
    auto reply = _daemon.call("interaction.list", "{}");
    if (!reply) {
      return std::unexpected(client_failure(reply.error()));
    }
    auto doc  = engine::json::document::parse(*reply);
    auto list = doc ? doc->at_key("interactions").and_then([](value v) { return v.get_array(); }) : std::unexpected(doc.error());
    if (!list) {
      return std::unexpected(failed("the daemon's interaction list is malformed"));
    }
    auto found = std::vector<row>{};
    for (auto item : *list) {
      found.push_back({field(item, "id"), field(item, "run_id"), field(item, "type"), field(item, "prompt")});
    }
    return found;
  }

  auto run(std::string_view id) -> result<std::optional<run_info>> override {
    auto request = engine::json::writer{}.begin_object().key("run_id").value(id).end_object().finish();
    if (!request) {
      return std::unexpected(failed("the run identifier cannot be encoded", exit_code::usage));
    }
    auto reply = _daemon.call("run.get", *request);
    if (!reply) {
      if (reply.error().code() == engine::client::error_code::not_found) {
        return std::optional<run_info>{};
      }
      return std::unexpected(client_failure(reply.error()));
    }
    auto doc = engine::json::document::parse(*reply);
    if (!doc) {
      return std::unexpected(failed("the daemon's run snapshot is malformed"));
    }
    auto parent = doc->at_pointer("/run/parent_run_id").and_then([](value v) { return v.get<std::string>(); });
    return std::optional{run_info{.parent_ = parent.value_or("")}};
  }

  auto answer(std::string_view id, std::string_view text, std::string_view key) -> result<answered> override {
    auto request = engine::json::writer{}
                       .begin_object()
                       .key("interaction_id")
                       .value(id)
                       .key("answer")
                       .value(text)
                       .key("request_key")
                       .value(key)
                       .end_object()
                       .finish();
    if (!request) {
      return std::unexpected(
          failed(std::format("the answer cannot be encoded: {}", request.error().message()), exit_code::usage));
    }
    auto reply = _daemon.call("interaction.answer", *request);
    if (!reply) {
      return std::unexpected(client_failure(reply.error()));
    }
    auto doc = engine::json::document::parse(*reply);
    if (!doc) {
      return std::unexpected(failed("the daemon's answer is malformed"));
    }
    auto flag = [&](std::string_view name) {
      return doc->at_key(name).and_then([](value v) { return v.get<bool>(); }).value_or(false);
    };
    return answered{.id_       = field(doc->root(), "id"),
                    .run_id_   = field(doc->root(), "run_id"),
                    .replayed_ = flag("replayed"),
                    .achieved_ = field(doc->root(), "outcome") == "achieved",
                    .released_ = flag("released")};
  }
};

// A request key for a mutation that was given none: random, so a repeat of the command is a new request.
auto new_key() -> std::string {
  auto device = std::random_device{};
  return std::format("gate-{:08x}{:08x}{:08x}", device(), device(), device());
}

auto open_source(engine::commands::context& invocation) -> result<std::unique_ptr<source>> {
  auto const& database = invocation.options_.database_.path_;
  if (engine::transport::served_by(database)) {
    auto daemon = engine::client::connection::open(engine::transport::socket_path(database),
                                                   {.scope_ = invocation.principal_, .client_ = "centurion-gate"});
    if (!daemon) {
      return std::unexpected(client_failure(daemon.error()));
    }
    return std::make_unique<daemon_source>(std::move(*daemon));
  }
  auto host = engine::runtime::runtime::open(invocation.options_);
  if (!host) {
    return std::unexpected(failed(std::string{host.error().message()}));
  }
  return std::make_unique<local_source>(std::move(*host), invocation.principal_);
}

auto fail(engine::commands::context& invocation, failure const& cause) -> exit_code {
  invocation.err_ << "error: " << display(cause.message_) << '\n';
  return cause.code_;
}

auto usage(engine::commands::context& invocation, std::string_view message) -> exit_code {
  invocation.err_ << "error: " << display(message) << '\n';
  return exit_code::usage;
}

// Whether @p run is @p ancestor or lies below it, walking up the parent runs the principal owns.
auto within(source& from, std::string_view run, std::string_view ancestor,
            std::map<std::string, std::string, std::less<>>& parents) -> result<bool> {
  auto current = std::string{run};
  for (std::size_t depth = 0; depth < tree_depth_max; ++depth) {
    if (current == ancestor) {
      return true;
    }
    auto known = parents.find(current);
    if (known == parents.end()) {
      auto info = from.run(current);
      if (!info) {
        return std::unexpected(info.error());
      }
      known = parents.emplace(current, *info ? (**info).parent_ : std::string{}).first;
    }
    if (known->second.empty()) {
      return false;
    }
    current = known->second;
  }
  return false;
}

// The pending interactions in the run's tree: the run itself and every descendant.
auto in_tree(source& from, std::string_view run) -> result<std::vector<row>> {
  auto all = from.pending();
  if (!all) {
    return std::unexpected(all.error());
  }
  auto parents = std::map<std::string, std::string, std::less<>>{};
  auto found   = std::vector<row>{};
  for (auto& item : *all) {
    auto inside = within(from, item.run_id_, run, parents);
    if (!inside) {
      return std::unexpected(inside.error());
    }
    if (*inside) {
      found.push_back(std::move(item));
    }
  }
  return found;
}

// The gate a question's prompt names, or empty: the exact prefix `[gate <name>] ` on a question.
auto gate_of(row const& item) -> std::optional<std::string_view> {
  return item.type_ == "question" ? gate_name(item.prompt_) : std::nullopt;
}

auto summary_of(row const& item) -> std::string_view {
  auto const name = gate_of(item);
  return name ? std::string_view{item.prompt_}.substr(gate_prefix.size() + name->size() + 2) : std::string_view{item.prompt_};
}

// What `gate approve|reject` was asked to settle.
struct chosen {
  std::string id_;
  std::string gate_; ///< The gate's name, or empty when the id names no pending interaction.
  std::string run_id_;
  bool        resolved_{}; ///< The target was a run and the command resolved it to this id.
};

auto describe(row const& item) -> std::string {
  return std::format("{}  run {}  gate {}", item.id_, item.run_id_, gate_of(item).value_or("?"));
}

// Resolves a target: an interaction id, or a run with exactly one pending gate in its tree (matching @p name when given).
auto resolve(source& from, std::string_view target, std::optional<std::string> const& name) -> result<chosen> {
  auto all = from.pending();
  if (!all) {
    return std::unexpected(all.error());
  }
  if (auto const hit = std::ranges::find(*all, target, &row::id_); hit != all->end()) {
    auto const gate = gate_of(*hit);
    if (!gate) {
      return std::unexpected(
          failed(std::format("interaction {} is not a gate: answer it with `interaction answer`", target), exit_code::usage));
    }
    if (name && *name != *gate) {
      return std::unexpected(failed(std::format("interaction {} is gate {}, not {}", target, *gate, *name), exit_code::usage));
    }
    return chosen{.id_ = hit->id_, .gate_ = std::string{*gate}, .run_id_ = hit->run_id_, .resolved_ = false};
  }
  auto info = from.run(target);
  if (!info) {
    return std::unexpected(info.error());
  }
  if (!*info) {
    if (name) {
      return std::unexpected(failed(std::format("run {} not found", target)));
    }
    // Neither a pending interaction nor a run: a stale id. The engine refuses it, and never lands it on another gate.
    return chosen{.id_ = std::string{target}, .gate_ = {}, .run_id_ = {}, .resolved_ = false};
  }
  auto tree = in_tree(from, target);
  if (!tree) {
    return std::unexpected(tree.error());
  }
  auto matches = std::vector<row const*>{};
  for (auto const& item : *tree) {
    if (auto const gate = gate_of(item); gate && (!name || *name == *gate)) {
      matches.push_back(&item);
    }
  }
  if (matches.size() == 1) {
    auto const& item = *matches.front();
    return chosen{.id_ = item.id_, .gate_ = std::string{*gate_of(item)}, .run_id_ = item.run_id_, .resolved_ = true};
  }
  auto message = std::string{};
  if (matches.empty()) {
    message = std::format("run {} has no pending gate{}", target, name ? std::format(" named {}", *name) : std::string{});
  } else {
    message = std::format("run {} has {} pending gates; name one by its interaction id:", target, matches.size());
    for (auto const* item : matches) {
      message += "\n  " + describe(*item);
    }
  }
  return std::unexpected(failed(std::move(message), exit_code::usage));
}

// The answer text the workflow reads: a JSON object whose `by` is the principal.
auto answer_text(std::string_view decision, std::optional<std::string> const& reason, std::string_view principal,
                 std::string_view id) -> std::string {
  auto out = engine::json::writer{};
  out.begin_object().key("decision").value(decision);
  if (reason) {
    out.key("reason").value(std::string_view{*reason});
  }
  out.key("by").value(principal).key("interaction_id").value(id).end_object();
  return out.finish().value_or("{}");
}

auto settle_gate(engine::cli::arguments const& args, engine::commands::context& invocation, bool approve) -> exit_code {
  auto const target = *args.value("target");
  auto const name   = args.value("gate");
  auto       reason = args.value(approve ? "note" : "reason");
  if (name && !gate_name(std::format("[gate {}] x", *name))) {
    return usage(invocation, "--gate takes 1 to 64 of a-z, 0-9, '.', '_' and '-'");
  }
  if (reason && reason->empty()) {
    return usage(invocation, approve ? "--note is empty" : "--reason is empty");
  }
  if (!approve && !reason) {
    return usage(invocation, "a reject needs its reason: --reason TEXT");
  }
  auto from = open_source(invocation);
  if (!from) {
    return fail(invocation, from.error());
  }
  auto picked = resolve(**from, target, name);
  if (!picked) {
    return fail(invocation, picked.error());
  }
  if (picked->resolved_) {
    // The id the target resolved to, before anything is answered.
    if (!invocation.json_) {
      invocation.out_ << std::format("resolved gate {} to interaction {} (run {})\n", display(picked->gate_), picked->id_,
                                     picked->run_id_);
    }
  }
  auto const key  = args.value("key").value_or("");
  auto const text = answer_text(approve ? "approve" : "reject", reason, invocation.principal_, picked->id_);
  auto const done = (*from)->answer(picked->id_, text, key.empty() ? new_key() : key);
  if (!done) {
    return fail(invocation, done.error());
  }
  // Settling a gate that was already settled the same way changes nothing: say so, and refuse.
  if (done->achieved_ && !done->replayed_) {
    return fail(invocation, failed(std::format("interaction {} was already answered", picked->id_)));
  }
  auto const decision = approve ? "approve" : "reject";
  if (invocation.json_) {
    auto out = engine::json::writer{};
    out.begin_object().key("id").value(done->id_).key("run_id").value(done->run_id_).key("gate");
    if (picked->gate_.empty()) {
      out.null();
    } else {
      out.value(std::string_view{picked->gate_});
    }
    out.key("decision").value(decision).key("outcome").value(done->replayed_ ? "replayed" : "answered");
    out.key("resolved").value(picked->resolved_).key("released").value(done->released_).end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  invocation.out_ << std::format("{}  {}  {}{}\n", done->id_, decision, done->replayed_ ? "replayed" : "answered",
                                 done->released_ ? std::format("  run {} is runnable", done->run_id_) : std::string{});
  return exit_code::ok;
}

} // namespace

/// @cond implementation
auto display(std::string_view text) -> std::string {
  if (std::ranges::all_of(text, [](char c) { return c >= 32 && c <= 126; })) {
    return std::string{text};
  }
  auto quoted = std::format("{:?}", text);
  return quoted.substr(1, quoted.size() - 2);
}

auto gate_name(std::string_view prompt) -> std::optional<std::string_view> {
  if (!prompt.starts_with(gate_prefix)) {
    return std::nullopt;
  }
  auto const rest = prompt.substr(gate_prefix.size());
  auto const end  = rest.find(']');
  if (end == std::string_view::npos || end < 1 || end > gate_name_max || rest.substr(end).substr(0, 2) != "] ") {
    return std::nullopt;
  }
  auto const name  = rest.substr(0, end);
  auto const valid = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'; };
  if (!std::ranges::all_of(name, valid)) {
    return std::nullopt;
  }
  return name;
}

auto gate_list(engine::cli::arguments const& args, engine::commands::context& invocation) -> exit_code {
  auto const target = *args.value("run");
  auto       from   = open_source(invocation);
  if (!from) {
    return fail(invocation, from.error());
  }
  auto info = (*from)->run(target);
  if (!info) {
    return fail(invocation, info.error());
  }
  if (!*info) {
    return fail(invocation, failed(std::format("workflow run {} not found", target)));
  }
  auto found = in_tree(**from, target);
  if (!found) {
    return fail(invocation, found.error());
  }
  if (invocation.json_) {
    auto out = engine::json::writer{};
    out.begin_array();
    for (auto const& item : *found) {
      auto const gate = gate_of(item);
      out.begin_object().key("id").value(item.id_).key("run_id").value(item.run_id_).key("type").value(item.type_);
      out.key("gate");
      if (gate) {
        out.value(*gate);
      } else {
        out.null();
      }
      out.key("summary");
      if (gate) {
        out.value(summary_of(item));
      } else {
        out.null();
      }
      out.key("prompt").value(item.prompt_).end_object();
    }
    out.end_array();
    invocation.out_ << out.finish().value_or("[]") << '\n';
    return exit_code::ok;
  }
  for (auto const& item : *found) {
    if (auto const gate = gate_of(item)) {
      invocation.out_ << std::format("{}  run {}  gate {}   {}\n", item.id_, item.run_id_, *gate, display(summary_of(item)));
    } else {
      invocation.out_ << std::format("{}  run {}  not a gate ({})   {}\n", item.id_, item.run_id_, item.type_,
                                     display(item.prompt_));
    }
  }
  return exit_code::ok;
}

auto gate_approve(engine::cli::arguments const& args, engine::commands::context& invocation) -> exit_code {
  return settle_gate(args, invocation, true);
}

auto gate_reject(engine::cli::arguments const& args, engine::commands::context& invocation) -> exit_code {
  return settle_gate(args, invocation, false);
}

auto steer(engine::cli::arguments const& args, engine::commands::context& invocation) -> exit_code {
  auto const note = *args.value("note");
  if (note.empty()) {
    return usage(invocation, "the note is empty");
  }
  if (note.size() > note_max) {
    return usage(invocation, std::format("the note is longer than {} bytes", note_max));
  }
  auto payload = engine::json::writer{}
                     .begin_object()
                     .key("note")
                     .value(std::string_view{note})
                     .key("by")
                     .value(invocation.principal_)
                     .end_object()
                     .finish();
  if (!payload) {
    return usage(invocation, std::format("the note cannot be encoded: {}", payload.error().message()));
  }
  // Always in-process: the engine has no run.signal operation on the wire (ADR-0089 section 6).
  auto host = engine::runtime::runtime::open(invocation.options_);
  if (!host) {
    invocation.err_ << "error: " << display(host.error().message()) << '\n';
    return exit_code::failure;
  }
  auto sent = host->signal(engine::runtime::signal_send{.run_id_       = *args.value("run"),
                                                        .name_         = std::string{steer_signal},
                                                        .payload_json_ = *payload,
                                                        .principal_    = invocation.principal_,
                                                        .lineage_ref_  = std::nullopt,
                                                        .request_key_  = args.value("key").value_or(new_key())});
  if (!sent) {
    auto message = std::string{sent.error().message()};
    // A durable refusal's message is "<code>\n<message>"; print it on one line.
    if (auto const split = message.find('\n'); split != std::string::npos) {
      message.replace(split, 1, ": ");
    }
    invocation.err_ << "error: " << display(message) << '\n';
    return sent.error().code() == engine::runtime::error_code::invalid ? exit_code::usage : exit_code::failure;
  }
  auto const outcome = sent->delivered_ ? "delivered" : "queued";
  if (invocation.json_) {
    auto out = engine::json::writer{};
    out.begin_object().key("signal_id").value(sent->signal_id_).key("ordinal").value(sent->ordinal_);
    out.key("outcome").value(outcome).key("replayed").value(sent->replayed_).end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  invocation.out_ << std::format("{}  ordinal {}  {}{}\n", sent->signal_id_, sent->ordinal_, outcome,
                                 sent->replayed_ ? "  (replayed)" : "");
  return exit_code::ok;
}
/// @endcond

} // namespace centurion::cmd::centurion
