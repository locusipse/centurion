/// @file
/// @brief Centurion's write operations on `centuriond`: `centurion.gate.answer`, `centurion.steer`,
/// `centurion.spec.send` and `centurion.spec.ready`.
///
/// Each resolves the caller's principal to an actor, checks the run as the caller, checks the actor's grant, writes the
/// store row with its action record (who acted, under which grant) in one transaction, then acts on the run as the caller
/// with a decision and ids only, and records whether that reached the run. The same handler serves `centuriond`, over the
/// consumer operation's context, and the CLI's `--local`, over the runtime in its process.
///
/// A gate is found by a pending question of the run that opened it whose prompt is exactly the
/// gate's reference, `centurion gate <key>`; nothing is parsed. A target is a pending gate's interaction id, or a run with
/// exactly one pending gate in its tree (matching `gate` when given).
module centurion.daemon;

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.transport;
import centurion.engine.wire;
import centurion.config;
import centurion.host.grant_list;
import centurion.store;

namespace centurion::daemon {

namespace {

namespace json = engine::json;
namespace wire = engine::wire;

constexpr std::string_view gate_reference_prefix = "centurion gate ";
constexpr std::size_t      gate_name_max         = 64;
constexpr std::size_t      request_key_max       = 128;
// The most levels walked from a run to its root: a corrupt parent chain ends the walk.
constexpr std::size_t tree_depth_max = 256;
// The interactions read per page.
constexpr std::size_t page_size = 100;
// The most runs of a tree one view lists.
constexpr std::size_t tree_runs_max = 2000;

/// A fresh identifier for a steering note.
auto new_note_id() -> std::string {
  static engine::crypto::uuid_v7_source source;
  return source();
}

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
auto store_refusal(store::error const& failure) -> std::unexpected<wire::failure> {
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
  if (!*text || (*text)->empty()) {
    return refusal(wire::status::invalid, std::format("{} is required", key));
  }
  return std::move(**text);
}

auto request_key_of(json::document const& args) -> std::expected<std::string, wire::failure> {
  auto key = required_text(args, "request_key");
  if (!key) {
    return std::unexpected(std::move(key.error()));
  }
  if (key->size() > request_key_max) {
    return refusal(wire::status::invalid, std::format("a request key must be 1 to {} bytes", request_key_max));
  }
  return key;
}

auto field(json::value object, std::string_view key) -> std::string {
  return object.at_key(key).and_then([](json::value item) { return item.get<std::string>(); }).value_or("");
}

auto flag(json::value object, std::string_view key) -> bool {
  return object.at_key(key).and_then([](json::value item) { return item.get<bool>(); }).value_or(false);
}

/// The actor @p who is: the workflow its bundle maps to, else the person its principal maps to; `not_found` when none does.
/// A workflow is never taken from a principal, and a person never from a bundle.
auto caller_of(store::database& target, write_caller const& who) -> std::expected<store::actor, wire::failure> {
  auto found = who.bundle_ ? store::actor_for_bundle(target, *who.bundle_) : store::actor_for_principal(target, who.principal_);
  if (!found) {
    return store_refusal(found.error());
  }
  if (!*found) {
    return refusal(wire::status::not_found,
                   who.bundle_
                       ? std::format("no actor maps from the bundle {:?}", std::string_view{*who.bundle_}.substr(0, 64))
                       : std::format("no actor maps from the principal {:?}", std::string_view{who.principal_}.substr(0, 64)),
                   "actor_not_found");
  }
  note_actor(**found);
  return std::move(**found);
}

/// What an operation's derived ids (an answer attempt's, a verdict's) are keyed by with the request key: a person's
/// principal, as before workflows acted; a workflow's bundle, so a workflow's request never names a person's row.
auto seed_of(write_caller const& who) -> std::string {
  return who.bundle_ ? std::format("workflow {}", *who.bundle_) : who.principal_;
}

/// The principal an action record names: a person's; none for a workflow.
auto recorded_principal(write_caller const& who) -> std::optional<std::string> {
  return who.bundle_ ? std::nullopt : std::optional{who.principal_};
}

/// The action record an earlier request of @p who wrote for one kind of row: by principal for a person, by actor for a
/// workflow, whose records carry no principal.
auto earlier_request(store::database& target, write_caller const& who, store::actor const& actor, std::string_view record,
                     std::string_view key) -> std::expected<std::optional<store::action_record>, store::error> {
  return who.bundle_ ? store::find_action_by_actor_request(target, actor.actor_id_, record, key)
                     : store::find_action_by_request(target, who.principal_, record, key);
}

auto not_granted(store::actor const& who, std::string_view action) -> std::unexpected<wire::failure> {
  note_grant(action);
  return refusal(
      wire::status::invalid,
      std::format("not_granted: the {} {} does not hold the action {}", store::to_string(who.kind_), who.name_, action),
      "not_granted");
}

auto write_actor(json::writer& out, store::actor const& who, std::string_view grant) -> void {
  out.key("actor").begin_object().key("kind").value(store::to_string(who.kind_)).key("name").value(who.name_).end_object();
  out.key("grant").value(grant);
}

/// Records whether the engine call reached the run. A record already `delivered` stays so: a failed repeat of a delivered
/// action does not undo it.
auto settle(store::database& target, std::string_view root, std::string_view record, std::string_view record_key,
            std::optional<wire::failure> const& failure) -> std::expected<void, wire::failure> {
  if (failure) {
    auto current = store::get_action_record(target, root, record, record_key);
    if (!current) {
      return store_refusal(current.error());
    }
    if (*current && (*current)->state_ == store::action_state::delivered) {
      return {};
    }
  }
  auto set = failure ? store::set_action_state(target, root, record, record_key, store::action_state::failed,
                                               wire::to_string(failure->code_))
                     : store::set_action_state(target, root, record, record_key, store::action_state::delivered);
  if (!set) {
    return store_refusal(set.error());
  }
  return {};
}

/// The runs a lookup has walked, through the runs the caller owns.
class lineage {
  run_engine&                                     _on;
  std::map<std::string, std::string, std::less<>> _parents; // a run to its parent; empty for a root or a run not owned

public:
  explicit lineage(run_engine& on) : _on(on) {
  }

  auto parent_of(std::string_view run) -> std::expected<std::string, wire::failure> {
    if (auto const known = _parents.find(run); known != _parents.end()) {
      return known->second;
    }
    auto found = _on.parent(run);
    if (!found) {
      return std::unexpected(std::move(found.error()));
    }
    return _parents.emplace(std::string{run}, found->value_or("")).first->second;
  }

  /// Whether @p run is @p ancestor or lies below it.
  auto contains(std::string_view ancestor, std::string_view run) -> std::expected<bool, wire::failure> {
    auto current = std::string{run};
    for (std::size_t depth = 0; depth < tree_depth_max; ++depth) {
      if (current == ancestor) {
        return true;
      }
      auto parent = parent_of(current);
      if (!parent) {
        return std::unexpected(std::move(parent.error()));
      }
      if (parent->empty()) {
        return false;
      }
      current = std::move(*parent);
    }
    return false;
  }

  /// The root of @p run's tree: the first run on the way up with no parent. A run the caller does not own ends the walk.
  auto root_of(std::string_view run) -> std::expected<std::string, wire::failure> {
    auto current = std::string{run};
    for (std::size_t depth = 0; depth < tree_depth_max; ++depth) {
      auto parent = parent_of(current);
      if (!parent) {
        return std::unexpected(std::move(parent.error()));
      }
      if (parent->empty()) {
        return current;
      }
      current = std::move(*parent);
    }
    return current;
  }
};

/// A workflow's gate waits on a question; the question a held start waits with is an approval the engine asks.
auto may_be_gate(pending_interaction const& item) -> bool {
  return item.type_ == "question" || (item.type_ == "approval" && item.prompt_ == host::grant_list::gate_prompt);
}

/// The gates Centurion's store records, found for the interactions the engine says are pending.
class gate_book {
  lineage                                                             _lineage;
  store::database&                                                    _store;
  std::map<std::string, std::vector<store::stored_gate>, std::less<>> _rows;

public:
  gate_book(run_engine& on, store::database& connection) : _lineage(on), _store(connection) {
  }

  auto tree() -> lineage& {
    return _lineage;
  }

  /// The gate a pending interaction is, or none: a question of the run that opened the gate whose prompt is exactly the
  /// gate's reference.
  auto find(pending_interaction const& item) -> std::expected<std::optional<store::stored_gate>, wire::failure> {
    if (!may_be_gate(item)) {
      return std::optional<store::stored_gate>{};
    }
    auto root = _lineage.root_of(item.run_id_);
    if (!root) {
      return std::unexpected(std::move(root.error()));
    }
    auto known = _rows.find(*root);
    if (known == _rows.end()) {
      auto listed = store::list_gates(_store, *root);
      if (!listed) {
        return store_refusal(listed.error());
      }
      known = _rows.emplace(*root, std::move(*listed)).first;
    }
    for (auto const& gate : known->second) {
      if (gate.gate_run_id_ == item.run_id_ && std::format("{}{}", gate_reference_prefix, gate.gate_key_) == item.prompt_) {
        return std::optional{gate};
      }
    }
    return std::optional<store::stored_gate>{};
  }
};

/// What a gate answer settles.
struct chosen {
  std::string              interaction_;    ///< The interaction.
  std::string              gate_;           ///< The gate's name; empty for a retry.
  std::string              run_id_;         ///< The run that opened the gate.
  std::string              root_;           ///< The root run the gate is recorded under.
  std::string              key_;            ///< The gate's key.
  std::int64_t             opened_at_ms_{}; ///< When the gate was first recorded; 0 for a retry.
  bool                     resolved_{};     ///< The target was a run and resolved to this interaction.
  bool                     retry_{}; ///< The target is neither pending nor a run: only a replay of the request key can succeed.
  bool                     question_{}; ///< The gate is a question.
  std::vector<std::string> choices_{};  ///< A question's choices; none takes free text.
};

auto chosen_from(pending_interaction const& item, store::stored_gate const& gate, bool resolved) -> chosen {
  return chosen{.interaction_  = item.id_,
                .gate_         = gate.content_.name_,
                .run_id_       = item.run_id_,
                .root_         = gate.run_id_,
                .key_          = gate.gate_key_,
                .opened_at_ms_ = gate.opened_at_ms_,
                .resolved_     = resolved,
                .retry_        = false,
                .question_     = store::kind_of(gate.content_) == store::gate_kind::question,
                .choices_      = store::kind_of(gate.content_) == store::gate_kind::question
                                     ? std::vector<std::string>(gate.content_.answers_.begin() + 1, gate.content_.answers_.end())
                                     : std::vector<std::string>{}};
}

auto valid_gate_name(std::string_view name) -> bool {
  auto const valid = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'; };
  return !name.empty() && name.size() <= gate_name_max && std::ranges::all_of(name, valid);
}

/// Resolves a target: a pending gate's interaction id, or a run with exactly one pending gate in its tree (matching
/// @p name when given). An id that is neither pending nor a run the caller owns can still be a retry of an answer that went
/// through under the same request key.
auto resolve(run_engine& on, gate_book& book, std::string_view target, std::optional<std::string> const& name)
    -> std::expected<chosen, wire::failure> {
  auto all = on.pending();
  if (!all) {
    return std::unexpected(std::move(all.error()));
  }
  if (auto const hit = std::ranges::find(*all, target, &pending_interaction::id_); hit != all->end()) {
    auto gate = book.find(*hit);
    if (!gate) {
      return std::unexpected(std::move(gate.error()));
    }
    if (!*gate) {
      return refusal(wire::status::invalid,
                     std::format("interaction {} is not a gate: answer it with `interaction answer`", target), "not_a_gate");
    }
    if (name && *name != (*gate)->content_.name_) {
      return refusal(wire::status::invalid,
                     std::format("interaction {} is gate {}, not {}", target, (*gate)->content_.name_, *name), "gate_name");
    }
    return chosen_from(*hit, **gate, false);
  }
  auto parent = on.parent(target);
  if (!parent) {
    return std::unexpected(std::move(parent.error()));
  }
  if (!*parent) {
    if (name) {
      return refusal(wire::status::not_found, std::format("run {} not found", target));
    }
    return chosen{.interaction_  = std::string{target},
                  .gate_         = {},
                  .run_id_       = {},
                  .root_         = {},
                  .key_          = {},
                  .opened_at_ms_ = 0,
                  .resolved_     = false,
                  .retry_        = true};
  }
  auto matches = std::vector<std::pair<pending_interaction const*, store::stored_gate>>{};
  for (auto const& item : *all) {
    auto inside = book.tree().contains(target, item.run_id_);
    if (!inside) {
      return std::unexpected(std::move(inside.error()));
    }
    if (!*inside) {
      continue;
    }
    auto gate = book.find(item);
    if (!gate) {
      return std::unexpected(std::move(gate.error()));
    }
    if (*gate && (!name || *name == (*gate)->content_.name_)) {
      matches.emplace_back(&item, std::move(**gate));
    }
  }
  if (matches.size() == 1) {
    return chosen_from(*matches.front().first, matches.front().second, true);
  }
  if (matches.empty()) {
    return refusal(wire::status::invalid,
                   std::format("run {} has no pending gate{}", target, name ? std::format(" named {}", *name) : std::string{}),
                   "no_pending_gate");
  }
  auto message = std::format("run {} has {} pending gates; name one by its interaction id:", target, matches.size());
  for (auto const& [item, gate] : matches) {
    message += std::format("\n  {}  run {}  gate {}", item->id_, item->run_id_, gate.content_.name_);
  }
  return refusal(wire::status::invalid, std::move(message), "ambiguous_gate");
}

/// The answer the engine holds: control data only, the decision and the ids that point at the record in the store. It is
/// a JSON string whose text is the object, as every gate answer has been.
auto answer_json(std::string_view decision, std::string_view interaction_id, std::string_view answer_id) -> std::string {
  auto inner = json::writer{};
  inner.begin_object()
      .key("decision")
      .value(decision)
      .key("interaction_id")
      .value(interaction_id)
      .key("answer_id")
      .value(answer_id)
      .end_object();
  auto text = inner.finish().value_or("{}");
  return json::writer{}.value(std::string_view{text}).finish().value_or("\"\"");
}

/// What the engine holds for a question's answer: the ids of the stored record, and the digest of the text so that the same
/// request key with another answer is refused. The text stays in the store.
auto question_json(std::string_view answer, std::string_view interaction_id, std::string_view answer_id) -> std::string {
  auto inner = json::writer{};
  inner.begin_object()
      .key("decision")
      .value(store::question_marker)
      .key("interaction_id")
      .value(interaction_id)
      .key("answer_id")
      .value(answer_id)
      .key("sha256")
      .value(std::string_view{engine::crypto::sha256_hex(answer)})
      .end_object();
  auto text = inner.finish().value_or("{}");
  return json::writer{}.value(std::string_view{text}).finish().value_or("\"\"");
}

auto gate_answer(store::database& target, write_caller const& who, run_engine& on, std::string_view args_json)
    -> std::expected<std::string, wire::failure> {
  static constexpr auto allowed = std::array<std::string_view, 5>{"target", "gate", "decision", "answer", "reason"};
  auto                  args    = args_of(args_json, allowed);
  if (!args) {
    return std::unexpected(std::move(args.error()));
  }
  auto const key = request_key_of(*args);
  if (!key) {
    return std::unexpected(key.error());
  }
  auto const target_run = required_text(*args, "target");
  if (!target_run) {
    return std::unexpected(target_run.error());
  }
  auto const decision = text_arg(*args, "decision");
  if (!decision) {
    return std::unexpected(decision.error());
  }
  auto const answer = text_arg(*args, "answer");
  if (!answer) {
    return std::unexpected(answer.error());
  }
  if (!*decision && !*answer) {
    return refusal(wire::status::invalid, "decision or answer is required");
  }
  if (*decision && *answer) {
    return refusal(wire::status::invalid, "send decision for an approval gate or answer for a question gate, not both",
                   "wrong_kind");
  }
  if (*answer && ((*answer)->empty() || (*answer)->size() > store::max_reason_bytes)) {
    return refusal(wire::status::invalid, std::format("an answer is 1 to {} bytes", store::max_reason_bytes));
  }
  // Revise is a batch's answer, reached only through centurion.spec.send under comment.
  if (*decision && **decision != "approve" && **decision != "reject") {
    return refusal(wire::status::invalid,
                   std::format("decision {:?} is not approve or reject", std::string_view{**decision}.substr(0, 32)), "decision");
  }
  auto const name = text_arg(*args, "gate");
  if (!name) {
    return std::unexpected(name.error());
  }
  if (*name && !valid_gate_name(**name)) {
    return refusal(wire::status::invalid, "gate takes 1 to 64 of a-z, 0-9, '.', '_' and '-'");
  }
  auto const reason = text_arg(*args, "reason");
  if (!reason) {
    return std::unexpected(reason.error());
  }
  if (*reason && (*reason)->size() > store::max_reason_bytes) {
    return refusal(wire::status::invalid, std::format("reason is longer than {} bytes", store::max_reason_bytes));
  }

  auto caller = caller_of(target, who);
  if (!caller) {
    return std::unexpected(std::move(caller.error()));
  }
  auto book   = gate_book{on, target};
  auto picked = resolve(on, book, *target_run, *name);
  if (!picked) {
    return std::unexpected(std::move(picked.error()));
  }
  auto const answer_id = engine::crypto::sha256_hex(std::format("{}\n{}", seed_of(who), *key));

  // A retry addresses no pending gate: the record its first attempt wrote names the gate's root and the grant it took.
  auto earlier = std::optional<store::action_record>{};
  if (picked->retry_) {
    auto found = earlier_request(target, who, *caller, "gate_answer", *key);
    if (!found) {
      return store_refusal(found.error());
    }
    earlier = std::move(*found);
    // Not this request's retry: say how the asking ended, so that an old answer is told apart from a wrong one.
    if (!earlier) {
      if (auto const ended = on.closed(picked->interaction_)) {
        return *ended == "answered"
                   ? refusal(wire::status::conflict, std::format("interaction {} was already answered", picked->interaction_),
                             "already_answered")
                   : refusal(wire::status::conflict,
                             std::format("interaction {} closed unanswered: its run ended", picked->interaction_), "run_ended");
      }
    }
  }
  auto const question =
      picked->retry_ ? (earlier ? earlier->action_ == "question.answer" : answer->has_value()) : picked->question_;
  // Authority is never delegated: an actor that acts for a person settles no approval. A workflow does so only under the
  // grant a person gave its bundle, checked below.
  // A target that names no pending gate and no earlier answer of the caller's is left to the engine to refuse.
  auto const gated = !picked->retry_ || earlier.has_value();
  if (gated && !question && caller->acts_for_) {
    note_grant("gate.answer");
    return refusal(wire::status::invalid,
                   std::format("{} may answer question gates only: an approval is never delegated", caller->name_),
                   "approval_needs_person");
  }
  if (question ? decision->has_value() : answer->has_value()) {
    return refusal(wire::status::invalid,
                   question ? "this is a question gate: send answer" : "this is an approval gate: send decision", "wrong_kind");
  }
  if (question && !picked->retry_) {
    if (!picked->choices_.empty() && !std::ranges::contains(picked->choices_, **answer)) {
      return refusal(wire::status::invalid, "the answer is not one of the gate's choices", "not_a_choice");
    }
    if (picked->choices_.empty() && *reason) {
      return refusal(wire::status::invalid, "a free-text answer takes no reason");
    }
  }
  // Approving a gate that shows a publication takes the action `publish`; rejecting one takes the gate's usual action.
  auto publishing = false;
  if (!picked->retry_ && !question && **decision == "approve" && picked->gate_ != "spec") {
    auto shown = store::get_gate_publication(target, picked->root_, picked->run_id_, picked->key_);
    if (!shown) {
      return store_refusal(shown.error());
    }
    publishing = shown->has_value();
  }
  auto const grant = picked->retry_ ? (earlier ? earlier->action_ : std::string{})
                                    : std::string{question                  ? "question.answer"
                                                  : publishing              ? "publish"
                                                  : picked->gate_ == "spec" ? "begin"
                                                                            : "gate.answer"};
  note_run(picked->run_id_, picked->root_.empty() && earlier ? earlier->run_id_ : picked->root_);
  note_grant(grant.empty() ? std::string_view{"gate.answer"} : std::string_view{grant});
  if (grant.empty() ? !caller->holds("begin") && !caller->holds("gate.answer") && !caller->holds("question.answer")
                    : !caller->holds(grant)) {
    return not_granted(*caller, grant.empty() ? std::string_view{"gate.answer"} : std::string_view{grant});
  }

  // The question a held start waits with is answered by settling the start; an approval of it first writes the list.
  auto const start   = picked->retry_ ? earlier && earlier->record_key_.contains(std::format("/{}/", host::grant_list::gate_key))
                                      : picked->key_ == host::grant_list::gate_key;
  auto       held_id = std::string{};
  auto       granted = std::vector<host::grant_list::item>{};
  auto       asking  = host::grant_list::workflow{};
  auto const list    = config::home() / config::file_name;
  if (start) {
    if (who.bundle_) {
      return refusal(wire::status::invalid, "a held start is answered by a person, never by a workflow", "approval_needs_person");
    }
    held_id = picked->retry_ ? earlier->run_id_ : picked->run_id_;
    if (!picked->retry_) {
      auto const hold = on.held_start(held_id);
      if (!hold) {
        return std::unexpected(hold.error());
      }
      if (!*hold || (**hold).interaction_ != picked->interaction_) {
        return refusal(wire::status::invalid, "this gate is not the question of a held start", "not_a_gate");
      }
      if (**decision == "approve") {
        auto const shown = store::get_gate(target, picked->root_, picked->run_id_, picked->key_);
        if (!shown) {
          return store_refusal(shown.error());
        }
        asking = host::grant_list::workflow_of((**hold).bundle_name_, (**hold).bundle_version_, (**hold).content_.content_sha256_,
                                               (**hold).content_.children_);
        auto needed = host::grant_list::approvable(*shown ? (**shown).content_.summary_ : "", (**hold).grants_, list, asking);
        if (!needed) {
          return refusal(wire::status::conflict, std::format("the answer was not taken: {}", needed.error()), "question_stale");
        }
        granted = std::move(*needed);
      }
    }
  }

  // What the record holds: an approval's decision and reason; a question's chosen word, or `answer` and the text.
  auto const free_text  = question && picked->choices_.empty();
  auto const recorded   = !question ? **decision : free_text || picked->retry_ ? std::string{store::question_marker} : **answer;
  auto const words      = free_text ? **answer : reason->value_or("");
  auto       root       = std::string{};
  auto       record_key = std::string{};
  if (!picked->retry_) {
    root       = picked->root_;
    record_key = store::gate_answer_record_key(picked->run_id_, picked->key_, answer_id);
    // A request key answers one gate. With an earlier answer to another under it, nothing is written: a second record of
    // the key would leave a retry of the first one's answer unable to tell which is its own.
    auto const used = earlier_request(target, who, *caller, "gate_answer", *key);
    if (!used) {
      return store_refusal(used.error());
    }
    if (*used && ((*used)->run_id_ != root || (*used)->record_key_ != record_key)) {
      return refusal(wire::status::conflict, std::format("request key {} was already used with another answer", *key),
                     "record_conflict");
    }
    auto const by      = who.principal_;
    auto       written = store::put_gate_answer(target, picked->root_, picked->run_id_, picked->key_,
                                                store::gate_answer{.answer_id_      = answer_id,
                                                                   .interaction_id_ = picked->interaction_,
                                                                   .decision_       = recorded,
                                                                   .reason_         = words,
                                                                   .by_principal_   = by},
                                                store::action_attempt{.actor_id_    = caller->actor_id_,
                                                                      .action_      = grant,
                                                                      .principal_   = recorded_principal(who),
                                                                      .request_key_ = *key,
                                                                      .source_      = who.source_});
    if (!written) {
      if (written.error().code() == store::error_code::record_conflict) {
        return refusal(wire::status::conflict, std::format("request key {} was already used with another answer", *key),
                       "record_conflict");
      }
      return store_refusal(written.error());
    }
  } else if (earlier) {
    root       = earlier->run_id_;
    record_key = earlier->record_key_;
  }

  // A delegated actor answers in the person's request ledger, so its key there is its own answer's id.
  auto const ledger_key = caller->acts_for_ ? answer_id : *key;
  auto const deliver    = [&]() -> std::expected<std::string, wire::failure> {
    if (!start) {
      return on.answer(picked->interaction_,
                       question ? question_json(**answer, picked->interaction_, answer_id)
                                : answer_json(**decision, picked->interaction_, answer_id),
                       ledger_key);
    }
    // The list first: a process that ends between the two leaves the question open with the lines in the file, and the
    // same approval then only admits.
    if (auto added = host::grant_list::add(list, asking, granted, on.list_wait()); !added) {
      // Not `unavailable`: a client sends that again, and would wait for the file a second time.
      return refusal(wire::status::internal,
                     std::format("the answer was not taken: {}. Nothing was approved and the question stays open", added.error()),
                     "list_not_written");
    }
    if (auto settled = on.settle_start(held_id, **decision == "approve", ledger_key); !settled) {
      // Whatever the engine's words say, a run whose hold still stands has not ended.
      auto failure = std::move(settled.error());
      if (auto const hold = on.held_start(held_id); hold && *hold && (**hold).waiting_) {
        failure.message_ =
            std::format("the run was not admitted: {}. The run has not ended and the question stays open", failure.message_);
        failure.details_json_ = R"({"reason":"still_held"})";
        if (!granted.empty()) {
          failure.message_ += std::format(". The folders and programs it named are in {} now; take one back with "
                                          "`centurion grant remove <label>`",
                                          list.string());
        }
      }
      return std::unexpected(std::move(failure));
    }
    auto out = json::writer{};
    out.begin_object().key("id").value(std::string_view{picked->interaction_});
    out.key("run_id").value(std::string_view{held_id});
    out.key("outcome").value("answered").key("replayed").value(picked->retry_).key("released").value(true);
    out.end_object();
    return finished(out);
  };
  auto done = deliver();
  if (!done) {
    auto failure = std::move(done.error());
    if (!root.empty()) {
      if (auto settled = settle(target, root, "gate_answer", record_key, failure); !settled) {
        return std::unexpected(std::move(settled.error()));
      }
    }
    if (failure.code_ == wire::status::conflict && failure.details_json_ == "{}") {
      // The engine's request ledger refuses a key another operation used, while the gate still waits.
      auto const ended      = on.closed(picked->interaction_);
      auto const reused     = earlier.has_value() || (!ended && failure.message_.contains("request key"));
      failure.details_json_ = reused                          ? R"({"reason":"record_conflict"})"
                              : ended && *ended == "answered" ? R"({"reason":"already_answered"})"
                              : ended                         ? R"({"reason":"run_ended"})"
                                                              : "{}";
    }
    if (picked->retry_) {
      failure.message_ = std::format("interaction {} was already answered or is not pending, and request key {} has no earlier "
                                     "answer to it: {}",
                                     picked->interaction_, *key, failure.message_);
    }
    return std::unexpected(std::move(failure));
  }
  auto result = json::document::parse(*done);
  if (!result) {
    return refusal(wire::status::internal, "the engine's answer is not JSON");
  }
  auto const replayed = flag(result->root(), "replayed");
  if (!picked->retry_) {
    note_gate_opened(picked->opened_at_ms_);
  }
  // The same answer was already there and this request settled nothing.
  if (field(result->root(), "outcome") == "achieved" && !replayed) {
    auto const failure = wire::failure{.code_         = wire::status::conflict,
                                       .message_      = std::format("interaction {} was already answered", picked->interaction_),
                                       .details_json_ = R"({"reason":"already_answered"})"};
    if (!root.empty()) {
      if (auto settled = settle(target, root, "gate_answer", record_key, failure); !settled) {
        return std::unexpected(std::move(settled.error()));
      }
    }
    return std::unexpected(failure);
  }
  if (!root.empty()) {
    if (auto settled = settle(target, root, "gate_answer", record_key, std::nullopt); !settled) {
      return std::unexpected(std::move(settled.error()));
    }
  }
  auto out = json::writer{};
  out.begin_object().key("id").value(field(result->root(), "id")).key("run_id").value(field(result->root(), "run_id"));
  out.key("gate");
  picked->gate_.empty() ? out.null() : out.value(std::string_view{picked->gate_});
  out.key("kind").value(question ? "question" : "approval");
  out.key("answer_id").value(std::string_view{answer_id});
  out.key("decision").value(question ? store::question_marker : std::string_view{**decision});
  out.key("outcome").value(replayed ? "replayed" : "answered").key("resolved").value(picked->resolved_);
  out.key("released").value(flag(result->root(), "released"));
  write_actor(out, *caller, grant.empty() ? std::string_view{"gate.answer"} : std::string_view{grant});
  out.end_object();
  return finished(out);
}

auto steer(store::database& target, write_caller const& who, run_engine& on, std::string_view args_json)
    -> std::expected<std::string, wire::failure> {
  static constexpr auto allowed = std::array<std::string_view, 2>{"run_id", "note"};
  auto                  args    = args_of(args_json, allowed);
  if (!args) {
    return std::unexpected(std::move(args.error()));
  }
  auto const key = request_key_of(*args);
  if (!key) {
    return std::unexpected(key.error());
  }
  auto const run = required_text(*args, "run_id");
  if (!run) {
    return std::unexpected(run.error());
  }
  auto const note = required_text(*args, "note");
  if (!note) {
    return std::unexpected(note.error());
  }
  if (note->size() > store::max_note_bytes) {
    return refusal(wire::status::invalid, std::format("the note is longer than {} bytes", store::max_note_bytes));
  }

  auto caller = caller_of(target, who);
  if (!caller) {
    return std::unexpected(std::move(caller.error()));
  }
  // The run must exist and be the caller's before anything is written: a run the caller does not own is absent.
  auto tree   = lineage{on};
  auto parent = on.parent(*run);
  if (!parent) {
    return std::unexpected(std::move(parent.error()));
  }
  if (!*parent) {
    return refusal(wire::status::not_found, std::format("workflow run {} not found", *run));
  }
  note_run(*run, {});
  note_grant("steer");
  if (!caller->holds("steer")) {
    return not_granted(*caller, "steer");
  }
  auto root = tree.root_of(*run);
  if (!root) {
    return std::unexpected(std::move(root.error()));
  }
  note_run(*run, *root);
  auto const by      = who.principal_;
  auto       written = store::put_steering_note(
      target, *root,
      store::steering_note{
          .note_id_ = new_note_id(), .target_run_id_ = *run, .by_principal_ = by, .request_key_ = *key, .note_ = *note},
      store::action_attempt{.actor_id_    = caller->actor_id_,
                            .action_      = "steer",
                            .principal_   = recorded_principal(who),
                            .request_key_ = *key,
                            .source_      = who.source_});
  if (!written) {
    if (written.error().code() == store::error_code::record_conflict) {
      return refusal(wire::status::conflict, std::format("request key {} was already used with another note", *key),
                     "record_conflict");
    }
    return store_refusal(written.error());
  }
  auto payload = json::writer{};
  payload.begin_object().key("note_id").value(std::string_view{written->note_id_}).end_object();
  auto const payload_json = payload.finish().value_or("{}");
  auto       sent         = on.signal(*run, steer_signal, payload_json, *key);
  if (auto settled = settle(target, *root, "steering_note", written->note_id_,
                            sent ? std::nullopt : std::optional<wire::failure>{sent.error()});
      !settled) {
    return std::unexpected(std::move(settled.error()));
  }
  if (!sent) {
    return std::unexpected(std::move(sent.error()));
  }
  auto result = json::document::parse(*sent);
  if (!result) {
    return refusal(wire::status::internal, "the engine's signal result is not JSON");
  }
  auto out = json::writer{};
  out.begin_object().key("note_id").value(std::string_view{written->note_id_});
  out.key("signal_id").value(field(result->root(), "signal_id"));
  out.key("ordinal").value(
      result->root().at_key("ordinal").and_then([](json::value v) { return v.get<std::uint64_t>(); }).value_or(0));
  out.key("outcome").value(field(result->root(), "outcome")).key("replayed").value(flag(result->root(), "replayed"));
  write_actor(out, *caller, "steer");
  out.end_object();
  return finished(out);
}

// ---------------------------------------------------------------------------
// Spec comments and ready verdicts.

constexpr std::string_view spec_gate_name  = "spec";
constexpr std::string_view revise_decision = "revise";

auto blob_ok(std::string_view blob) -> bool {
  return (blob.size() == 40 || blob.size() == 64) &&
         std::ranges::all_of(blob, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

auto integer_of(json::value object, std::string_view key) -> std::optional<std::int64_t> {
  auto found = object.at_key(key).and_then([](json::value item) { return item.get<std::int64_t>(); });
  if (!found) {
    return std::nullopt;
  }
  return *found;
}

auto optional_text_of(json::value object, std::string_view key) -> std::expected<std::optional<std::string>, std::string> {
  auto found = object.at_key(key);
  if (!found) {
    return std::optional<std::string>{};
  }
  auto text = found->get<std::string>();
  if (!text) {
    return std::unexpected(std::format("{} is not a string", key));
  }
  return std::optional{std::move(*text)};
}

/// One comment of the args, in the batch's own shape: `{id, kind, lines: {start, end}, quote, text, replacement?,
/// requirement_id?}`, with no other key. The store checks the bounds.
auto comment_of(json::value node) -> std::expected<store::spec_comment, std::string> {
  static constexpr auto allowed =
      std::array<std::string_view, 7>{"id", "kind", "lines", "quote", "text", "replacement", "requirement_id"};
  auto members = node.get_object();
  if (!members) {
    return std::unexpected("a comment is not an object");
  }
  for (auto const member : *members) {
    if (!std::ranges::contains(allowed, member.key_)) {
      return std::unexpected(std::format("a comment has an unknown key {:?}", member.key_.substr(0, 64)));
    }
  }
  auto const lines = node.at_key("lines");
  auto const start = lines ? integer_of(*lines, "start") : std::nullopt;
  auto const end   = lines ? integer_of(*lines, "end") : std::nullopt;
  if (!start || !end) {
    return std::unexpected("a comment's lines are not {start, end}");
  }
  auto replacement = optional_text_of(node, "replacement");
  if (!replacement) {
    return std::unexpected(replacement.error());
  }
  auto requirement = optional_text_of(node, "requirement_id");
  if (!requirement) {
    return std::unexpected(requirement.error());
  }
  for (auto const key : {"id", "kind", "quote", "text"}) {
    if (!node.at_key(key).and_then([](json::value item) { return item.get<std::string>(); })) {
      return std::unexpected(std::format("a comment's {} is not a string", key));
    }
  }
  return store::spec_comment{.id_             = field(node, "id"),
                             .kind_           = field(node, "kind"),
                             .first_line_     = *start,
                             .last_line_      = *end,
                             .quote_          = field(node, "quote"),
                             .requirement_id_ = std::move(*requirement),
                             .text_           = field(node, "text"),
                             .replacement_    = std::move(*replacement)};
}

/// The batch a caller sends on a gate's version: its author is the resolved actor, so `centurion.spec.v1` keeps its shape.
auto send_batch(store::actor const& who, std::string_view principal, std::string_view gate_run, std::string_view gate_key,
                std::string_view path, std::string_view blob, std::vector<store::spec_comment> const& comments)
    -> std::expected<store::spec_batch, wire::failure> {
  auto made      = store::spec_batch{.batch_id_    = {},
                                     .gate_run_id_ = std::string{gate_run},
                                     .gate_key_    = std::string{gate_key},
                                     .spec_path_   = std::string{path},
                                     .blob_        = std::string{blob},
                                     .actor_kind_  = std::string{store::to_string(who.kind_)},
                                     .by_claimed_  = who.kind_ == store::actor_kind::person ? std::string{principal}
                                                                                            : who.bundle_.value_or(who.name_),
                                     .comments_    = comments};
  made.batch_id_ = store::batch_id(made);
  if (auto const size = store::canonical(made).size(); size > store::max_batch_bytes) {
    return refusal(wire::status::invalid,
                   std::format("the batch is {} bytes and a batch holds at most {}", size, store::max_batch_bytes),
                   "batch_too_large");
  }
  if (auto const valid = store::validate(made); !valid) {
    return refusal(wire::status::invalid, std::string{valid.error().message()}, "invalid_batch");
  }
  return made;
}

/// The answer a batch gives its gate: the decision `revise` and the ids of the batch and of the stored attempt.
auto revise_json(std::string_view batch, std::string_view interaction_id, std::string_view answer_id) -> std::string {
  auto inner = json::writer{};
  inner.begin_object()
      .key("decision")
      .value(revise_decision)
      .key("batch")
      .value(batch)
      .key("interaction_id")
      .value(interaction_id)
      .key("answer_id")
      .value(answer_id)
      .end_object();
  return inner.finish().value_or("{}");
}

/// A spec gate that takes comments, pending in the tree of a run.
struct revise_gate {
  std::string interaction_; ///< The interaction.
  std::string run_id_;      ///< The run that opened it: the conductor.
  std::string key_;         ///< Its key.
};

/// The pending spec gates that take comments in @p run's tree (opened by @p conductor when given).
auto revise_gates(run_engine& on, gate_book& book, std::string_view run, std::optional<std::string> const& conductor)
    -> std::expected<std::vector<revise_gate>, wire::failure> {
  auto all = on.pending();
  if (!all) {
    return std::unexpected(std::move(all.error()));
  }
  auto found = std::vector<revise_gate>{};
  for (auto const& item : *all) {
    if (conductor && item.run_id_ != *conductor) {
      continue;
    }
    auto inside = book.tree().contains(run, item.run_id_);
    if (!inside) {
      return std::unexpected(std::move(inside.error()));
    }
    if (!*inside) {
      continue;
    }
    auto gate = book.find(item);
    if (!gate) {
      return std::unexpected(std::move(gate.error()));
    }
    if (*gate && (*gate)->content_.name_ == spec_gate_name &&
        std::ranges::contains((*gate)->content_.answers_, revise_decision)) {
      found.push_back({.interaction_ = item.id_, .run_id_ = item.run_id_, .key_ = (*gate)->gate_key_});
    }
  }
  return found;
}

/// Checks that a run (and the conductor, when named) is the caller's: a run it does not own is absent.
auto owned(run_engine& on, std::string_view run) -> std::expected<void, wire::failure> {
  auto parent = on.parent(run);
  if (!parent) {
    return std::unexpected(std::move(parent.error()));
  }
  if (!*parent) {
    return refusal(wire::status::not_found, std::format("workflow run {} not found", run));
  }
  return {};
}

auto send_result(store::spec_batch const& batch, std::string_view interaction, bool created, json::value engine_result,
                 store::actor const& who) -> std::expected<std::string, wire::failure> {
  auto const replayed = flag(engine_result, "replayed");
  auto       out      = json::writer{};
  out.begin_object().key("batch_id").value(std::string_view{batch.batch_id_});
  out.key("comments").value(batch.comments_.size());
  out.key("conductor_run_id").value(std::string_view{batch.gate_run_id_});
  out.key("gate_key").value(std::string_view{batch.gate_key_});
  out.key("interaction_id").value(interaction);
  out.key("run_id").value(field(engine_result, "run_id"));
  out.key("created").value(created);
  out.key("outcome").value(replayed ? "replayed" : "answered");
  out.key("achieved").value(field(engine_result, "outcome") == "achieved" && !replayed);
  out.key("released").value(flag(engine_result, "released"));
  write_actor(out, who, "comment");
  out.end_object();
  return finished(out);
}

/// Answers the gate with the batch's revise as the caller, and records whether it reached the run.
auto deliver_batch(store::database& target, std::string_view root, run_engine& on, store::spec_batch const& batch,
                   std::string_view interaction, std::string_view answer_id, std::string_view key, bool created,
                   store::actor const& who) -> std::expected<std::string, wire::failure> {
  auto done = on.answer(
      interaction,
      json::writer{}.value(std::string_view{revise_json(batch.batch_id_, interaction, answer_id)}).finish().value_or("\"\""),
      key);
  if (!done) {
    if (auto settled = settle(target, root, "spec_batch", batch.batch_id_, done.error()); !settled) {
      return std::unexpected(std::move(settled.error()));
    }
    return std::unexpected(std::move(done.error()));
  }
  auto result = json::document::parse(*done);
  if (!result) {
    return refusal(wire::status::internal, "the engine's answer is not JSON");
  }
  // An answer already committed with the same text is this request's own: its answer id derives from the principal and the
  // request key, so the revise took effect.
  if (auto settled = settle(target, root, "spec_batch", batch.batch_id_, std::nullopt); !settled) {
    return std::unexpected(std::move(settled.error()));
  }
  return send_result(batch, interaction, created, result->root(), who);
}

/// A retry whose gate is no longer pending: the batch the request stored names its gate and attempt, and the engine replays
/// the answer under the same key, or refuses it.
auto resend(store::database& target, write_caller const& caller, run_engine& on, store::actor const& who,
            store::action_record const& earlier, std::string_view blob, std::vector<store::spec_comment> const& comments,
            std::string_view key) -> std::expected<std::string, wire::failure> {
  auto history = store::spec_history(target, earlier.run_id_);
  if (!history) {
    return store_refusal(history.error());
  }
  for (auto const& conductor : history->conductors_) {
    for (auto const& stored : conductor.batches_) {
      if (stored.content_.batch_id_ != earlier.record_key_) {
        continue;
      }
      auto const& was  = stored.content_;
      auto        same = send_batch(who, caller.principal_, was.gate_run_id_, was.gate_key_, was.spec_path_, blob, comments);
      if (!same || same->batch_id_ != was.batch_id_) {
        return refusal(wire::status::conflict, std::format("request key {} was already used with another batch", key),
                       "record_conflict");
      }
      auto const answer_id = engine::crypto::sha256_hex(std::format("{}\n{}", seed_of(caller), key));
      auto       attempt   = store::get_gate_answer(target, earlier.run_id_, was.gate_run_id_, was.gate_key_, answer_id);
      if (!attempt) {
        return store_refusal(attempt.error());
      }
      if (!*attempt) {
        break;
      }
      return deliver_batch(target, earlier.run_id_, on, was, (*attempt)->content_.interaction_id_, answer_id, key, false, who);
    }
  }
  return refusal(wire::status::internal, std::format("request key {} has an action record and no batch", key));
}

auto spec_send(store::database& target, write_caller const& who, run_engine& on, std::string_view args_json)
    -> std::expected<std::string, wire::failure> {
  static constexpr auto allowed = std::array<std::string_view, 4>{"run_id", "conductor_run_id", "blob", "comments"};
  auto                  args    = args_of(args_json, allowed);
  if (!args) {
    return std::unexpected(std::move(args.error()));
  }
  auto const key = request_key_of(*args);
  if (!key) {
    return std::unexpected(key.error());
  }
  auto const run = required_text(*args, "run_id");
  if (!run) {
    return std::unexpected(run.error());
  }
  auto const conductor = text_arg(*args, "conductor_run_id");
  if (!conductor) {
    return std::unexpected(conductor.error());
  }
  auto const blob = required_text(*args, "blob");
  if (!blob) {
    return std::unexpected(blob.error());
  }
  if (!blob_ok(*blob)) {
    return refusal(wire::status::invalid, "blob must be 40 or 64 lowercase hexadecimal digits");
  }
  auto const listed = args->root().at_key("comments").and_then([](json::value item) { return item.get_array(); });
  if (!listed) {
    return refusal(wire::status::invalid, "comments is required: an array of comments");
  }
  auto comments = std::vector<store::spec_comment>{};
  for (auto const item : *listed) {
    if (comments.size() == store::max_batch_comments) {
      return refusal(wire::status::invalid, std::format("a batch holds at most {} comments", store::max_batch_comments),
                     "too_many_comments");
    }
    auto comment = comment_of(item);
    if (!comment) {
      return refusal(wire::status::invalid, std::move(comment.error()), "invalid_batch");
    }
    comments.push_back(std::move(*comment));
  }
  if (comments.empty()) {
    return refusal(wire::status::invalid, "a batch holds at least one comment", "invalid_batch");
  }

  auto caller = caller_of(target, who);
  if (!caller) {
    return std::unexpected(std::move(caller.error()));
  }
  if (auto checked = owned(on, *run); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (*conductor) {
    if (auto checked = owned(on, **conductor); !checked) {
      return std::unexpected(std::move(checked.error()));
    }
  }
  note_grant("comment");
  if (!caller->holds("comment")) {
    return not_granted(*caller, "comment");
  }
  auto book  = gate_book{on, target};
  auto gates = revise_gates(on, book, *run, *conductor);
  if (!gates) {
    return std::unexpected(std::move(gates.error()));
  }
  if (gates->empty()) {
    // A retry of a send whose answer went through: the gate is no longer pending, and the request's record names the batch.
    auto earlier = earlier_request(target, who, *caller, "spec_batch", *key);
    if (!earlier) {
      return store_refusal(earlier.error());
    }
    if (*earlier) {
      return resend(target, who, on, *caller, **earlier, *blob, comments, *key);
    }
    return refusal(wire::status::invalid,
                   std::format("run {} has no pending spec gate that takes comments; nothing was sent", *run), "no_revise_gate");
  }
  if (gates->size() > 1) {
    auto message = std::format("run {} has {} pending spec gates that take comments; name the conductor:", *run, gates->size());
    for (auto const& item : *gates) {
      message += std::format("\n  {}  run {}", item.interaction_, item.run_id_);
    }
    return refusal(wire::status::invalid, std::move(message), "ambiguous_gate");
  }
  auto const& gate = gates->front();
  auto        root = book.tree().root_of(gate.run_id_);
  if (!root) {
    return std::unexpected(std::move(root.error()));
  }
  note_run(gate.run_id_, *root);

  // The comments are on the conductor's latest version, which no delivered ready verdict has closed.
  auto history = store::spec_history(target, *root);
  if (!history) {
    return store_refusal(history.error());
  }
  auto const record = std::ranges::find(history->conductors_, gate.run_id_, &store::spec_conductor_record::conductor_run_id_);
  if (record == history->conductors_.end() || record->versions_.empty()) {
    return refusal(wire::status::invalid, std::format("the spec gate's conductor {} has recorded no spec version", gate.run_id_),
                   "no_version");
  }
  auto const& latest = record->versions_.back();
  if (latest.content_.blob_ != *blob) {
    auto const older =
        std::ranges::any_of(record->versions_, [&](auto const& version) { return version.content_.blob_ == *blob; });
    if (older) {
      return refusal(wire::status::conflict,
                     std::format("the comments are on spec version {}, and the latest is {}", *blob, latest.content_.blob_),
                     "stale_version");
    }
    return refusal(wire::status::invalid, std::format("conductor {} recorded no spec version {}", gate.run_id_, *blob),
                   "no_version");
  }
  auto ready = store::ready_for_version(target, *root, gate.run_id_, *blob);
  if (!ready) {
    return store_refusal(ready.error());
  }
  if (*ready) {
    return refusal(wire::status::conflict,
                   std::format("spec version {} was marked ready by the {} {} (verdict {}): it takes no more comments", *blob,
                               store::to_string((*ready)->actor_kind_), (*ready)->actor_name_, (*ready)->content_.verdict_id_),
                   "version_ready");
  }
  auto batch = send_batch(*caller, who.principal_, gate.run_id_, gate.key_, latest.content_.path_, *blob, comments);
  if (!batch) {
    return std::unexpected(std::move(batch.error()));
  }

  // The batch, its revise attempt and the action record in one transaction, then the answer as the caller with ids only.
  auto const answer_id = engine::crypto::sha256_hex(std::format("{}\n{}", seed_of(who), *key));
  auto const by        = who.principal_;
  auto       written   = store::put_spec_send(target, *root, gate.run_id_, *batch,
                                              store::gate_answer{.answer_id_      = answer_id,
                                                                 .interaction_id_ = gate.interaction_,
                                                                 .decision_       = std::string{revise_decision},
                                                                 .reason_         = {},
                                                                 .by_principal_   = by},
                                              store::action_attempt{.actor_id_    = caller->actor_id_,
                                                                    .action_      = "comment",
                                                                    .principal_   = recorded_principal(who),
                                                                    .request_key_ = *key,
                                                                    .source_      = who.source_});
  if (!written) {
    switch (written.error().code()) {
    case store::error_code::record_conflict:
      return refusal(wire::status::conflict, std::format("request key {} was already used with another batch", *key),
                     "record_conflict");
    case store::error_code::too_many_batches:
      return refusal(wire::status::invalid, std::string{written.error().message()}, "too_many_batches");
    default:
      return store_refusal(written.error());
    }
  }
  return deliver_batch(target, *root, on, *batch, gate.interaction_, answer_id, *key, written->created_, *caller);
}

auto spec_ready(store::database& target, write_caller const& who, run_engine& on, std::string_view args_json)
    -> std::expected<std::string, wire::failure> {
  static constexpr auto allowed = std::array<std::string_view, 3>{"run_id", "conductor_run_id", "blob"};
  auto                  args    = args_of(args_json, allowed);
  if (!args) {
    return std::unexpected(std::move(args.error()));
  }
  auto const key = request_key_of(*args);
  if (!key) {
    return std::unexpected(key.error());
  }
  auto const run = required_text(*args, "run_id");
  if (!run) {
    return std::unexpected(run.error());
  }
  auto const conductor = text_arg(*args, "conductor_run_id");
  if (!conductor) {
    return std::unexpected(conductor.error());
  }
  auto const blob = required_text(*args, "blob");
  if (!blob) {
    return std::unexpected(blob.error());
  }
  if (!blob_ok(*blob)) {
    return refusal(wire::status::invalid, "blob must be 40 or 64 lowercase hexadecimal digits");
  }

  auto caller = caller_of(target, who);
  if (!caller) {
    return std::unexpected(std::move(caller.error()));
  }
  if (auto checked = owned(on, *run); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (*conductor) {
    if (auto checked = owned(on, **conductor); !checked) {
      return std::unexpected(std::move(checked.error()));
    }
  }
  note_grant("ready");
  if (!caller->holds("ready")) {
    return not_granted(*caller, "ready");
  }
  auto tree = lineage{on};
  auto root = tree.root_of(*run);
  if (!root) {
    return std::unexpected(std::move(root.error()));
  }
  note_run(*run, *root);
  auto history = store::spec_history(target, *root);
  if (!history) {
    return store_refusal(history.error());
  }
  // The conductor: the one named, else the only one of the root that recorded a version.
  auto candidates = std::vector<store::spec_conductor_record const*>{};
  for (auto const& each : history->conductors_) {
    if (!each.versions_.empty() && (!*conductor || each.conductor_run_id_ == **conductor)) {
      candidates.push_back(&each);
    }
  }
  if (candidates.empty()) {
    return refusal(wire::status::invalid, std::format("run {} has recorded no spec version", *run), "no_version");
  }
  if (candidates.size() > 1) {
    auto message = std::format("run {} has {} conductors with spec versions; name one:", *run, candidates.size());
    for (auto const* each : candidates) {
      message += std::format("\n  {}", each->conductor_run_id_);
    }
    return refusal(wire::status::invalid, std::move(message), "ambiguous_conductor");
  }
  auto const& record  = *candidates.front();
  auto const  version = std::ranges::find_if(record.versions_ | std::views::reverse,
                                             [&](auto const& each) { return each.content_.blob_ == *blob; });
  if (version == (record.versions_ | std::views::reverse).end()) {
    return refusal(wire::status::invalid,
                   std::format("conductor {} recorded no spec version {}", record.conductor_run_id_, *blob), "no_version");
  }
  auto const current    = record.versions_.back().content_.blob_ == *blob;
  auto const verdict_id = engine::crypto::sha256_hex(std::format("{}\n{}", seed_of(who), *key));
  auto const verdict    = store::spec_ready_verdict{
      .verdict_id_ = verdict_id, .conductor_run_id_ = record.conductor_run_id_, .revision_ = version->revision_, .blob_ = *blob};
  // A retry keeps the route its first attempt took: a verdict that was signalled is signalled again, which the engine replays.
  auto earlier = store::get_action_record(target, *root, "spec_ready", verdict_id);
  if (!earlier) {
    return store_refusal(earlier.error());
  }
  auto const signalled = *earlier ? (*earlier)->state_ != store::action_state::recorded : current;
  auto       written   = store::put_spec_ready(target, *root, verdict,
                                               store::action_attempt{.actor_id_    = caller->actor_id_,
                                                                     .action_      = "ready",
                                                                     .principal_   = recorded_principal(who),
                                                                     .request_key_ = *key,
                                                                     .source_      = who.source_},
                                               signalled ? store::action_state::pending : store::action_state::recorded);
  if (!written) {
    if (written.error().code() == store::error_code::record_conflict) {
      return refusal(wire::status::conflict, std::format("request key {} was already used with another verdict", *key),
                     "record_conflict");
    }
    return store_refusal(written.error());
  }
  auto out = json::writer{};
  out.begin_object().key("verdict_id").value(std::string_view{verdict_id});
  out.key("conductor_run_id").value(std::string_view{record.conductor_run_id_});
  out.key("revision").value(version->revision_).key("blob").value(std::string_view{*blob});
  out.key("created").value(written->created_);
  if (!signalled) {
    // A superseded version: the verdict is history, and nothing reaches the run.
    out.key("outcome").value("superseded");
    write_actor(out, *caller, "ready");
    out.end_object();
    return finished(out);
  }
  auto payload = json::writer{};
  payload.begin_object()
      .key("verdict_id")
      .value(std::string_view{verdict_id})
      .key("blob")
      .value(std::string_view{*blob})
      .end_object();
  auto const payload_json = payload.finish().value_or("{}");
  auto       sent         = on.signal(record.conductor_run_id_, ready_signal, payload_json, *key);
  if (auto settled =
          settle(target, *root, "spec_ready", verdict_id, sent ? std::nullopt : std::optional<wire::failure>{sent.error()});
      !settled) {
    return std::unexpected(std::move(settled.error()));
  }
  if (!sent) {
    return std::unexpected(std::move(sent.error()));
  }
  auto result = json::document::parse(*sent);
  if (!result) {
    return refusal(wire::status::internal, "the engine's signal result is not JSON");
  }
  out.key("outcome").value("ready");
  out.key("signal_id").value(field(result->root(), "signal_id"));
  out.key("ordinal").value(
      result->root().at_key("ordinal").and_then([](json::value v) { return v.get<std::uint64_t>(); }).value_or(0));
  out.key("signal_outcome").value(field(result->root(), "outcome")).key("replayed").value(flag(result->root(), "replayed"));
  write_actor(out, *caller, "ready");
  out.end_object();
  return finished(out);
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

/// The interactions pending for @p principal, page by page.
auto pending_in(engine::store::interaction_repository const& interactions, std::string_view principal)
    -> std::expected<std::vector<pending_interaction>, wire::failure> {
  auto found = std::vector<pending_interaction>{};
  auto after = std::optional<engine::store::interaction_cursor>{};
  while (true) {
    auto page = interactions.page(engine::store::interaction_page_request{.principal_   = std::string{principal},
                                                                          .lineage_ref_ = std::nullopt,
                                                                          .status_ = engine::store::interaction_status::pending,
                                                                          .after_  = after,
                                                                          .limit_  = page_size});
    if (!page) {
      return refusal(wire::status::internal, std::string{page.error().message()});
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

/// The parent of a run @p principal owns, empty for a root; none when it does not exist or is another's.
auto parent_in(engine::store::workflow_repository const& workflows, std::string_view principal, std::string_view run_id)
    -> std::expected<std::optional<std::string>, wire::failure> {
  auto read = workflows.run(run_id);
  if (!read) {
    return refusal(wire::status::internal, std::string{read.error().message()});
  }
  if (!*read) {
    return std::optional<std::string>{};
  }
  auto owners = workflows.run_principals(run_id);
  if (!owners) {
    return refusal(wire::status::internal, std::string{owners.error().message()});
  }
  // A run the caller does not own is absent, as the engine treats it everywhere.
  if (!std::ranges::contains(*owners, principal)) {
    return std::optional<std::string>{};
  }
  return std::optional{(**read).parent_run_id_.value_or("")};
}

/// How an interaction of a run @p principal owns ended.
auto closed_in(engine::store::interaction_repository const& interactions, engine::store::workflow_repository const& workflows,
               std::string_view principal, std::string_view interaction_id) -> std::optional<std::string> {
  auto found = interactions.get(interaction_id);
  if (!found || !*found) {
    return std::nullopt;
  }
  auto const owners = workflows.run_principals((**found).run_id_);
  if (!owners || !std::ranges::contains(*owners, principal)) {
    return std::nullopt;
  }
  switch ((**found).status_) {
  case engine::store::interaction_status::answered:
    return "answered";
  case engine::store::interaction_status::cancelled:
    return "cancelled";
  case engine::store::interaction_status::expired:
    return "expired";
  case engine::store::interaction_status::pending:
    break;
  }
  return std::nullopt;
}

/// `interaction.answer` as @p principal, with `centuriond`'s results and codes.
auto answer_in(engine::store::interaction_repository& interactions, std::string_view principal, std::string event_id,
               std::string_view interaction_id, std::string_view answer_json, std::string_view request_key)
    -> std::expected<std::string, wire::failure> {
  auto const id     = std::string{interaction_id};
  auto const digest = engine::crypto::sha256_hex(answer_json);
  auto       reply  = interactions.answer(engine::store::interaction_answer_request{
      .lineage_ref_           = std::nullopt,
      .interaction_id_        = id,
      .response_json_         = std::string{answer_json},
      .response_sha256_       = digest,
      .expected_run_sequence_ = std::nullopt,
      .event_id_              = std::move(event_id),
      .correlation_id_        = id,
      .answered_at_           = engine::runtime::utc_now(),
      .request_ = engine::store::request_identity{.scope_ = std::string{principal},
                                                  .key_   = std::string{request_key},
                                                  .operation_digest_ =
                                                      engine::crypto::sha256_hex(std::format("answer\n{}\n\n{}", id, digest))},
  });
  if (!reply) {
    auto const& cause   = reply.error();
    auto        message = std::string{cause.message()};
    switch (cause.code()) {
    case engine::store::error_code::not_found:
      return refusal(wire::status::not_found, std::move(message));
    case engine::store::error_code::conflict:
    case engine::store::error_code::invalid_state:
    case engine::store::error_code::already_exists:
      return refusal(wire::status::conflict, std::move(message));
    case engine::store::error_code::invalid_data:
      return refusal(wire::status::invalid, std::move(message));
    default:
      return refusal(wire::status::internal, std::move(message));
    }
  }
  auto out = json::writer{};
  out.begin_object().key("id").value(reply->value_.id_).key("run_id").value(reply->value_.run_id_);
  out.key("outcome").value(reply->achieved_state_ ? "achieved" : "answered");
  out.key("replayed").value(reply->replayed_).key("released").value(reply->released_).end_object();
  return finished(out);
}

/// The engine database on a connection of its own, as a person a delegated actor acts for. It reads and answers; it sends
/// no signal, since a delegated actor holds no grant that sends one.
class delegated_engine final : public run_engine {
  std::unique_ptr<engine::store::database> _database;
  std::string                              _principal;

public:
  delegated_engine(std::unique_ptr<engine::store::database> database, std::string principal)
      : _database(std::move(database)), _principal(std::move(principal)) {
  }

  auto pending() -> std::expected<std::vector<pending_interaction>, wire::failure> override {
    auto const interactions = engine::store::interaction_repository{*_database};
    return pending_in(interactions, _principal);
  }

  auto parent(std::string_view run_id) -> std::expected<std::optional<std::string>, wire::failure> override {
    return parent_in(engine::store::workflow_repository{*_database}, _principal, run_id);
  }

  auto closed(std::string_view interaction_id) -> std::optional<std::string> override {
    auto const interactions = engine::store::interaction_repository{*_database};
    return closed_in(interactions, engine::store::workflow_repository{*_database}, _principal, interaction_id);
  }

  auto answer(std::string_view interaction_id, std::string_view answer_json, std::string_view request_key)
      -> std::expected<std::string, wire::failure> override {
    static engine::crypto::uuid_v7_source events;
    auto                                  interactions = engine::store::interaction_repository{*_database};
    return answer_in(interactions, _principal, events(), interaction_id, answer_json, request_key);
  }

  auto signal(std::string_view /*run_id*/, std::string_view /*name*/, std::string_view /*payload_json*/,
              std::string_view /*request_key*/) -> std::expected<std::string, wire::failure> override {
    return refusal(wire::status::unsupported, "a delegated actor sends no signal");
  }
};

/// The serving runtimes, by the database each serves: a held start is settled by a runtime, which a consumer operation's
/// context does not offer. A mutation's handler runs on that runtime's scheduler thread.
struct serving_runtimes {
  std::mutex                                                    mutex_;
  std::map<std::string, engine::runtime::runtime*, std::less<>> by_database_;

  static auto instance() -> serving_runtimes& {
    static auto all = serving_runtimes{};
    return all;
  }

  auto of(std::string const& database) -> engine::runtime::runtime* {
    auto const lock  = std::scoped_lock{mutex_};
    auto const found = by_database_.find(database);
    return found == by_database_.end() ? nullptr : found->second;
  }
};

/// The engine's refusal to settle a held start, as the protocol's failure.
auto settle_failure(engine::runtime::error const& failed) -> wire::failure {
  auto const text = std::string{failed.message()};
  auto const cut  = text.find('\n');
  using enum engine::runtime::error_code;
  auto const status = failed.code() == not_found ? wire::status::not_found
                      : failed.code() == invalid ? wire::status::invalid
                      : failed.code() == store   ? wire::status::unavailable
                                                 : wire::status::conflict;
  if (cut == std::string::npos) {
    return wire::failure{.code_ = status, .message_ = text, .details_json_ = "{}"};
  }
  return wire::failure{.code_         = status,
                       .message_      = text.substr(cut + 1),
                       .details_json_ = std::format(R"({{"reason":"{}"}})", text.substr(0, cut))};
}

auto held_in(engine::runtime::runtime& host, engine::store::workflow_repository const& workflows, std::string_view run_id)
    -> std::expected<std::optional<held_run>, wire::failure> {
  auto const hold = workflows.start_hold_of(run_id);
  if (!hold) {
    return refusal(wire::status::internal, std::string{hold.error().message()});
  }
  if (!*hold) {
    return std::optional<held_run>{};
  }
  auto grants = workflows.grants(run_id);
  if (!grants) {
    return refusal(wire::status::internal, std::string{grants.error().message()});
  }
  auto starter = workflows.bundle_starter_of(run_id);
  if (!starter) {
    return refusal(wire::status::internal, std::string{starter.error().message()});
  }
  if (!*starter) {
    return refusal(wire::status::internal, "a held run has no bundle admission");
  }
  auto out = held_run{.interaction_    = (**hold).interaction_id_,
                      .waiting_        = (**hold).state_ == engine::store::start_hold_state::held,
                      .grants_         = std::move(*grants),
                      .bundle_name_    = (**starter).bundle_name_,
                      .bundle_version_ = (**starter).bundle_version_};
  if (out.waiting_) {
    auto content = engine::runtime::read_installed_content(host, out.bundle_name_, out.bundle_version_, (**starter).principal_);
    if (!content) {
      return refusal(wire::status::conflict, std::string{content.error().message()});
    }
    out.content_ = std::move(*content);
  }
  return std::optional{std::move(out)};
}

auto settle_in(engine::runtime::runtime& host, std::string_view principal, std::string_view run_id, bool admit,
               std::string_view request_key) -> std::expected<void, wire::failure> {
  auto const decision = admit ? engine::store::start_decision::admit : engine::store::start_decision::refuse;
  if (auto settled = host.settle_start(run_id, decision, principal, request_key); !settled) {
    return std::unexpected(settle_failure(settled.error()));
  }
  return {};
}

/// The engine database as a consumer operation reads it, or null when it cannot be opened.
auto open_engine_database(std::filesystem::path const& database) -> std::unique_ptr<engine::store::database> {
  auto opened = engine::store::database::open(engine::store::options{.path_ = database, .create_ = false});
  if (!opened) {
    return nullptr;
  }
  return std::make_unique<engine::store::database>(std::move(*opened));
}

/// The engine as a consumer operation's caller reaches it: the context's ownership check, answer and
/// signal, and the caller's pending interactions read on a connection of the call's own.
class context_engine final : public run_engine {
  engine::transport::operation_context const& _context;
  std::filesystem::path                       _database;

public:
  context_engine(engine::transport::operation_context const& context, std::filesystem::path database)
      : _context(context), _database(std::move(database)) {
  }

  auto pending() -> std::expected<std::vector<pending_interaction>, wire::failure> override {
    auto opened = engine::store::database::open(engine::store::options{.path_ = _database, .create_ = false});
    if (!opened) {
      return refusal(wire::status::unavailable, std::string{opened.error().message()});
    }
    auto const interactions = engine::store::interaction_repository{*opened};
    return pending_in(interactions, _context.principal());
  }

  auto parent(std::string_view run_id) -> std::expected<std::optional<std::string>, wire::failure> override {
    auto run = _context.owned_run(run_id);
    if (!run) {
      if (run.error().code_ == wire::status::not_found) {
        return std::optional<std::string>{};
      }
      return std::unexpected(std::move(run.error()));
    }
    return std::optional{run->parent_run_id_.value_or("")};
  }

  auto acting_for(std::string_view principal) -> std::unique_ptr<run_engine> override {
    auto opened = open_engine_database(_database);
    return opened ? std::make_unique<delegated_engine>(std::move(opened), std::string{principal}) : nullptr;
  }

  auto closed(std::string_view interaction_id) -> std::optional<std::string> override {
    auto opened = open_engine_database(_database);
    if (!opened) {
      return std::nullopt;
    }
    auto const interactions = engine::store::interaction_repository{*opened};
    return closed_in(interactions, engine::store::workflow_repository{*opened}, _context.principal(), interaction_id);
  }

  auto answer(std::string_view interaction_id, std::string_view answer_json, std::string_view request_key)
      -> std::expected<std::string, wire::failure> override {
    return _context.answer_interaction(interaction_id, answer_json, request_key);
  }

  auto signal(std::string_view run_id, std::string_view name, std::string_view payload_json, std::string_view request_key)
      -> std::expected<std::string, wire::failure> override {
    return _context.send_signal(run_id, name, payload_json, request_key);
  }

  auto list_wait() const -> std::chrono::milliseconds override {
    return host::grant_list::daemon_wait;
  }

  auto held_start(std::string_view run_id) -> std::expected<std::optional<held_run>, wire::failure> override {
    if (auto const run = _context.owned_run(run_id); !run) {
      return std::unexpected(run.error());
    }
    auto opened = open_engine_database(_database);
    if (!opened) {
      return refusal(wire::status::unavailable, "the engine database cannot be read");
    }
    auto* const host = serving_runtimes::instance().of(_database.string());
    if (host == nullptr) {
      return refusal(wire::status::unavailable, "no runtime serves this database");
    }
    return held_in(*host, engine::store::workflow_repository{*opened}, run_id);
  }

  auto settle_start(std::string_view run_id, bool admit, std::string_view request_key)
      -> std::expected<void, wire::failure> override {
    auto* const host = serving_runtimes::instance().of(_database.string());
    if (host == nullptr) {
      return refusal(wire::status::unsupported, "this daemon cannot answer a held start");
    }
    return settle_in(*host, _context.principal(), run_id, admit, request_key);
  }
};

/// The engine of this process: the runtime's repositories, answer and signal, with `centuriond`'s results and codes.
class runtime_engine final : public run_engine {
  engine::runtime::runtime& _host;
  std::string               _principal;

public:
  runtime_engine(engine::runtime::runtime& host, std::string principal) : _host(host), _principal(std::move(principal)) {
  }

  auto pending() -> std::expected<std::vector<pending_interaction>, wire::failure> override {
    return pending_in(_host.interactions(), _principal);
  }

  auto parent(std::string_view run_id) -> std::expected<std::optional<std::string>, wire::failure> override {
    return parent_in(_host.workflows(), _principal, run_id);
  }

  auto closed(std::string_view interaction_id) -> std::optional<std::string> override {
    return closed_in(_host.interactions(), _host.workflows(), _principal, interaction_id);
  }

  auto acting_for(std::string_view principal) -> std::unique_ptr<run_engine> override {
    return std::make_unique<runtime_engine>(_host, std::string{principal});
  }

  auto held_start(std::string_view run_id) -> std::expected<std::optional<held_run>, wire::failure> override {
    return held_in(_host, _host.workflows(), run_id);
  }

  auto settle_start(std::string_view run_id, bool admit, std::string_view request_key)
      -> std::expected<void, wire::failure> override {
    return settle_in(_host, _principal, run_id, admit, request_key);
  }

  auto answer(std::string_view interaction_id, std::string_view answer_json, std::string_view request_key)
      -> std::expected<std::string, wire::failure> override {
    return answer_in(_host.interactions(), _principal, _host.new_identifier(), interaction_id, answer_json, request_key);
  }

  auto signal(std::string_view run_id, std::string_view name, std::string_view payload_json, std::string_view request_key)
      -> std::expected<std::string, wire::failure> override {
    auto sent = _host.signal(engine::runtime::signal_send{.run_id_       = std::string{run_id},
                                                          .name_         = std::string{name},
                                                          .payload_json_ = std::string{payload_json},
                                                          .principal_    = _principal,
                                                          .lineage_ref_  = std::nullopt,
                                                          .request_key_  = std::string{request_key}});
    if (!sent) {
      auto const& cause   = sent.error();
      auto        message = std::string{cause.message()};
      switch (cause.code()) {
      case engine::runtime::error_code::not_found:
        return refusal(wire::status::not_found, std::move(message));
      case engine::runtime::error_code::invalid:
        return refusal(wire::status::invalid, std::move(message));
      case engine::runtime::error_code::conflict:
        return refusal(wire::status::conflict, std::move(message));
      case engine::runtime::error_code::refused: {
        // A durable refusal's message is "<code>\n<message>": a full inbox, or an ended run.
        auto const split  = message.find('\n');
        auto const code   = message.substr(0, split);
        auto       reason = split == std::string::npos ? message : message.substr(split + 1);
        if (code == "not_found") {
          return refusal(wire::status::not_found, std::move(reason));
        }
        if (code == "resource_exhausted") {
          return refusal(wire::status::resource_exhausted, std::move(reason));
        }
        return refusal(wire::status::conflict, std::format("{}: {}", code, reason), "ended");
      }
      default:
        return refusal(wire::status::internal, std::move(message));
      }
    }
    auto out = json::writer{};
    out.begin_object().key("signal_id").value(sent->signal_id_).key("ordinal").value(sent->ordinal_);
    out.key("outcome").value(sent->delivered_ ? "delivered" : "queued").key("replayed").value(sent->replayed_).end_object();
    return finished(out);
  }
};

// ---------------------------------------------------------------------------
// A run read by its id: `centurion.run.get`.

auto status_name(engine::store::run_status status) -> std::string_view {
  using enum engine::store::run_status;
  switch (status) {
  case pending:
    return "pending";
  case runnable:
    return "runnable";
  case running:
    return "running";
  case waiting_activity:
    return "waiting_activity";
  case waiting_retry:
    return "waiting_retry";
  case waiting_user:
    return "waiting_user";
  case paused:
    return "paused";
  case suspended:
    return "suspended";
  case completed:
    return "completed";
  case failed:
    return "failed";
  case cancelled:
    return "cancelled";
  case nondeterministic:
    return "nondeterministic";
  case waiting_children:
    return "waiting_children";
  case waiting_timer:
    return "waiting_timer";
  case waiting_signal:
    return "waiting_signal";
  }
  return "unknown";
}

auto ended(engine::store::run_status status) -> bool {
  using enum engine::store::run_status;
  return status == completed || status == failed || status == cancelled || status == nondeterministic;
}

/// Writes a stored JSON text as the value it is, or null.
auto write_document(json::writer& out, std::optional<std::string> const& text) -> void {
  if (text) {
    if (auto document = json::document::parse(*text)) {
      out.value(document->root());
      return;
    }
  }
  out.null();
}

/// A run of the tree and its events.
struct viewed_run {
  engine::store::workflow_run                run_;
  std::vector<engine::store::workflow_event> events_;
};

/// @p root and every child run of it a child group started, breadth first. A run's status and cursor are read before its
/// gates, so that a follower from the cursor sees every change the reply may have missed.
auto tree_of(engine::store::workflow_repository const& workflows, engine::store::workflow_run root)
    -> std::expected<std::vector<viewed_run>, wire::failure> {
  auto found = std::vector<viewed_run>{};
  found.push_back({.run_ = std::move(root), .events_ = {}});
  for (auto next = std::size_t{0}; next < found.size() && found.size() <= tree_runs_max; ++next) {
    auto events = workflows.events(found[next].run_.id_);
    if (!events) {
      return refusal(wire::status::internal, std::string{events.error().message()});
    }
    found[next].events_ = std::move(*events);
    auto children       = std::vector<std::string>{};
    for (auto const& event : found[next].events_) {
      if (event.event_type_ != "children.requested" || !event.command_key_) {
        continue;
      }
      auto items = workflows.child_items(found[next].run_.id_, *event.command_key_);
      if (!items) {
        return refusal(wire::status::internal, std::string{items.error().message()});
      }
      for (auto const& item : *items) {
        if (item.child_run_id_) {
          children.push_back(*item.child_run_id_);
        }
      }
    }
    for (auto const& child : children) {
      auto read = workflows.run(child);
      if (!read) {
        return refusal(wire::status::internal, std::string{read.error().message()});
      }
      if (*read) {
        found.push_back({.run_ = std::move(**read), .events_ = {}});
      }
    }
  }
  return found;
}

/// The grant answering @p gate takes, or none when @p who may not answer it.
auto may_answer(std::optional<store::actor> const& who, store::stored_gate const& gate, bool publishes) -> bool {
  if (!who) {
    return false;
  }
  if (store::kind_of(gate.content_) == store::gate_kind::question) {
    return who->holds("question.answer");
  }
  auto const* grant = publishes ? "publish" : gate.content_.name_ == "spec" ? "begin" : "gate.answer";
  return !who->acts_for_ && who->holds(grant);
}

auto write_pending_gate(json::writer& out, pending_interaction const& item, store::stored_gate const& gate, bool publishes,
                        std::optional<store::actor> const& who) -> void {
  auto const question = store::kind_of(gate.content_) == store::gate_kind::question;
  out.begin_object().key("interaction_id").value(std::string_view{item.id_});
  out.key("run_id").value(std::string_view{item.run_id_});
  out.key("key").value(std::string_view{gate.gate_key_});
  out.key("name").value(std::string_view{gate.content_.name_});
  out.key("kind").value(question ? "question" : "approval");
  out.key("prompt").value(std::string_view{gate.content_.summary_});
  out.key("send").value(question ? "answer" : "decision");
  out.key("choices").begin_array();
  if (question) {
    for (auto const& choice : gate.content_.answers_ | std::views::drop(1)) {
      out.value(std::string_view{choice});
    }
  } else {
    for (auto const& decision : gate.content_.answers_) {
      if (decision != revise_decision) {
        out.value(std::string_view{decision});
      }
    }
  }
  out.end_array();
  out.key("publishes").value(publishes);
  out.key("may_answer").value(may_answer(who, gate, publishes));
  out.key("opened_at_ms").value(gate.opened_at_ms_);
  out.end_object();
}

auto view_run(std::filesystem::path const& database, std::string_view principal, std::string_view args_json)
    -> std::expected<std::string, wire::failure> {
  static constexpr auto allowed = std::array<std::string_view, 1>{"run_id"};
  auto                  args    = args_of(args_json, allowed);
  if (!args) {
    return std::unexpected(std::move(args.error()));
  }
  auto const run_id = required_text(*args, "run_id");
  if (!run_id) {
    return std::unexpected(run_id.error());
  }
  note_run(*run_id, {});

  // The store may not exist yet: then there is no actor, no gate and no turn to report.
  auto recorded = std::optional<store::database>{};
  if (auto opened = open_call_store(database, true)) {
    recorded.emplace(std::move(*opened));
  }
  auto who = std::optional<store::actor>{};
  if (recorded) {
    auto found = store::actor_for_principal(*recorded, principal);
    if (!found) {
      return store_refusal(found.error());
    }
    who = std::move(*found);
  }
  if (who) {
    note_actor(*who);
  }
  auto const reach = who && who->acts_for_ ? *who->acts_for_ : std::string{principal};

  auto opened = open_engine_database(database);
  if (!opened) {
    return refusal(wire::status::unavailable, "the engine database cannot be read");
  }
  auto const workflows    = engine::store::workflow_repository{*opened};
  auto const interactions = engine::store::interaction_repository{*opened};
  auto       parent       = parent_in(workflows, reach, *run_id);
  if (!parent) {
    return std::unexpected(std::move(parent.error()));
  }
  if (!*parent) {
    return refusal(wire::status::not_found, std::format("workflow run {} not found", *run_id));
  }
  auto read = workflows.run(*run_id);
  if (!read || !*read) {
    return refusal(wire::status::internal, "the run could not be read");
  }
  auto tree = tree_of(workflows, std::move(**read));
  if (!tree) {
    return std::unexpected(std::move(tree.error()));
  }
  auto const& run  = tree->front().run_;
  auto const  root = run.root_run_id_.empty() ? run.id_ : run.root_run_id_;
  note_run(*run_id, root);

  auto pending = pending_in(interactions, reach);
  if (!pending) {
    return std::unexpected(std::move(pending.error()));
  }
  auto gates = std::vector<store::stored_gate>{};
  auto turns = std::vector<store::turn_progress_row>{};
  if (recorded) {
    auto listed = store::list_gates(*recorded, root);
    if (!listed) {
      return store_refusal(listed.error());
    }
    gates     = std::move(*listed);
    auto rows = store::turn_progress(*recorded, root);
    if (!rows) {
      return store_refusal(rows.error());
    }
    turns = std::move(*rows);
  }
  auto const in_view = [&](std::string_view id) {
    return std::ranges::any_of(*tree, [&](viewed_run const& each) { return each.run_.id_ == id; });
  };

  auto out = json::writer{};
  out.begin_object().key("format").value("centurion.run.v1");
  out.key("run_id").value(std::string_view{run.id_});
  out.key("root_run_id").value(std::string_view{root});
  out.key("parent_run_id");
  run.parent_run_id_ ? out.value(std::string_view{*run.parent_run_id_}) : out.null();
  out.key("status").value(status_name(run.status_));
  out.key("ended").value(ended(run.status_));
  out.key("last_event_sequence").value(run.last_event_sequence_);
  // The step: the key of the latest event that names one.
  out.key("step");
  auto const& events = tree->front().events_;
  auto const  latest =
      std::ranges::find_if(events | std::views::reverse, [](auto const& event) { return event.command_key_.has_value(); });
  if (latest == (events | std::views::reverse).end()) {
    out.null();
  } else {
    out.begin_object().key("key").value(std::string_view{*latest->command_key_});
    out.key("event").value(std::string_view{latest->event_type_}).end_object();
  }
  out.key("turns").begin_array();
  for (auto const& turn : turns) {
    if (!in_view(turn.caller_run_id_)) {
      continue;
    }
    out.begin_object().key("run_id").value(std::string_view{turn.caller_run_id_});
    out.key("vendor").value(std::string_view{turn.vendor_});
    out.key("model").value(std::string_view{turn.model_});
    out.key("output_tokens").value(turn.output_tokens_);
    out.key("started_at_ms").value(turn.started_at_ms_);
    out.key("last_event_at_ms").value(turn.last_event_at_ms_).end_object();
  }
  out.end_array();
  out.key("result");
  write_document(out, ended(run.status_) ? run.result_json_ : std::nullopt);
  out.key("error");
  write_document(out, ended(run.status_) ? run.error_json_ : std::nullopt);
  out.key("runs").begin_array();
  for (auto const& each : *tree) {
    out.begin_object().key("run_id").value(std::string_view{each.run_.id_});
    out.key("parent_run_id");
    each.run_.parent_run_id_ ? out.value(std::string_view{*each.run_.parent_run_id_}) : out.null();
    out.key("status").value(status_name(each.run_.status_));
    out.key("last_event_sequence").value(each.run_.last_event_sequence_).end_object();
  }
  out.end_array();
  out.key("gates").begin_array();
  for (auto const& item : *pending) {
    if (!may_be_gate(item) || !in_view(item.run_id_)) {
      continue;
    }
    for (auto const& gate : gates) {
      if (gate.gate_run_id_ != item.run_id_ || std::format("{}{}", gate_reference_prefix, gate.gate_key_) != item.prompt_) {
        continue;
      }
      auto shown = store::get_gate_publication(*recorded, gate.run_id_, gate.gate_run_id_, gate.gate_key_);
      if (!shown) {
        return store_refusal(shown.error());
      }
      write_pending_gate(out, item, gate, shown->has_value(), who);
    }
  }
  out.end_array().end_object();
  return finished(out);
}

} // namespace

auto bind_starts(engine::runtime::runtime& host, std::filesystem::path const& served) -> review_binding {
  auto&      all      = serving_runtimes::instance();
  auto const database = served.string();
  {
    auto const lock = std::scoped_lock{all.mutex_};
    all.by_database_.insert_or_assign(database, &host);
  }
  return review_binding{[&all, &host, database] {
    auto const lock  = std::scoped_lock{all.mutex_};
    auto const found = all.by_database_.find(database);
    if (found != all.by_database_.end() && found->second == &host) {
      all.by_database_.erase(found);
    }
  }};
}

auto in_process_engine(engine::runtime::runtime& host, std::string principal) -> std::unique_ptr<run_engine> {
  return std::make_unique<runtime_engine>(host, std::move(principal));
}

auto write_operation(store::database& target, std::string_view principal, run_engine& on, std::string_view operation,
                     std::string_view args_json) -> std::expected<std::string, engine::wire::failure> {
  return write_operation(target, write_caller{.principal_ = std::string{principal}, .bundle_ = std::nullopt}, on, operation,
                         args_json);
}

auto write_operation(store::database& target, write_caller const& who, run_engine& on, std::string_view operation,
                     std::string_view args_json) -> std::expected<std::string, engine::wire::failure> {
  // Observed here too, so the CLI's `--local` and a reviewer workflow's calls log as `centuriond`'s do.
  return observed_call(operation, args_json, [&]() -> std::expected<std::string, engine::wire::failure> {
    // A delegated actor reaches the runs of the person it acts for; its own grants still decide what it may do there.
    auto delegated = std::unique_ptr<run_engine>{};
    if (!who.bundle_) {
      auto const actor = store::actor_for_principal(target, who.principal_);
      if (actor && *actor && (*actor)->acts_for_) {
        delegated = on.acting_for(*(*actor)->acts_for_);
        if (!delegated) {
          return refusal(wire::status::unavailable, "the runs of the person acted for cannot be reached");
        }
      }
    }
    auto& reach  = delegated ? *delegated : on;
    auto  result = [&]() -> std::expected<std::string, engine::wire::failure> {
      if (operation == gate_answer_operation) {
        return gate_answer(target, who, reach, args_json);
      }
      if (operation == steer_operation) {
        return steer(target, who, reach, args_json);
      }
      if (operation == spec_send_operation) {
        return spec_send(target, who, reach, args_json);
      }
      if (operation == spec_ready_operation) {
        return spec_ready(target, who, reach, args_json);
      }
      return refusal(wire::status::unsupported, std::format("no write operation {:?}", operation.substr(0, 64)));
    }();
    if (result) {
      log_write(operation, *result);
    }
    return result;
  });
}

auto run_operations(std::filesystem::path const& database) -> std::vector<engine::transport::consumer_operation> {
  return {engine::transport::consumer_operation{
      .name_    = std::string{run_get_operation},
      .kind_    = engine::transport::operation_kind::read,
      .handler_ = [database](engine::transport::operation_context const& context, std::string_view args_json)
          -> std::expected<std::string, wire::failure> { return view_run(database, context.principal(), args_json); },
      .stream_ = {}}};
}

auto write_operations(std::filesystem::path const& database) -> std::vector<engine::transport::consumer_operation> {
  auto served = std::vector<engine::transport::consumer_operation>{};
  for (auto const name : {gate_answer_operation, steer_operation, spec_send_operation, spec_ready_operation}) {
    served.push_back(engine::transport::consumer_operation{
        .name_    = std::string{name},
        .kind_    = engine::transport::operation_kind::mutation,
        .handler_ = [database, name](engine::transport::operation_context const& context,
                                     std::string_view args_json) -> std::expected<std::string, wire::failure> {
          auto opened = open_call_store(database, false);
          if (!opened) {
            return std::unexpected(std::move(opened.error()));
          }
          auto       on = context_engine{context, database};
          auto const who =
              write_caller{.principal_ = std::string{context.principal()}, .bundle_ = std::nullopt, .source_ = "daemon"};
          return write_operation(*opened, who, on, name, args_json);
        },
        .stream_ = {}});
  }
  return served;
}

} // namespace centurion::daemon
