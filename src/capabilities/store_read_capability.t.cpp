// The `store.read` capability and `centurion.store-read@1`: an installed bundle reads rows of Centurion's
// store that the CLI wrote, scoped to its own root run and, for a gate answer or a steering note, to the run that asks. A
// read changes nothing, a row outside the scope is missing, and a replayed or resumed run does not read again.
#include <catch2/catch_test_macros.hpp>

#include <sqlite3.h>
#include <stdlib.h>
#include <unistd.h>

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.engine.store.sqlite;
import centurion.engine.workflow;
import centurion.host;
import centurion.capabilities.store_capability;
import centurion.capabilities.store_read_capability;
import centurion.store;

namespace {

namespace fs     = std::filesystem;
namespace engine = centurion::engine;
namespace cap    = centurion::engine::capability;
namespace json   = centurion::engine::json;
namespace host   = centurion::host;
namespace sc     = centurion::capabilities::store_capability;
namespace sr     = centurion::capabilities::store_read_capability;
namespace store  = centurion::store;
namespace sqlite = centurion::engine::store::sqlite;

/// A directory that exists for one test.
class directory {
  fs::path _root;

public:
  directory() {
    auto pattern = (fs::temp_directory_path() / "centurion-store-read-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
  }
  directory(directory const&)                    = delete;
  auto operator=(directory const&) -> directory& = delete;
  ~directory() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }
  [[nodiscard]] auto path(std::string_view name = "") const -> fs::path {
    return name.empty() ? _root : _root / name;
  }
};

/// Clears CENTURION_STORE for one test and restores what was there.
class no_store_variable {
  std::optional<std::string> _previous;

public:
  no_store_variable() {
    if (auto const* current = std::getenv("CENTURION_STORE")) {
      _previous = current;
    }
    ::unsetenv("CENTURION_STORE");
  }
  no_store_variable(no_store_variable const&)                    = delete;
  auto operator=(no_store_variable const&) -> no_store_variable& = delete;
  ~no_store_variable() {
    if (_previous) {
      ::setenv("CENTURION_STORE", _previous->c_str(), 1);
    }
  }
};

/// The engine database a store file is taken to belong to in these tests: `centurion.db` beside it.
auto engine_identity(fs::path const& file) -> std::string {
  return store::identity_of(file.parent_path() / "centurion.db");
}

constexpr auto root_id    = "01a2595a-7588-7988-8083-c03b5c56b70a";
constexpr auto caller_id  = "01a2595a-7588-7988-8083-c03b5c56b70b";
constexpr auto other_id   = "01a2595a-7588-7988-8083-c03b5c56b70c";
constexpr auto other_root = "01a2595a-7588-7988-8083-c03b5c56b70d";
constexpr auto both       = R"({"records":["gate_answer","steering_note"]})";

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

auto number_at(json::document const& document, std::string_view pointer) -> std::int64_t {
  CAPTURE(pointer);
  auto number = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<std::int64_t>(); });
  REQUIRE(number.has_value());
  return *number;
}

auto size_at(json::document const& document, std::string_view pointer) -> std::size_t {
  CAPTURE(pointer);
  auto list = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get_array(); });
  REQUIRE(list.has_value());
  return list->size();
}

/// The JSON text of one activity input.
auto read_input(std::string_view record, std::initializer_list<std::string_view> keys) -> std::string {
  auto out = json::writer{};
  out.begin_object().key("record").value(record).key("keys").begin_array();
  for (auto const key : keys) {
    out.value(key);
  }
  out.end_array().end_object();
  auto text = out.finish();
  REQUIRE(text.has_value());
  return *text;
}

/// One direct call of the capability as an installed bundle's run would make it, or as another origin would. The caller is
/// the run `caller_id`, in the tree of `root_id`.
auto invoke(cap::capability& implementation, std::string_view source, std::string_view grant = both,
            engine::store::workflow_origin origin = engine::store::workflow_origin::file) -> cap::call_outcome {
  auto data   = json::document::parse(source);
  auto limits = json::document::parse(grant);
  REQUIRE(data.has_value());
  REQUIRE(limits.has_value());
  auto executor = engine::async::thread_executor{};
  auto scope    = engine::async::task_scope{executor};
  auto result   = std::optional<cap::call_outcome>{};
  auto consume  = [&]() -> engine::async::task<void> {
    auto context                = cap::capability_context{};
    context.run_id_             = caller_id;
    context.root_run_id_        = root_id;
    context.caller_.origin_     = origin;
    context.granted_by_.origin_ = origin;
    result                      = co_await implementation.call(std::move(context), data->root(), limits->root());
  };
  REQUIRE(scope.spawn(consume()));
  REQUIRE(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

/// The JSON of a successful call's value.
auto value_of(cap::call_outcome const& outcome) -> json::document {
  INFO(std::string{outcome ? "" : outcome.error().message_});
  REQUIRE(outcome.has_value());
  auto text = json::minify(outcome->value_.root());
  REQUIRE(text.has_value());
  return parse(*text);
}

auto code_of(cap::call_outcome const& outcome) -> std::string {
  REQUIRE_FALSE(outcome.has_value());
  return outcome.error().code_;
}

/// A store the tests write the CLI's rows into, with the capability over it.
struct fixture {
  no_store_variable                unset_;
  directory                        space_;
  std::shared_ptr<sc::probe>       probe_ = std::make_shared<sc::probe>();
  std::shared_ptr<cap::capability> reader_;
  [[nodiscard]] auto               file() const -> fs::path {
    return space_.path("store.db");
  }

  fixture() {
    reader_ = sr::make(sc::options{.file_ = file(), .identity_ = engine_identity(file()), .probe_ = probe_});
  }

  /// A writer on the store, as the CLI opens it.
  [[nodiscard]] auto writer() const -> store::database {
    auto opened = store::open_writer(file(), engine_identity(file()));
    REQUIRE(opened.has_value());
    return std::move(*opened);
  }

  /// A gate opened by @p opener in the tree of @p root, with the answer attempt @p answer_id to it.
  void gate_with_answer(std::string_view root, std::string_view opener, std::string_view gate_key, std::string_view answer_id,
                        std::string_view decision = "reject", std::string_view reason = "the second step is wrong") const {
    auto db = writer();
    REQUIRE(store::put_gate(db, root, opener, gate_key,
                            store::gate{.name_ = "review", .summary_ = "Review it.", .answers_ = {"approve", "reject"}})
                .has_value());
    auto const answered = store::put_gate_answer(db, root, opener, gate_key,
                                                 store::gate_answer{.answer_id_      = std::string{answer_id},
                                                                    .interaction_id_ = "interaction-1",
                                                                    .decision_       = std::string{decision},
                                                                    .reason_         = std::string{reason},
                                                                    .by_principal_   = "local"});
    INFO((answered ? "" : std::string{answered.error().message()}));
    REQUIRE(answered.has_value());
  }

  /// A steering note in the tree of @p root for the run @p target.
  void note(std::string_view root, std::string_view note_id, std::string_view target, std::string_view text = "Be brief.") const {
    auto db = writer();
    REQUIRE(store::put_steering_note(db, root,
                                     store::steering_note{.note_id_       = std::string{note_id},
                                                          .target_run_id_ = std::string{target},
                                                          .by_principal_  = "local",
                                                          .request_key_   = std::string{note_id},
                                                          .note_          = std::string{text}})
                .has_value());
  }
};

} // namespace

TEST_CASE("a bundle reads the answers to the gates it opened, with what the CLI recorded", "[host][store][read]") {
  auto const test = fixture{};
  test.gate_with_answer(root_id, caller_id, "phase-1.gate-1", "answer-1");

  auto const result = value_of(invoke(*test.reader_, read_input("gate_answer", {"phase-1.gate-1/answer-1"})));
  CHECK(text_at(result, "/record") == "gate_answer");
  CHECK(text_at(result, "/run_id") == root_id);
  REQUIRE(size_at(result, "/items") == 1);
  CHECK(size_at(result, "/missing") == 0);
  CHECK(text_at(result, "/items/0/key") == "phase-1.gate-1/answer-1");
  CHECK(text_at(result, "/items/0/sha256").size() == 64);
  CHECK(text_at(result, "/items/0/value/gate_key") == "phase-1.gate-1");
  CHECK(text_at(result, "/items/0/value/interaction_id") == "interaction-1");
  CHECK(text_at(result, "/items/0/value/decision") == "reject");
  CHECK(text_at(result, "/items/0/value/reason") == "the second step is wrong");
  CHECK(text_at(result, "/items/0/value/by") == "local");
  CHECK(number_at(result, "/items/0/value/answered_at_ms") > 0);
  CHECK(test.probe_->reads_.load() == 1);
}

TEST_CASE("a bundle reads the steering notes addressed to it", "[host][store][read]") {
  auto const test = fixture{};
  test.note(root_id, "note-1", caller_id, "Prefer the smaller change.");
  test.note(root_id, "note-2", caller_id, "And add a test.");

  auto const result = value_of(invoke(*test.reader_, read_input("steering_note", {"note-2", "note-1"})));
  REQUIRE(size_at(result, "/items") == 2);
  // The items come in the order of the keys.
  CHECK(text_at(result, "/items/0/key") == "note-2");
  CHECK(text_at(result, "/items/0/value/note") == "And add a test.");
  CHECK(text_at(result, "/items/0/value/by") == "local");
  CHECK(number_at(result, "/items/0/value/sent_at_ms") > 0);
  CHECK(text_at(result, "/items/1/key") == "note-1");
  CHECK(text_at(result, "/items/1/value/note") == "Prefer the smaller change.");
  CHECK(size_at(result, "/missing") == 0);
}

TEST_CASE("a row outside the root, the caller or the target is missing, not forbidden", "[host][store][read]") {
  auto const test = fixture{};
  // The caller's own gate and note.
  test.gate_with_answer(root_id, caller_id, "phase-1.gate-1", "mine");
  test.note(root_id, "note-mine", caller_id);
  // Another run of the same tree: a gate it opened and a note for it.
  test.gate_with_answer(root_id, other_id, "phase-1.gate-2", "theirs");
  test.note(root_id, "note-other", other_id);
  // Another tree altogether, with rows addressed to the same caller id and the same keys.
  test.gate_with_answer(other_root, caller_id, "phase-1.gate-3", "elsewhere");
  test.note(other_root, "note-elsewhere", caller_id);

  SECTION("gate answers") {
    auto const result =
        value_of(invoke(*test.reader_, read_input("gate_answer", {"phase-1.gate-1/mine", "phase-1.gate-2/theirs",
                                                                  "phase-1.gate-3/elsewhere", "phase-1.gate-1/nobody"})));
    REQUIRE(size_at(result, "/items") == 1);
    CHECK(text_at(result, "/items/0/key") == "phase-1.gate-1/mine");
    REQUIRE(size_at(result, "/missing") == 3);
    CHECK(text_at(result, "/missing/0") == "phase-1.gate-2/theirs");
    CHECK(text_at(result, "/missing/1") == "phase-1.gate-3/elsewhere");
    CHECK(text_at(result, "/missing/2") == "phase-1.gate-1/nobody");
  }
  SECTION("an answer is found under its own gate, not under another gate's key") {
    test.gate_with_answer(root_id, caller_id, "phase-1.gate-9", "shared-id");
    test.gate_with_answer(root_id, caller_id, "phase-1.gate-8", "other-id");
    auto const result =
        value_of(invoke(*test.reader_, read_input("gate_answer", {"phase-1.gate-9/shared-id", "phase-1.gate-8/shared-id"})));
    REQUIRE(size_at(result, "/items") == 1);
    CHECK(text_at(result, "/items/0/value/gate_key") == "phase-1.gate-9");
    CHECK(text_at(result, "/missing/0") == "phase-1.gate-8/shared-id");
  }
  SECTION("steering notes") {
    auto const result = value_of(
        invoke(*test.reader_, read_input("steering_note", {"note-mine", "note-other", "note-elsewhere", "note-nobody"})));
    REQUIRE(size_at(result, "/items") == 1);
    CHECK(text_at(result, "/items/0/key") == "note-mine");
    CHECK(size_at(result, "/missing") == 3);
  }
}

TEST_CASE("a read changes nothing and never creates or migrates the store", "[host][store][read]") {
  auto const test = fixture{};

  SECTION("a store that does not exist holds nothing, and stays absent") {
    auto const result = value_of(invoke(*test.reader_, read_input("steering_note", {"note-1", "note-2"})));
    CHECK(size_at(result, "/items") == 0);
    CHECK(size_at(result, "/missing") == 2);
    CHECK_FALSE(fs::exists(test.file()));
  }
  SECTION("a store an older Centurion left has no such table, and is left as it is") {
    {
      std::vector<sqlite::migration_file> files;
      for (auto const& entry : store::migration_files()) {
        if (entry.name_.starts_with("0001_")) {
          files.push_back(entry);
        }
      }
      auto set = sqlite::migrator::from_files(files, "test", std::string{store::migrations_table});
      REQUIRE(set.has_value());
      auto opened = store::database::open(sqlite::options{.path_ = test.file()});
      REQUIRE(opened.has_value());
      REQUIRE(set->run(*opened).has_value());
    }
    auto const result = value_of(invoke(*test.reader_, read_input("gate_answer", {"phase-1.gate-1/a"})));
    CHECK(size_t{0} == size_at(result, "/items"));
    CHECK(size_at(result, "/missing") == 1);
    auto opened = store::database::open(sqlite::options{.path_ = test.file()});
    REQUIRE(opened.has_value());
    auto query = sqlite::statement{};
    REQUIRE(query.prepare(opened->native_handle(), "select count(*) from sqlite_master where name in ('gates', 'store_identity')")
                .has_value());
    REQUIRE(sqlite3_step(query.get()) == SQLITE_ROW);
    CHECK(sqlite3_column_int64(query.get(), 0) == 0);
  }
  SECTION("a store of another engine database is not read from a workflow") {
    {
      auto other = store::open_writer(test.file(), "/somewhere/else/centurion.db");
      REQUIRE(other.has_value());
    }
    auto const outcome = invoke(*test.reader_, read_input("steering_note", {"note-1"}));
    CHECK(code_of(outcome) == "store_mismatch");
    CHECK_FALSE(outcome.error().retryable_);
  }
  SECTION("a store written by a newer Centurion is not retried") {
    {
      auto scripts = std::vector<std::pair<std::string, std::string>>{};
      for (auto const& entry : store::migration_files()) {
        scripts.emplace_back(std::string{entry.name_}, std::string{entry.sql_});
      }
      scripts.emplace_back("0017_later.up.sql", "create table later (a integer);");
      scripts.emplace_back("0017_later.down.sql", "drop table later;");
      auto files = std::vector<sqlite::migration_file>{};
      for (auto const& [name, sql] : scripts) {
        files.push_back({.name_ = name, .sql_ = sql});
      }
      auto set = sqlite::migrator::from_files(files, "test", std::string{store::migrations_table});
      REQUIRE(set.has_value());
      auto opened = store::database::open(sqlite::options{.path_ = test.file()});
      REQUIRE(opened.has_value());
      REQUIRE(set->run(*opened).has_value());
    }
    auto const outcome = invoke(*test.reader_, read_input("steering_note", {"note-1"}));
    CHECK(code_of(outcome) == "store_unavailable");
    CHECK_FALSE(outcome.error().retryable_);
  }
  SECTION("rows are the same after a read") {
    test.gate_with_answer(root_id, caller_id, "phase-1.gate-1", "answer-1");
    auto const before = std::filesystem::file_size(test.file());
    (void)value_of(invoke(*test.reader_, read_input("gate_answer", {"phase-1.gate-1/answer-1"})));
    CHECK(std::filesystem::file_size(test.file()) == before);
  }
}

TEST_CASE("a read is refused for its origin, its grant and its input", "[host][store][read]") {
  auto const test = fixture{};
  test.gate_with_answer(root_id, caller_id, "phase-1.gate-1", "answer-1");
  // A refused call never reaches the store.
  auto const reads = [&](std::string_view input, std::string_view grant = both) {
    auto code = code_of(invoke(*test.reader_, input, grant));
    CHECK(test.probe_->reads_.load() == 0);
    return code;
  };

  SECTION("code that is not an installed bundle's") {
    CHECK(code_of(invoke(*test.reader_, read_input("gate_answer", {"phase-1.gate-1/answer-1"}), both,
                         engine::store::workflow_origin::generated)) == "store_admission_refused");
    CHECK(test.probe_->reads_.load() == 0);
  }
  SECTION("a grant with another key, no key, no kinds, a repeat or a kind that cannot be read") {
    auto const input = read_input("gate_answer", {"phase-1.gate-1/answer-1"});
    CHECK(reads(input, R"({"records":["gate_answer"],"extra":1})") == "store_admission_refused");
    CHECK(reads(input, "{}") == "store_admission_refused");
    CHECK(reads(input, R"({"records":[]})") == "store_admission_refused");
    CHECK(reads(input, R"({"records":["gate_answer","gate_answer"]})") == "store_admission_refused");
    CHECK(reads(input, R"({"records":["plan"]})") == "store_admission_refused");
    CHECK(reads(input, R"({"records":["gate"]})") == "store_admission_refused");
  }
  SECTION("a kind outside the grant") {
    CHECK(reads(read_input("gate_answer", {"phase-1.gate-1/answer-1"}), R"({"records":["steering_note"]})") ==
          "record_not_granted");
    CHECK(reads(read_input("steering_note", {"note-1"}), R"({"records":["gate_answer"]})") == "record_not_granted");
  }
  SECTION("a kind a workflow does not read") {
    for (auto const* kind : {"plan", "gate", "gate_settlement", "workspace_snapshot", "nothing"}) {
      CAPTURE(kind);
      CHECK(reads(read_input(kind, {"1"})) == "invalid_input");
    }
  }
  SECTION("an input with another key or a missing one") {
    CHECK(reads(R"({"record":"steering_note","keys":["a"],"extra":true})") == "invalid_input");
    CHECK(reads(R"({"record":"steering_note"})") == "invalid_input");
    CHECK(reads(R"({"record":"steering_note","keys":"a"})") == "invalid_input");
    CHECK(reads(R"({"record":"steering_note","keys":[1]})") == "invalid_input");
    CHECK(reads(R"({"record":7,"keys":["a"]})") == "invalid_input");
  }
  SECTION("keys that are empty, repeated, too many, too long or not a gate answer's") {
    CHECK(reads(read_input("steering_note", {})) == "invalid_input");
    CHECK(reads(read_input("steering_note", {"a", "a"})) == "invalid_input");
    CHECK(reads(read_input("steering_note", {""})) == "invalid_input");
    CHECK(reads(read_input("steering_note", {std::string(sr::max_key_bytes + 1, 'k')})) == "invalid_input");
    auto many = std::vector<std::string>{};
    for (auto index = 0U; index <= sr::max_keys; ++index) {
      many.push_back(std::format("note-{}", index));
    }
    auto out = json::writer{};
    out.begin_object().key("record").value("steering_note").key("keys").begin_array();
    for (auto const& key : many) {
      out.value(std::string_view{key});
    }
    out.end_array().end_object();
    CHECK(reads(*out.finish()) == "invalid_input");
    for (auto const* key : {"phase-1.gate-1", "/answer", "phase-1.gate-1/", "gate-1/answer", "phase-1.gate-x/answer"}) {
      CAPTURE(key);
      CHECK(reads(read_input("gate_answer", {key})) == "invalid_input");
    }
  }
  SECTION("32 keys are allowed") {
    auto out = json::writer{};
    out.begin_object().key("record").value("steering_note").key("keys").begin_array();
    for (auto index = 0U; index < sr::max_keys; ++index) {
      out.value(std::format("note-{}", index));
    }
    out.end_array().end_object();
    auto const result = value_of(invoke(*test.reader_, *out.finish()));
    CHECK(size_at(result, "/missing") == sr::max_keys);
    CHECK(test.probe_->reads_.load() == 1);
  }
}

TEST_CASE("a read with no store configured is store_unavailable", "[host][store][read]") {
  auto const unset  = no_store_variable{};
  auto const reader = sr::make(sc::options{.file_ = std::nullopt, .identity_ = "x", .probe_ = nullptr});
  auto const failed = invoke(*reader, read_input("steering_note", {"a"}));
  CHECK(code_of(failed) == "store_unavailable");
  CHECK(failed.error().message_.contains("no store"));
}

TEST_CASE("the gate answer key is the gate key, a slash and the answer id", "[host][store][read]") {
  CHECK(sr::gate_answer_key("phase-2.gate-1", "abc") == "phase-2.gate-1/abc");
}

TEST_CASE("the store-read activity is registered, authorized and refused a second time", "[host][store][read]") {
  auto executor   = engine::async::thread_executor{};
  auto extensions = host::make_extensions(executor);
  REQUIRE(extensions.has_value());
  REQUIRE(host::add_store_read_activity(**extensions).has_value());
  CHECK_FALSE(host::add_store_read_activity(**extensions).has_value());
  auto const options = host::runtime_options(":memory:", *extensions);
  auto const found = std::ranges::find(options.capabilities_, "store.read", [](auto const& c) { return c->descriptor().name_; });
  REQUIRE(found != options.capabilities_.end());
  // A retry reads again, which is safe: a read changes nothing.
  CHECK((*found)->descriptor().default_ == cap::call_default::run_again);
  CHECK((*found)->descriptor().version_ == 1);
  CHECK((*found)->descriptor().input_schema_digest_ == sr::input_schema_sha256());
}

namespace {

/// A runtime that serves `centurion.store-read@1`, with the test bundles installed.
struct bench {
  no_store_variable                            unset_;
  directory                                    space_;
  engine::async::thread_executor               executor_;
  std::shared_ptr<engine::extension::registry> registry_;
  std::shared_ptr<sc::probe>                   probe_ = std::make_shared<sc::probe>();
  engine::runtime::runtime_options             options_;
  std::optional<engine::runtime::runtime>      runtime_;

  bench() {
    auto extensions = host::make_extensions(executor_);
    REQUIRE(extensions.has_value());
    registry_ = *extensions;
    REQUIRE(host::add_store_read_activity(*registry_).has_value());
    options_ = host::runtime_options(space_.path("centurion.db"), registry_, {},
                                     sc::options{.file_ = std::nullopt, .identity_ = {}, .probe_ = probe_});
    open();
  }

  /// Opens the runtime on the same database again, as a restarted process does.
  void open() {
    runtime_.reset();
    auto opened = engine::runtime::runtime::open(options_);
    REQUIRE(opened.has_value());
    runtime_.emplace(std::move(*opened));
    REQUIRE(runtime_->recover().has_value());
    REQUIRE(engine::runtime::install_bundles(
                runtime_->bundles(), CENTURION_HOST_TEST_BUNDLES, [this] { return runtime_->new_identifier(); },
                engine::runtime::utc_now())
                .has_value());
  }

  [[nodiscard]] auto store_file() const -> fs::path {
    return space_.path("centurion-store.db");
  }

  auto settle(std::string const& id) -> engine::scheduler::wait_report {
    auto const waited = runtime_->run_until_settled(id, std::chrono::seconds{30});
    REQUIRE(waited.has_value());
    return *waited;
  }

  void send(std::string const& id, std::string_view name) {
    auto const sent = runtime_->signal(
        engine::runtime::signal_send{.run_id_ = id, .name_ = std::string{name}, .payload_json_ = "{}", .principal_ = "local"});
    REQUIRE(sent.has_value());
  }
};

} // namespace

TEST_CASE("a run reads what the CLI wrote under its own identifier, and a replay or a restart does not read again",
          "[host][store][read]") {
  auto test = bench{};
  auto out  = json::writer{};
  out.begin_object().key("calls").begin_array();
  out.value(std::string_view{read_input("gate_answer", {"phase-1.gate-1/answer-1", "phase-1.gate-1/answer-2"})});
  out.value(std::string_view{read_input("steering_note", {"note-1", "note-for-another-run"})});
  out.end_array().end_object();
  auto started = engine::runtime::start_bundle_run(
      *test.runtime_, engine::runtime::bundle_start{.name_        = "store-read",
                                                    .input_json_  = *out.finish(),
                                                    .principal_   = "local",
                                                    .request_key_ = test.runtime_->new_identifier()});
  REQUIRE(started.has_value());
  auto const id = started->id_;

  // The run is blocked before its first read. The CLI writes its rows under the run's own identifier.
  REQUIRE(test.settle(id).outcome_ == engine::scheduler::wait_outcome::blocked);
  {
    auto db = store::open_writer(test.store_file(), store::identity_of(test.space_.path("centurion.db")));
    REQUIRE(db.has_value());
    REQUIRE(store::put_gate(*db, id, id, "phase-1.gate-1",
                            store::gate{.name_ = "review", .summary_ = "s", .answers_ = {"approve", "reject"}})
                .has_value());
    REQUIRE(store::put_gate_answer(*db, id, id, "phase-1.gate-1",
                                   store::gate_answer{.answer_id_      = "answer-1",
                                                      .interaction_id_ = "interaction-1",
                                                      .decision_       = "reject",
                                                      .reason_         = "no",
                                                      .by_principal_   = "local"})
                .has_value());
    REQUIRE(
        store::put_steering_note(
            *db, id,
            store::steering_note{
                .note_id_ = "note-1", .target_run_id_ = id, .by_principal_ = "local", .request_key_ = "k1", .note_ = "Be brief."})
            .has_value());
    REQUIRE(store::put_steering_note(*db, id,
                                     store::steering_note{.note_id_       = "note-for-another-run",
                                                          .target_run_id_ = other_id,
                                                          .by_principal_  = "local",
                                                          .request_key_   = "k2",
                                                          .note_          = "Not for this run."})
                .has_value());
  }

  // Release the reads, then the run stops again before it ends.
  test.send(id, "go");
  REQUIRE(test.settle(id).outcome_ == engine::scheduler::wait_outcome::blocked);
  CHECK(test.probe_->reads_.load() == 2);

  // A runtime opened afresh resumes from history: the reads are taken from the effects they recorded.
  test.open();
  auto const midway = test.runtime_->replay(id);
  REQUIRE(midway.has_value());
  INFO(midway->detail_);
  CHECK(midway->verdict_ == engine::workflow::replay_verdict::consistent);
  CHECK(test.probe_->reads_.load() == 2);
  test.send(id, "done");
  auto const settled = test.settle(id);
  REQUIRE(settled.run_.has_value());
  INFO(settled.run_->error_json_.value_or(""));
  REQUIRE(settled.run_->status_ == engine::store::run_status::completed);
  CHECK(test.probe_->reads_.load() == 2);

  auto const result = parse(*settled.run_->result_json_);
  CHECK(text_at(result, "/replies/0/items/0/key") == "phase-1.gate-1/answer-1");
  CHECK(text_at(result, "/replies/0/items/0/value/decision") == "reject");
  CHECK(text_at(result, "/replies/0/items/0/value/reason") == "no");
  CHECK(text_at(result, "/replies/0/missing/0") == "phase-1.gate-1/answer-2");
  CHECK(text_at(result, "/replies/1/items/0/value/note") == "Be brief.");
  CHECK(text_at(result, "/replies/1/missing/0") == "note-for-another-run");

  auto const final_replay = test.runtime_->replay(id);
  REQUIRE(final_replay.has_value());
  CHECK(final_replay->verdict_ == engine::workflow::replay_verdict::consistent);
  CHECK(test.probe_->reads_.load() == 2);
}

TEST_CASE("a run without the grant reads nothing", "[host][store][read]") {
  auto       test    = bench{};
  auto const started = engine::runtime::start_script_run(
      *test.runtime_, engine::runtime::script_start{.source_         = R"lua(
local body, failure = workflow.try_activity("read", "centurion.store-read@1", ')lua" +
                                                                       read_input("steering_note", {"note-1"}) + R"lua(')
return workflow.complete(json.encode({ failed = body == nil, error = failure }))
)lua",
                                                    .name_           = "store-read-without-grant",
                                                    .engine_version_ = "lua-5.5-v11",
                                                    .principal_      = "local",
                                                    .request_key_    = test.runtime_->new_identifier(),
                                                    .grants_         = {}});
  REQUIRE(started.has_value());
  auto const waited = test.settle(started->id_);
  REQUIRE(waited.run_.has_value());
  REQUIRE(waited.run_->result_json_.has_value());
  auto const result = parse(*waited.run_->result_json_);
  CHECK(text_at(result, "/error").contains("capability_not_granted"));
  CHECK(test.probe_->reads_.load() == 0);
}

TEST_CASE("a bundle reads the model call totals of its own tree under the key total", "[host][store][read][model_calls]") {
  auto const test = fixture{};
  {
    auto db  = test.writer();
    auto row = store::model_call_row{.run_id_        = std::string{root_id},
                                     .caller_run_id_ = std::string{caller_id},
                                     .activity_id_   = "act-1",
                                     .attempt_id_    = "att-1",
                                     .kind_          = "model",
                                     .vendor_        = "anthropic",
                                     .model_         = "claude-opus-5-5",
                                     .outcome_       = "completed",
                                     .cost_usd_      = 0.25,
                                     .latency_ms_    = 10};
    REQUIRE(store::put_model_call(db, row).has_value());
    row.activity_id_    = "act-2";
    row.implementation_ = "replay";
    row.cost_usd_       = 5.0;
    REQUIRE(store::put_model_call(db, row).has_value());
  }
  auto const grant  = std::string_view{R"({"records":["model_calls"]})"};
  auto const result = value_of(invoke(*test.reader_, read_input("model_calls", {"total"}), grant));
  CHECK(text_at(result, "/record") == "model_calls");
  REQUIRE(size_at(result, "/items") == 1);
  CHECK(text_at(result, "/items/0/key") == "total");
  CHECK(number_at(result, "/items/0/value/calls") == 1);
  CHECK(number_at(result, "/items/0/value/replayed_calls") == 1);
  auto const cost = result.root().at_pointer("/items/0/value/cost_usd").and_then([](json::value v) { return v.get<double>(); });
  REQUIRE(cost.has_value());
  CHECK(*cost == 0.25); // a replayed call adds no cost

  SECTION("another key is missing") {
    auto const other = value_of(invoke(*test.reader_, read_input("model_calls", {"by_model"}), grant));
    CHECK(size_at(other, "/items") == 0);
    CHECK(size_at(other, "/missing") == 1);
  }
}
