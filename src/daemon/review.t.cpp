// The capability `spec.review` and the activity `centurion.review@1`: a reviewer workflow, installed
// from a file, sends a batch, marks a version ready and answers a gate on a run its root's principal owns, through the same
// handlers as `centuriond`'s write operations, as the workflow actor its bundle maps to, under the action grants a person
// gave that actor. The runtime is the one `compose` builds, bound with `bind_review`, in this process; no model is called.
#include <catch2/catch_test_macros.hpp>

#include <sqlite3.h>
#include <stdlib.h>
#include <unistd.h>

import std;
import centurion.daemon;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.store.sqlite;
import centurion.store;

namespace {

namespace daemon = centurion::daemon;
namespace engine = centurion::engine;
namespace cap    = centurion::engine::capability;
namespace json   = centurion::engine::json;
namespace sqlite = centurion::engine::store::sqlite;
namespace store  = centurion::store;
namespace fs     = std::filesystem;

constexpr auto gate_key = std::string_view{"phase-0.gate-1"};
auto const     blob_v1  = std::string(40, 'a');
auto const     blob_v2  = std::string(40, 'b');

auto parse(std::string_view text) -> json::document {
  INFO(text);
  auto document = json::document::parse(text);
  REQUIRE(document.has_value());
  return std::move(*document);
}

auto text_at(json::document const& document, std::string_view pointer) -> std::string {
  CAPTURE(pointer);
  auto text = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<std::string>(); });
  REQUIRE(text.has_value());
  return *text;
}

/// The answer a run received: the response is the JSON text of a JSON string whose text is the answer object, as every gate
/// answer is.
auto answer_in(json::document const& result) -> json::document {
  auto const outer = parse(text_at(result, "/response"));
  auto const inner = outer.root().get<std::string>();
  REQUIRE(inner.has_value());
  return parse(*inner);
}

auto has(json::document const& document, std::string_view pointer) -> bool {
  return document.root().at_pointer(pointer).has_value();
}

/// A database in a directory of its own, Centurion composed over it as `centuriond` composes it, the runtime bound for
/// `spec.review`, and the test bundles installed.
class bench {
  fs::path                                _root;
  std::optional<daemon::composition>      _composed;
  std::optional<engine::runtime::runtime> _runtime;
  daemon::review_binding                  _binding;

public:
  bench() {
    auto pattern = (fs::temp_directory_path() / "centurion-review-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    ::unsetenv("CENTURION_STORE");
    auto composed = daemon::compose(database());
    INFO((composed ? std::string{} : composed.error()));
    REQUIRE(composed.has_value());
    _composed.emplace(std::move(*composed));
    auto opened = engine::runtime::runtime::open(_composed->options_);
    REQUIRE(opened.has_value());
    _runtime.emplace(std::move(*opened));
    auto bound = daemon::bind_review(*_runtime);
    REQUIRE(bound.has_value());
    _binding = std::move(*bound);
    REQUIRE(_runtime->recover().has_value());
    REQUIRE(engine::runtime::install_bundles(
                _runtime->bundles(), CENTURION_DAEMON_TEST_BUNDLES, [this] { return _runtime->new_identifier(); },
                engine::runtime::utc_now())
                .has_value());
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;
  ~bench() {
    _binding.reset();
    _runtime.reset();
    _composed.reset();
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto database() const -> fs::path {
    return _root / "centurion.db";
  }

  [[nodiscard]] auto runtime() -> engine::runtime::runtime& {
    return *_runtime;
  }

  [[nodiscard]] auto options() -> engine::runtime::runtime_options& {
    return _composed->options_;
  }

  /// A writer of Centurion's store beside the database.
  [[nodiscard]] auto store_writer() const -> store::database {
    auto opened = store::open_writer(_root / "centurion-store.db", store::identity_of(database()));
    REQUIRE(opened.has_value());
    return std::move(*opened);
  }

  auto start(std::string_view bundle, std::string input, std::string_view principal = "local") -> std::string {
    auto started =
        engine::runtime::start_bundle_run(*_runtime, engine::runtime::bundle_start{.name_        = std::string{bundle},
                                                                                   .input_json_  = std::move(input),
                                                                                   .principal_   = std::string{principal},
                                                                                   .request_key_ = _runtime->new_identifier()});
    INFO((started ? std::string{} : std::string{started.error().message()}));
    REQUIRE(started.has_value());
    return started->id_;
  }

  auto settle(std::string const& id) -> engine::store::workflow_run {
    auto const waited = _runtime->run_until_settled(id, std::chrono::seconds{30});
    REQUIRE(waited.has_value());
    REQUIRE(waited->run_.has_value());
    return *waited->run_;
  }

  /// Starts `review-target` as @p principal, waits for its question, and records its spec gate and version 1 in the store
  /// as the conductor does.
  auto target(std::string_view principal = "local") -> std::string {
    auto const id  = start("review-target", "{}", principal);
    auto const run = settle(id);
    REQUIRE(run.status_ == engine::store::run_status::waiting_user);
    auto writer = store_writer();
    REQUIRE(
        store::put_gate(writer, id, id, gate_key,
                        store::gate{.name_ = "spec", .summary_ = "Review the spec", .answers_ = {"approve", "reject", "revise"}})
            .has_value());
    add_version(writer, id, 1, blob_v1);
    return id;
  }

  static auto add_version(store::database& writer, std::string const& id, std::int64_t revision, std::string const& blob)
      -> void {
    auto const text = std::string{"Line one.\nLine two.\n"};
    REQUIRE(store::put_spec_version(writer, id, id, revision,
                                    store::spec_version_record{.path_       = "docs/spec.md",
                                                               .blob_       = blob,
                                                               .bytes_      = static_cast<std::int64_t>(text.size()),
                                                               .line_count_ = store::count_lines(text),
                                                               .text_       = text},
                                    std::nullopt)
                .has_value());
  }

  /// Adds the workflow actor `reviewer` for the bundle `reviewer`, holding @p grants, given by `owner`.
  auto reviewer_actor(std::vector<std::string> const& grants) -> std::string {
    auto writer = store_writer();
    auto added  = store::add_actor(writer, store::actor_kind::workflow, "reviewer", "reviewer");
    REQUIRE(added.has_value());
    grant(added->first.actor_id_, grants);
    return added->first.actor_id_;
  }

  auto grant(std::string const& actor_id, std::vector<std::string> const& grants) -> void {
    auto writer = store_writer();
    auto owner  = store::find_actor(writer, store::actor_kind::person, "owner");
    REQUIRE(owner.has_value());
    REQUIRE(owner->has_value());
    REQUIRE(store::grant_actions(writer, actor_id, grants, (**owner).actor_id_).has_value());
  }

  /// Runs the reviewer with @p calls, each the JSON text of one activity input, and returns its replies.
  auto review(std::vector<std::string> const& calls) -> json::document {
    auto out = json::writer{};
    out.begin_object().key("calls").begin_array();
    for (auto const& call : calls) {
      out.value(std::string_view{call});
    }
    out.end_array().end_object();
    auto input = out.finish();
    REQUIRE(input.has_value());
    auto const run = settle(start("reviewer", *input));
    INFO(run.result_json_.value_or(run.error_json_.value_or("")));
    REQUIRE(run.status_ == engine::store::run_status::completed);
    return parse(*run.result_json_);
  }
};

auto send_call(std::string const& run, std::string const& blob) -> std::string {
  return std::format(R"({{"op":"send","run_id":"{}","blob":"{}","comments":[{{"id":"c1","kind":"remark",)"
                     R"("lines":{{"start":1,"end":1}},"quote":"Line one.","text":"Why this line?"}}]}})",
                     run, blob);
}

auto ready_call(std::string const& run, std::string const& blob) -> std::string {
  return std::format(R"({{"op":"ready","run_id":"{}","blob":"{}"}})", run, blob);
}

auto answer_call(std::string const& run, std::string_view decision) -> std::string {
  return std::format(R"({{"op":"answer","target":"{}","decision":"{}"}})", run, decision);
}

/// Calls the capability directly, as an activity of a run of @p origin would, with no runtime behind it unless bound.
auto invoke(cap::capability& implementation, std::string_view input, std::string_view limits,
            engine::store::workflow_origin origin = engine::store::workflow_origin::file) -> cap::call_outcome {
  auto data    = json::document::parse(input);
  auto granted = json::document::parse(limits);
  REQUIRE(data.has_value());
  REQUIRE(granted.has_value());
  auto executor = engine::async::thread_executor{};
  auto scope    = engine::async::task_scope{executor};
  auto result   = std::optional<cap::call_outcome>{};
  auto consume  = [&]() -> engine::async::task<void> {
    auto context                = cap::capability_context{};
    context.run_id_             = "01a2595a-7588-7988-8083-c03b5c56b70a";
    context.root_run_id_        = context.run_id_;
    context.activity_id_        = "activity-1";
    context.caller_.origin_     = origin;
    context.caller_.name_       = "reviewer";
    context.granted_by_.origin_ = origin;
    result                      = co_await implementation.call(std::move(context), data->root(), granted->root());
  };
  REQUIRE(scope.spawn(consume()));
  REQUIRE(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

/// The `spec.review` capability of a fresh composition, not bound to any runtime.
auto unbound_capability(fs::path const& database) -> std::pair<daemon::composition, std::shared_ptr<cap::capability>> {
  auto composed = daemon::compose(database);
  REQUIRE(composed.has_value());
  auto found = std::shared_ptr<cap::capability>{};
  for (auto const& each : composed->options_.capabilities_) {
    if (each->descriptor().name_ == daemon::review_capability_name) {
      found = each;
    }
  }
  REQUIRE(found != nullptr);
  return {std::move(*composed), found};
}

} // namespace

TEST_CASE("a reviewer workflow sends a batch on a run its root's principal owns; the store names the workflow and its bundle",
          "[daemon][review]") {
  bench      here;
  auto const target   = here.target();
  auto const actor_id = here.reviewer_actor({"comment", "ready"});

  auto const replies = here.review({send_call(target, blob_v1)});
  auto const reply   = text_at(replies, "/replies/0/outcome");
  CHECK(reply == "answered");
  CHECK(text_at(replies, "/replies/0/actor/kind") == "workflow");
  CHECK(text_at(replies, "/replies/0/actor/name") == "reviewer");
  CHECK(text_at(replies, "/replies/0/grant") == "comment");

  auto writer  = here.store_writer();
  auto history = store::spec_history(writer, target);
  REQUIRE(history.has_value());
  REQUIRE(history->conductors_.size() == 1);
  REQUIRE(history->conductors_.front().batches_.size() == 1);
  auto const& batch = history->conductors_.front().batches_.front().content_;
  CHECK(batch.actor_kind_ == "workflow");
  CHECK(batch.by_claimed_ == "reviewer");
  auto const record = store::get_action_record(writer, target, "spec_batch", batch.batch_id_);
  REQUIRE(record.has_value());
  REQUIRE(record->has_value());
  CHECK((**record).actor_id_ == actor_id);
  CHECK((**record).action_ == "comment");
  CHECK_FALSE((**record).principal_.has_value());
  // The record says the action came from a workflow.
  auto from = sqlite::statement{};
  REQUIRE(from.prepare(writer.native_handle(), "select source = 'workflow' from action_records where record = 'spec_batch'")
              .has_value());
  REQUIRE(sqlite3_step(from.get()) == SQLITE_ROW);
  CHECK(sqlite3_column_int(from.get(), 0) == 1);
  CHECK((**record).state_ == store::action_state::delivered);

  // The target received the revise with ids only, and ends with it.
  auto const ended = here.settle(target);
  REQUIRE(ended.status_ == engine::store::run_status::completed);
  auto const result   = parse(*ended.result_json_);
  auto const response = answer_in(result);
  CHECK(text_at(response, "/decision") == "revise");
  CHECK(text_at(response, "/batch") == batch.batch_id_);
  CHECK_FALSE(ended.result_json_->contains("Why this line"));
}

TEST_CASE("a reviewer workflow marks ready and is refused begin until a person grants its bundle begin", "[daemon][review]") {
  bench      here;
  auto const target   = here.target();
  auto const actor_id = here.reviewer_actor({"comment", "ready"});

  // Begin is refused, a ready verdict leaves the run waiting for begin, and the version then takes no batch.
  auto const first = here.review({answer_call(target, "approve"), ready_call(target, blob_v1), send_call(target, blob_v1)});
  CHECK(text_at(first, "/replies/0/error") == "invalid");
  CHECK(text_at(first, "/replies/0/reason") == "not_granted");
  CHECK(text_at(first, "/replies/1/outcome") == "ready");
  CHECK(text_at(first, "/replies/1/signal_outcome") == "queued");
  CHECK(text_at(first, "/replies/1/actor/kind") == "workflow");
  CHECK(text_at(first, "/replies/2/error") == "conflict");
  CHECK(text_at(first, "/replies/2/reason") == "version_ready");
  auto const waiting = here.settle(target);
  CHECK(waiting.status_ == engine::store::run_status::waiting_user);

  {
    auto writer   = here.store_writer();
    auto verdicts = store::list_spec_ready(writer, target);
    REQUIRE(verdicts.has_value());
    REQUIRE(verdicts->size() == 1);
    CHECK(verdicts->front().actor_kind_ == store::actor_kind::workflow);
    CHECK(verdicts->front().actor_name_ == "reviewer");
    auto answers = store::list_gate_answers(writer, target, target, gate_key);
    REQUIRE(answers.has_value());
    CHECK(answers->empty());
  }

  // The configuration change: a person grants the bundle begin, and the workflow's answer goes through.
  here.grant(actor_id, {"begin"});
  auto const second = here.review({answer_call(target, "approve")});
  CHECK(text_at(second, "/replies/0/outcome") == "answered");
  CHECK(text_at(second, "/replies/0/grant") == "begin");
  CHECK(text_at(second, "/replies/0/actor/name") == "reviewer");
  auto const ended = here.settle(target);
  REQUIRE(ended.status_ == engine::store::run_status::completed);
  auto const result = parse(*ended.result_json_);
  CHECK(text_at(answer_in(result), "/decision") == "approve");
  // The verdict waited in the inbox, as the conductor drains it after the gate.
  CHECK(has(result, "/verdicts/0"));
}

TEST_CASE("a reviewer workflow cannot act on a run its root's principal does not own, nor with no actor for its bundle",
          "[daemon][review]") {
  bench      here;
  auto const foreign = here.target("other");

  // No actor maps from the bundle yet: refused before anything else, and nothing is written.
  auto const unmapped = here.review({send_call(foreign, blob_v1)});
  CHECK(text_at(unmapped, "/replies/0/error") == "not_found");
  CHECK(text_at(unmapped, "/replies/0/reason") == "actor_not_found");

  here.reviewer_actor({"comment", "ready", "begin"});
  auto const replies = here.review({send_call(foreign, blob_v1), ready_call(foreign, blob_v1), answer_call(foreign, "approve")});
  for (auto const* pointer : {"/replies/0/error", "/replies/1/error", "/replies/2/error"}) {
    CHECK(text_at(replies, pointer) == "not_found");
  }
  auto writer  = here.store_writer();
  auto history = store::spec_history(writer, foreign);
  REQUIRE(history.has_value());
  CHECK(history->conductors_.front().batches_.empty());
  CHECK(here.settle(foreign).status_ == engine::store::run_status::waiting_user);
}

TEST_CASE("spec.review admits only installed bundles, takes no limits and closed inputs, and acts only when bound",
          "[daemon][review]") {
  auto pattern = (fs::temp_directory_path() / "centurion-review-XXXXXX").string();
  REQUIRE(::mkdtemp(pattern.data()) != nullptr);
  auto const root = fs::path{pattern};
  {
    auto [composed, capability] = unbound_capability(root / "centurion.db");
    auto const valid            = std::string{R"({"op":"ready","run_id":"r","blob":")"} + blob_v1 + R"("})";

    // The actor is a workflow only when the run's code and whoever fixed its grants were installed from a file.
    for (auto const origin : {engine::store::workflow_origin::generated, engine::store::workflow_origin::imported}) {
      auto const refused = invoke(*capability, valid, "{}", origin);
      REQUIRE_FALSE(refused.has_value());
      CHECK(refused.error().code_ == "review_admission_refused");
      CHECK_FALSE(refused.error().retryable_);
    }
    auto const limited = invoke(*capability, valid, R"({"actions":["begin"]})");
    REQUIRE_FALSE(limited.has_value());
    CHECK(limited.error().code_ == "review_admission_refused");

    // Closed inputs: no op, an unknown op, a key of another op, and a request key the workflow picked.
    for (auto const* input :
         {R"({"run_id":"r"})", R"({"op":"begin","run_id":"r"})", R"({"op":"ready","run_id":"r","blob":"b","comments":[]})",
          R"({"op":"answer","target":"r","decision":"approve","request_key":"mine"})",
          R"({"op":"send","run_id":"r","actor":"owner"})"}) {
      CAPTURE(input);
      auto const refused = invoke(*capability, input, "{}");
      REQUIRE_FALSE(refused.has_value());
      CHECK(refused.error().code_ == "review_input_refused");
    }

    // A process that bound no runtime acts on nothing.
    auto const unbound = invoke(*capability, valid, "{}");
    REQUIRE_FALSE(unbound.has_value());
    CHECK(unbound.error().code_ == "review_unavailable");

    // A grant with limits is refused when the run starts: what the workflow may do is its action grants.
    auto const grants = std::vector<engine::store::capability_grant>{
        engine::store::capability_grant{.capability_ = "spec.review", .limits_json_ = R"({"actions":["begin"]})"}};
    CHECK_FALSE(composed.options_.grant_policy_("local", grants).has_value());
    auto const plain = std::vector<engine::store::capability_grant>{
        engine::store::capability_grant{.capability_ = "spec.review", .limits_json_ = "{}"}};
    CHECK(composed.options_.grant_policy_("local", plain).has_value());
  }
  auto error = std::error_code{};
  fs::remove_all(root, error);
}

TEST_CASE("bind_review binds one runtime at a time", "[daemon][review]") {
  bench here;
  auto  again = daemon::bind_review(here.runtime());
  CHECK_FALSE(again.has_value());
  auto other = engine::runtime::runtime::open(here.options());
  REQUIRE(other.has_value());
  auto refused = daemon::bind_review(*other);
  CHECK_FALSE(refused.has_value());
}
