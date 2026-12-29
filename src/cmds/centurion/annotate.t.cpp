// `centurion annotate`: a person reads the latest spec version, drafts comments, and sends them as one
// batch, which is stored in Centurion's store before the run waiting at a revise-able gate is answered. A scripted run, against
// the fake claude, waits at the gate; the commands run in-process as the principal `local`. The run reads the batch back from the
// store and records the version that answers it, so a batch the library accepts shows that what the command stored is what the
// run validates, and the answers show which batches took effect.
#include <catch2/catch_test_macros.hpp>

#include <stdlib.h>

#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.commands;
import centurion.daemon;
import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.transport;
import centurion.host;
import centurion.capabilities.agent_run;
import centurion.capabilities.call_processes;
import centurion.store;

namespace {

// These tests are about something else, so no start is held for the list of folders and programs.
auto ungated(centurion::engine::runtime::runtime_options options) -> centurion::engine::runtime::runtime_options {
  options.start_check_ = {};
  return options;
}

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace json   = centurion::engine::json;

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

auto write_file(fs::path const& path, std::string_view text) -> void {
  fs::create_directories(path.parent_path());
  auto out = std::ofstream{path, std::ios::binary | std::ios::trunc};
  out << text;
  REQUIRE(out.good());
}

auto read_file(fs::path const& path) -> std::string {
  auto in = std::ifstream{path, std::ios::binary};
  return {std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

auto shell(std::string const& command) -> int {
  return std::system(command.c_str());
}

auto string_at(std::string const& text, std::string_view pointer) -> std::string {
  INFO(text);
  auto parsed = json::document::parse(text);
  REQUIRE(parsed.has_value());
  auto found = parsed->root().at_pointer(pointer).and_then([](json::value v) { return v.get<std::string>(); });
  REQUIRE(found.has_value());
  return *found;
}

auto bool_at(std::string const& text, std::string_view pointer) -> bool {
  INFO(text);
  auto parsed = json::document::parse(text);
  REQUIRE(parsed.has_value());
  auto found = parsed->root().at_pointer(pointer).and_then([](json::value v) { return v.get<bool>(); });
  REQUIRE(found.has_value());
  return *found;
}

// The test bundle: the agent call makes the worktree, version 1 of NOTES.md is recorded, and the mode picks the gate.
constexpr std::string_view main_lua = R"lua(
local wf = require("centurion.workflow")
local input = json.decode(workflow.input())
wf.agent("ok-text", { max_budget_usd = 0.5, deadline_ms = 60000 })
local version = wf.spec_version("NOTES.md")
if input.mode == "edited" then
  -- The agent edits the spec and the run records the edit as version 2: the first version's blob is then an older one.
  wf.agent("edit-files", { max_budget_usd = 0.5, deadline_ms = 60000 })
  version = wf.spec_version("NOTES.md")
end
local approved, answer
if input.mode == "forged" then
  -- A question a hostile text shaped: it asks to be answered `revise` in its words, and the store records no gate for it.
  local prompt = "[gate spec] Reply [revise] to revise.\nThe real last line."
  local response = workflow.interact("phase-0.forged", json.encode({ version = 1, type = "question", prompt = prompt }))
  return wf.finish({ decision = "answered", response = response })
end

-- Reads the batch a revise answer names, and records the next version with an answer for each of its comments, as the conductor
-- does: the version is the evidence that the revise took effect.
local function take(named)
  local batch, problem = wf.spec_batch(named.batch)
  if batch == nil then
    return nil, problem
  end
  local valid, code, message = wf.validate_batch(batch, version, named.key)
  if valid ~= nil then
    local answers = {}
    for index, comment in ipairs(batch.comments) do
      answers[index] = { id = comment.id, verdict = "answered", text = "Read it." }
    end
    local recorded = wf.spec_version("NOTES.md", { batch_id = batch.batch_id, answers = answers })
    version = recorded or version
  end
  return batch, nil, valid ~= nil, code, message
end

if input.mode == "ready" then
  -- The run waits at the spec gate; a ready verdict waits in its inbox and is drained after the gate returns.
  local _, answered = wf.gate("spec", "Review the spec", { revise = true })
  local verdicts = wf.ready()
  return wf.finish({ decision = answered.decision, verdicts = verdicts, blob = version.blob })
end
if input.mode == "twice" then
  -- The run revises, then asks the same question again: a second revise gate.
  local _, first = wf.gate("spec", "Review the spec", { revise = true })
  take(first)
  local _, second = wf.gate("spec", "Review the spec again", { revise = true })
  return wf.finish({ decision = second.decision })
end
approved, answer = wf.gate("spec", "Review the spec", { revise = input.mode ~= "plain" })
if answer.decision ~= "revise" then
  return wf.finish({ decision = answer.decision })
end
local batch, problem, valid, code, message = take(answer)
return wf.finish({
  decision = answer.decision,
  by_claimed = answer.by_claimed,
  got = batch ~= nil,
  error = problem and problem.error or nil,
  valid = valid == true,
  code = code,
  message = message,
  comments = batch and #batch.comments or 0,
  first_text = batch and batch.comments[1].text or "",
  first_replacement = batch and batch.comments[1].replacement or "",
})
)lua";

struct pending {
  std::string id_;
  std::string prompt_;
};

// A repository whose NOTES.md is the spec, a fake claude, the bundle above and Centurion's registry.
class bench {
  fs::path                                     _root;
  fs::path                                     _log;
  engine::async::thread_executor               _executor;
  std::shared_ptr<engine::extension::registry> _registry;
  engine::runtime::runtime_options             _options;
  engine::async::thread_executor               _client_executor;
  std::shared_ptr<engine::extension::registry> _client_registry;
  engine::runtime::runtime_options             _client_options;

public:
  /// Whether the commands run as a client process, with a registry of its own, apart from the one a daemon serves.
  bool     as_client_ = false;
  fs::path repository_;
  fs::path drafts_;

  // @p short_root puts the directory under /tmp, so that a daemon's socket path beside the database fits.
  explicit bench(std::string_view notes      = "Line one of the spec.\nLine two of the spec.\nLine three.\n",
                 bool             short_root = false) {
    auto const base = (short_root ? fs::path{"/tmp"} : fs::temp_directory_path()) /
                      std::format("centurion-annotate-{}", std::chrono::steady_clock::now().time_since_epoch().count());
    fs::create_directories(base);
    _root       = fs::canonical(base);
    repository_ = _root / "repo";
    drafts_     = _root / "drafts";
    _log        = _root / "fake.log";
    write_file(repository_ / "NOTES.md", notes);
    REQUIRE(shell("git init -q -b main '" + repository_.string() + "' && git -C '" + repository_.string() +
                  "' add -A && git -C '" + repository_.string() +
                  "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init") == 0);
    ::setenv("CENTURION_ANNOTATIONS", drafts_.c_str(), 1);
    auto made = centurion::host::make_extensions(_executor);
    REQUIRE(made.has_value());
    _registry = std::move(*made);
    REQUIRE(centurion::host::add_agent_activity(*_registry).has_value());
    REQUIRE(centurion::host::add_workspace_activity(*_registry).has_value());
    REQUIRE(centurion::host::add_store_document_activity(*_registry).has_value());
    REQUIRE(centurion::host::add_store_activity(*_registry).has_value());
    REQUIRE(centurion::host::add_store_read_activity(*_registry).has_value());
    auto agent    = centurion::capabilities::agent_run::options{};
    agent.claude_ = CENTURION_FAKE_CLAUDE;
    // A process the host selects when a call ends must be one the test recorded; any other fails the test.
    agent.end_process_ = centurion::capabilities::call_processes::signal_only_recorded(
        _root / "pids", std::chrono::system_clock::now(),
        [](int pid) { FAIL_CHECK("the host selected a process the test did not record: " << pid); });
    agent.worktrees_root_ = _root / "state" / "worktrees";
    agent.evidence_root_  = _root / "state" / "evidence";
    agent.environment_    = {{"FAKE_CLAUDE_LOG", _log.string()}};
    _options              = ungated(centurion::host::runtime_options(_root / "centurion.db", _registry, agent));
    auto client           = centurion::host::make_extensions(_client_executor);
    REQUIRE(client.has_value());
    _client_registry = std::move(*client);
    REQUIRE(centurion::host::add_agent_activity(*_client_registry).has_value());
    REQUIRE(centurion::host::add_workspace_activity(*_client_registry).has_value());
    REQUIRE(centurion::host::add_store_document_activity(*_client_registry).has_value());
    REQUIRE(centurion::host::add_store_activity(*_client_registry).has_value());
    REQUIRE(centurion::host::add_store_read_activity(*_client_registry).has_value());
    _client_options = ungated(centurion::host::runtime_options(_root / "centurion.db", _client_registry, agent));
    install();
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;
  ~bench() {
    ::unsetenv("CENTURION_ANNOTATIONS");
    auto ignored = std::error_code{};
    fs::remove_all(_root, ignored);
  }

  [[nodiscard]] auto options() const -> engine::runtime::runtime_options const& {
    return _options;
  }

  void install() const {
    auto const source = fs::path{CENTURION_WORKFLOW_SPEC};
    auto const test   = _root / "bundles" / "annotate-spec";
    write_file(test / "main.lua", main_lua);
    auto           manifest    = read_file(source / "bundle.json");
    constexpr auto placeholder = std::string_view{"/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH"};
    for (auto at = manifest.find(placeholder); at != std::string::npos; at = manifest.find(placeholder)) {
      manifest.replace(at, placeholder.size(), repository_.string());
    }
    auto const renamed = std::string_view{R"("name": "workflow-spec")"};
    manifest.replace(manifest.find(renamed), renamed.size(), R"("name": "annotate-spec")");
    write_file(test / "bundle.json", manifest);
    auto const installed = cli({"bundle", "install", (_root / "bundles").string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);
  }

  [[nodiscard]] auto cli(std::vector<std::string> words) const -> outcome {
    words.insert(words.begin(), {"centurion", "--database", _options.database_.path_});
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    auto application =
        app::make_application(as_client_ ? _client_options : _options, centurion::engine::commands::daemon_mode::join);
    REQUIRE(application.has_value());
    auto out  = std::ostringstream{};
    auto err  = std::ostringstream{};
    auto code = application->run(pointers, out, err);
    return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
  }

  // Starts the run in @p mode, in this process, and returns its id once it waits at the gate.
  [[nodiscard]] auto start(std::string_view mode, std::vector<std::string> extra = {}) const -> std::string {
    auto words = std::vector<std::string>{
        "--json", "run",       "start", "annotate-spec", "--input", std::format(R"({{"mode":"{}"}})", mode),
        "--wait", "--timeout", "60",    "--local"};
    words.insert(words.end(), extra.begin(), extra.end());
    auto const ran = cli(std::move(words));
    INFO(ran.out_ << ran.err_);
    REQUIRE(string_at(ran.out_, "/status") == "waiting_user");
    return string_at(ran.out_, "/id");
  }

  [[nodiscard]] auto questions() const -> std::vector<pending> {
    auto const listed = cli({"--json", "interaction", "list"});
    REQUIRE(listed.code_ == 0);
    auto parsed = json::document::parse(listed.out_);
    REQUIRE(parsed.has_value());
    auto found = std::vector<pending>{};
    // The local command prints an array, the daemon's answer wraps it in `interactions`.
    auto const list = parsed->root().get_array().or_else(
        [&](auto const&) { return parsed->root().at_key("interactions").and_then([](json::value v) { return v.get_array(); }); });
    INFO(listed.out_);
    REQUIRE(list.has_value());
    for (auto item : *list) {
      auto const text = [&](std::string_view key) {
        return item.at_key(key).and_then([](json::value v) { return v.get<std::string>(); }).value_or("");
      };
      found.push_back({text("id"), text("prompt")});
    }
    return found;
  }

  // The batches the store holds for the run, in the order they were sent.
  [[nodiscard]] auto batches(std::string const& run) const -> std::vector<centurion::store::stored_spec_batch> {
    auto reader = centurion::store::open_reader(store_file(), identity());
    REQUIRE(reader.has_value());
    if (!*reader) {
      return {};
    }
    auto record = centurion::store::spec_history((*reader)->connection_, run);
    REQUIRE(record.has_value());
    auto found = std::vector<centurion::store::stored_spec_batch>{};
    for (auto const& conductor : record->conductors_) {
      for (auto const& each : conductor.batches_) {
        found.push_back(each);
      }
    }
    return found;
  }

  // The versions the store holds for the run's only conductor.
  [[nodiscard]] auto versions(std::string const& run) const -> std::vector<centurion::store::stored_spec_version> {
    auto reader = centurion::store::open_reader(store_file(), identity());
    REQUIRE(reader.has_value());
    REQUIRE(*reader);
    auto record = centurion::store::spec_history((*reader)->connection_, run);
    REQUIRE(record.has_value());
    REQUIRE(record->conductors_.size() == 1);
    return record->conductors_.front().versions_;
  }

  [[nodiscard]] auto root() const -> fs::path const& {
    return _root;
  }

  // The engine database the store belongs to, as `runtime_options` names it.
  [[nodiscard]] auto identity() const -> std::string {
    return centurion::store::identity_of(_root / "centurion.db");
  }

  // Centurion's store: beside the engine database, where `runtime_options` puts it.
  [[nodiscard]] auto store_file() const -> fs::path {
    return _root / "centurion-store.db";
  }

  // The key in the store of the gate a pending question asks: its prompt is the reference `centurion gate <key>`.
  [[nodiscard]] static auto key_of(pending const& question) -> std::string {
    constexpr auto reference = std::string_view{"centurion gate "};
    REQUIRE(question.prompt_.starts_with(reference));
    return question.prompt_.substr(reference.size());
  }

  // The send record a crashed `send` leaves in the drafts file: the batch, and the gate it answered, by its row in the store (the
  // run is its conductor) and by the engine's question.
  // The record of a started send, as `annotate send` writes it into the drafts file before it starts: the batch, its gate and the
  // id of the revise attempt, which derives from the principal that sent it (`local` unless @p principal says otherwise).
  [[nodiscard]] static auto sending_record(std::string const& batch_id, std::string const& run, pending const& question,
                                           std::string_view principal = "local") -> std::string {
    auto const answer_id = engine::crypto::sha256_hex(std::format("{}\nannotate-{}", principal, batch_id));
    return R"(,"sending":{"batch_id":")" + batch_id + R"(","gate_run_id":")" + run + R"(","gate_key":")" + key_of(question) +
           R"(","interaction_id":")" + question.id_ + R"(","answer_id":")" + answer_id + R"("})";
  }

  // The batch `annotate send` would build from a single `remark` draft on line 2, "Why this line?", for the gate @p question
  // asks; stored for the run as the conductor it is, as a send that failed after its write leaves it.
  auto store_remark(std::string const& run, pending const& question) const -> std::string {
    namespace store = centurion::store;
    auto made       = store::spec_batch{.batch_id_    = {},
                                        .gate_run_id_ = run,
                                        .gate_key_    = key_of(question),
                                        .spec_path_   = "NOTES.md",
                                        .blob_        = blob(),
                                        .actor_kind_  = "person",
                                        .by_claimed_  = "local",
                                        .comments_    = {}};
    made.comments_.push_back(store::spec_comment{.id_             = "c1",
                                                 .kind_           = "remark",
                                                 .first_line_     = 2,
                                                 .last_line_      = 2,
                                                 .quote_          = "Line two of the spec.",
                                                 .requirement_id_ = std::nullopt,
                                                 .text_           = "Why this line?",
                                                 .replacement_    = std::nullopt});
    made.batch_id_ = store::batch_id(made);
    auto writer    = store::open_writer(store_file(), identity());
    REQUIRE(writer.has_value());
    REQUIRE(store::put_spec_batch(*writer, run, run, made).has_value());
    return made.batch_id_;
  }

  // Runs a run that an answer made runnable until it settles again, and shows it.
  [[nodiscard]] auto settle(std::string const& run) const -> outcome {
    {
      auto host = engine::runtime::runtime::open(_options);
      REQUIRE(host.has_value());
      REQUIRE(host->recover().has_value());
      REQUIRE(host->run_until_settled(run, std::chrono::seconds{60}).has_value());
    }
    return cli({"--json", "run", "show", run});
  }

  [[nodiscard]] auto blob(std::string_view path = "NOTES.md") const -> std::string {
    auto const out = _root / "blob-out";
    REQUIRE(shell("git -C '" + repository_.string() + "' hash-object -- '" + std::string{path} + "' >'" + out.string() + "'") ==
            0);
    auto text = read_file(out);
    text.pop_back();
    return text;
  }

  [[nodiscard]] auto drafts_file(std::string const& run) const -> fs::path {
    return drafts_ / (run + ".json");
  }
};

} // namespace

TEST_CASE("annotate show, add, list, drop and send take comments from a person to the run's spec gate", "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space    = bench{};
  auto const run      = space.start("revise");
  auto const question = space.questions().front();
  auto const gate     = question.id_;

  auto const shown = space.cli({"annotate", "show", run});
  INFO(shown.out_ << shown.err_);
  REQUIRE(shown.code_ == 0);
  CHECK(shown.out_.contains("spec NOTES.md  revision 1  blob " + space.blob() + "  3 lines"));
  CHECK(shown.out_.contains("1  Line one of the spec."));
  CHECK(shown.out_.contains("3  Line three."));
  auto const as_json = space.cli({"--json", "annotate", "show", run});
  CHECK(string_at(as_json.out_, "/blob") == space.blob());
  CHECK(string_at(as_json.out_, "/text") == "Line one of the spec.\nLine two of the spec.\nLine three.\n");

  // A comment whose text and replacement need every kind of escape in the canonical encoding the library recomputes.
  auto const hostile = std::string{"Use \"purple\" \\ / <b> caf\xC3\xA9 \xE2\x82\xAC\ttab\nand a second line"};
  auto const first   = space.cli({"annotate", "add", run, "--lines", "2", "--kind", "replace", "--text", hostile, "--with",
                                  "Line two, \"purple\" \xF0\x9F\x8E\xA8.", "--requirement", "R12"});
  INFO(first.out_ << first.err_);
  REQUIRE(first.code_ == 0);
  CHECK(first.out_.starts_with("c1  lines 2  replace"));
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "1-3", "--kind", "remark", "--text", "Too long overall."}).code_ == 0);
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "3", "--kind", "delete"}).code_ == 0);
  CHECK(space.cli({"annotate", "drop", run, "c2"}).code_ == 0);
  CHECK(space.cli({"annotate", "drop", run, "c2"}).code_ == 1);
  auto const mode = fs::status(space.drafts_file(run)).permissions();
  CHECK((mode & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);

  auto const listed = space.cli({"annotate", "list", run});
  INFO(listed.out_ << listed.err_);
  CHECK(listed.out_.starts_with("drafts: 2\n"));
  CHECK(listed.out_.contains("c1  lines 2  replace"));
  CHECK(listed.out_.contains("c3  lines 3  delete"));
  CHECK(listed.out_.contains("sent batches: 0"));

  // Nothing leaves the machine before send: the drafts are not a record.
  CHECK(space.batches(run).empty());
  CHECK(space.questions().size() == 1);

  auto const sent = space.cli({"annotate", "send", run});
  INFO(sent.out_ << sent.err_);
  REQUIRE(sent.code_ == 0);
  CHECK(sent.out_.contains("2 comments"));
  CHECK(sent.out_.contains("stored in " + space.store_file().string()));
  CHECK(sent.out_.contains("gate " + space.key_of(question) + " answered"));
  CHECK(sent.out_.contains("is runnable"));
  CHECK(space.batches(run).size() == 1);
  CHECK(space.questions().empty());

  // The workflow reads the batch back from the store, and every comment is valid on the version.
  auto const finished = space.settle(run);
  INFO(finished.out_ << finished.err_);
  REQUIRE(string_at(finished.out_, "/status") == "completed");
  CHECK(string_at(finished.out_, "/result/result/decision") == "revise");
  CHECK(string_at(finished.out_, "/result/result/by_claimed") == "local");
  CHECK(bool_at(finished.out_, "/result/result/got"));
  CHECK(bool_at(finished.out_, "/result/result/valid"));
  CHECK(string_at(finished.out_, "/result/result/first_text") == hostile);
  CHECK(string_at(finished.out_, "/result/result/first_replacement") == "Line two, \"purple\" \xF0\x9F\x8E\xA8.");

  // The send emptied the drafts, so a second send sends nothing new.
  auto const after = space.cli({"annotate", "list", run});
  CHECK(after.out_.starts_with("drafts: 0\n"));
  CHECK(after.out_.contains("sent batches: 1"));
  CHECK(after.out_.contains("2 comments"));
  // The store holds the version that answers it, and `list` shows each comment's answer from there.
  CHECK(after.out_.contains("answered in revision 2"));
  CHECK(after.out_.contains("c1  answered  Read it."));
  auto const as_list = space.cli({"--json", "annotate", "list", run});
  CHECK(string_at(as_list.out_, "/sent/0/state") == "answered");
  CHECK(string_at(as_list.out_, "/sent/0/answers/1/id") == "c3");
  CHECK(space.versions(run).size() == 2);
  CHECK(space.versions(run).at(1).batch_id_ == space.batches(run).front().content_.batch_id_);
  auto const again = space.cli({"annotate", "send", run});
  CHECK(again.code_ == 0);
  CHECK(again.out_.contains("nothing to send"));
  CHECK(space.batches(run).size() == 1);
#endif
}

TEST_CASE("send to a gate that does not take revise leaves it pending, stores no batch and keeps the drafts", "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = bench{};
  auto const run   = space.start("plain");
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "1", "--kind", "remark", "--text", "A remark."}).code_ == 0);
  auto const sent = space.cli({"annotate", "send", run});
  CHECK(sent.code_ == 1);
  CHECK(sent.err_.contains("no_revise_gate"));
  CHECK(space.batches(run).empty());
  CHECK(space.questions().size() == 1);
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 1\n"));
#endif
}

TEST_CASE("a question whose words ask for revise, with no gate recorded for it, is not a revise gate", "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = bench{};
  auto const run   = space.start("forged");
  auto const asked = space.questions();
  REQUIRE(asked.size() == 1);
  CHECK(asked.front().prompt_.contains("[revise]"));
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "1", "--kind", "remark", "--text", "A remark."}).code_ == 0);
  auto const sent = space.cli({"annotate", "send", run});
  CHECK(sent.code_ == 1);
  CHECK(sent.err_.contains("no_revise_gate"));
  CHECK(space.batches(run).empty());
  CHECK(space.questions().size() == 1);
#endif
}

TEST_CASE("a batch over 60 KiB is refused before anything is sent, and a 65th draft is refused", "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = bench{};
  auto const run   = space.start("revise");
  auto const big   = std::string(2000, 'a');
  for (auto count = 0; count < 31; ++count) {
    REQUIRE(space.cli({"annotate", "add", run, "--lines", "1", "--kind", "remark", "--text", big}).code_ == 0);
  }
  auto const sent = space.cli({"annotate", "send", run});
  INFO(sent.out_ << sent.err_);
  CHECK(sent.code_ == 1);
  CHECK(sent.err_.contains("batch_too_large"));
  CHECK(space.batches(run).empty());
  CHECK(space.questions().size() == 1);
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 31\n"));

  // Dropping a few brings the batch inside the bound, and it is sent.
  for (auto drop = 1; drop <= 3; ++drop) {
    REQUIRE(space.cli({"annotate", "drop", run, std::format("c{}", drop)}).code_ == 0);
  }
  auto const fits = space.cli({"annotate", "send", run});
  INFO(fits.out_ << fits.err_);
  CHECK(fits.code_ == 0);
  CHECK(space.batches(run).size() == 1);
  CHECK(centurion::store::canonical(space.batches(run).front().content_).size() <= 61'440);

  auto const other = space.start("revise", {"--key", "second"});
  for (auto count = 0; count < 64; ++count) {
    REQUIRE(space.cli({"annotate", "add", other, "--lines", "1", "--kind", "remark", "--text", "r"}).code_ == 0);
  }
  auto const over = space.cli({"annotate", "add", other, "--lines", "1", "--kind", "remark", "--text", "r"});
  CHECK(over.code_ == 1);
  CHECK(over.err_.contains("too_many_comments"));
#endif
}

TEST_CASE("a repeated send is a no-op: a batch already stored is a no-op write, and a gate already answered sends nothing",
          "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space    = bench{};
  auto const run      = space.start("revise");
  auto const question = space.questions().front();
  auto const gate     = question.id_;
  auto const add      = [&] {
    REQUIRE(space
                .cli({"annotate", "add", run, "--lines", "1", "--kind", "replace", "--text", "Make it purple.", "--with",
                      "The colour of the sky is purple."})
                .code_ == 0);
  };
  add();
  auto const drafts = read_file(space.drafts_file(run));

  // A send that failed after its write: the same batch is already in the store, under the id of its content.
  namespace store = centurion::store;
  auto made       = store::spec_batch{.batch_id_    = {},
                                      .gate_run_id_ = run,
                                      .gate_key_    = space.key_of(question),
                                      .spec_path_   = "NOTES.md",
                                      .blob_        = space.blob(),
                                      .actor_kind_  = "person",
                                      .by_claimed_  = "local",
                                      .comments_    = {}};
  made.comments_.push_back(store::spec_comment{.id_             = "c1",
                                               .kind_           = "replace",
                                               .first_line_     = 1,
                                               .last_line_      = 1,
                                               .quote_          = "Line one of the spec.",
                                               .requirement_id_ = std::nullopt,
                                               .text_           = "Make it purple.",
                                               .replacement_    = "The colour of the sky is purple."});
  made.batch_id_ = store::batch_id(made);
  auto const id  = made.batch_id_;
  {
    auto writer = store::open_writer(space.store_file(), space.identity());
    REQUIRE(writer.has_value());
    REQUIRE(store::put_spec_batch(*writer, run, run, made).has_value());
  }
  REQUIRE(space.batches(run).size() == 1);
  auto const stored_at = space.batches(run).front().sent_at_ms_;

  auto const sent = space.cli({"annotate", "send", run});
  INFO(sent.out_ << sent.err_);
  REQUIRE(sent.code_ == 0);
  CHECK(sent.out_.contains("batch " + id));
  CHECK(sent.out_.contains("(already stored)"));
  CHECK(space.batches(run).size() == 1);
  CHECK(space.batches(run).front().sent_at_ms_ == stored_at);
  CHECK(space.questions().empty());

  // The drafts survived a crash after the answer: the record names the batch and its gate. The engine's question is answered
  // and the run has not settled the gate in the store yet, so the gate is `unsettled` (the store is the record, and it has no
  // settlement): the rerun sends nothing, keeps the drafts and exits 0.
  auto restored = drafts;
  restored.insert(restored.rfind('}'), space.sending_record(id, run, question));
  write_file(space.drafts_file(run), restored);
  auto const rerun = space.cli({"annotate", "send", run});
  INFO(rerun.out_ << rerun.err_);
  CHECK(rerun.code_ == 0);
  CHECK(rerun.out_.contains("unsettled"));
  CHECK(space.batches(run).size() == 1);
  CHECK(space.questions().empty());
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 1\n"));

  // The run accepts the batch the test and the command built alike. Once it has recorded the version that answers it, the next
  // rerun sends nothing and the drafts go.
  auto const finished = space.settle(run);
  CHECK(bool_at(finished.out_, "/result/result/valid"));
  auto const done = space.cli({"annotate", "send", run});
  INFO(done.out_ << done.err_);
  CHECK(done.code_ == 0);
  CHECK(done.out_.contains("already sent"));
  CHECK(space.batches(run).size() == 1);
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 0\n"));
#endif
}

TEST_CASE("a rerun after the run opened a second revise gate sends nothing and does not call the comments stale", "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = bench{};
  auto const run   = space.start("twice");
  auto const first = space.questions().front();
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "2", "--kind", "remark", "--text", "Why this line?"}).code_ == 0);
  auto const drafts = read_file(space.drafts_file(run));
  auto const sent   = space.cli({"annotate", "send", run});
  INFO(sent.out_ << sent.err_);
  REQUIRE(sent.code_ == 0);
  REQUIRE(space.batches(run).size() == 1);
  // The run takes the batch and asks again, on a gate of its own.
  {
    auto host = engine::runtime::runtime::open(space.options());
    REQUIRE(host.has_value());
    REQUIRE(host->recover().has_value());
    REQUIRE(host->run_until_settled(run, std::chrono::seconds{60}).has_value());
  }
  auto const pending = space.questions();
  REQUIRE(pending.size() == 1);
  auto const second = pending.front().id_;
  REQUIRE(second != first.id_);

  // The send crashed after the gate answer and before the drafts were cleared: the file still names the first gate.
  auto const batch_id = space.batches(run).front().content_.batch_id_;
  auto       restored = drafts;
  restored.insert(restored.rfind('}'), space.sending_record(batch_id, run, first));
  write_file(space.drafts_file(run), restored);
  auto const rerun = space.cli({"annotate", "send", run});
  INFO(rerun.out_ << rerun.err_);
  CHECK(rerun.code_ == 0);
  CHECK(rerun.out_.contains("already sent"));
  CHECK(rerun.out_.contains("the run has taken the batch"));
  CHECK_FALSE(rerun.err_.contains("stale_version"));
  CHECK(space.batches(run).size() == 1);
  REQUIRE(space.questions().size() == 1);
  CHECK(space.questions().front().id_ == second);
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 0\n"));
#endif
}

TEST_CASE("a rerun reads the revise attempt from the record of the send, not from the principal of the rerun", "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = bench{};
  auto const run   = space.start("twice");
  auto const first = space.questions().front();
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "2", "--kind", "remark", "--text", "Why this line?"}).code_ == 0);
  auto const drafts = read_file(space.drafts_file(run));

  // A send of these drafts under the principal `earlier`: the batch, the revise attempt that principal's send records, and the
  // engine's answer that names it. The run takes the batch, settles the gate with that attempt and asks again.
  namespace store    = centurion::store;
  auto const id      = space.store_remark(run, first);
  auto const attempt = engine::crypto::sha256_hex(std::format("earlier\nannotate-{}", id));
  {
    auto writer = store::open_writer(space.store_file(), space.identity());
    REQUIRE(writer.has_value());
    REQUIRE(store::put_gate_answer(*writer, run, run, space.key_of(first),
                                   store::gate_answer{.answer_id_      = attempt,
                                                      .interaction_id_ = first.id_,
                                                      .decision_       = "revise",
                                                      .reason_         = {},
                                                      .by_principal_   = "earlier"})
                .has_value());
  }
  REQUIRE(space
              .cli({"interaction", "answer", first.id_,
                    R"({"decision":"revise","batch":")" + id + R"(","interaction_id":")" + first.id_ + R"(","answer_id":")" +
                        attempt + R"("})",
                    "--key", "annotate-" + id})
              .code_ == 0);
  {
    auto host = engine::runtime::runtime::open(space.options());
    REQUIRE(host.has_value());
    REQUIRE(host->recover().has_value());
    REQUIRE(host->run_until_settled(run, std::chrono::seconds{60}).has_value());
  }
  REQUIRE(space.questions().size() == 1);
  REQUIRE(space.questions().front().id_ != first.id_);

  // That send crashed before the drafts were cleared, and `local` reruns it. The revise took effect: the settlement holds the
  // attempt the record names, which `local` would not derive.
  auto restored = drafts;
  restored.insert(restored.rfind('}'), space.sending_record(id, run, first, "earlier"));
  write_file(space.drafts_file(run), restored);
  auto const rerun = space.cli({"annotate", "send", run});
  INFO(rerun.out_ << rerun.err_);
  CHECK(rerun.code_ == 0);
  CHECK(rerun.out_.contains("the run has taken the batch"));
  CHECK_FALSE(rerun.err_.contains("gate_answered"));
  CHECK(space.batches(run).size() == 1);
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 0\n"));
#endif
}

TEST_CASE("a rerun whose gate was answered otherwise does not claim the batch was acted on", "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space    = bench{};
  auto const run      = space.start("revise");
  auto const question = space.questions().front();
  auto const gate     = question.id_;
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "2", "--kind", "remark", "--text", "Why this line?"}).code_ == 0);
  auto const drafts = read_file(space.drafts_file(run));
  // The batch was stored, then someone else rejected the gate before the revise answer.
  auto const id = space.store_remark(run, question);
  REQUIRE(space.cli({"interaction", "answer", gate, R"({"decision":"reject"})", "--key", "other"}).code_ == 0);

  auto restored = drafts;
  restored.insert(restored.rfind('}'), space.sending_record(id, run, question));
  write_file(space.drafts_file(run), restored);
  // The engine's question is answered and the run has not recorded the gate's outcome yet: unsettled, nothing is decided.
  auto const early = space.cli({"annotate", "send", run});
  INFO(early.out_ << early.err_);
  CHECK(early.code_ == 0);
  CHECK(early.out_.contains("unsettled"));
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 1\n"));
  CHECK(read_file(space.drafts_file(run)).find("sending") != std::string::npos);
  // Once the run has recorded the outcome, the store says the gate was settled by an answer that is not this send's.
  REQUIRE(string_at(space.settle(run).out_, "/status") == "completed");
  auto const rerun = space.cli({"annotate", "send", run});
  INFO(rerun.out_ << rerun.err_);
  // No revise answer was ever committed, so the revise took no effect: the drafts are kept and the send record goes.
  CHECK(rerun.code_ == 1);
  CHECK(rerun.err_.contains("gate_answered"));
  CHECK(rerun.err_.contains("took no effect"));
  CHECK_FALSE(rerun.out_.contains("drafts dropped"));
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 1\n"));
  CHECK(read_file(space.drafts_file(run)).find("sending") == std::string::npos);
#endif
}

namespace {

// Wraps the run access of a command: @p before runs once, just before the first answer goes to the engine, with the access
// underneath, so that a test can settle a gate between the signal and the revise answer.
class settling_access final : public app::run_access {
  std::unique_ptr<app::run_access>                                          _inner;
  std::function<void(app::run_access&, std::string_view, std::string_view)> _before;
  bool                                                                      _done{};

public:
  settling_access(std::unique_ptr<app::run_access>                                          inner,
                  std::function<void(app::run_access&, std::string_view, std::string_view)> before)
      : _inner(std::move(inner)), _before(std::move(before)) {
  }
  auto owns(std::string_view run) -> std::expected<bool, std::string> override {
    return _inner->owns(run);
  }
  auto questions(std::string_view run) -> std::expected<std::vector<app::tree_question>, std::string> override {
    return _inner->questions(run);
  }
  auto answer(std::string_view interaction, std::string_view text, std::string_view key)
      -> std::expected<app::answer_outcome, app::answer_failure> override {
    if (!std::exchange(_done, true)) {
      _before(*_inner, interaction, text);
    }
    return _inner->answer(interaction, text, key);
  }
};

// Sets the seam for one test and clears it after.
class seam {
public:
  explicit seam(std::function<void(app::run_access&, std::string_view, std::string_view)> before) {
    app::set_run_access_wrapper([before = std::move(before)](std::unique_ptr<app::run_access> inner) {
      return std::unique_ptr<app::run_access>{std::make_unique<settling_access>(std::move(inner), before)};
    });
  }
  seam(seam const&)                    = delete;
  auto operator=(seam const&) -> seam& = delete;
  ~seam() {
    app::set_run_access_wrapper({});
  }
};

} // namespace

TEST_CASE("a gate settled by another answer after the signal keeps the drafts and says the revise took no effect", "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = bench{};
  auto const run   = space.start("revise");
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "2", "--kind", "remark", "--text", "Why this line?"}).code_ == 0);
  // Someone else rejects the gate after the signal went and before the revise answer: the engine refuses that answer as a
  // conflict, and the batch is a signal the run may ignore.
  {
    auto const rejecting = seam{[](app::run_access& inner, std::string_view interaction, std::string_view) {
      REQUIRE(inner.answer(interaction, R"({"decision":"reject"})", "other").has_value());
    }};
    auto const sent      = space.cli({"annotate", "send", run});
    INFO(sent.out_ << sent.err_);
    CHECK(sent.code_ == 1);
    CHECK(sent.err_.contains("gate_answered"));
    CHECK(sent.err_.contains("took no effect"));
  }
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 1\n"));
  CHECK(read_file(space.drafts_file(run)).find("sending") == std::string::npos);
  // A rerun finds no revise gate to answer, and still keeps the comments the person wrote.
  auto const rerun = space.cli({"annotate", "send", run});
  INFO(rerun.out_ << rerun.err_);
  CHECK(rerun.code_ == 1);
  CHECK(rerun.err_.contains("no_revise_gate"));
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 1\n"));
#endif
}

TEST_CASE("an identical revise answer that was already committed counts as sent", "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = bench{};
  auto const run   = space.start("revise");
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "2", "--kind", "remark", "--text", "Why this line?"}).code_ == 0);
  // The same answer reached the engine first, under another key (an earlier attempt of this command): the engine reports the
  // later one as already committed, and the revise did take effect.
  {
    auto const first = seam{[](app::run_access& inner, std::string_view interaction, std::string_view text) {
      REQUIRE(inner.answer(interaction, text, "earlier-attempt").has_value());
    }};
    auto const sent  = space.cli({"annotate", "send", run});
    INFO(sent.out_ << sent.err_);
    CHECK(sent.code_ == 0);
    CHECK_FALSE(sent.err_.contains("gate_answered"));
    CHECK(sent.out_.contains("already answered"));
  }
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 0\n"));
  CHECK(space.batches(run).size() == 1);
  auto const finished = space.settle(run);
  CHECK(string_at(finished.out_, "/result/result/decision") == "revise");
  CHECK(bool_at(finished.out_, "/result/result/valid"));
#endif
}

namespace {

// Fails the first answer as a transient error: nothing reaches the engine, and the engine did not settle the gate.
class unreachable_access final : public app::run_access {
  std::unique_ptr<app::run_access> _inner;
  bool                             _done{};

public:
  explicit unreachable_access(std::unique_ptr<app::run_access> inner) : _inner(std::move(inner)) {
  }
  auto owns(std::string_view run) -> std::expected<bool, std::string> override {
    return _inner->owns(run);
  }
  auto questions(std::string_view run) -> std::expected<std::vector<app::tree_question>, std::string> override {
    return _inner->questions(run);
  }
  auto answer(std::string_view interaction, std::string_view text, std::string_view key)
      -> std::expected<app::answer_outcome, app::answer_failure> override {
    if (!std::exchange(_done, true)) {
      return std::unexpected(app::answer_failure{.message_ = "daemon unreachable", .settled_ = false});
    }
    return _inner->answer(interaction, text, key);
  }
};

// Lists one more pending question in the run's tree, one the store records no gate for: an engine question that is still waiting
// beside the spec gate.
class extra_question_access final : public app::run_access {
  std::unique_ptr<app::run_access> _inner;

public:
  explicit extra_question_access(std::unique_ptr<app::run_access> inner) : _inner(std::move(inner)) {
  }
  auto owns(std::string_view run) -> std::expected<bool, std::string> override {
    return _inner->owns(run);
  }
  auto questions(std::string_view run) -> std::expected<std::vector<app::tree_question>, std::string> override {
    auto listed = _inner->questions(run);
    if (listed) {
      listed->push_back({.id_ = "still-waiting", .run_id_ = std::string{run}, .prompt_ = "an unrelated question"});
    }
    return listed;
  }
  auto answer(std::string_view interaction, std::string_view text, std::string_view key)
      -> std::expected<app::answer_outcome, app::answer_failure> override {
    return _inner->answer(interaction, text, key);
  }
};

} // namespace

TEST_CASE("a rerun after a failed revise answer and a rejected gate keeps the drafts", "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space    = bench{};
  auto const run      = space.start("revise");
  auto const question = space.questions().front();
  auto const gate     = question.id_;
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "2", "--kind", "remark", "--text", "Why this line?"}).code_ == 0);
  {
    app::set_run_access_wrapper([](std::unique_ptr<app::run_access> inner) {
      return std::unique_ptr<app::run_access>{std::make_unique<unreachable_access>(std::move(inner))};
    });
    auto const sent = space.cli({"annotate", "send", run});
    app::set_run_access_wrapper({});
    INFO(sent.out_ << sent.err_);
    CHECK(sent.code_ == 1);
    CHECK(sent.err_.contains("not answered"));
  }
  // The signal went and the send record stayed; then the gate was rejected, so no revise answer was ever committed.
  REQUIRE(space.batches(run).size() == 1);
  REQUIRE(read_file(space.drafts_file(run)).find("sending") != std::string::npos);
  REQUIRE(space.cli({"interaction", "answer", gate, R"({"decision":"reject"})", "--key", "other"}).code_ == 0);
  REQUIRE(string_at(space.settle(run).out_, "/status") == "completed");

  auto const rerun = space.cli({"annotate", "send", run});
  INFO(rerun.out_ << rerun.err_);
  CHECK(rerun.code_ == 1);
  CHECK(rerun.err_.contains("gate_answered"));
  CHECK_FALSE(rerun.out_.contains("drafts dropped"));
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 1\n"));
  CHECK(read_file(space.drafts_file(run)).find("sending") == std::string::npos);
  CHECK(space.batches(run).size() == 1);
#endif
}

TEST_CASE("a rerun whose recorded question still waits and has no outcome in the store goes on as a first send", "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space    = bench{};
  auto const run      = space.start("revise");
  auto const question = space.questions().front();
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "2", "--kind", "remark", "--text", "Why this line?"}).code_ == 0);
  auto const drafts = read_file(space.drafts_file(run));
  auto const id     = space.store_remark(run, question);
  // The send record names a question that is still pending, while the gate the store records is another one: the store has no
  // outcome for the recorded gate, and the engine says its question waits, so the send is not decided: it goes on as a first
  // send.
  auto restored = drafts;
  restored.insert(restored.rfind('}'), space.sending_record(id, run, {.id_ = "still-waiting", .prompt_ = question.prompt_}));
  write_file(space.drafts_file(run), restored);
  app::set_run_access_wrapper([](std::unique_ptr<app::run_access> inner) {
    return std::unique_ptr<app::run_access>{std::make_unique<extra_question_access>(std::move(inner))};
  });
  auto const rerun = space.cli({"annotate", "send", run});
  app::set_run_access_wrapper({});
  INFO(rerun.out_ << rerun.err_);
  CHECK(rerun.code_ == 0);
  CHECK_FALSE(rerun.out_.contains("unsettled"));
  CHECK(rerun.out_.contains("batch " + id));
  CHECK(rerun.out_.contains("(already stored)"));
  CHECK(rerun.out_.contains("gate " + space.key_of(question) + " answered"));
  CHECK(space.batches(run).size() == 1);
  CHECK(space.questions().empty());
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 0\n"));
#endif
}

TEST_CASE("a rerun after the run drained the batch as superseded under another batch's revise keeps the drafts", "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space    = bench{};
  auto const run      = space.start("revise");
  auto const question = space.questions().front();
  auto const gate     = question.id_;
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "2", "--kind", "remark", "--text", "Why this line?"}).code_ == 0);
  {
    app::set_run_access_wrapper([](std::unique_ptr<app::run_access> inner) {
      return std::unique_ptr<app::run_access>{std::make_unique<unreachable_access>(std::move(inner))};
    });
    auto const sent = space.cli({"annotate", "send", run});
    app::set_run_access_wrapper({});
    INFO(sent.out_ << sent.err_);
    REQUIRE(sent.code_ == 1);
  }
  // Batch A went as a signal and its revise answer did not; someone else then answers the gate with the revise of another
  // batch. The run wakes and drains its whole inbox, so it consumes A as superseded, though A was never acted on.
  REQUIRE(space.batches(run).size() == 1);
  auto const other = std::string(64, 'b');
  REQUIRE(space
              .cli({"interaction", "answer", gate,
                    R"({"decision":"revise","batch":")" + other + R"(","by":"someone","interaction_id":")" + gate + R"("})",
                    "--key", "other"})
              .code_ == 0);
  auto const finished = space.settle(run);
  INFO(finished.out_);
  REQUIRE(string_at(finished.out_, "/status") == "completed");

  auto const rerun = space.cli({"annotate", "send", run});
  INFO(rerun.out_ << rerun.err_);
  CHECK(rerun.code_ == 1);
  CHECK(rerun.err_.contains("gate_answered"));
  CHECK_FALSE(rerun.out_.contains("drafts dropped"));
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 1\n"));
#endif
}

TEST_CASE(
    "a rerun whose revise answer is settled in the store but whose batch the run has not taken reports it pending and keeps "
    "the drafts",
    "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space    = bench{};
  auto const run      = space.start("revise");
  auto const question = space.questions().front();
  auto const gate     = question.id_;
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "2", "--kind", "remark", "--text", "Why this line?"}).code_ == 0);
  auto const drafts = read_file(space.drafts_file(run));
  REQUIRE(space.cli({"annotate", "send", run}).code_ == 0);
  REQUIRE(space.batches(run).size() == 1);
  // The send crashed after the revise answer and before the record was cleared; the run has not woken yet.
  auto const batch_id = space.batches(run).front().content_.batch_id_;
  auto       restored = drafts;
  restored.insert(restored.rfind('}'), space.sending_record(batch_id, run, question));
  write_file(space.drafts_file(run), restored);
  // The engine's question is answered and the store holds no outcome yet: nothing is known about the answer's text.
  auto const early = space.cli({"annotate", "send", run});
  INFO(early.out_ << early.err_);
  CHECK(early.code_ == 0);
  CHECK(early.out_.contains("unsettled"));
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 1\n"));

  // The run records the outcome, a revise by this send's attempt, and has not yet recorded the version that answers the batch.
  {
    namespace store = centurion::store;
    auto writer     = store::open_writer(space.store_file(), space.identity());
    REQUIRE(writer.has_value());
    auto const answer_id = engine::crypto::sha256_hex(std::format("local\nannotate-{}", batch_id));
    REQUIRE(store::put_gate_settlement(*writer, run, run, bench::key_of(question),
                                       store::gate_settlement{.answer_id_ = answer_id, .decision_ = "revise"})
                .has_value());
  }
  auto const rerun = space.cli({"annotate", "send", run});
  INFO(rerun.out_ << rerun.err_);
  CHECK(rerun.code_ == 0);
  CHECK(rerun.out_.contains("pending"));
  CHECK_FALSE(rerun.out_.contains("drafts dropped"));
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 1\n"));
  CHECK(read_file(space.drafts_file(run)).find("sending") != std::string::npos);
  CHECK(space.batches(run).size() == 1);

  // Once the run has taken the batch, the revise is known to have taken effect and the drafts go.
  auto const finished = space.settle(run);
  REQUIRE(bool_at(finished.out_, "/result/result/valid"));
  auto const done = space.cli({"annotate", "send", run});
  INFO(done.out_ << done.err_);
  CHECK(done.code_ == 0);
  CHECK(done.out_.contains("the run has taken the batch"));
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 0\n"));
#endif
}

TEST_CASE("a batch with non-ASCII and control characters has the id the workflow library recomputes", "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  // The quotes carry multi-byte text, an astral character, a tab, DEL, an escape, a quotation mark, a backslash, a slash, an
  // angle bracket and the line separator U+2028: each is escaped by the command as the library escapes it.
  auto const space = bench{"Caf\xC3\xA9 \xE2\x98\x83 \xF0\x9F\x98\x80 done\n\"quoted\" back\\slash </tag> \xE2\x80\xA8 tail\n"
                           "tab\there \x7f del \x1b[1m bold\n"};
  auto const run   = space.start("revise");
  REQUIRE(space
              .cli({"annotate", "add", run, "--lines", "1-3", "--kind", "replace", "--text",
                    "Pr\xC3\xA9"
                    "cis: \xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E \xF0\x9F\x98\x80 \"q\" back\\slash / <b>",
                    "--with", "Na\xC3\xAFve \xE2\x98\x83 \xF0\x9F\x98\x80 \"r\" back\\slash / </b>"})
              .code_ == 0);
  auto const sent = space.cli({"annotate", "send", run});
  INFO(sent.out_ << sent.err_);
  REQUIRE(sent.code_ == 0);
  auto const finished = space.settle(run);
  INFO(finished.out_);
  CHECK(bool_at(finished.out_, "/result/result/got"));
  CHECK(bool_at(finished.out_, "/result/result/valid"));
  CHECK(string_at(finished.out_, "/result/result/first_text").starts_with("Pr\xC3\xA9"));
  CHECK(string_at(finished.out_, "/result/result/first_replacement").starts_with("Na\xC3\xAFve"));
#endif
}

TEST_CASE("a draft on an older spec version is stale, and nothing is sent", "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = bench{};
  auto const run   = space.start("revise");
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "1", "--kind", "remark", "--text", "A remark."}).code_ == 0);
  // The run then records a newer version: the drafts are on the first, which the store holds as an older one.
  {
    namespace store = centurion::store;
    auto writer     = store::open_writer(space.store_file(), space.identity());
    REQUIRE(writer.has_value());
    auto const next = store::spec_version_record{
        .path_ = "NOTES.md", .blob_ = std::string(40, '2'), .bytes_ = 6, .line_count_ = 1, .text_ = "Newer\n"};
    REQUIRE(store::put_spec_version(*writer, run, run, 2, next, std::nullopt).has_value());
  }
  auto const sent = space.cli({"annotate", "send", run});
  CHECK(sent.code_ == 1);
  CHECK(sent.err_.contains("stale_version"));
  CHECK(space.batches(run).empty());
  CHECK(space.questions().size() == 1);
#endif
}

TEST_CASE("a draft on a version the store does not hold is no_version, and a store that is not the run's holds no gate and "
          "creates no file",
          "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = bench{};
  auto const run   = space.start("revise");
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "1", "--kind", "remark", "--text", "A remark."}).code_ == 0);
  auto       text = read_file(space.drafts_file(run));
  auto const at   = text.find(space.blob());
  REQUIRE(at != std::string::npos);
  text.replace(at, space.blob().size(), std::string(space.blob().size(), '1'));
  write_file(space.drafts_file(run), text);
  auto const sent = space.cli({"annotate", "send", run});
  CHECK(sent.code_ == 1);
  CHECK(sent.err_.contains("no_version"));
  CHECK(space.batches(run).empty());
  CHECK(space.questions().size() == 1);

  // A wrong store, which holds none of the run's records: the gate is recorded only in the run's store, so
  // the command finds no gate that takes comments, exits no_revise_gate and creates no file.
  auto const elsewhere = space.root() / "elsewhere" / "other-store.db";
  REQUIRE(::setenv("CENTURION_STORE", elsewhere.string().c_str(), 1) == 0);
  auto const wrong = space.cli({"annotate", "send", run});
  ::unsetenv("CENTURION_STORE");
  INFO(wrong.out_ << wrong.err_);
  CHECK(wrong.code_ == 1);
  CHECK(wrong.err_.contains("no_revise_gate"));
  CHECK_FALSE(std::filesystem::exists(elsewhere));
  CHECK_FALSE(std::filesystem::exists(elsewhere.parent_path()));
#endif
}

TEST_CASE("the commands read the store, so metadata capture of the run's effects changes nothing", "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = bench{};
  auto const run   = space.start("revise", {"--effects", R"({"capture":"metadata"})"});
  auto const shown = space.cli({"annotate", "show", run});
  INFO(shown.out_ << shown.err_);
  CHECK(shown.code_ == 0);
  CHECK(shown.out_.contains("3 lines"));
  auto const added = space.cli({"annotate", "add", run, "--lines", "1", "--kind", "remark", "--text", "x"});
  CHECK(added.code_ == 0);
  auto const sent = space.cli({"annotate", "send", run});
  INFO(sent.out_ << sent.err_);
  CHECK(sent.code_ == 0);
  auto const history = space.cli({"--json", "annotate", "history", run});
  CHECK(history.code_ == 0);
  CHECK(history.out_.contains("\"revision\":1"));
  CHECK(space.cli({"annotate", "show", "no-such-run"}).code_ == 1);
#endif
}

TEST_CASE("add refuses what a batch could not carry", "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = bench{};
  auto const run   = space.start("revise");
  auto const add   = [&](std::vector<std::string> words) {
    words.insert(words.begin(), {"annotate", "add", run});
    return space.cli(std::move(words));
  };
  CHECK(add({"--lines", "9", "--kind", "remark", "--text", "x"}).code_ == 2);
  CHECK(add({"--lines", "0", "--kind", "remark", "--text", "x"}).code_ == 2);
  CHECK(add({"--lines", "3-1", "--kind", "remark", "--text", "x"}).code_ == 2);
  CHECK(add({"--lines", "1", "--kind", "bogus", "--text", "x"}).code_ == 2);
  CHECK(add({"--lines", "1", "--kind", "remark"}).code_ == 2);
  CHECK(add({"--lines", "1", "--kind", "remark", "--text", "   "}).code_ == 2);
  CHECK(add({"--lines", "1", "--kind", "remark", "--text", "x", "--with", "y"}).code_ == 2);
  CHECK(add({"--lines", "1", "--kind", "replace", "--text", "x"}).code_ == 2);
  CHECK(add({"--lines", "1", "--kind", "remark", "--text", "bad \x1b[31m escape"}).code_ == 2);
  CHECK(add({"--lines", "1", "--kind", "remark", "--text", std::string(2049, 'a')}).code_ == 2);
  CHECK(add({"--lines", "1", "--kind", "remark", "--text", "bad \xC3\x28 utf8"}).code_ == 2);
  CHECK(add({"--lines", "1", "--kind", "remark", "--text", "x", "--requirement", "has space"}).code_ == 2);
  CHECK_FALSE(fs::exists(space.drafts_file(run)));
  CHECK(add({"--lines", "1", "--kind", "delete"}).code_ == 0);
#endif
}

TEST_CASE("terminal output escapes the hostile text of a spec and of drafts", "[annotate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = bench{"\x1b[31mred\x1b[0m and a bell \x07 here\n\x1b]0;title\x07second\n"};
  auto const run   = space.start("revise");
  auto const clean = [](std::string const& text) { return !text.contains('\x1b') && !text.contains('\x07'); };

  auto const shown = space.cli({"annotate", "show", run});
  INFO(shown.out_ << shown.err_);
  REQUIRE(shown.code_ == 0);
  CHECK(clean(shown.out_));
  CHECK(shown.out_.contains("red"));

  // The quote of a draft is the spec's text, escape bytes included: kept as they are, shown escaped.
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "1-2", "--kind", "remark", "--text", "Unsafe lines."}).code_ == 0);
  auto const listed = space.cli({"annotate", "list", run});
  INFO(listed.out_ << listed.err_);
  CHECK(clean(listed.out_));
  CHECK(clean(listed.err_));
  CHECK(listed.out_.contains("quote:"));

  // A refusal that echoes its input escapes it too.
  auto const refused = space.cli({"annotate", "drop", run, "c\x1b[2J"});
  CHECK(refused.code_ == 1);
  CHECK(clean(refused.err_));

  // The batch the library reads back has the same quote byte for byte.
  REQUIRE(space.cli({"annotate", "send", run}).code_ == 0);
  auto const finished = space.settle(run);
  CHECK(bool_at(finished.out_, "/result/result/valid"));
#endif
}

TEST_CASE("through a daemon the commands read the store and send the batch through centurion.spec.send", "[annotate][daemon]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto       space = bench{"Line one of the spec.\nLine two of the spec.\nLine three.\n", true};
  auto const db    = space.options().database_.path_;
  auto       lock  = engine::transport::daemon_lock::acquire(db);
  REQUIRE(lock.has_value());
  auto host = engine::runtime::runtime::open(space.options());
  REQUIRE(host.has_value());
  REQUIRE(host->recover().has_value());
  // Served as centuriond serves it: the direct answer withheld, Centurion's write operations offered.
  auto serving = engine::transport::server::start(*host, *lock, centurion::daemon::serve_options(db));
  REQUIRE(serving.has_value());
  REQUIRE(host->start().has_value());
  REQUIRE(engine::transport::served_by(db).has_value());
  space.as_client_ = true;

  auto const started = space.cli({"--json", "run", "start", "annotate-spec", "--input", R"({"mode":"revise"})", "--key", "d-1"});
  INFO(started.out_ << started.err_);
  REQUIRE(started.code_ == 0);
  auto const run = string_at(started.out_, "/id");
  for (auto tries = 0; tries < 300 && space.questions().empty(); ++tries) {
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
  }
  REQUIRE(space.questions().size() == 1);

  auto const shown = space.cli({"annotate", "show", run});
  INFO(shown.out_ << shown.err_);
  REQUIRE(shown.code_ == 0);
  CHECK(shown.out_.contains("3 lines"));
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "2", "--kind", "remark", "--text", "Through the daemon."}).code_ == 0);
  auto const sent = space.cli({"annotate", "send", run});
  INFO(sent.out_ << sent.err_);
  REQUIRE(sent.code_ == 0);
  CHECK(sent.out_.contains("answered"));
  for (auto tries = 0; tries < 300; ++tries) {
    auto const read = host->workflows().run(run);
    if (read && *read && (**read).status_ == engine::store::run_status::completed) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
  }
  auto const done = space.cli({"--json", "run", "show", run});
  CHECK(string_at(done.out_, "/status") == "completed");
  CHECK(bool_at(done.out_, "/result/result/valid"));
  static_cast<void>(host->stop());
#endif
}

TEST_CASE("a run marked ready still waits for begin, refuses a batch on that version, and drains the verdict after the gate",
          "[annotate][ready]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space    = bench{};
  auto const run      = space.start("ready");
  auto const question = space.questions().front();

  auto const marked = space.cli({"--json", "spec", "ready", run, "--key", "r-1"});
  INFO(marked.out_ << marked.err_);
  REQUIRE(marked.code_ == 0);
  CHECK(string_at(marked.out_, "/outcome") == "ready");
  // The run waits at an interaction, so the signal waits in its inbox.
  CHECK(string_at(marked.out_, "/signal_outcome") == "queued");
  CHECK(string_at(marked.out_, "/blob") == space.blob());
  CHECK(string_at(marked.out_, "/actor/name") == "owner");
  auto const verdict = string_at(marked.out_, "/verdict_id");

  // Ready is not an answer: the gate is still pending, waiting for begin.
  auto const waiting = space.questions();
  REQUIRE(waiting.size() == 1);
  CHECK(waiting.front().id_ == question.id_);

  // The version takes no more comments: the send is refused before anything is written, and the drafts stay.
  REQUIRE(space.cli({"annotate", "add", run, "--lines", "2", "--kind", "remark", "--text", "Too late?"}).code_ == 0);
  auto const refused = space.cli({"annotate", "send", run});
  INFO(refused.out_ << refused.err_);
  CHECK(refused.code_ == 1);
  CHECK(refused.err_.contains("version_ready"));
  CHECK(space.batches(run).empty());
  CHECK(space.cli({"annotate", "list", run}).out_.starts_with("drafts: 1\n"));
  CHECK(space.questions().size() == 1);

  // A repeat of the same request replays.
  auto const again = space.cli({"--json", "spec", "ready", run, "--key", "r-1"});
  INFO(again.out_ << again.err_);
  REQUIRE(again.code_ == 0);
  CHECK(bool_at(again.out_, "/replayed"));

  // The person who may begin approves; the run drains one verdict on its version.
  REQUIRE(space.cli({"gate", "approve", question.id_, "--key", "g-1"}).code_ == 0);
  auto const finished = space.settle(run);
  INFO(finished.out_);
  REQUIRE(string_at(finished.out_, "/status") == "completed");
  CHECK(string_at(finished.out_, "/result/result/decision") == "approve");
  CHECK(string_at(finished.out_, "/result/result/verdicts/0/verdict_id") == verdict);
  CHECK(string_at(finished.out_, "/result/result/verdicts/0/blob") == space.blob());
#endif
}
