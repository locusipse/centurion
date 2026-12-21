// The `store.document` capability and `centurion.store-document@1`: a version is read from a run's worktree
// and written to Centurion's own store, under the root run and the calling run, before the call completes; a stored comment batch
// is read back for the caller's own root and conductor. A retry after the commit is a no-op, a changed file under the same
// revision is a conflict, and the engine keeps no more than the result of a call. No model is called.
#include <catch2/catch_test_macros.hpp>

#include <stdlib.h>
#include <unistd.h>

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.store;
import centurion.host;
import centurion.capabilities.agent_run;
import centurion.capabilities.spec_annotations;
import centurion.capabilities.spec_capability;
import centurion.capabilities.store_capability;
import centurion.store;

namespace {

namespace fs     = std::filesystem;
namespace engine = centurion::engine;
namespace cap    = centurion::engine::capability;
namespace json   = centurion::engine::json;
namespace host   = centurion::host;
namespace sc     = centurion::capabilities::store_capability;
namespace store  = centurion::store;

constexpr auto root_id       = "01a2595a-7588-7988-8083-c03b5c56b70a";
constexpr auto conductor_id  = "01a2595a-7588-7988-8083-c03b5c56b70b";
constexpr auto conductor_two = "01a2595a-7588-7988-8083-c03b5c56b70c";
constexpr auto spec_v1       = std::string_view{"# Spec\n\nThe colour of the sky is teal.\nSecond line.\n"};
constexpr auto spec_v2       = std::string_view{"# Spec\n\nThe colour of the sky is purple.\nSecond line.\n"};

auto shell(std::string const& command) -> int {
  return std::system(command.c_str());
}

auto write(fs::path const& path, std::string_view text) -> void {
  fs::create_directories(path.parent_path());
  auto out = std::ofstream{path, std::ios::binary};
  out << text;
  REQUIRE(out.good());
}

auto parse(std::string_view text) -> json::document {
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

auto flag_at(json::document const& document, std::string_view pointer) -> bool {
  CAPTURE(pointer);
  auto flag = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<bool>(); });
  REQUIRE(flag.has_value());
  return *flag;
}

/// A repository with a spec, the worktree of the root run as `agent.run` makes one, and a store beside them.
class bench {
  fs::path _root;

public:
  fs::path                                    repository_;
  fs::path                                    worktree_;
  fs::path                                    store_file_;
  centurion::capabilities::agent_run::options settings_;
  std::shared_ptr<sc::probe>                  probe_ = std::make_shared<sc::probe>();

  bench() {
    auto pattern = (fs::temp_directory_path() / "centurion-spec-capability-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root       = fs::canonical(pattern);
    repository_ = _root / "repo";
    write(repository_ / "docs" / "spec.md", spec_v1);
    REQUIRE(shell("git init -q -b main '" + repository_.string() + "' && git -C '" + repository_.string() +
                  "' add -A && git -C '" + repository_.string() +
                  "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init") == 0);
    settings_.worktrees_root_ = _root / "worktrees";
    settings_.evidence_root_  = _root / "evidence";
    worktree_                 = settings_.worktrees_root_ / root_id;
    fs::create_directories(worktree_.parent_path());
    REQUIRE(shell("git -C '" + repository_.string() + "' worktree add -q --detach '" + worktree_.string() + "' HEAD") == 0);
    store_file_ = _root / "centurion-store.db";
  }
  ~bench() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;

  [[nodiscard]] auto root() const -> fs::path const& {
    return _root;
  }

  /// The engine database the store belongs to, beside it.
  [[nodiscard]] auto identity() const -> std::string {
    return store::identity_of(_root / "centurion.db");
  }

  /// The capability as the host builds it, over this bench's store, or over @p file.
  [[nodiscard]] auto make(std::optional<fs::path> file = std::nullopt, bool disabled = false) const
      -> std::shared_ptr<cap::capability> {
    auto options =
        sc::options{.file_ = file ? file : std::optional<fs::path>{store_file_}, .identity_ = identity(), .probe_ = probe_};
    if (disabled) {
      options.file_ = std::nullopt;
    }
    return centurion::capabilities::spec_capability::make(settings_, std::move(options));
  }

  [[nodiscard]] auto grant() const -> std::string {
    return R"({"repository":")" + repository_.string() + R"("})";
  }

  /// The blob id git gives the bytes of the spec in the worktree.
  [[nodiscard]] auto blob_of(std::string_view bytes) const -> std::string {
    auto const file = _root / "blob-input";
    write(file, bytes);
    auto const out = _root / "blob-out";
    REQUIRE(shell("git -C '" + repository_.string() + "' hash-object -- '" + file.string() + "' >'" + out.string() + "'") == 0);
    auto in   = std::ifstream{out};
    auto text = std::string{};
    std::getline(in, text);
    return text;
  }

  /// A batch of two comments on the first spec version, for the gate `phase-0.gate-<number>` that @p conductor opened.
  [[nodiscard]] auto batch(int number, std::string_view text = "Make it purple.", std::string_view conductor = conductor_id) const
      -> store::spec_batch {
    auto made = store::spec_batch{.batch_id_    = {},
                                  .gate_run_id_ = std::string{conductor},
                                  .gate_key_    = std::format("phase-0.gate-{}", number),
                                  .spec_path_   = "docs/spec.md",
                                  .blob_        = blob_of(spec_v1),
                                  .actor_kind_  = "person",
                                  .by_claimed_  = "mn",
                                  .comments_    = {}};
    made.comments_.push_back(store::spec_comment{.id_             = "c1",
                                                 .kind_           = "replace",
                                                 .first_line_     = 3,
                                                 .last_line_      = 3,
                                                 .quote_          = "The colour of the sky is teal.",
                                                 .requirement_id_ = std::nullopt,
                                                 .text_           = std::string{text},
                                                 .replacement_    = "The colour of the sky is purple."});
    made.comments_.push_back(store::spec_comment{.id_             = "c2",
                                                 .kind_           = "remark",
                                                 .first_line_     = 4,
                                                 .last_line_      = 4,
                                                 .quote_          = "Second line.",
                                                 .requirement_id_ = std::nullopt,
                                                 .text_           = "Why?",
                                                 .replacement_    = std::nullopt});
    made.batch_id_ = store::batch_id(made);
    return made;
  }

  /// Stores @p value as a batch of the conductor that opened its gate, under the root run, as `centurion annotate send` does:
  /// the gate's row is in the store first, as `wf.gate` records it before it asks.
  void put(store::spec_batch const& value, std::string_view root_run = root_id) const {
    auto writer = store::open_writer(store_file_, identity());
    REQUIRE(writer.has_value());
    REQUIRE(
        store::put_gate(*writer, root_run, value.gate_run_id_, value.gate_key_,
                        store::gate{.name_ = "spec", .summary_ = "Review the spec", .answers_ = {"approve", "reject", "revise"}})
            .has_value());
    REQUIRE(store::put_spec_batch(*writer, root_run, value.gate_run_id_, value).has_value());
  }

  /// Everything the store holds for the root run.
  [[nodiscard]] auto history() const -> store::spec_record {
    auto reader = store::open_reader(store_file_, identity());
    REQUIRE(reader.has_value());
    if (!*reader) {
      return {};
    }
    auto record = store::spec_history((*reader)->connection_, root_id);
    REQUIRE(record.has_value());
    return std::move(*record);
  }
};

/// The JSON text of a version call.
auto version_input(std::int64_t revision = 1, std::string_view extra = "") -> std::string {
  return std::format(R"({{"op":"version","path":"docs/spec.md","revision":{}{}}})", revision, extra);
}

auto batch_input(std::string_view id) -> std::string {
  return std::format(R"({{"op":"batch","batch_id":"{}"}})", id);
}

auto answered_input(std::string_view batch_id, std::vector<std::string> const& ids) -> std::string {
  auto list = std::string{};
  for (auto const& id : ids) {
    list += std::format(R"({}{{"id":"{}","verdict":"applied","text":"Done {}."}})", list.empty() ? "" : ",", id, id);
  }
  return std::format(R"(,"answered":{{"batch_id":"{}","answers":[{}]}})", batch_id, list);
}

/// One direct call of the capability as the conductor run of an installed bundle would make it.
auto invoke(cap::capability& implementation, std::string_view source, std::string_view grant,
            std::string_view run_id = conductor_id, std::string_view root_run = root_id,
            engine::store::workflow_origin origin = engine::store::workflow_origin::file, std::string_view bundle = "")
    -> cap::call_outcome {
  auto data   = json::document::parse(source);
  auto limits = json::document::parse(grant);
  REQUIRE(data.has_value());
  REQUIRE(limits.has_value());
  auto executor = engine::async::thread_executor{};
  auto scope    = engine::async::task_scope{executor};
  auto result   = std::optional<cap::call_outcome>{};
  auto consume  = [&]() -> engine::async::task<void> {
    auto context                = cap::capability_context{};
    context.run_id_             = std::string{run_id};
    context.root_run_id_        = std::string{root_run};
    context.caller_.origin_     = origin;
    context.caller_.name_       = std::string{bundle};
    context.granted_by_.origin_ = origin;
    result                      = co_await implementation.call(std::move(context), data->root(), limits->root());
  };
  REQUIRE(scope.spawn(consume()));
  REQUIRE(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

/// The result of a call that completed, as a document; a failure ends the test.
auto result_of(cap::call_outcome const& outcome) -> json::document {
  REQUIRE(outcome.has_value());
  auto text = json::minify(outcome->value_.root());
  REQUIRE(text.has_value());
  return parse(*text);
}

} // namespace

TEST_CASE("a version call writes the version to the store under the root run and the calling run", "[host][spec][store]") {
  auto const tree = bench{};
  auto const spec = tree.make();
  auto const done = result_of(invoke(*spec, version_input(), tree.grant()));
  CHECK(text_at(done, "/run_id") == root_id);
  CHECK(text_at(done, "/blob") == tree.blob_of(spec_v1));
  CHECK(text_at(done, "/text") == spec_v1);
  CHECK(flag_at(done, "/created"));

  // The record is Centurion's, in its own file, and it is what a reader reads.
  auto const record = tree.history();
  REQUIRE(record.conductors_.size() == 1);
  CHECK(record.conductors_.front().conductor_run_id_ == conductor_id);
  REQUIRE(record.conductors_.front().versions_.size() == 1);
  auto const& stored = record.conductors_.front().versions_.front();
  CHECK(stored.run_id_ == root_id);
  CHECK(stored.revision_ == 1);
  CHECK(stored.content_.path_ == "docs/spec.md");
  CHECK(stored.content_.blob_ == tree.blob_of(spec_v1));
  CHECK(stored.content_.text_ == spec_v1);
  CHECK(stored.content_.line_count_ == 4);
  CHECK_FALSE(stored.batch_id_.has_value());
}

TEST_CASE("the same version again is a no-op, and one that changed under the same revision is a conflict",
          "[host][spec][store]") {
  auto const tree = bench{};
  auto const spec = tree.make();
  REQUIRE(flag_at(result_of(invoke(*spec, version_input(), tree.grant())), "/created"));

  auto const again = result_of(invoke(*spec, version_input(), tree.grant()));
  CHECK_FALSE(flag_at(again, "/created"));
  CHECK(tree.history().conductors_.front().versions_.size() == 1);

  // The spec changes between a committed write and its retry: the revision holds other content, which is never replaced.
  write(tree.worktree_ / "docs" / "spec.md", spec_v2);
  auto const conflict = result_of(invoke(*spec, version_input(), tree.grant()));
  CHECK(text_at(conflict, "/error") == "record_conflict");
  auto const record = tree.history();
  CHECK(record.conductors_.front().versions_.size() == 1);
  CHECK(record.conductors_.front().versions_.front().content_.text_ == spec_v1);

  // The next revision records the new text.
  auto const next = result_of(invoke(*spec, version_input(2), tree.grant()));
  CHECK(flag_at(next, "/created"));
  CHECK(tree.history().conductors_.front().versions_.size() == 2);
}

TEST_CASE("a write that fails after it committed is retried, and the retry finds the version and changes nothing",
          "[host][spec][store]") {
  auto const tree                 = bench{};
  auto const spec                 = tree.make();
  tree.probe_->fail_after_commit_ = 1;

  auto const first = invoke(*spec, version_input(), tree.grant());
  REQUIRE_FALSE(first.has_value());
  CHECK(first.error().code_ == "store_unavailable");
  CHECK(first.error().retryable_);
  // The first call committed before it failed.
  CHECK(tree.history().conductors_.front().versions_.size() == 1);

  auto const retried = result_of(invoke(*spec, version_input(), tree.grant()));
  CHECK_FALSE(flag_at(retried, "/created"));
  CHECK(tree.probe_->puts_.load() == 2);
  CHECK(tree.history().conductors_.front().versions_.size() == 1);
}

TEST_CASE("a version that answers a batch is written with its answers in one transaction", "[host][spec][store]") {
  auto const tree  = bench{};
  auto const spec  = tree.make();
  auto const batch = tree.batch(1);
  REQUIRE(flag_at(result_of(invoke(*spec, version_input(), tree.grant())), "/created"));
  tree.put(batch);

  write(tree.worktree_ / "docs" / "spec.md", spec_v2);
  auto const done = result_of(invoke(*spec, version_input(2, answered_input(batch.batch_id_, {"c1", "c2"})), tree.grant()));
  CHECK(flag_at(done, "/created"));
  // The answers are the store's; the result does not echo them.
  CHECK_FALSE(done.root().at_key("answered").has_value());

  auto const  record = tree.history();
  auto const& second = record.conductors_.front().versions_.at(1);
  CHECK(second.batch_id_ == batch.batch_id_);
  REQUIRE(second.answers_.size() == 2);
  CHECK(second.answers_[0].comment_id_ == "c1");
  CHECK(second.answers_[0].verdict_ == "applied");
  CHECK(second.answers_[1].text_ == "Done c2.");

  // The same version with the same answers again is a no-op.
  CHECK_FALSE(flag_at(result_of(invoke(*spec, version_input(2, answered_input(batch.batch_id_, {"c1", "c2"})), tree.grant())),
                      "/created"));
}

TEST_CASE("answers to a batch that is not stored, is another conductor's, or is not covered are refused and write nothing",
          "[host][spec][store]") {
  auto const tree  = bench{};
  auto const spec  = tree.make();
  auto const batch = tree.batch(1);
  REQUIRE(flag_at(result_of(invoke(*spec, version_input(), tree.grant())), "/created"));
  write(tree.worktree_ / "docs" / "spec.md", spec_v2);

  SECTION("no such batch") {
    auto const refused = invoke(*spec, version_input(2, answered_input(batch.batch_id_, {"c1", "c2"})), tree.grant());
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code_ == "spec_input_refused");
  }
  SECTION("a batch of another conductor") {
    auto const foreign = tree.batch(1, "Make it purple.", conductor_two);
    tree.put(foreign);
    auto const refused = invoke(*spec, version_input(2, answered_input(foreign.batch_id_, {"c1", "c2"})), tree.grant());
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code_ == "spec_input_refused");
  }
  SECTION("answers that miss a comment or name one it does not have") {
    tree.put(batch);
    for (auto const& ids :
         {std::vector<std::string>{"c1"}, std::vector<std::string>{"c1", "c2", "c3"}, std::vector<std::string>{"c1", "c9"}}) {
      auto const refused = invoke(*spec, version_input(2, answered_input(batch.batch_id_, ids)), tree.grant());
      REQUIRE_FALSE(refused.has_value());
      CHECK(refused.error().code_ == "spec_input_refused");
    }
  }
  CHECK(tree.history().conductors_.front().versions_.size() == 1);
}

TEST_CASE("a batch call returns the stored batch of the caller's own root and conductor, and nothing else",
          "[host][spec][store]") {
  auto const tree  = bench{};
  auto const spec  = tree.make();
  auto const batch = tree.batch(1);
  tree.put(batch);

  auto const found = result_of(invoke(*spec, batch_input(batch.batch_id_), tree.grant()));
  CHECK(text_at(found, "/batch_id") == batch.batch_id_);
  CHECK(text_at(found, "/gate_run_id") == conductor_id);
  CHECK(text_at(found, "/gate_key") == "phase-0.gate-1");
  CHECK(text_at(found, "/spec_path") == "docs/spec.md");
  CHECK(text_at(found, "/blob") == tree.blob_of(spec_v1));
  CHECK(text_at(found, "/by_claimed") == "mn");
  CHECK(text_at(found, "/comments/0/text") == "Make it purple.");
  CHECK(text_at(found, "/comments/1/quote") == "Second line.");
  // It is the stored canonical form, so it hashes to its id.
  auto minified = json::minify(found.root());
  REQUIRE(minified.has_value());
  CHECK(*minified == store::canonical(batch));

  // It is a record, not a message: a second read finds it again.
  CHECK(text_at(result_of(invoke(*spec, batch_input(batch.batch_id_), tree.grant())), "/batch_id") == batch.batch_id_);

  SECTION("another conductor of the same root does not see it") {
    auto const other = result_of(invoke(*spec, batch_input(batch.batch_id_), tree.grant(), conductor_two));
    CHECK(text_at(other, "/error") == "batch_missing");
  }
  SECTION("another root run does not see it") {
    auto const other = result_of(
        invoke(*spec, batch_input(batch.batch_id_), tree.grant(), conductor_id, "01a2595a-7588-7988-8083-c03b5c56b70d"));
    CHECK(text_at(other, "/error") == "batch_missing");
  }
  SECTION("an id the store does not hold") {
    CHECK(text_at(result_of(invoke(*spec, batch_input(std::string(64, 'a')), tree.grant())), "/error") == "batch_missing");
  }
}

TEST_CASE("without a store file a batch is missing, and a store that cannot be reached or is not configured is unavailable",
          "[host][spec][store]") {
  auto const tree = bench{};
  SECTION("no file yet: nothing was recorded, and reading creates none") {
    auto const spec = tree.make();
    CHECK(text_at(result_of(invoke(*spec, batch_input(std::string(64, 'a')), tree.grant())), "/error") == "batch_missing");
    CHECK_FALSE(fs::exists(tree.store_file_));
  }
  SECTION("a store that cannot be opened") {
    auto const spec = tree.make(tree.root() / "no-such-directory" / "store.db");
    CHECK(text_at(result_of(invoke(*spec, version_input(), tree.grant())), "/error") == "store_unavailable");
    CHECK(text_at(result_of(invoke(*spec, batch_input(std::string(64, 'a')), tree.grant())), "/error") == "batch_missing");
  }
  SECTION("no store configured") {
    auto const spec = tree.make(std::nullopt, true);
    CHECK(text_at(result_of(invoke(*spec, version_input(), tree.grant())), "/error") == "store_unavailable");
    CHECK(text_at(result_of(invoke(*spec, batch_input(std::string(64, 'a')), tree.grant())), "/error") == "store_unavailable");
  }
}

TEST_CASE("two conductors under one root record their own versions and batches", "[host][spec][store]") {
  auto const tree = bench{};
  auto const spec = tree.make();
  REQUIRE(flag_at(result_of(invoke(*spec, version_input(), tree.grant(), conductor_id)), "/created"));
  REQUIRE(flag_at(result_of(invoke(*spec, version_input(), tree.grant(), conductor_two)), "/created"));
  auto const batch = tree.batch(1, "Make it purple.", conductor_two);
  tree.put(batch);

  auto const record = tree.history();
  REQUIRE(record.conductors_.size() == 2);
  CHECK(record.conductors_[0].conductor_run_id_ == conductor_id);
  CHECK(record.conductors_[0].versions_.size() == 1);
  CHECK(record.conductors_[0].batches_.empty());
  CHECK(record.conductors_[1].conductor_run_id_ == conductor_two);
  CHECK(record.conductors_[1].batches_.size() == 1);
  CHECK(text_at(result_of(invoke(*spec, batch_input(batch.batch_id_), tree.grant(), conductor_two)), "/batch_id") ==
        batch.batch_id_);
  CHECK(text_at(result_of(invoke(*spec, batch_input(batch.batch_id_), tree.grant(), conductor_id)), "/error") == "batch_missing");
}

TEST_CASE("a file that cannot be read, or a worktree that is missing, is an error result and writes nothing",
          "[host][spec][store]") {
  auto const tree = bench{};
  auto const spec = tree.make();
  auto const gone = std::string{R"({"op":"version","path":"docs/missing.md","revision":1})"};
  CHECK(text_at(result_of(invoke(*spec, gone, tree.grant())), "/error") == "spec_unreadable");
  CHECK(text_at(result_of(invoke(*spec, version_input(), tree.grant(), conductor_id, "01a2595a-7588-7988-8083-c03b5c56b70d")),
                "/error") == "no_worktree");
  CHECK_FALSE(fs::exists(tree.store_file_));
}

TEST_CASE("a file whose result would be too large to return is not recorded", "[host][spec][store]") {
  auto const tree = bench{};
  auto const spec = tree.make();
  // 40,000 quotation marks are under 64 KiB raw and over it once escaped.
  write(tree.worktree_ / "docs" / "quotes.md", std::string(40'000, '"'));
  auto const input = std::string{R"({"op":"version","path":"docs/quotes.md","revision":1})"};
  CHECK(text_at(result_of(invoke(*spec, input, tree.grant())), "/error") == "spec_too_large");
  CHECK_FALSE(fs::exists(tree.store_file_));
  // Revision 1 is still free for the spec.
  CHECK(flag_at(result_of(invoke(*spec, version_input(), tree.grant())), "/created"));
}

TEST_CASE("a call is refused for its origin, its grant and its input", "[host][spec][store]") {
  auto const tree = bench{};
  auto const spec = tree.make();
  auto const code = [](cap::call_outcome const& outcome) {
    REQUIRE_FALSE(outcome.has_value());
    return outcome.error().code_;
  };
  CHECK(code(invoke(*spec, version_input(), tree.grant(), conductor_id, root_id, engine::store::workflow_origin::generated)) ==
        "spec_admission_refused");
  CHECK(code(invoke(*spec, version_input(), R"({"repository":"relative"})")) == "spec_admission_refused");
  CHECK(code(invoke(*spec, R"({"op":"digest","text":"abc"})", tree.grant())) == "spec_input_refused");
  CHECK(code(invoke(*spec, R"({"op":"version","path":"../x.md","revision":1})", tree.grant())) == "spec_input_refused");
  CHECK(code(invoke(*spec, R"({"op":"batch","batch_id":"short"})", tree.grant())) == "spec_input_refused");
  CHECK_FALSE(fs::exists(tree.store_file_));
}

TEST_CASE("the conductor's versions and the answers they give name the conductor's workflow actor", "[host][spec][store]") {
  auto const tree             = bench{};
  auto const spec             = tree.make();
  auto const conductor_bundle = std::string_view{"centurion-delivery-conductor"};
  auto const first            = result_of(invoke(*spec, version_input(), tree.grant(), conductor_id, root_id,
                                                 engine::store::workflow_origin::file, conductor_bundle));
  CHECK(flag_at(first, "/created"));

  auto opened = store::open_writer(tree.store_file_, tree.identity());
  REQUIRE(opened.has_value());
  auto const record = store::get_action_record(*opened, root_id, "spec_version", store::spec_version_record_key(conductor_id, 1));
  REQUIRE(record.has_value());
  REQUIRE(record->has_value());
  auto const conductor = store::actor_for_bundle(*opened, conductor_bundle);
  REQUIRE(conductor.has_value());
  REQUIRE(conductor->has_value());
  CHECK((*record)->actor_id_ == (**conductor).actor_id_);
  CHECK((*record)->action_ == "revise_loop");
  CHECK((*record)->state_ == store::action_state::recorded);
  CHECK_FALSE((*record)->principal_.has_value());

  SECTION("a bundle no actor maps from writes the version without a record") {
    auto const other = tree.make();
    auto const done  = result_of(invoke(*other, version_input(), tree.grant(), "another-conductor", root_id,
                                        engine::store::workflow_origin::file, "some-other-bundle"));
    CHECK(flag_at(done, "/created"));
    auto none =
        store::get_action_record(*opened, root_id, "spec_version", store::spec_version_record_key("another-conductor", 1));
    REQUIRE(none.has_value());
    CHECK_FALSE(none->has_value());
  }
}
