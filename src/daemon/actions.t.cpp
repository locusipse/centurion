// Centurion's write operations, `centurion.gate.answer` and `centurion.steer`, over a store on disk and
// an engine that records what reaches it: the actor and grant check, the store row and its action record, the decision and
// ids the engine receives, retries, and engine refusals.
#include <catch2/catch_test_macros.hpp>

#include <stdlib.h>
#include <unistd.h>

import std;
import centurion.daemon;
import centurion.engine.wire;
import centurion.store;

namespace {

namespace daemon = centurion::daemon;
namespace store  = centurion::store;
namespace wire   = centurion::engine::wire;
namespace fs     = std::filesystem;

constexpr auto identity = std::string_view{"/engine/c.db"};
constexpr auto root     = std::string_view{"run-root"};
constexpr auto child    = std::string_view{"run-child"};

/// A store in a directory of its own, migrated, with a gate named @p gate_name opened by the root run.
class bench {
  fs::path _root;

public:
  std::optional<store::database> store_;

  bench() {
    auto pattern = (fs::temp_directory_path() / "cwo-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root      = pattern;
    auto wrote = store::open_writer(_root / "store.db", identity, store::migration_mode::apply);
    REQUIRE(wrote.has_value());
    store_.emplace(std::move(*wrote));
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;
  ~bench() {
    store_.reset();
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  auto open_gate(std::string_view name, std::string_view key, std::string_view by = root) -> void {
    auto put =
        store::put_gate(*store_, root, by, key,
                        store::gate{.name_ = std::string{name}, .summary_ = "look", .answers_ = {"approve", "reject", "revise"}});
    REQUIRE(put.has_value());
  }

  auto add_person(std::string_view name, std::vector<std::string> const& grants) -> void {
    auto added = store::add_actor(*store_, store::actor_kind::person, name, name);
    REQUIRE(added.has_value());
    auto owner = store::find_actor(*store_, store::actor_kind::person, "owner");
    REQUIRE(owner.has_value());
    REQUIRE(owner->has_value());
    if (!grants.empty()) {
      REQUIRE(store::grant_actions(*store_, added->first.actor_id_, grants, (**owner).actor_id_).has_value());
    }
  }

  /// Records revision @p revision of the root conductor's spec, with blob @p blob.
  auto add_version(std::int64_t revision, std::string_view blob) -> void {
    auto const text = std::string{"Line one.\nLine two.\n"};
    auto       put  = store::put_spec_version(*store_, root, root, revision,
                                              store::spec_version_record{.path_       = "docs/spec.md",
                                                                         .blob_       = std::string{blob},
                                                                         .bytes_      = static_cast<std::int64_t>(text.size()),
                                                                         .line_count_ = store::count_lines(text),
                                                                         .text_       = text},
                                              std::nullopt);
    REQUIRE(put.has_value());
  }

  auto call(std::string_view principal, daemon::run_engine& on, std::string_view operation, std::string_view args)
      -> std::expected<std::string, wire::failure> {
    return daemon::write_operation(*store_, principal, on, operation, args);
  }

  /// Adds the workflow actor @p name for bundle @p name with @p grants, given by `owner`.
  auto add_workflow(std::string_view name, std::vector<std::string> const& grants) -> void {
    auto added = store::add_actor(*store_, store::actor_kind::workflow, name, name);
    REQUIRE(added.has_value());
    auto owner = store::find_actor(*store_, store::actor_kind::person, "owner");
    REQUIRE(owner.has_value());
    REQUIRE(owner->has_value());
    if (!grants.empty()) {
      REQUIRE(store::grant_actions(*store_, added->first.actor_id_, grants, (**owner).actor_id_).has_value());
    }
  }

  /// Runs @p operation as the workflow of bundle @p bundle, reaching the engine as `local`.
  auto call_as_workflow(std::string_view bundle, daemon::run_engine& on, std::string_view operation, std::string_view args)
      -> std::expected<std::string, wire::failure> {
    return daemon::write_operation(*store_, daemon::write_caller{.principal_ = "local", .bundle_ = std::string{bundle}}, on,
                                   operation, args);
  }
};

struct answer_call {
  std::string interaction_;
  std::string answer_json_;
  std::string key_;
};

struct signal_call {
  std::string run_;
  std::string name_;
  std::string payload_json_;
  std::string key_;
};

/// An engine that owns a root run and its child for `local`, asks what @p pending holds, and records each call.
class fake_engine final : public daemon::run_engine {
public:
  std::vector<daemon::pending_interaction>        pending_;
  std::map<std::string, std::string, std::less<>> owned_{{std::string{root}, ""}, {std::string{child}, std::string{root}}};
  std::vector<answer_call>                        answers_;
  std::vector<signal_call>                        signals_;
  std::optional<wire::failure>                    refuse_next_;

  auto pending() -> std::expected<std::vector<daemon::pending_interaction>, wire::failure> override {
    return pending_;
  }

  auto parent(std::string_view run_id) -> std::expected<std::optional<std::string>, wire::failure> override {
    if (auto const found = owned_.find(run_id); found != owned_.end()) {
      return std::optional{found->second};
    }
    return std::optional<std::string>{};
  }

  auto answer(std::string_view interaction_id, std::string_view answer_json, std::string_view request_key)
      -> std::expected<std::string, wire::failure> override {
    if (refuse_next_) {
      auto refused = std::move(*refuse_next_);
      refuse_next_.reset();
      return std::unexpected(std::move(refused));
    }
    auto const replayed = std::ranges::any_of(answers_, [&](answer_call const& each) { return each.key_ == request_key; });
    answers_.push_back({std::string{interaction_id}, std::string{answer_json}, std::string{request_key}});
    return std::format(R"({{"id":"{}","run_id":"{}","outcome":"answered","replayed":{},"released":true}})", interaction_id, root,
                       replayed);
  }

  auto signal(std::string_view run_id, std::string_view name, std::string_view payload_json, std::string_view request_key)
      -> std::expected<std::string, wire::failure> override {
    if (refuse_next_) {
      auto refused = std::move(*refuse_next_);
      refuse_next_.reset();
      return std::unexpected(std::move(refused));
    }
    auto const replayed = std::ranges::any_of(signals_, [&](signal_call const& each) { return each.key_ == request_key; });
    signals_.push_back({std::string{run_id}, std::string{name}, std::string{payload_json}, std::string{request_key}});
    return std::format(R"({{"signal_id":"sig-1","ordinal":1,"outcome":"queued","replayed":{}}})", replayed);
  }
};

auto reason_of(wire::failure const& failure) -> std::string {
  auto const at = failure.details_json_.find(R"("reason":")");
  if (at == std::string::npos) {
    return {};
  }
  auto const from = at + 10;
  return failure.details_json_.substr(from, failure.details_json_.find('"', from) - from);
}

auto answers_of(bench& here, std::string_view gate_key, std::string_view gate_run = root)
    -> std::vector<store::stored_gate_answer> {
  auto listed = store::list_gate_answers(*here.store_, root, gate_run, gate_key);
  REQUIRE(listed.has_value());
  return std::move(*listed);
}

auto record_of(bench& here, std::string_view record, std::string_view key) -> std::optional<store::action_record> {
  auto found = store::get_action_record(*here.store_, root, record, key);
  REQUIRE(found.has_value());
  return std::move(*found);
}

auto actor_id(bench& here, std::string_view name) -> std::string {
  auto found = store::find_actor(*here.store_, store::actor_kind::person, name);
  REQUIRE(found.has_value());
  REQUIRE(found->has_value());
  return (**found).actor_id_;
}

auto gate_answer_args(std::string_view target, std::string_view decision, std::string_view key) -> std::string {
  return std::format(R"({{"target":"{}","decision":"{}","request_key":"{}"}})", target, decision, key);
}

// Two spec versions' blobs.
auto const blob_v1 = std::string(40, 'a');
auto const blob_v2 = std::string(40, 'b');

auto send_args(std::string_view blob, std::string_view key) -> std::string {
  return std::format(R"({{"run_id":"{}","blob":"{}","comments":[{{"id":"c1","kind":"remark","lines":{{"start":1,"end":1}},)"
                     R"("quote":"Line one.","text":"Why this line?"}}],"request_key":"{}"}})",
                     root, blob, key);
}

auto ready_args(std::string_view blob, std::string_view key) -> std::string {
  return std::format(R"({{"run_id":"{}","blob":"{}","request_key":"{}"}})", root, blob, key);
}

auto batches_of(bench& here) -> std::vector<store::stored_spec_batch> {
  auto record = store::spec_history(*here.store_, root);
  REQUIRE(record.has_value());
  auto found = std::vector<store::stored_spec_batch>{};
  for (auto const& conductor : record->conductors_) {
    found.insert(found.end(), conductor.batches_.begin(), conductor.batches_.end());
  }
  return found;
}

auto verdicts_of(bench& here) -> std::vector<store::stored_spec_ready> {
  auto listed = store::list_spec_ready(*here.store_, root);
  REQUIRE(listed.has_value());
  return std::move(*listed);
}

} // namespace

TEST_CASE("gate.answer records the attempt and who gave it under which grant, and the engine receives ids only",
          "[daemon][actions]") {
  bench here;
  here.open_gate("review", "phase-0.gate-1");
  fake_engine on;
  on.pending_ = {{"i-1", std::string{root}, "question", "centurion gate phase-0.gate-1"}};

  auto answered = here.call("local", on, daemon::gate_answer_operation, gate_answer_args(root, "approve", "k-1"));
  INFO((answered ? *answered : answered.error().message_));
  REQUIRE(answered.has_value());
  CHECK(answered->contains(R"("gate":"review")"));
  CHECK(answered->contains(R"("outcome":"answered")"));
  CHECK(answered->contains(R"("resolved":true)"));
  CHECK(answered->contains(R"("actor":{"kind":"person","name":"owner"})"));
  CHECK(answered->contains(R"("grant":"gate.answer")"));

  REQUIRE(on.answers_.size() == 1);
  CHECK(on.answers_.front().interaction_ == "i-1");
  CHECK(on.answers_.front().key_ == "k-1");
  auto const rows = answers_of(here, "phase-0.gate-1");
  REQUIRE(rows.size() == 1);
  auto const& row = rows.front().content_;
  CHECK(row.decision_ == "approve");
  CHECK(row.by_principal_ == "local");
  // A JSON string whose text is the decision and the ids that point at the row; no reason, no principal.
  CHECK(on.answers_.front().answer_json_ ==
        std::format(R"("{{\"decision\":\"approve\",\"interaction_id\":\"i-1\",\"answer_id\":\"{}\"}}")", row.answer_id_));

  auto const record = record_of(here, "gate_answer", store::gate_answer_record_key(root, "phase-0.gate-1", row.answer_id_));
  REQUIRE(record.has_value());
  CHECK(record->actor_id_ == actor_id(here, "owner"));
  CHECK(record->action_ == "gate.answer");
  CHECK(record->principal_ == std::optional<std::string>{"local"});
  CHECK(record->request_key_ == std::optional<std::string>{"k-1"});
  CHECK(record->state_ == store::action_state::delivered);

  SECTION("a retry under the same key writes nothing new and the engine replays") {
    auto again = here.call("local", on, daemon::gate_answer_operation, gate_answer_args("i-1", "approve", "k-1"));
    REQUIRE(again.has_value());
    CHECK(again->contains(R"("outcome":"replayed")"));
    CHECK(answers_of(here, "phase-0.gate-1").size() == 1);
  }
  SECTION("other content under the same key is a conflict, and the engine is not called") {
    auto other = here.call("local", on, daemon::gate_answer_operation,
                           R"({"target":"i-1","decision":"reject","reason":"no","request_key":"k-1"})");
    REQUIRE_FALSE(other.has_value());
    CHECK(other.error().code_ == wire::status::conflict);
    CHECK(other.error().message_.contains("already used with another answer"));
    CHECK(on.answers_.size() == 1);
  }
}

TEST_CASE("gate.answer refuses revise, and any decision but approve and reject, before it writes", "[daemon][actions]") {
  bench here;
  here.open_gate("spec", "phase-0.gate-1");
  fake_engine on;
  on.pending_ = {{"i-1", std::string{root}, "question", "centurion gate phase-0.gate-1"}};
  for (auto const* decision : {"revise", "ready", "maybe"}) {
    auto refused = here.call("local", on, daemon::gate_answer_operation, gate_answer_args("i-1", decision, "k-1"));
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code_ == wire::status::invalid);
    CHECK(reason_of(refused.error()) == "decision");
  }
  CHECK(answers_of(here, "phase-0.gate-1").empty());
  CHECK(on.answers_.empty());
}

TEST_CASE("the spec gate takes begin and the others gate.answer; a refusal writes nothing", "[daemon][actions]") {
  bench here;
  here.open_gate("spec", "phase-0.gate-1");
  here.open_gate("plan", "phase-0.gate-2", child);
  // alice answers gates but may not begin; the runs are hers too.
  here.add_person("alice", {"gate.answer", "comment", "ready"});
  fake_engine on;
  on.pending_ = {{"i-spec", std::string{root}, "question", "centurion gate phase-0.gate-1"},
                 {"i-plan", std::string{child}, "question", "centurion gate phase-0.gate-2"}};

  auto spec = here.call("alice", on, daemon::gate_answer_operation, gate_answer_args("i-spec", "approve", "a-1"));
  REQUIRE_FALSE(spec.has_value());
  CHECK(spec.error().code_ == wire::status::invalid);
  CHECK(reason_of(spec.error()) == "not_granted");
  CHECK(answers_of(here, "phase-0.gate-1").empty());
  CHECK(on.answers_.empty());

  auto plan = here.call("alice", on, daemon::gate_answer_operation,
                        R"({"target":"run-root","gate":"plan","decision":"reject","reason":"too big","request_key":"a-2"})");
  INFO((plan ? *plan : plan.error().message_));
  REQUIRE(plan.has_value());
  CHECK(plan->contains(R"("grant":"gate.answer")"));
  CHECK(plan->contains(R"("name":"alice")"));
  auto const rows = answers_of(here, "phase-0.gate-2", child);
  REQUIRE(rows.size() == 1);
  CHECK(rows.front().content_.reason_ == "too big");
  // The reason stays in the store: the engine's answer carries none.
  REQUIRE(on.answers_.size() == 1);
  CHECK_FALSE(on.answers_.front().answer_json_.contains("too big"));

  SECTION("the owner, who holds begin, answers the spec gate") {
    auto begun = here.call("local", on, daemon::gate_answer_operation, gate_answer_args("i-spec", "approve", "o-1"));
    REQUIRE(begun.has_value());
    CHECK(begun->contains(R"("grant":"begin")"));
  }
}

TEST_CASE("approving a gate that shows a publication takes publish; rejecting it takes gate.answer",
          "[daemon][actions][publish]") {
  bench      here;
  auto const block = std::string{"Publish acme/widgets\nbase main\nbranch centurion/change\n"};
  auto const id    = std::string(64, 'e');
  auto const shown = store::publication{.publication_id_ = id,
                                        .step_key_       = "phase-1.publish-1",
                                        .owner_          = "acme",
                                        .repo_           = "widgets",
                                        .base_           = "main",
                                        .merge_base_     = std::string(40, 'b'),
                                        .branch_         = "centurion/change",
                                        .head_           = std::string(40, 'a'),
                                        .commit_count_   = 1,
                                        .title_          = "Add the widget",
                                        .body_           = "A body.",
                                        .block_          = block};
  REQUIRE(store::put_publication(*here.store_, root, shown).has_value());
  REQUIRE(store::put_gate(*here.store_, root, root, "phase-1.gate-1",
                          store::gate{.name_ = "pr", .summary_ = "Approve?\n" + block, .answers_ = {"approve", "reject"}}, id)
              .has_value());
  here.add_person("alice", {"gate.answer", "comment", "ready", "begin"});
  here.add_person("bob", {"publish"});
  fake_engine on;
  on.pending_ = {{"i-pr", std::string{root}, "question", "centurion gate phase-1.gate-1"}};

  auto const approve_by_alice = here.call("alice", on, daemon::gate_answer_operation, gate_answer_args("i-pr", "approve", "a-1"));
  REQUIRE_FALSE(approve_by_alice.has_value());
  CHECK(reason_of(approve_by_alice.error()) == "not_granted");
  CHECK(answers_of(here, "phase-1.gate-1").empty());
  CHECK(on.answers_.empty());

  SECTION("a person who holds publish approves it") {
    auto approved = here.call("bob", on, daemon::gate_answer_operation, gate_answer_args("i-pr", "approve", "b-1"));
    INFO((approved ? *approved : approved.error().message_));
    REQUIRE(approved.has_value());
    CHECK(approved->contains(R"("grant":"publish")"));
    CHECK(on.answers_.size() == 1);
  }
  SECTION("a person who only answers gates may reject it") {
    auto rejected = here.call("alice", on, daemon::gate_answer_operation, gate_answer_args("i-pr", "reject", "a-2"));
    REQUIRE(rejected.has_value());
    CHECK(rejected->contains(R"("grant":"gate.answer")"));
  }
  SECTION("a person who holds publish and not gate.answer cannot reject it") {
    auto rejected = here.call("bob", on, daemon::gate_answer_operation, gate_answer_args("i-pr", "reject", "b-2"));
    REQUIRE_FALSE(rejected.has_value());
    CHECK(reason_of(rejected.error()) == "not_granted");
  }
}

TEST_CASE("a principal with no actor, or a run the caller does not own, is not_found", "[daemon][actions]") {
  bench here;
  here.open_gate("review", "phase-0.gate-1");
  fake_engine on;
  on.pending_ = {{"i-1", std::string{root}, "question", "centurion gate phase-0.gate-1"}};

  auto stranger = here.call("mallory", on, daemon::gate_answer_operation, gate_answer_args("i-1", "approve", "m-1"));
  REQUIRE_FALSE(stranger.has_value());
  CHECK(stranger.error().code_ == wire::status::not_found);
  auto steered = here.call("mallory", on, daemon::steer_operation, R"({"run_id":"run-root","note":"hi","request_key":"m-2"})");
  REQUIRE_FALSE(steered.has_value());
  CHECK(steered.error().code_ == wire::status::not_found);

  // bob holds every grant but owns no run: the engine shows him none of these runs.
  here.add_person("bob", {"begin", "gate.answer", "steer"});
  fake_engine theirs;
  theirs.owned_.clear();
  auto by_run = here.call("bob", theirs, daemon::gate_answer_operation,
                          R"({"target":"run-root","gate":"review","decision":"approve","request_key":"b-1"})");
  REQUIRE_FALSE(by_run.has_value());
  CHECK(by_run.error().code_ == wire::status::not_found);
  auto steer_other =
      here.call("bob", theirs, daemon::steer_operation, R"({"run_id":"run-root","note":"hi","request_key":"b-2"})");
  REQUIRE_FALSE(steer_other.has_value());
  CHECK(steer_other.error().code_ == wire::status::not_found);
  CHECK(answers_of(here, "phase-0.gate-1").empty());
  CHECK(theirs.answers_.empty());
  CHECK(theirs.signals_.empty());
}

TEST_CASE("an engine refusal leaves the attempt failed with its code, and a retry delivers once", "[daemon][actions]") {
  bench here;
  here.open_gate("review", "phase-0.gate-1");
  fake_engine on;
  on.pending_     = {{"i-1", std::string{root}, "question", "centurion gate phase-0.gate-1"}};
  on.refuse_next_ = wire::failure{.code_ = wire::status::unavailable, .message_ = "lost", .details_json_ = "{}"};

  auto lost = here.call("local", on, daemon::gate_answer_operation, gate_answer_args("i-1", "approve", "r-1"));
  REQUIRE_FALSE(lost.has_value());
  CHECK(lost.error().code_ == wire::status::unavailable);
  auto const rows = answers_of(here, "phase-0.gate-1");
  REQUIRE(rows.size() == 1);
  auto const key    = store::gate_answer_record_key(root, "phase-0.gate-1", rows.front().content_.answer_id_);
  auto const failed = record_of(here, "gate_answer", key);
  REQUIRE(failed.has_value());
  CHECK(failed->state_ == store::action_state::failed);
  CHECK(failed->error_ == std::optional<std::string>{"unavailable"});

  // The same request again finds its rows, writes none, and the engine call is made now.
  auto retried = here.call("local", on, daemon::gate_answer_operation, gate_answer_args("i-1", "approve", "r-1"));
  REQUIRE(retried.has_value());
  CHECK(answers_of(here, "phase-0.gate-1").size() == 1);
  REQUIRE(on.answers_.size() == 1);
  auto const delivered = record_of(here, "gate_answer", key);
  REQUIRE(delivered.has_value());
  CHECK(delivered->state_ == store::action_state::delivered);
  CHECK_FALSE(delivered->error_.has_value());
}

TEST_CASE("a target that is not a gate, several gates or none are refused as before", "[daemon][actions]") {
  bench here;
  here.open_gate("alpha", "phase-0.gate-1");
  here.open_gate("beta", "phase-0.gate-2", child);
  fake_engine on;
  on.pending_ = {{"i-a", std::string{root}, "question", "centurion gate phase-0.gate-1"},
                 {"i-b", std::string{child}, "question", "centurion gate phase-0.gate-2"},
                 {"i-p", std::string{root}, "question", "plain question"}};
  auto plain  = here.call("local", on, daemon::gate_answer_operation, gate_answer_args("i-p", "approve", "p-1"));
  REQUIRE_FALSE(plain.has_value());
  CHECK(reason_of(plain.error()) == "not_a_gate");
  auto both = here.call("local", on, daemon::gate_answer_operation, gate_answer_args(root, "approve", "p-2"));
  REQUIRE_FALSE(both.has_value());
  CHECK(reason_of(both.error()) == "ambiguous_gate");
  CHECK(both.error().message_.contains("i-a"));
  CHECK(both.error().message_.contains("i-b"));
  auto none = here.call("local", on, daemon::gate_answer_operation,
                        R"({"target":"run-root","gate":"gamma","decision":"approve","request_key":"p-3"})");
  REQUIRE_FALSE(none.has_value());
  CHECK(reason_of(none.error()) == "no_pending_gate");
  auto unknown = here.call("local", on, daemon::gate_answer_operation,
                           R"({"target":"i-a","decision":"approve","request_key":"p-4","by":"someone"})");
  REQUIRE_FALSE(unknown.has_value());
  CHECK(unknown.error().code_ == wire::status::invalid);
  CHECK(on.answers_.empty());
}

TEST_CASE("steer records the note and who sent it, and signals the note's id only", "[daemon][actions][steering]") {
  bench       here;
  fake_engine on;
  auto sent = here.call("local", on, daemon::steer_operation, R"({"run_id":"run-child","note":"use tabs","request_key":"s-1"})");
  INFO((sent ? *sent : sent.error().message_));
  REQUIRE(sent.has_value());
  CHECK(sent->contains(R"("outcome":"queued")"));
  CHECK(sent->contains(R"("grant":"steer")"));
  auto notes = store::list_steering_notes(*here.store_, root);
  REQUIRE(notes.has_value());
  REQUIRE(notes->size() == 1);
  auto const& note = notes->front().content_;
  CHECK(note.target_run_id_ == child);
  CHECK(note.by_principal_ == "local");
  REQUIRE(on.signals_.size() == 1);
  CHECK(on.signals_.front().run_ == child);
  CHECK(on.signals_.front().name_ == daemon::steer_signal);
  CHECK(on.signals_.front().payload_json_ == std::format(R"({{"note_id":"{}"}})", note.note_id_));
  auto const record = record_of(here, "steering_note", note.note_id_);
  REQUIRE(record.has_value());
  CHECK(record->actor_id_ == actor_id(here, "owner"));
  CHECK(record->action_ == "steer");
  CHECK(record->state_ == store::action_state::delivered);

  SECTION("the same request replays; another note under the key is a conflict") {
    auto again =
        here.call("local", on, daemon::steer_operation, R"({"run_id":"run-child","note":"use tabs","request_key":"s-1"})");
    REQUIRE(again.has_value());
    CHECK(again->contains(R"("replayed":true)"));
    CHECK(again->contains(note.note_id_));
    auto other = here.call("local", on, daemon::steer_operation, R"({"run_id":"run-child","note":"spaces","request_key":"s-1"})");
    REQUIRE_FALSE(other.has_value());
    CHECK(other.error().code_ == wire::status::conflict);
    CHECK(other.error().message_.contains("already used with another note"));
    CHECK(on.signals_.size() == 2);
  }
  SECTION("an ended run leaves the note failed with the engine's code") {
    on.refuse_next_ =
        wire::failure{.code_ = wire::status::conflict, .message_ = "ended", .details_json_ = R"({"reason":"ended"})"};
    auto ended =
        here.call("local", on, daemon::steer_operation, R"({"run_id":"run-root","note":"too late","request_key":"s-2"})");
    REQUIRE_FALSE(ended.has_value());
    CHECK(ended.error().code_ == wire::status::conflict);
    auto listed = store::list_steering_notes(*here.store_, root);
    REQUIRE(listed.has_value());
    auto const late = std::ranges::find(*listed, std::string{"too late"}, [](auto const& each) { return each.content_.note_; });
    REQUIRE(late != listed->end());
    auto const failed = record_of(here, "steering_note", late->content_.note_id_);
    REQUIRE(failed.has_value());
    CHECK(failed->state_ == store::action_state::failed);
    CHECK(failed->error_ == std::optional<std::string>{"conflict"});
  }
  SECTION("a person without steer is refused before anything is written") {
    here.add_person("carol", {"comment"});
    fake_engine hers;
    auto refused = here.call("carol", hers, daemon::steer_operation, R"({"run_id":"run-root","note":"hi","request_key":"c-1"})");
    REQUIRE_FALSE(refused.has_value());
    CHECK(reason_of(refused.error()) == "not_granted");
    CHECK(hers.signals_.empty());
  }
}

TEST_CASE("spec.send stores one batch with its revise attempt and who sent it, and answers the spec gate with ids only",
          "[daemon][actions][spec]") {
  bench here;
  here.open_gate("spec", "phase-0.gate-1");
  here.add_version(1, blob_v1);
  fake_engine on;
  on.pending_ = {{"i-1", std::string{root}, "question", "centurion gate phase-0.gate-1"}};

  auto sent = here.call("local", on, daemon::spec_send_operation, send_args(blob_v1, "s-1"));
  INFO((sent ? *sent : sent.error().message_));
  REQUIRE(sent.has_value());
  CHECK(sent->contains(R"("outcome":"answered")"));
  CHECK(sent->contains(R"("created":true)"));
  CHECK(sent->contains(R"("actor":{"kind":"person","name":"owner"})"));
  CHECK(sent->contains(R"("grant":"comment")"));

  auto const batches = batches_of(here);
  REQUIRE(batches.size() == 1);
  auto const& batch = batches.front().content_;
  CHECK(batch.blob_ == blob_v1);
  CHECK(batch.gate_key_ == "phase-0.gate-1");
  CHECK(batch.actor_kind_ == "person");
  CHECK(batch.by_claimed_ == "local");
  REQUIRE(batch.comments_.size() == 1);
  CHECK(batch.comments_.front().text_ == "Why this line?");

  auto const rows = answers_of(here, "phase-0.gate-1");
  REQUIRE(rows.size() == 1);
  CHECK(rows.front().content_.decision_ == "revise");
  auto const record = record_of(here, "spec_batch", batch.batch_id_);
  REQUIRE(record.has_value());
  CHECK(record->actor_id_ == actor_id(here, "owner"));
  CHECK(record->action_ == "comment");
  CHECK(record->request_key_ == std::optional<std::string>{"s-1"});
  CHECK(record->state_ == store::action_state::delivered);

  // The engine receives the decision and the ids; the comments stay in the store.
  REQUIRE(on.answers_.size() == 1);
  CHECK(on.answers_.front().interaction_ == "i-1");
  CHECK(on.answers_.front().answer_json_ ==
        std::format(R"("{{\"decision\":\"revise\",\"batch\":\"{}\",\"interaction_id\":\"i-1\",\"answer_id\":\"{}\"}}")",
                    batch.batch_id_, rows.front().content_.answer_id_));
  CHECK_FALSE(on.answers_.front().answer_json_.contains("Why this line"));

  SECTION("a retry under the same key writes nothing new and the engine replays") {
    auto again = here.call("local", on, daemon::spec_send_operation, send_args(blob_v1, "s-1"));
    REQUIRE(again.has_value());
    CHECK(again->contains(R"("outcome":"replayed")"));
    CHECK(again->contains(R"("created":false)"));
    CHECK(batches_of(here).size() == 1);
    CHECK(answers_of(here, "phase-0.gate-1").size() == 1);
  }
  SECTION("a retry after the gate was answered finds its batch by the request and the engine replays") {
    on.pending_.clear();
    auto again = here.call("local", on, daemon::spec_send_operation, send_args(blob_v1, "s-1"));
    INFO((again ? *again : again.error().message_));
    REQUIRE(again.has_value());
    CHECK(again->contains(R"("outcome":"replayed")"));
    CHECK(batches_of(here).size() == 1);
  }
}

TEST_CASE("spec.send refuses without comment, on an older version, and with no spec gate that takes comments; nothing is "
          "written",
          "[daemon][actions][spec]") {
  bench here;
  here.open_gate("spec", "phase-0.gate-1");
  here.open_gate("review", "phase-0.gate-2");
  here.add_version(1, blob_v1);
  here.add_person("alice", {"ready", "begin"});
  fake_engine on;
  on.pending_ = {{"i-1", std::string{root}, "question", "centurion gate phase-0.gate-1"}};

  auto ungranted = here.call("alice", on, daemon::spec_send_operation, send_args(blob_v1, "a-1"));
  REQUIRE_FALSE(ungranted.has_value());
  CHECK(reason_of(ungranted.error()) == "not_granted");

  here.add_version(2, blob_v2);
  auto stale = here.call("local", on, daemon::spec_send_operation, send_args(blob_v1, "s-1"));
  REQUIRE_FALSE(stale.has_value());
  CHECK(stale.error().code_ == wire::status::conflict);
  CHECK(reason_of(stale.error()) == "stale_version");

  auto unknown = here.call("local", on, daemon::spec_send_operation, send_args(std::string(40, 'c'), "s-2"));
  REQUIRE_FALSE(unknown.has_value());
  CHECK(reason_of(unknown.error()) == "no_version");

  on.pending_  = {{"i-2", std::string{root}, "question", "centurion gate phase-0.gate-2"}};
  auto no_gate = here.call("local", on, daemon::spec_send_operation, send_args(blob_v2, "s-3"));
  REQUIRE_FALSE(no_gate.has_value());
  CHECK(reason_of(no_gate.error()) == "no_revise_gate");

  CHECK(batches_of(here).empty());
  CHECK(answers_of(here, "phase-0.gate-1").empty());
  CHECK(on.answers_.empty());
}

TEST_CASE("spec.ready on the current version records the verdict and signals the conductor with ids only; it never answers "
          "the spec gate, and the version takes no more comments",
          "[daemon][actions][spec]") {
  bench here;
  here.open_gate("spec", "phase-0.gate-1");
  here.add_version(1, blob_v1);
  here.add_person("reviewer", {"ready"});
  fake_engine on;
  on.pending_ = {{"i-1", std::string{root}, "question", "centurion gate phase-0.gate-1"}};

  auto ready = here.call("reviewer", on, daemon::spec_ready_operation, ready_args(blob_v1, "r-1"));
  INFO((ready ? *ready : ready.error().message_));
  REQUIRE(ready.has_value());
  CHECK(ready->contains(R"("outcome":"ready")"));
  CHECK(ready->contains(R"("signal_outcome":"queued")"));
  CHECK(ready->contains(R"("revision":1)"));
  CHECK(ready->contains(R"("actor":{"kind":"person","name":"reviewer"})"));
  CHECK(ready->contains(R"("grant":"ready")"));

  // Ready is a verdict, not an answer: the gate still waits for begin.
  CHECK(on.answers_.empty());
  REQUIRE(on.signals_.size() == 1);
  CHECK(on.signals_.front().run_ == root);
  CHECK(on.signals_.front().name_ == daemon::ready_signal);
  CHECK(on.signals_.front().name_ == "spec.ready");
  auto const verdicts = verdicts_of(here);
  REQUIRE(verdicts.size() == 1);
  auto const& verdict = verdicts.front();
  CHECK(on.signals_.front().payload_json_ ==
        std::format(R"({{"verdict_id":"{}","blob":"{}"}})", verdict.content_.verdict_id_, blob_v1));
  CHECK(verdict.content_.revision_ == 1);
  CHECK(verdict.actor_name_ == "reviewer");
  CHECK(verdict.state_ == std::optional{store::action_state::delivered});

  auto closed = here.call("local", on, daemon::spec_send_operation, send_args(blob_v1, "s-1"));
  REQUIRE_FALSE(closed.has_value());
  CHECK(closed.error().code_ == wire::status::conflict);
  CHECK(reason_of(closed.error()) == "version_ready");
  CHECK(closed.error().message_.contains("reviewer"));
  CHECK(batches_of(here).empty());
  CHECK(on.answers_.empty());

  // The person who may begin still answers the gate.
  auto begun = here.call("local", on, daemon::gate_answer_operation, gate_answer_args("i-1", "approve", "g-1"));
  REQUIRE(begun.has_value());
  CHECK(begun->contains(R"("grant":"begin")"));

  SECTION("a retry under the same key records nothing new and the engine replays") {
    auto again = here.call("reviewer", on, daemon::spec_ready_operation, ready_args(blob_v1, "r-1"));
    REQUIRE(again.has_value());
    CHECK(again->contains(R"("replayed":true)"));
    CHECK(again->contains(R"("created":false)"));
    CHECK(verdicts_of(here).size() == 1);
  }
}

TEST_CASE("spec.ready on a superseded version is recorded and reaches no run; without the grant it writes nothing",
          "[daemon][actions][spec]") {
  bench here;
  here.open_gate("spec", "phase-0.gate-1");
  here.add_version(1, blob_v1);
  here.add_version(2, blob_v2);
  here.add_person("bob", {"comment"});
  fake_engine on;
  on.pending_ = {{"i-1", std::string{root}, "question", "centurion gate phase-0.gate-1"}};

  auto refused = here.call("bob", on, daemon::spec_ready_operation, ready_args(blob_v2, "b-1"));
  REQUIRE_FALSE(refused.has_value());
  CHECK(reason_of(refused.error()) == "not_granted");
  CHECK(verdicts_of(here).empty());

  auto old = here.call("local", on, daemon::spec_ready_operation, ready_args(blob_v1, "r-1"));
  INFO((old ? *old : old.error().message_));
  REQUIRE(old.has_value());
  CHECK(old->contains(R"("outcome":"superseded")"));
  CHECK(on.signals_.empty());
  auto const verdicts = verdicts_of(here);
  REQUIRE(verdicts.size() == 1);
  CHECK(verdicts.front().state_ == std::optional{store::action_state::recorded});
  auto none = store::ready_for_version(*here.store_, root, root, blob_v1);
  REQUIRE(none.has_value());
  CHECK_FALSE(none->has_value());

  // The current version still takes comments.
  auto sent = here.call("local", on, daemon::spec_send_operation, send_args(blob_v2, "s-1"));
  INFO((sent ? *sent : sent.error().message_));
  CHECK(sent.has_value());
}

TEST_CASE("a ready verdict whose signal failed is recorded failed and closes nothing", "[daemon][actions][spec]") {
  bench here;
  here.open_gate("spec", "phase-0.gate-1");
  here.add_version(1, blob_v1);
  fake_engine on;
  on.pending_     = {{"i-1", std::string{root}, "question", "centurion gate phase-0.gate-1"}};
  on.refuse_next_ = wire::failure{
      .code_ = wire::status::conflict, .message_ = "invalid_state: the run has ended", .details_json_ = R"({"reason":"ended"})"};

  auto ready = here.call("local", on, daemon::spec_ready_operation, ready_args(blob_v1, "r-1"));
  REQUIRE_FALSE(ready.has_value());
  CHECK(ready.error().code_ == wire::status::conflict);
  auto const verdicts = verdicts_of(here);
  REQUIRE(verdicts.size() == 1);
  CHECK(verdicts.front().state_ == std::optional{store::action_state::failed});
  CHECK(verdicts.front().error_ == std::optional<std::string>{"conflict"});

  auto sent = here.call("local", on, daemon::spec_send_operation, send_args(blob_v1, "s-1"));
  INFO((sent ? *sent : sent.error().message_));
  CHECK(sent.has_value());
}

// ---------------------------------------------------------------------------
// Workflow actors: the same handlers, with the actor the calling run's bundle maps to.

namespace {

auto workflow_id(bench& here, std::string_view name) -> std::string {
  auto found = store::find_actor(*here.store_, store::actor_kind::workflow, name);
  REQUIRE(found.has_value());
  REQUIRE(found->has_value());
  return (**found).actor_id_;
}

} // namespace

TEST_CASE("a workflow sends a batch and marks ready under its own grants; the store names its kind and bundle",
          "[daemon][actions][review]") {
  bench here;
  here.open_gate("spec", "phase-0.gate-1");
  here.add_version(1, blob_v1);
  here.add_workflow("reviewer", {"comment", "ready"});
  fake_engine on;
  on.pending_ = {{"i-1", std::string{root}, "question", "centurion gate phase-0.gate-1"}};

  auto sent = here.call_as_workflow("reviewer", on, daemon::spec_send_operation, send_args(blob_v1, "review-1"));
  INFO((sent ? *sent : sent.error().message_));
  REQUIRE(sent.has_value());
  CHECK(sent->contains(R"("actor":{"kind":"workflow","name":"reviewer"})"));
  auto const batches = batches_of(here);
  REQUIRE(batches.size() == 1);
  auto const& batch = batches.front().content_;
  CHECK(batch.actor_kind_ == "workflow");
  CHECK(batch.by_claimed_ == "reviewer");
  auto const record = record_of(here, "spec_batch", batch.batch_id_);
  REQUIRE(record.has_value());
  CHECK(record->actor_id_ == workflow_id(here, "reviewer"));
  CHECK(record->action_ == "comment");
  // A workflow's record names no principal.
  CHECK_FALSE(record->principal_.has_value());
  CHECK(record->state_ == store::action_state::delivered);
  REQUIRE(on.answers_.size() == 1);
  CHECK(on.answers_.front().key_ == "review-1");

  SECTION("a retry after the gate was answered finds the workflow's batch by its actor and the engine replays") {
    on.pending_.clear();
    auto again = here.call_as_workflow("reviewer", on, daemon::spec_send_operation, send_args(blob_v1, "review-1"));
    INFO((again ? *again : again.error().message_));
    REQUIRE(again.has_value());
    CHECK(again->contains(R"("outcome":"replayed")"));
    CHECK(batches_of(here).size() == 1);
  }
  SECTION("the same request key from a person is the person's own request, not the workflow's") {
    on.pending_.clear();
    auto person = here.call("local", on, daemon::spec_send_operation, send_args(blob_v1, "review-1"));
    REQUIRE_FALSE(person.has_value());
    CHECK(reason_of(person.error()) == "no_revise_gate");
  }
  SECTION("a ready verdict on the next version names the workflow and signals the conductor") {
    here.add_version(2, blob_v2);
    auto ready = here.call_as_workflow("reviewer", on, daemon::spec_ready_operation, ready_args(blob_v2, "review-2"));
    INFO((ready ? *ready : ready.error().message_));
    REQUIRE(ready.has_value());
    CHECK(ready->contains(R"("outcome":"ready")"));
    CHECK(ready->contains(R"("actor":{"kind":"workflow","name":"reviewer"})"));
    auto const verdicts = verdicts_of(here);
    REQUIRE(verdicts.size() == 1);
    CHECK(verdicts.front().actor_kind_ == store::actor_kind::workflow);
    CHECK(verdicts.front().actor_name_ == "reviewer");
    auto const verdict = record_of(here, "spec_ready", verdicts.front().content_.verdict_id_);
    REQUIRE(verdict.has_value());
    CHECK_FALSE(verdict->principal_.has_value());
    REQUIRE(on.signals_.size() == 1);
    CHECK(on.signals_.front().name_ == "spec.ready");
  }
}

TEST_CASE("a workflow is refused begin until a person grants it, and a bundle no actor maps from is not_found",
          "[daemon][actions][review]") {
  bench here;
  here.open_gate("spec", "phase-0.gate-1");
  here.add_version(1, blob_v1);
  here.add_workflow("reviewer", {"comment", "ready"});
  fake_engine on;
  on.pending_ = {{"i-1", std::string{root}, "question", "centurion gate phase-0.gate-1"}};

  auto refused = here.call_as_workflow("reviewer", on, daemon::gate_answer_operation, gate_answer_args(root, "approve", "r-1"));
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code_ == wire::status::invalid);
  CHECK(reason_of(refused.error()) == "not_granted");
  CHECK(answers_of(here, "phase-0.gate-1").empty());
  CHECK(on.answers_.empty());

  // A person whose principal equals the bundle's name is no workflow: the workflow is never taken from a principal.
  auto unmapped =
      here.call_as_workflow("someone-else", on, daemon::gate_answer_operation, gate_answer_args(root, "approve", "r-2"));
  REQUIRE_FALSE(unmapped.has_value());
  CHECK(unmapped.error().code_ == wire::status::not_found);
  CHECK(reason_of(unmapped.error()) == "actor_not_found");

  // The conductor's own actor holds nothing, so the conductor cannot begin either.
  auto conductor = here.call_as_workflow("centurion-delivery-conductor", on, daemon::gate_answer_operation,
                                         gate_answer_args(root, "approve", "r-3"));
  REQUIRE_FALSE(conductor.has_value());
  CHECK(reason_of(conductor.error()) == "not_granted");

  // The configuration change: a person grants the bundle begin, and the same answer goes through as the workflow.
  auto owner = store::find_actor(*here.store_, store::actor_kind::person, "owner");
  REQUIRE(owner.has_value());
  REQUIRE(
      store::grant_actions(*here.store_, workflow_id(here, "reviewer"), std::vector<std::string>{"begin"}, (**owner).actor_id_)
          .has_value());
  auto begun = here.call_as_workflow("reviewer", on, daemon::gate_answer_operation, gate_answer_args(root, "approve", "r-4"));
  INFO((begun ? *begun : begun.error().message_));
  REQUIRE(begun.has_value());
  CHECK(begun->contains(R"("actor":{"kind":"workflow","name":"reviewer"})"));
  CHECK(begun->contains(R"("grant":"begin")"));
  auto const rows = answers_of(here, "phase-0.gate-1");
  REQUIRE(rows.size() == 1);
  auto const record =
      record_of(here, "gate_answer", store::gate_answer_record_key(root, "phase-0.gate-1", rows.front().content_.answer_id_));
  REQUIRE(record.has_value());
  CHECK(record->actor_id_ == workflow_id(here, "reviewer"));
  CHECK(record->action_ == "begin");
  CHECK_FALSE(record->principal_.has_value());
}
