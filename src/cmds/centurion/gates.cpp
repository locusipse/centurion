/// @file
/// @brief The gate and steering commands: `gate list`, `gate approve`, `gate reject` and
/// `steer`.
///
/// A gate is recorded in Centurion's store by the workflow that opens it (its name, summary and the decisions it accepts)
/// and asked as one engine `question` interaction whose prompt is the fixed reference `centurion gate <key>`. A command
/// finds a gate by the run that opened it and by exact equality of the interaction's prompt with that reference; it never
/// parses a prompt. `gate list` reads the store, and asks the engine only which gates are pending and which runs the
/// principal owns, through the daemon when one serves the database (`engine::client`) and in-process otherwise.
///
/// `gate approve|reject` and `steer` are `centuriond`'s write operations `centurion.gate.answer` and `centurion.steer`:
/// through the daemon when one serves the database (the actor and grant check, the store row with its action record, then
/// the answer or the signal as the caller, with a decision and ids only), and with `--local`, or when no daemon serves, the
/// same handler in this process over the runtime. The CLI writes the store itself only on that in-process route, a known
/// gap the daemon's checks do not cover.
module;

#include <unistd.h>

module centurion.cmd.centurion.application;

import std;
import centurion.daemon;
import centurion.engine.client;
import centurion.engine.commands;
import centurion.engine.commands.handlers.shared;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.transport;
import centurion.engine.wire;
import centurion.host.grant_list;
import centurion.store;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
namespace handlers = engine::commands::handlers;
using engine::json::value;

constexpr std::string_view gate_reference_prefix = "centurion gate ";
constexpr std::size_t      gate_name_max         = 64;
// The longest steering note: well inside the engine's 64 KiB payload bound, even with every character escaped.
constexpr std::size_t note_max = store::max_note_bytes;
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
  bool        settled_{}; ///< The engine refused the request as `conflict` or `invalid_state`.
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

// The question a held start waits with is an approval the engine asks, under the gate's reference.
auto asks_to_start(row const& item) -> bool {
  return item.type_ == "approval" && item.prompt_ == host::grant_list::gate_prompt;
}

// What a person types when asked at the terminal; none when there is no terminal to ask at.
auto ask_at_terminal(std::ostream& out, std::string_view question) -> std::optional<std::string> {
  if (::isatty(STDIN_FILENO) == 0 || ::isatty(STDERR_FILENO) == 0) {
    return std::nullopt;
  }
  out << question << "\n\nType yes to approve: " << std::flush;
  auto line = std::string{};
  return std::getline(std::cin, line) ? std::optional{line} : std::optional{std::string{}};
}

// The test seam of `set_approval_prompt`.
approval_prompt_type approval_prompt;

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
      auto refused      = failed(std::string{cause.message()},
                                 cause.code() == engine::store::error_code::invalid_data ? exit_code::usage : exit_code::failure);
      refused.settled_ =
          cause.code() == engine::store::error_code::conflict || cause.code() == engine::store::error_code::invalid_state;
      return std::unexpected(std::move(refused));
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
      // The daemon reports a conflict and an illegal state alike as `conflict`.
      auto refused     = client_failure(reply.error());
      refused.settled_ = reply.error().code() == engine::client::error_code::conflict;
      return std::unexpected(std::move(refused));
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

// A name `--gate` takes: 1 to 64 of a-z, 0-9, '.', '_' and '-'.
auto valid_gate_name(std::string_view name) -> bool {
  auto const valid = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'; };
  return !name.empty() && name.size() <= gate_name_max && std::ranges::all_of(name, valid);
}

// The runs a gate lookup has walked: a run's parent, and its root, through the runs the principal owns.
class lineage {
  source&                                         _from;
  std::map<std::string, std::string, std::less<>> _parents;

public:
  explicit lineage(source& from) : _from(from) {
  }

  // Whether @p run is @p ancestor or lies below it.
  auto contains(std::string_view ancestor, std::string_view run) -> result<bool> {
    return within(_from, run, ancestor, _parents);
  }

  // The root run of @p run's tree: the first run on the way up that has no parent. A run the principal does not own ends
  // the walk, so it is its own root.
  auto root_of(std::string_view run) -> result<std::string> {
    auto current = std::string{run};
    for (std::size_t depth = 0; depth < tree_depth_max; ++depth) {
      auto known = _parents.find(current);
      if (known == _parents.end()) {
        auto info = _from.run(current);
        if (!info) {
          return std::unexpected(info.error());
        }
        known = _parents.emplace(current, *info ? (**info).parent_ : std::string{}).first;
      }
      if (known->second.empty()) {
        return current;
      }
      current = known->second;
    }
    return current;
  }
};

// The gates Centurion's store records, found for the interactions the engine says are pending. The store may be absent
// (nothing recorded yet): then no interaction is a gate.
class gate_book {
  lineage                                                             _lineage;
  store::database*                                                    _store;
  std::map<std::string, std::vector<store::stored_gate>, std::less<>> _rows;

public:
  gate_book(source& from, store::database* connection) : _lineage(from), _store(connection) {
  }

  auto tree() -> lineage& {
    return _lineage;
  }

  // The gates recorded under the root run @p root, oldest first.
  auto rows(std::string const& root) -> result<std::vector<store::stored_gate> const*> {
    if (_store == nullptr) {
      static auto const none = std::vector<store::stored_gate>{};
      return &none;
    }
    if (auto const known = _rows.find(root); known != _rows.end()) {
      return &known->second;
    }
    auto listed = store::list_gates(*_store, root);
    if (!listed) {
      return std::unexpected(failed(std::string{listed.error().message()}));
    }
    return &_rows.emplace(root, std::move(*listed)).first->second;
  }

  // The gate a pending interaction is, or null: a question of the run that opened the gate whose prompt is exactly the gate's
  // reference. Nothing is parsed.
  auto find(row const& item) -> result<store::stored_gate const*> {
    if (item.type_ != "question" && !asks_to_start(item)) {
      return nullptr;
    }
    auto root = _lineage.root_of(item.run_id_);
    if (!root) {
      return std::unexpected(root.error());
    }
    auto recorded = rows(*root);
    if (!recorded) {
      return std::unexpected(recorded.error());
    }
    for (auto const& gate : **recorded) {
      if (gate.gate_run_id_ == item.run_id_ && gate_reference(gate.gate_key_) == item.prompt_) {
        return &gate;
      }
    }
    return nullptr;
  }
};

// Approving a held start widens what runs may do on this machine, so a person types yes to it at a terminal, having
// read what is asked. A rejection asks nothing.
auto confirm_start(engine::commands::context& invocation, gate_answer_arguments const& args) -> std::optional<exit_code> {
  auto from = open_source(invocation);
  if (!from) {
    return fail(invocation, from.error());
  }
  auto pending = (*from)->pending();
  if (!pending) {
    return fail(invocation, pending.error());
  }
  auto const held = std::ranges::find_if(*pending, [&](row const& item) {
    return asks_to_start(item) && (item.id_ == args.target_ || item.run_id_ == args.target_) &&
           (!args.gate_ || *args.gate_ == host::grant_list::gate_name);
  });
  if (held == pending->end()) {
    return std::nullopt;
  }
  auto const where = store::environment_location(invocation.options_.database_.path_);
  if (!where) {
    return fail(invocation, failed("no store configured: the database is in memory and CENTURION_STORE is not set"));
  }
  auto recorded = store::open_reader(*where, store::identity_of(invocation.options_.database_.path_));
  if (!recorded) {
    return fail(invocation, failed(std::string{recorded.error().message()}));
  }
  auto const shown = *recorded
                         ? store::get_gate((*recorded)->connection_, held->run_id_, held->run_id_, host::grant_list::gate_key)
                         : std::expected<std::optional<store::stored_gate>, store::error>{};
  if (!shown) {
    return fail(invocation, failed(std::string{shown.error().message()}));
  }
  if (!*shown) {
    return fail(invocation, failed("the question of this held start is not recorded; reject it and start the run again"));
  }
  auto const typed = typed_approval(invocation.err_, (**shown).content_.summary_);
  if (!typed) {
    return fail(invocation, failed(std::format("a held start is approved at a terminal, by typing yes: run `centurion gate "
                                               "approve {}` in one. Nothing was approved",
                                               held->id_)));
  }
  if (*typed != "yes") {
    return fail(invocation, failed("not approved: the answer was not yes. The question stays open"));
  }
  return std::nullopt;
}

// Runs one of `centuriond`'s write operations: through the daemon when one serves the database, else, or with
// `--local`, the same handler in this process over the runtime, after the store's identity check.
auto run_write(engine::commands::context& invocation, bool local, std::string_view operation, std::string const& args_json)
    -> std::expected<std::string, exit_code> {
  if (auto refused = handlers::refuse_local(invocation, local)) {
    return std::unexpected(*refused);
  }
  if (handlers::through_daemon(invocation, local)) {
    auto sent = handlers::mutate_through_daemon(invocation, operation, args_json);
    if (!sent) {
      return std::unexpected(sent.error());
    }
    if (*sent) {
      return std::move(**sent);
    }
    // Under `join` the daemon went away: go ahead in this process, as the engine's commands do.
  }
  // The store first: its identity check refuses a store that belongs to another engine database before anything is answered.
  auto recorded = open_store_writer(invocation.options_.database_.path_, store_write::action);
  if (!recorded) {
    invocation.err_ << "error: " << display(recorded.error().message()) << '\n';
    return std::unexpected(store_exit_code(recorded.error()));
  }
  auto host = engine::runtime::runtime::open(invocation.options_);
  if (!host) {
    invocation.err_ << "error: " << display(host.error().message()) << '\n';
    return std::unexpected(exit_code::failure);
  }
  auto on     = daemon::in_process_engine(*host, invocation.principal_);
  auto result = daemon::write_operation(*recorded, invocation.principal_, *on, operation, args_json);
  if (!result) {
    invocation.err_ << std::format("error: {}: {}\n", engine::wire::to_string(result.error().code_),
                                   display(result.error().message_));
    return std::unexpected(result.error().code_ == engine::wire::status::invalid ? exit_code::usage : exit_code::failure);
  }
  return std::move(*result);
}

auto send_answer(engine::commands::context& invocation, gate_answer_arguments const& args, std::string_view field_name,
                 std::string_view value_text) -> exit_code;

auto settle_gate(engine::commands::context& invocation, gate_answer_arguments const& args, bool approve) -> exit_code {
  auto const name   = args.gate_;
  auto       reason = args.reason_;
  if (name && !valid_gate_name(*name)) {
    return usage(invocation, "--gate takes 1 to 64 of a-z, 0-9, '.', '_' and '-'");
  }
  if (reason && reason->empty()) {
    return usage(invocation, approve ? "--note is empty" : "--reason is empty");
  }
  if (reason && reason->size() > store::max_reason_bytes) {
    return usage(invocation, std::format("{} is longer than {} bytes", approve ? "--note" : "--reason", store::max_reason_bytes));
  }
  if (!approve && !reason) {
    return usage(invocation, "a reject needs its reason: --reason TEXT");
  }
  if (approve) {
    if (auto const stopped = confirm_start(invocation, args)) {
      return *stopped;
    }
  }
  return send_answer(invocation, args, "decision", approve ? "approve" : "reject");
}

auto send_answer(engine::commands::context& invocation, gate_answer_arguments const& args, std::string_view field_name,
                 std::string_view value_text) -> exit_code {
  auto const reason  = args.reason_;
  auto       request = engine::json::writer{};
  request.begin_object().key("target").value(args.target_);
  if (args.gate_) {
    request.key("gate").value(*args.gate_);
  }
  request.key(field_name).value(value_text);
  if (reason) {
    request.key("reason").value(*reason);
  }
  request.key("request_key").value(args.key_ ? std::string{*args.key_} : new_key()).end_object();
  auto const args_json = request.finish();
  if (!args_json) {
    return usage(invocation, std::format("the answer cannot be encoded: {}", args_json.error().message()));
  }
  auto done = run_write(invocation, args.local_, daemon::gate_answer_operation, *args_json);
  if (!done) {
    return done.error();
  }
  if (invocation.json_) {
    invocation.out_ << *done << '\n';
    return exit_code::ok;
  }
  auto doc = engine::json::document::parse(*done);
  if (!doc) {
    return fail(invocation, failed("the answer's result is malformed"));
  }
  auto const root = doc->root();
  auto const flag = [&](std::string_view key) {
    return root.at_key(key).and_then([](value v) { return v.get<bool>(); }).value_or(false);
  };
  if (flag("resolved")) {
    invocation.out_ << std::format("resolved gate {} to interaction {} (run {})\n", display(field(root, "gate")),
                                   field(root, "id"), field(root, "run_id"));
  }
  invocation.out_ << std::format("{}  {}  {}{}\n", field(root, "id"), field(root, "decision"), field(root, "outcome"),
                                 flag("released") ? std::format("  run {} is runnable", field(root, "run_id")) : std::string{});
  return exit_code::ok;
}

// The engine as `--local` reaches it for a write that answers through a run access: the runtime of this process for what the
// operation reads and signals, and the command's run access for the answer, so that the annotate commands answer a gate as
// they always have (and their test seam sees it).
class access_engine final : public daemon::run_engine {
  engine::runtime::runtime            _host;
  std::unique_ptr<daemon::run_engine> _base;
  run_access&                         _access;

public:
  access_engine(engine::runtime::runtime host, std::string principal, run_access& access)
      : _host(std::move(host)), _access(access) {
    _base = daemon::in_process_engine(_host, std::move(principal));
  }
  access_engine(access_engine const&)                    = delete;
  auto operator=(access_engine const&) -> access_engine& = delete;

  auto pending() -> std::expected<std::vector<daemon::pending_interaction>, engine::wire::failure> override {
    return _base->pending();
  }

  auto parent(std::string_view run_id) -> std::expected<std::optional<std::string>, engine::wire::failure> override {
    return _base->parent(run_id);
  }

  auto answer(std::string_view interaction_id, std::string_view answer_json, std::string_view request_key)
      -> std::expected<std::string, engine::wire::failure> override {
    // The operation's answer is a JSON string whose text is the answer object; the run access takes that text.
    auto document = engine::json::document::parse(answer_json);
    auto text     = document ? document->root().get<std::string>() : std::unexpected(document.error());
    if (!text) {
      return std::unexpected(engine::wire::failure{
          .code_ = engine::wire::status::internal, .message_ = "the answer is not a JSON string", .details_json_ = "{}"});
    }
    auto done = _access.answer(interaction_id, *text, request_key);
    if (!done) {
      return std::unexpected(engine::wire::failure{.code_         = done.error().settled_ ? engine::wire::status::conflict
                                                                                          : engine::wire::status::unavailable,
                                                   .message_      = std::move(done.error().message_),
                                                   .details_json_ = "{}"});
    }
    auto out = engine::json::writer{};
    out.begin_object().key("id").value(interaction_id).key("run_id").value(std::string_view{done->run_id_});
    out.key("outcome").value(done->achieved_ ? "achieved" : "answered");
    out.key("replayed").value(done->replayed_).key("released").value(done->released_).end_object();
    return out.finish().value_or("{}");
  }

  auto signal(std::string_view run_id, std::string_view name, std::string_view body_json, std::string_view request_key)
      -> std::expected<std::string, engine::wire::failure> override {
    return _base->signal(run_id, name, body_json, request_key);
  }
};

// The test seam of `set_run_access_wrapper`.
run_access_wrapper run_access_wrap;

// The annotate commands' view of a run: the gate commands' own source, over the daemon or this process.
class access_over_source final : public run_access {
  std::unique_ptr<source> _from;

public:
  explicit access_over_source(std::unique_ptr<source> from) : _from(std::move(from)) {
  }

  auto owns(std::string_view run) -> std::expected<bool, std::string> override {
    auto info = _from->run(run);
    if (!info) {
      return std::unexpected(info.error().message_);
    }
    return info->has_value();
  }

  auto questions(std::string_view run) -> std::expected<std::vector<tree_question>, std::string> override {
    auto found = in_tree(*_from, run);
    if (!found) {
      return std::unexpected(found.error().message_);
    }
    auto out = std::vector<tree_question>{};
    for (auto& item : *found) {
      if (item.type_ == "question") {
        out.push_back({.id_ = std::move(item.id_), .run_id_ = std::move(item.run_id_), .prompt_ = std::move(item.prompt_)});
      }
    }
    return out;
  }

  auto answer(std::string_view interaction, std::string_view text, std::string_view key)
      -> std::expected<answer_outcome, answer_failure> override {
    auto done = _from->answer(interaction, text, key);
    if (!done) {
      return std::unexpected(answer_failure{.message_ = std::move(done.error().message_), .settled_ = done.error().settled_});
    }
    return answer_outcome{.run_id_   = std::move(done->run_id_),
                          .replayed_ = done->replayed_,
                          .achieved_ = done->achieved_,
                          .released_ = done->released_};
  }
};

} // namespace

/// @cond implementation
auto display(std::string_view text) -> std::string {
  if (std::ranges::all_of(text, [](char c) { return c >= 32 && c <= 126; })) {
    return std::string{text};
  }
  auto quoted = std::format("{:?}", text);
  return quoted.substr(1, quoted.size() - 2);
}

auto gate_reference(std::string_view key) -> std::string {
  return std::format("{}{}", gate_reference_prefix, key);
}

auto engine_run_visibility(engine::commands::context& invocation, std::string_view run)
    -> std::expected<run_visibility, std::string> {
  auto const& database  = invocation.options_.database_.path_;
  auto const  in_memory = database == ":memory:" || database.string().starts_with("file:");
  auto        error     = std::error_code{};
  // A daemon, or an engine database that exists: nothing here creates the engine's file.
  if (!engine::transport::served_by(database) && (in_memory || !std::filesystem::exists(database, error))) {
    return run_visibility::unreachable;
  }
  auto from = open_source(invocation);
  if (!from) {
    return std::unexpected(from.error().message_);
  }
  auto info = (*from)->run(run);
  if (!info) {
    return std::unexpected(info.error().message_);
  }
  return *info ? run_visibility::visible : run_visibility::absent;
}

// The recorded state of one gate, for `gate list`.
namespace {

struct gate_state {
  store::stored_gate                           gate_;
  std::string                                  status_;      ///< pending, settled or closed.
  std::string                                  interaction_; ///< The pending interaction's id, or empty.
  std::optional<store::stored_gate_settlement> settlement_;
  std::optional<store::stored_gate_answer>     answer_;   ///< The attempt the settlement names, when it names one.
  std::optional<store::answer_origin>          origin_{}; ///< Who gave that attempt, and from where.
};

auto write_settlement(engine::json::writer& out, gate_state const& state) -> void {
  out.key("settlement");
  if (!state.settlement_) {
    out.null();
    return;
  }
  out.begin_object().key("decision").value(std::string_view{state.settlement_->content_.decision_});
  if (state.answer_ && !state.answer_->content_.reason_.empty()) {
    out.key("reason").value(std::string_view{state.answer_->content_.reason_});
  }
  if (state.answer_) {
    out.key("by").value(std::string_view{state.answer_->content_.by_principal_});
  }
  if (state.origin_) {
    out.key("actor").begin_object().key("kind").value(std::string_view{state.origin_->actor_kind_});
    out.key("name").value(std::string_view{state.origin_->actor_name_});
    out.key("delegated").value(state.origin_->delegated_).end_object();
    if (!state.origin_->source_.empty()) {
      out.key("source").value(std::string_view{state.origin_->source_});
    }
  }
  out.key("settled_at_ms").value(state.settlement_->settled_at_ms_).end_object();
}

// Reads the settlement of @p state's gate, and the answer it names, into @p state; the status becomes @p settled when the
// store holds one. The same read serves `gate list` and `gate list --recorded`.
auto read_settlement(store::database& connection, gate_state& state, std::string_view settled) -> std::optional<failure> {
  auto const& gate       = state.gate_;
  auto        settlement = store::get_gate_settlement(connection, gate.run_id_, gate.gate_run_id_, gate.gate_key_);
  if (!settlement) {
    return failed(std::string{settlement.error().message()});
  }
  if (!*settlement) {
    return std::nullopt;
  }
  state.status_     = std::string{settled};
  state.settlement_ = **settlement;
  if (auto const& answer_id = state.settlement_->content_.answer_id_) {
    auto answer = store::get_gate_answer(connection, gate.run_id_, gate.gate_run_id_, gate.gate_key_, *answer_id);
    if (!answer) {
      return failed(std::string{answer.error().message()});
    }
    state.answer_ = std::move(*answer);
    auto origin   = store::get_answer_origin(connection, gate.run_id_, gate.gate_run_id_, gate.gate_key_, *answer_id);
    if (!origin) {
      return failed(std::string{origin.error().message()});
    }
    state.origin_ = std::move(*origin);
  }
  return std::nullopt;
}

// One gate's fields in `centurion.gates.v1`.
auto write_gate(engine::json::writer& out, gate_state const& state) -> void {
  out.begin_object()
      .key("run_id")
      .value(std::string_view{state.gate_.gate_run_id_})
      .key("key")
      .value(std::string_view{state.gate_.gate_key_})
      .key("name")
      .value(std::string_view{state.gate_.content_.name_})
      .key("summary")
      .value(std::string_view{state.gate_.content_.summary_})
      .key("kind")
      .value(store::kind_of(state.gate_.content_) == store::gate_kind::question ? "question" : "approval")
      .key("answers")
      .begin_array();
  for (auto const& answer : state.gate_.content_.answers_) {
    out.value(std::string_view{answer});
  }
  out.end_array().key("opened_at_ms").value(state.gate_.opened_at_ms_).key("status").value(std::string_view{state.status_});
  if (!state.interaction_.empty()) {
    out.key("interaction_id").value(std::string_view{state.interaction_});
  }
  if (state.settlement_) {
    write_settlement(out, state);
  }
  out.end_object();
}

// `gate list ROOT --recorded`: the gates the store holds for the root run ROOT, read through the store alone. ROOT is used as
// it is as the key the rows are recorded under (a child run id lists nothing); nothing resolves it, and no engine database,
// daemon or runtime is opened. A gate with no recorded settlement is `open` (the store does not know whether its question is
// still pending), and the engine's interaction ids are not part of the answer.
auto gate_list_recorded(std::string_view root, engine::commands::context& invocation) -> exit_code {
  auto const where = store::environment_location(invocation.options_.database_.path_);
  if (!where) {
    return fail(invocation, failed("no store configured: the database is in memory and CENTURION_STORE is not set"));
  }
  auto recorded = store::open_reader(*where, store::identity_of(invocation.options_.database_.path_));
  if (!recorded) {
    invocation.err_ << "error: " << display(recorded.error().message()) << '\n';
    return store_exit_code(recorded.error());
  }
  if (*recorded && !(*recorded)->warning_.empty()) {
    invocation.err_ << "warning: " << display((*recorded)->warning_) << '\n';
  }
  auto states = std::vector<gate_state>{};
  if (*recorded) {
    auto rows = store::list_gates((*recorded)->connection_, root);
    if (!rows) {
      return fail(invocation, failed(std::string{rows.error().message()}));
    }
    for (auto& gate : *rows) {
      auto state = gate_state{
          .gate_ = std::move(gate), .status_ = "open", .interaction_ = {}, .settlement_ = std::nullopt, .answer_ = std::nullopt};
      if (auto const refused = read_settlement((*recorded)->connection_, state, "settled")) {
        return fail(invocation, *refused);
      }
      states.push_back(std::move(state));
    }
  }
  if (invocation.json_) {
    auto out = engine::json::writer{};
    out.begin_object().key("format").value("centurion.gates.v1").key("root_run_id").value(root).key("gates").begin_array();
    for (auto const& state : states) {
      write_gate(out, state);
    }
    out.end_array().key("other_interactions").begin_array().end_array().end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  for (auto const& state : states) {
    auto const& gate = state.gate_;
    auto const  mark = state.settlement_ ? std::format("settled {}", state.settlement_->content_.decision_) : state.status_;
    invocation.out_ << std::format("-  run {}  gate {}  {}   {}\n", gate.gate_run_id_, display(gate.content_.name_),
                                   display(mark), display(gate.content_.summary_));
  }
  return exit_code::ok;
}

} // namespace

auto gate_list(engine::commands::context& invocation, gate_list_arguments const& args) -> exit_code {
  auto const target = args.run_;
  if (args.recorded_) {
    if (target.empty()) {
      return usage(invocation, "gate list --recorded takes a root run id");
    }
    return gate_list_recorded(target, invocation);
  }
  auto const where = store::environment_location(invocation.options_.database_.path_);
  if (!where) {
    return fail(invocation, failed("no store configured: the database is in memory and CENTURION_STORE is not set"));
  }
  auto recorded = store::open_reader(*where, store::identity_of(invocation.options_.database_.path_));
  if (!recorded) {
    invocation.err_ << "error: " << display(recorded.error().message()) << '\n';
    return store_exit_code(recorded.error());
  }
  if (*recorded && !(*recorded)->warning_.empty()) {
    invocation.err_ << "warning: " << display((*recorded)->warning_) << '\n';
  }
  auto from = open_source(invocation);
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
  auto book = gate_book{**from, *recorded ? &(*recorded)->connection_ : nullptr};
  auto root = book.tree().root_of(target);
  if (!root) {
    return fail(invocation, root.error());
  }
  auto pending = in_tree(**from, target);
  if (!pending) {
    return fail(invocation, pending.error());
  }
  auto recorded_gates = book.rows(*root);
  if (!recorded_gates) {
    return fail(invocation, recorded_gates.error());
  }
  // Each pending interaction is a recorded gate or another interaction.
  auto pending_gate = std::map<std::string, row const*, std::less<>>{};
  auto others       = std::vector<row const*>{};
  for (auto const& item : *pending) {
    auto gate = book.find(item);
    if (!gate) {
      return fail(invocation, gate.error());
    }
    if (*gate != nullptr) {
      pending_gate.emplace((*gate)->gate_run_id_ + '\n' + (*gate)->gate_key_, &item);
    } else {
      others.push_back(&item);
    }
  }
  auto states = std::vector<gate_state>{};
  for (auto const& gate : **recorded_gates) {
    auto inside = book.tree().contains(target, gate.gate_run_id_);
    if (!inside) {
      return fail(invocation, inside.error());
    }
    if (!*inside) {
      continue;
    }
    auto state =
        gate_state{.gate_ = gate, .status_ = "closed", .interaction_ = {}, .settlement_ = std::nullopt, .answer_ = std::nullopt};
    if (auto const hit = pending_gate.find(gate.gate_run_id_ + '\n' + gate.gate_key_); hit != pending_gate.end()) {
      state.status_      = "pending";
      state.interaction_ = hit->second->id_;
    } else if (*recorded) {
      if (auto const refused = read_settlement((*recorded)->connection_, state, "settled")) {
        return fail(invocation, *refused);
      }
    }
    states.push_back(std::move(state));
  }
  if (invocation.json_) {
    auto out = engine::json::writer{};
    out.begin_object().key("format").value("centurion.gates.v1").key("root_run_id").value(std::string_view{*root});
    out.key("gates").begin_array();
    for (auto const& state : states) {
      write_gate(out, state);
    }
    out.end_array().key("other_interactions").begin_array();
    for (auto const* item : others) {
      out.begin_object()
          .key("id")
          .value(item->id_)
          .key("run_id")
          .value(item->run_id_)
          .key("type")
          .value(item->type_)
          .end_object();
    }
    out.end_array().end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  for (auto const& state : states) {
    auto const& gate = state.gate_;
    auto const  mark =
        state.status_ == "settled" ? std::format("settled {}", state.settlement_->content_.decision_) : state.status_;
    invocation.out_ << std::format("{}  run {}  gate {}  {}   {}\n", state.interaction_.empty() ? "-" : state.interaction_,
                                   gate.gate_run_id_, display(gate.content_.name_), display(mark),
                                   display(gate.content_.summary_));
  }
  for (auto const* item : others) {
    invocation.out_ << std::format("{}  run {}  not a gate ({})   {}\n", item->id_, item->run_id_, item->type_,
                                   display(item->prompt_));
  }
  return exit_code::ok;
}

auto gate_approve(engine::commands::context& invocation, gate_answer_arguments const& args) -> exit_code {
  return settle_gate(invocation, args, true);
}

auto gate_reject(engine::commands::context& invocation, gate_answer_arguments const& args) -> exit_code {
  return settle_gate(invocation, args, false);
}

auto gate_answer(engine::commands::context& invocation, gate_answer_arguments const& args) -> exit_code {
  if (args.gate_ && !valid_gate_name(*args.gate_)) {
    return usage(invocation, "--gate takes 1 to 64 of a-z, 0-9, '.', '_' and '-'");
  }
  if (args.answer_.empty() || args.answer_.size() > store::max_reason_bytes) {
    return usage(invocation, std::format("an answer is 1 to {} bytes", store::max_reason_bytes));
  }
  return send_answer(invocation, args, "answer", args.answer_);
}

auto open_run_access(engine::commands::context& invocation) -> std::expected<std::unique_ptr<run_access>, std::string> {
  auto from = open_source(invocation);
  if (!from) {
    return std::unexpected(from.error().message_);
  }
  auto access = std::unique_ptr<run_access>{std::make_unique<access_over_source>(std::move(*from))};
  if (run_access_wrap) {
    access = run_access_wrap(std::move(access));
  }
  return access;
}

auto local_engine(engine::commands::context& invocation, run_access& answers)
    -> std::expected<std::unique_ptr<daemon::run_engine>, std::string> {
  auto host = engine::runtime::runtime::open(invocation.options_);
  if (!host) {
    return std::unexpected(std::string{host.error().message()});
  }
  return std::make_unique<access_engine>(std::move(*host), invocation.principal_, answers);
}

auto say_held_starts(engine::commands::context& invocation) -> void {
  auto from = open_source(invocation);
  if (!from) {
    return;
  }
  auto const pending = (*from)->pending();
  if (!pending) {
    return;
  }
  // One line however many wait. Run ids sort by when they were made.
  auto waiting = std::size_t{0};
  auto newest  = std::string{};
  for (auto const& item : *pending) {
    if (asks_to_start(item)) {
      ++waiting;
      newest = std::max(newest, std::string{item.run_id_});
    }
  }
  if (waiting == 1) {
    invocation.err_ << std::format("run {} waits for your approval before its first step: centurion gate approve {}\n", newest,
                                   newest);
  } else if (waiting > 1) {
    invocation.err_ << std::format("{} runs wait for your approval before their first step, the newest {}: centurion gate "
                                   "approve {}\n",
                                   waiting, newest, newest);
  }
}

auto typed_approval(std::ostream& out, std::string_view question) -> std::optional<std::string> {
  return approval_prompt ? approval_prompt(out, question) : ask_at_terminal(out, question);
}

auto set_approval_prompt(approval_prompt_type prompt) -> void {
  approval_prompt = std::move(prompt);
}

auto set_run_access_wrapper(run_access_wrapper wrapper) -> void {
  run_access_wrap = std::move(wrapper);
}

auto steer(engine::commands::context& invocation, steer_arguments const& args) -> exit_code {
  auto const note = args.note_;
  if (note.empty()) {
    return usage(invocation, "the note is empty");
  }
  if (note.size() > note_max) {
    return usage(invocation, std::format("the note is longer than {} bytes", note_max));
  }
  auto request = engine::json::writer{};
  request.begin_object().key("run_id").value(args.run_).key("note").value(note);
  request.key("request_key").value(args.key_ ? std::string{*args.key_} : new_key()).end_object();
  auto const args_json = request.finish();
  if (!args_json) {
    return usage(invocation, std::format("the note cannot be encoded: {}", args_json.error().message()));
  }
  auto done = run_write(invocation, args.local_, daemon::steer_operation, *args_json);
  if (!done) {
    return done.error();
  }
  if (invocation.json_) {
    invocation.out_ << *done << '\n';
    return exit_code::ok;
  }
  auto doc = engine::json::document::parse(*done);
  if (!doc) {
    return fail(invocation, failed("the steering result is malformed"));
  }
  auto const root     = doc->root();
  auto const ordinal  = root.at_key("ordinal").and_then([](value v) { return v.get<std::uint64_t>(); }).value_or(0);
  auto const replayed = root.at_key("replayed").and_then([](value v) { return v.get<bool>(); }).value_or(false);
  invocation.out_ << std::format("{}  note {}  ordinal {}  {}{}\n", field(root, "signal_id"), field(root, "note_id"), ordinal,
                                 field(root, "outcome"), replayed ? "  (replayed)" : "");
  return exit_code::ok;
}
/// @endcond

} // namespace centurion::cmd::centurion
