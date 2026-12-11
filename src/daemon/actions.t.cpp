// Centurion's write operations (ADR-0102 section 1), `centurion.gate.answer` and `centurion.steer`, over a store on disk and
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

  auto call(std::string_view principal, daemon::run_engine& on, std::string_view operation, std::string_view args)
      -> std::expected<std::string, wire::failure> {
    return daemon::write_operation(*store_, principal, on, operation, args);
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
