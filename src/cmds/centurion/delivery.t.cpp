// The delivery chain end to end (ADR-0091 section 5), offline: the conductor bundle and the five stage bundles from
// plugins/centurion/delivery, installed with their placeholders filled in, started through `centurion delivery start` against
// the fake claude, with the gates answered through `centurion gate` and the run continued in-process after each, as a person and
// `centurion serve` would. The conductor's pure helpers in `centurion.delivery` run through a table-of-cases bundle.
#include <catch2/catch_test_macros.hpp>

#include <sys/stat.h>
#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.host;
import centurion.host.agent_run;
import centurion.process.install;
import centurion.store;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace json   = centurion::engine::json;

auto quote(std::string_view text) -> std::string {
  auto result = std::string{"\""};
  for (auto const c : text) {
    if (c == '"' || c == '\\') {
      result += '\\';
      result += c;
    } else if (c == '\n') {
      result += "\\n";
    } else {
      result += c;
    }
  }
  return result + '"';
}

auto write(fs::path const& path, std::string_view text) -> void {
  fs::create_directories(path.parent_path());
  auto file = std::ofstream{path, std::ios::binary | std::ios::trunc};
  file << text;
  REQUIRE(file.good());
}

auto read(fs::path const& path) -> std::string {
  auto file = std::ifstream{path, std::ios::binary};
  return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

auto shell(std::string const& command) -> int {
  return std::system(command.c_str());
}

auto capture(std::string const& command, fs::path const& scratch) -> std::string {
  auto const file = scratch / "capture.txt";
  REQUIRE(shell("(" + command + ") > '" + file.string() + "' 2>&1") == 0);
  auto text = read(file);
  while (!text.empty() && text.back() == '\n') {
    text.pop_back();
  }
  return text;
}

auto find_git() -> std::string {
  auto const* path = std::getenv("PATH");
  REQUIRE(path != nullptr);
  auto stream = std::istringstream{path};
  auto part   = std::string{};
  while (std::getline(stream, part, ':')) {
    auto const candidate = fs::path{part} / "git";
    if (!part.empty() && fs::exists(candidate)) {
      return candidate.string();
    }
  }
  FAIL("no git on PATH");
  return {};
}

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

auto parse(std::string const& text) -> json::document {
  INFO(text);
  auto parsed = json::document::parse(text);
  REQUIRE(parsed.has_value());
  return std::move(*parsed);
}

auto string_at(json::document const& document, std::string_view pointer) -> std::string {
  CAPTURE(pointer);
  auto found = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<std::string>(); });
  REQUIRE(found.has_value());
  return *found;
}

auto int_at(json::document const& document, std::string_view pointer) -> std::int64_t {
  CAPTURE(pointer);
  auto found = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<std::int64_t>(); });
  REQUIRE(found.has_value());
  return *found;
}

auto number_at(json::document const& document, std::string_view pointer) -> double {
  CAPTURE(pointer);
  auto found = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<double>(); });
  REQUIRE(found.has_value());
  return *found;
}

auto has(json::document const& document, std::string_view pointer) -> bool {
  return document.root().at_pointer(pointer).has_value();
}

/// The run's log lines in the engine's record of it, as one text: the lines of a finished run's result, or of a failed run's
/// error.
auto log_lines(json::document const& document) -> std::string {
  auto text = std::string{};
  for (auto const* base : {"/result/logs", "/error/logs"}) {
    for (auto index = 0; has(document, std::format("{}/{}", base, index)); ++index) {
      text += string_at(document, std::format("{}/{}", base, index)) + '\n';
    }
  }
  return text;
}

auto count_of(std::string const& haystack, std::string_view needle) -> std::size_t {
  auto count = std::size_t{};
  for (auto at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + needle.size())) {
    ++count;
  }
  return count;
}

auto replace_all(std::string text, std::string_view from, std::string_view to) -> std::string {
  for (auto at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
    text.replace(at, from.size(), to);
  }
  return text;
}

auto copy_bundle(fs::path const& from, fs::path const& to, std::string const& repository, std::string const& git) -> void {
  for (auto const* file : {"bundle.json", "main.lua"}) {
    auto text = read(from / file);
    if (std::string_view{file} == "bundle.json") {
      text = replace_all(std::move(text), "/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH", repository);
      text = replace_all(std::move(text), "/REPLACE/WITH/ABSOLUTE/PATH/TO/git", git);
      text = replace_all(std::move(text), "/REPLACE/WITH/ABSOLUTE/PATH/TO/CHECK_PROGRAM", "/bin/sh");
    }
    write(to / file, text);
  }
}

struct gate_row {
  std::string gate_;
  std::string summary_;
};

/// How a bench differs from the binary's composition, for the tests of what the conductor does when its store is not there.
struct bench_options {
  bool store_grant_     = true; ///< `false` installs the conductor without its `store.put` and `store.read` grants.
  bool plan_grant_      = true; ///< `false` lets `store.put` write gates and their outcomes but not the plan.
  bool store_reachable_ = true; ///< `false` points the store at a directory that does not exist, so it cannot be opened.
};

/// A repository, the fake claude and the composition the binary builds (a main one that serves runs, and a client's), with the
/// conductor, the five stage bundles and the test bundle for the module's cases installed.
class chain_bench {
  bench_options                                _bench;
  fs::path                                     _root;
  std::string                                  _git;
  engine::async::thread_executor               _executor;
  engine::async::thread_executor               _client_executor;
  std::shared_ptr<engine::extension::registry> _registry;
  std::shared_ptr<engine::extension::registry> _client_registry;
  engine::runtime::runtime_options             _options;
  engine::runtime::runtime_options             _client_options;

  [[nodiscard]] auto compose(engine::async::executor& executor, std::shared_ptr<engine::extension::registry>& registry) const
      -> engine::runtime::runtime_options {
    auto made = centurion::host::make_extensions(executor);
    REQUIRE(made.has_value());
    registry = std::move(*made);
    REQUIRE(centurion::host::add_agent_activity(*registry).has_value());
    REQUIRE(centurion::host::add_workspace_activity(*registry).has_value());
    REQUIRE(centurion::host::add_store_activity(*registry).has_value());
    REQUIRE(centurion::host::add_store_read_activity(*registry).has_value());
    auto const agent = settings();
    auto       out   = _bench.store_reachable_
                           ? centurion::host::runtime_options(_root / "centurion.db", registry, agent)
                           : centurion::host::runtime_options(
                                 _root / "centurion.db", registry, agent,
                                 {.file_ = _root / "no-such-directory" / "store.db", .identity_ = {}, .probe_ = nullptr});
    auto       installed =
        centurion::process::install(*registry, out, {.worktree_for_root_run_ = centurion::host::worktree_resolver(agent)});
    REQUIRE(installed.has_value());
    return out;
  }

public:
  chain_bench(bench_options bench = {}) : _bench(bench), _git(find_git()) {
    auto pattern = (fs::temp_directory_path() / "centurion-chain-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    fs::create_directories(repository());
    write(repository() / "NOTES.md", "The colour of the sky in this repo is teal.\n");
    REQUIRE(shell("git init -q -b main '" + repository().string() + "' && git -C '" + repository().string() +
                  "' add -A && git -C '" + repository().string() +
                  "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init") == 0);
    _options        = compose(_executor, _registry);
    _client_options = compose(_client_executor, _client_registry);
    install_bundles();
  }
  chain_bench(chain_bench const&)                    = delete;
  auto operator=(chain_bench const&) -> chain_bench& = delete;
  ~chain_bench() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto root() const -> fs::path {
    return _root;
  }
  [[nodiscard]] auto repository() const -> fs::path {
    return _root / "repo";
  }
  /// Centurion's store, which `runtime_options` puts beside the engine's database.
  [[nodiscard]] auto store_file() const -> fs::path {
    return _root / "centurion-store.db";
  }

  /// Plan revision @p revision of @p run as Centurion's store holds it (the latest when empty); empty when there is none.
  [[nodiscard]] auto stored_plan(std::string const& run, std::optional<std::int64_t> revision = std::nullopt) const
      -> std::optional<centurion::store::stored_plan> {
    auto reader = centurion::store::open_reader(store_file(), centurion::store::identity_of(_root / "centurion.db"));
    REQUIRE(reader.has_value());
    if (!*reader) {
      return std::nullopt;
    }
    auto plan = centurion::store::get_plan((*reader)->connection_, run, revision);
    REQUIRE(plan.has_value());
    return std::move(*plan);
  }
  /// The pull requests, reviews and decisions Centurion's store holds under @p run (ADR-0096); empty lists when there is no
  /// store.
  [[nodiscard]] auto stored_requests(std::string const& run) const -> std::vector<centurion::store::stored_delivery_request> {
    auto reader = centurion::store::open_reader(store_file(), centurion::store::identity_of(_root / "centurion.db"));
    REQUIRE(reader.has_value());
    if (!*reader) {
      return {};
    }
    auto found = centurion::store::list_delivery_requests((*reader)->connection_, run, std::nullopt);
    REQUIRE(found.has_value());
    return std::move(*found);
  }
  [[nodiscard]] auto stored_pull_requests(std::string const& run) const -> std::vector<centurion::store::stored_pull_request> {
    auto reader = centurion::store::open_reader(store_file(), centurion::store::identity_of(_root / "centurion.db"));
    REQUIRE(reader.has_value());
    if (!*reader) {
      return {};
    }
    auto found = centurion::store::list_pull_requests((*reader)->connection_, run, std::nullopt);
    REQUIRE(found.has_value());
    return std::move(*found);
  }
  [[nodiscard]] auto stored_reviews(std::string const& run) const -> std::vector<centurion::store::stored_review> {
    auto reader = centurion::store::open_reader(store_file(), centurion::store::identity_of(_root / "centurion.db"));
    REQUIRE(reader.has_value());
    if (!*reader) {
      return {};
    }
    auto found = centurion::store::list_reviews((*reader)->connection_, run, std::nullopt, std::nullopt);
    REQUIRE(found.has_value());
    return std::move(*found);
  }
  [[nodiscard]] auto stored_decisions(std::string const& run) const -> std::vector<centurion::store::stored_decision> {
    auto reader = centurion::store::open_reader(store_file(), centurion::store::identity_of(_root / "centurion.db"));
    REQUIRE(reader.has_value());
    if (!*reader) {
      return {};
    }
    auto found = centurion::store::list_decisions((*reader)->connection_, run, std::nullopt, std::nullopt);
    REQUIRE(found.has_value());
    return std::move(*found);
  }
  /// Writes a review of @p round under @p run as the run itself, so the conductor's own write of that round conflicts with it.
  void plant_review(std::string const& run, std::int64_t round) const {
    auto opened = centurion::store::open_writer(store_file(), centurion::store::identity_of(_root / "centurion.db"));
    REQUIRE(opened.has_value());
    auto planted = centurion::store::review{.actor_         = "someone-else@1",
                                            .summary_       = "A review the conductor did not write.",
                                            .lenses_        = {},
                                            .truncated_     = false,
                                            .files_changed_ = std::nullopt,
                                            .findings_      = {}};
    REQUIRE(centurion::store::put_review(*opened, run, run, round, planted).has_value());
  }
  [[nodiscard]] auto log() const -> fs::path {
    return _root / "fake.log";
  }
  [[nodiscard]] auto options() const -> engine::runtime::runtime_options const& {
    return _options;
  }
  [[nodiscard]] auto settings() const -> centurion::host::agent_run::options {
    auto out            = centurion::host::agent_run::options{};
    out.claude_         = CENTURION_FAKE_CLAUDE;
    out.worktrees_root_ = _root / "state/worktrees";
    out.evidence_root_  = _root / "state/evidence";
    out.environment_    = {{"FAKE_CLAUDE_LOG", log().string()}, {"FAKE_CLAUDE_STATE", (_root / "fake-state").string()}};
    return out;
  }

  /// The occurrences of @p needle in the fake's log: its launches and what each was asked.
  [[nodiscard]] auto logged(std::string_view needle) const -> std::size_t {
    return count_of(read(log()), needle);
  }

  /// A git command in the shared repository, printed.
  [[nodiscard]] auto git(std::string const& words) const -> std::string {
    return capture("git -C '" + repository().string() + "' " + words, _root);
  }

  [[nodiscard]] auto cli(std::vector<std::string> words, bool as_client = false) const -> outcome {
    words.insert(words.begin(), {"centurion", "--database", (_root / "centurion.db").string()});
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    auto application = app::make_application(as_client ? _client_options : _options);
    REQUIRE(application.has_value());
    auto out  = std::ostringstream{};
    auto err  = std::ostringstream{};
    auto code = application->run(pointers, out, err);
    return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
  }

  /// Starts the conductor with `delivery start` and returns where it first stopped (the spec gate).
  [[nodiscard]] auto start(std::string const& input, std::string const& key = "chain-1") const -> json::document {
    auto const ran = cli({"--json", "delivery", "start", "centurion-delivery-conductor", "--input", input, "--wait", "--timeout",
                          "120", "--local", "--key", key});
    INFO(ran.out_ << ran.err_);
    auto document = parse(ran.out_);
    last_run_     = string_at(document, "/id");
    return document;
  }

  /// Evaluates the run in-process until it waits again or ends, as `centurion serve` would, and shows it.
  [[nodiscard]] auto advance(std::string const& run) const -> json::document {
    {
      auto host = engine::runtime::runtime::open(_options);
      REQUIRE(host.has_value());
      REQUIRE(host->recover().has_value());
      auto const waited = host->run_until_settled(run, std::chrono::seconds{180});
      REQUIRE(waited.has_value());
    }
    auto const shown = cli({"--json", "run", "show", run});
    INFO(shown.out_ << shown.err_);
    REQUIRE(shown.code_ == 0);
    return parse(shown.out_);
  }

  /// The gates a person can answer now.
  [[nodiscard]] auto pending(std::string const& run, bool as_client = false) const -> std::vector<gate_row> {
    auto const listed = cli({"--json", "gate", "list", run}, as_client);
    INFO(listed.out_ << listed.err_);
    REQUIRE(listed.code_ == 0);
    auto const rows = parse(listed.out_);
    auto       out  = std::vector<gate_row>{};
    for (auto index = 0; has(rows, std::format("/gates/{}/name", index)); ++index) {
      if (string_at(rows, std::format("/gates/{}/status", index)) == "pending") {
        out.push_back(
            {string_at(rows, std::format("/gates/{}/name", index)), string_at(rows, std::format("/gates/{}/summary", index))});
      }
    }
    return out;
  }

  /// Removes the `.git` file of every linked worktree of the shared repository: what a run's agents left there can no longer be
  /// read by git, as when the disk fails or a person deletes it.
  void break_worktrees() const {
    auto const listed = git("worktree list --porcelain");
    auto       lines  = std::istringstream{listed};
    auto       line   = std::string{};
    auto       first  = true;
    while (std::getline(lines, line)) {
      if (!line.starts_with("worktree ")) {
        continue;
      }
      if (first) {
        first = false;
        continue;
      }
      auto error = std::error_code{};
      fs::remove(fs::path{line.substr(9)} / ".git", error);
      REQUIRE_FALSE(error);
    }
    REQUIRE_FALSE(first);
  }

  /// The one pending gate, which must be named @p name.
  [[nodiscard]] auto only_gate(std::string const& run, std::string_view name) const -> gate_row {
    auto const gates = pending(run);
    REQUIRE(gates.size() == 1);
    REQUIRE(gates.front().gate_ == name);
    return gates.front();
  }

  /// Answers the run's one pending gate and continues the run to its next stop.
  [[nodiscard]] auto answer(std::string const& run, std::string_view name, bool approve, std::string const& reason = "") const
      -> json::document {
    static_cast<void>(only_gate(run, name));
    auto const key = std::format("answer-{}", ++_answers);
    auto const out =
        approve ? cli({"gate", "approve", run, "--gate", std::string{name}, "--note", "approved in the test", "--key", key})
                : cli({"gate", "reject", run, "--gate", std::string{name}, "--reason", reason, "--key", key});
    INFO(out.out_ << out.err_);
    REQUIRE(out.code_ == 0);
    return advance(run);
  }

  /// The reason recorded in Centurion's store for the answer to gate @p name, as `gate list --json` prints it.
  [[nodiscard]] auto gate_reason(std::string const& run, std::string_view name) const -> std::string {
    auto const listed = cli({"--json", "gate", "list", run});
    INFO(listed.out_ << listed.err_);
    REQUIRE(listed.code_ == 0);
    auto const rows = parse(listed.out_);
    for (auto index = 0; has(rows, std::format("/gates/{}/name", index)); ++index) {
      if (string_at(rows, std::format("/gates/{}/name", index)) == name) {
        return string_at(rows, std::format("/gates/{}/settlement/reason", index));
      }
    }
    FAIL("no gate " << name);
    return {};
  }

  /// The recorded capability calls of the last run and of every run under it, as `run effects --json` prints them.
  [[nodiscard]] auto effects() const -> std::string {
    return per_run("effects");
  }

  /// The event histories of the last run and of every run under it, as `run history --json` prints them: the keys, the child
  /// group names and the log lines the engine stored.
  [[nodiscard]] auto histories() const -> std::string {
    return per_run("history");
  }

  /// What the engine records of the run, as `run show --json` prints it: its status, its result or its failure, and the log
  /// lines in them. A reader that reads the record of an application's data reads it here, so the data must not be here.
  [[nodiscard]] auto engine_record(std::string const& run) const -> std::string {
    auto const shown = cli({"--json", "run", "show", run});
    INFO(shown.out_ << shown.err_);
    REQUIRE(shown.code_ == 0);
    return shown.out_;
  }

  [[nodiscard]] auto per_run(std::string const& command) const -> std::string {
    auto const listed = cli({"--json", "run", "list", "--all"});
    REQUIRE(listed.code_ == 0);
    auto const rows = parse(listed.out_);
    auto       text = std::string{};
    for (auto index = 0;; ++index) {
      auto const root = rows.root().at_pointer(std::format("/{}/root_run_id", index)).and_then([](json::value v) {
        return v.get<std::string>();
      });
      if (!root.has_value()) {
        break;
      }
      if (*root != last_run_) {
        continue;
      }
      auto const shown = cli({"--json", "run", command, string_at(rows, std::format("/{}/id", index))});
      INFO(shown.out_ << shown.err_);
      REQUIRE(shown.code_ == 0);
      text += shown.out_;
    }
    return text;
  }

  /// A table of cases for one function of the module: `{a, b}` each, called as fn(a, b).
  [[nodiscard]] auto module(std::string const& fn, std::string const& cases) const -> json::document {
    auto const ran =
        cli({"--json", "run", "start", "delivery-module", "--input", std::format(R"({{"fn":{},"cases":{}}})", quote(fn), cases),
             "--wait", "--timeout", "60", "--local", "--key", "module-" + fn});
    INFO(ran.out_ << ran.err_);
    REQUIRE(ran.code_ == 0);
    auto document = parse(ran.out_);
    REQUIRE(string_at(document, "/status") == "completed");
    return document;
  }

  /// Installs one of the authoring plugin's examples with its placeholders filled in, as its reader would.
  void install_example(std::string const& name) const {
    auto const directory = _root / "examples";
    copy_bundle(fs::path{CENTURION_EXAMPLES} / name, directory / name, repository().string(), _git);
    auto const installed = cli({"bundle", "install", directory.string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);
  }

  mutable std::string last_run_;

private:
  mutable int _answers = 0;

  void install_bundles() const {
    auto const bundles  = _root / "bundles";
    auto const delivery = fs::path{CENTURION_DELIVERY_BUNDLES};
    for (auto const* stage : {"conductor", "spec", "plan", "build", "review", "decide"}) {
      copy_bundle(delivery / stage, bundles / (std::string{"delivery-"} + stage), repository().string(), _git);
    }
    if (!_bench.store_grant_) {
      auto const file = bundles / "delivery-conductor" / "bundle.json";
      auto       text = read(file);
      auto const from = text.find(R"({
      "capability": "store.put",)");
      REQUIRE(from != std::string::npos);
      auto const to = text.find(R"({
      "capability": "workspace.changes",)");
      REQUIRE(to != std::string::npos);
      write(file, text.erase(from, to - from));
    }
    if (!_bench.plan_grant_) {
      auto const     file = bundles / "delivery-conductor" / "bundle.json";
      auto           text = read(file);
      constexpr auto all  = std::string_view{
          R"("records": ["plan", "gate", "gate_settlement", "delivery_request", "pull_request", "review", "decision"])"};
      auto const from = text.find(all);
      REQUIRE(from != std::string::npos);
      text.replace(from, all.size(),
                   R"("records": ["gate", "gate_settlement", "delivery_request", "pull_request", "review", "decision"])");
      write(file, text);
    }
    copy_bundle(fs::path{CENTURION_TEST_BUNDLES} / "delivery-module", bundles / "delivery-module", repository().string(), _git);
    copy_bundle(CENTURION_AGENT_CALL, bundles / "agent-call", repository().string(), _git);
    auto const installed = cli({"bundle", "install", bundles.string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);
  }
};

constexpr auto shape = std::string_view{R"({"name":"lightweight","instructions":"One short document.","template":"# Spec\n"})"};
constexpr auto both_files =
    std::string_view{R"([{"name":"files-exist","argv":["sh","-c","test -f one.txt && test -f two.txt"]}])"};

/// The conductor's input: the task carries the fake claude's scenario, @p extra is more members (with a leading comma).
auto conductor_input(std::string_view scenario, std::string_view extra = "", std::string_view acceptance = both_files,
                     std::size_t padding = 0) -> std::string {
  auto prompt = std::format("Add two files. @fake:{}", scenario);
  while (padding > 0) {
    // Words with no brackets, so the fake claude's markers are found only where the stages put them.
    auto const word = std::string_view{" lorem"}.substr(0, padding);
    prompt += word;
    padding -= word.size();
  }
  return std::format(R"({{"prompt":{},"shape":{},"spec_path":"docs/spec.md","branch":"feat/chain","acceptance_checks":{},)"
                     R"("check_programs":["sh"],"budget_usd":20,"max_call_usd":0.5{}}})",
                     quote(prompt), shape, acceptance, extra);
}

/// Every word that would be a fetch, a push or a remote, and every git call that does not carry the fixed prefix.
void check_no_network_git(std::string const& effects) {
  for (auto const* word : {"fetch", "push", "pull", "remote", "clone", "--signoff", "--amend", "--force", "reset"}) {
    CAPTURE(word);
    CHECK(count_of(effects, "\"" + std::string{word} + "\"") == 0);
  }
  CHECK(count_of(effects, R"("-s")") == 0);
  auto const git_calls = count_of(effects, R"("argv":["git")");
  CHECK(git_calls > 0);
  CHECK(count_of(effects, R"("argv":["git","-c","core.hooksPath=/dev/null")") == git_calls);
}

auto status_of(json::document const& document) -> std::string {
  auto status = string_at(document, "/status");
  if (status == "failed") {
    auto const code = document.root().at_pointer("/error/code").and_then([](json::value v) { return v.get<std::string>(); });
    auto const message =
        document.root().at_pointer("/error/message").and_then([](json::value v) { return v.get<std::string>(); });
    UNSCOPED_INFO("the run failed: " << code.value_or("?") << ": " << message.value_or("?"));
  }
  return status;
}

/// The path the fake claude's `wide-escalate` scenario writes for file @p index: 100 bytes.
auto wide_path(int index) -> std::string {
  auto const base = std::format("gen/wide-{:03}-", index);
  return base + std::string(100 - base.size() - 4, 'x') + ".txt";
}

} // namespace

TEST_CASE("the chain reaches the pr gate through the spec and plan gates, with one commit per step and no push",
          "[delivery][chain][happy]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space   = chain_bench{};
  auto const started = space.start(conductor_input("happy"));
  REQUIRE(status_of(started) == "waiting_user");
  auto const run = string_at(started, "/id");

  // The first thing the run did was to record what it was asked to do, with its limits; `centurion request show` reads it from
  // the store alone (ADR-0096 section 4).
  auto const asked = space.stored_requests(run);
  REQUIRE(asked.size() == 1);
  CHECK(asked[0].writer_run_id_ == run);
  CHECK(asked[0].content_.prompt_ == "Add two files. @fake:happy");
  CHECK(asked[0].content_.spec_path_ == "docs/spec.md");
  CHECK(asked[0].content_.branch_ == "feat/chain");
  CHECK(asked[0].content_.shape_name_ == "lightweight");
  CHECK(asked[0].content_.max_rounds_ == 2);
  CHECK(asked[0].content_.fix_rounds_ == 1);
  CHECK(asked[0].content_.attempt_budget_ == 4096);
  CHECK(asked[0].content_.budget_micro_usd_ == 20'000'000);
  CHECK(asked[0].content_.max_call_micro_usd_ == 500'000);
  CHECK(asked[0].content_.lenses_ == std::vector<std::string>{"correctness", "coverage", "risk"});
  CHECK_FALSE(asked[0].content_.block_on_major_);
  auto const shown_request = space.cli({"--json", "request", "show", run});
  INFO(shown_request.err_);
  REQUIRE(shown_request.code_ == 0);
  CHECK(shown_request.out_.contains(R"("prompt":"Add two files. @fake:happy")"));
  CHECK(shown_request.out_.contains(R"("budget_micro_usd":20000000)"));

  // The spec gate shows the file; a rejected or an approved answer is the person's. Approve commits the specification.
  auto const spec_gate = space.only_gate(run, "spec");
  CHECK(spec_gate.summary_.contains("docs/spec.md"));
  CHECK(spec_gate.summary_.contains("The specification covers two files."));
  CHECK(space.git("rev-list --count --all") == "1");
  auto const planned = space.answer(run, "spec", true);
  REQUIRE(status_of(planned) == "waiting_user");
  CHECK(space.git("log --format=%s feat/chain") == "docs: add the specification\ninit");

  // The plan gate shows the plan digest.
  auto const plan_gate = space.only_gate(run, "plan");
  CHECK(plan_gate.summary_.contains("Add two files."));
  CHECK(plan_gate.summary_.contains("[one] Add the first file"));
  // The plan is recorded in Centurion's store under this run before the gate is asked, and the gate says where and how to read
  // it.
  CHECK(plan_gate.summary_.contains(
      std::format("Recorded as plan revision 1 of run {}: centurion plan show {} --revision 1", run, run)));
  auto const recorded = space.stored_plan(run, 1);
  REQUIRE(recorded.has_value());
  CHECK(recorded->run_id_ == run);
  CHECK(recorded->writer_run_id_ == run);
  CHECK(recorded->content_.summary_ == "Add two files.");
  REQUIRE(recorded->content_.steps_.size() == 2);
  CHECK(recorded->content_.steps_[0].id_ == "one");
  CHECK(recorded->content_.steps_[0].title_ == "Add the first file");
  CHECK(recorded->content_.steps_[1].id_ == "two");
  CHECK_FALSE(space.stored_plan(run, 2).has_value());
  // `centurion plan show` reads the store alone, as the gate says.
  auto const shown = space.cli({"plan", "show", run});
  INFO(shown.out_ << shown.err_);
  CHECK(shown.code_ == 0);
  CHECK(shown.out_.contains("1. one  Add the first file"));
  auto const built = space.answer(run, "plan", true);
  REQUIRE(status_of(built) == "waiting_user");

  // The build ran, the person's acceptance check passed, the review was clean: the pr gate presents the branch.
  auto const pr_gate = space.only_gate(run, "pr");
  CHECK(pr_gate.summary_.contains("Verdict: done"));
  CHECK(pr_gate.summary_.contains("Branch feat/chain"));
  CHECK(pr_gate.summary_.contains("files-exist: passed"));
  // The pull request text is recorded in the store before the gate, which names the command that reads it (ADR-0096).
  CHECK(pr_gate.summary_.contains(std::format("Recorded as the pull request of run {}: centurion pr show {}", run, run)));
  auto const requests = space.stored_pull_requests(run);
  REQUIRE(requests.size() == 1);
  CHECK(requests[0].writer_run_id_ == run);
  CHECK(requests[0].content_.verdict_ == "done");
  CHECK(requests[0].content_.title_ == "Add two files. @fake:happy");
  CHECK(requests[0].content_.branch_ == "feat/chain");
  CHECK(requests[0].content_.body_.contains("- files-exist: passed"));
  CHECK(requests[0].content_.head_ == std::optional<std::string>{space.git("rev-parse refs/heads/feat/chain")});
  // One review and one decision for the one round: the verdict of three lenses, and every acceptance check and step outcome.
  auto const reviews = space.stored_reviews(run);
  REQUIRE(reviews.size() == 1);
  CHECK(reviews[0].round_ == 1);
  CHECK(reviews[0].writer_run_id_ == run);
  CHECK(reviews[0].content_.actor_ == "centurion-delivery-review@1");
  CHECK(reviews[0].content_.lenses_ == std::vector<std::string>{"correctness", "coverage", "risk"});
  CHECK(reviews[0].content_.files_changed_.has_value());
  auto const decisions = space.stored_decisions(run);
  REQUIRE(decisions.size() == 1);
  CHECK(decisions[0].round_ == 1);
  CHECK(decisions[0].content_.action_ == "done");
  CHECK(decisions[0].content_.blocking_ == 0);
  REQUIRE(decisions[0].content_.acceptance_.size() == 1);
  CHECK(decisions[0].content_.acceptance_[0].name_ == "files-exist");
  CHECK(decisions[0].content_.acceptance_[0].passed_);
  REQUIRE(decisions[0].content_.steps_.size() == 2);
  CHECK(decisions[0].content_.steps_[0].id_ == "one");
  CHECK(decisions[0].content_.steps_[0].passed_);
  CHECK(decisions[0].content_.steps_[0].commit_.has_value());
  CHECK(decisions[0].content_.steps_[1].id_ == "two");
  CHECK_FALSE(decisions[0].content_.rework_.has_value());
  // The readers read the store alone, as the gate says.
  auto const shown_pr = space.cli({"--json", "pr", "show", run});
  REQUIRE(shown_pr.code_ == 0);
  CHECK(shown_pr.out_.contains(R"("title":"Add two files. @fake:happy")"));
  auto const shown_review = space.cli({"--json", "review", "show", run});
  REQUIRE(shown_review.code_ == 0);
  CHECK(shown_review.out_.contains(R"("action":"done")"));
  CHECK(shown_review.out_.contains(R"("lenses":["correctness","coverage","risk"])"));
  CHECK(space.git("log --format=%s feat/chain") ==
        "feat: add the second file\nfeat: add the first file\ndocs: add the specification\ninit");
  CHECK(space.git("rev-list --count main") == "1");

  auto const finished = space.answer(run, "pr", true);
  INFO(finished.root().at_pointer("/result").has_value());
  REQUIRE(status_of(finished) == "completed");
  CHECK(string_at(finished, "/result/actor") == "centurion-delivery-conductor@1");
  CHECK(string_at(finished, "/result/verdict") == "done");
  CHECK(string_at(finished, "/result/branch") == "feat/chain");
  CHECK(string_at(finished, "/result/head") == space.git("rev-parse refs/heads/feat/chain"));
  CHECK(string_at(finished, "/result/pr_title") == "Add two files. @fake:happy");
  CHECK(string_at(finished, "/result/pr_body").contains("- files-exist: passed"));
  CHECK(string_at(finished, "/result/pr_body").contains("- r1/two: passed, commit "));
  CHECK_FALSE(string_at(finished, "/result/pr_body").contains("Escalated"));
  CHECK(int_at(finished, "/result/rounds") == 1);
  CHECK(int_at(finished, "/result/plan_revisions") == 1);
  CHECK(number_at(finished, "/result/spend_usd") > 0.03);
  CHECK(string_at(finished, "/result/files/0").size() > 0);

  // One spec call, one plan call, per step an edit and a step review, and three lenses.
  CHECK(space.logged("[stage:spec]") == 1);
  CHECK(space.logged("[stage:plan]") == 1);
  CHECK(space.logged("[stage:build]") == 2);
  CHECK(space.logged("[stage:build-review]") == 2);
  CHECK(space.logged("[stage:review]") == 3);
  CHECK(space.logged("[stage:build-fix]") == 0);
  // The worktree and its branch are the run's; the commits carry the step trailers and no sign-off.
  auto const message = space.git("log -1 --format=%B refs/heads/feat/chain");
  CHECK(message.contains("Centurion-Step: feat/chain/p1/r1/two"));
  CHECK_FALSE(message.contains("Signed-off-by"));
  CHECK(space.git("log --format=%B refs/heads/feat/chain~2").contains("Centurion-Step: feat/chain/spec"));
  check_no_network_git(space.effects());
#endif
}

// The store is the record of a gate and of the plan: when it cannot be written the run ends by name before anything is spent
// (ADR-0096 section 4: the request is the first record). Nothing is committed or built.
TEST_CASE("a conductor that cannot use the store ends the run store_unavailable before its first agent call",
          "[delivery][chain][store]") {
#ifdef CENTURION_IMPULSOR_SESSION
  // Without the grant the conductor fails when it records the request, its first write. With a store that cannot be opened the
  // write is refused by the capability the same way.
  for (auto const& [name, bench] : {std::tuple{"no store grant", bench_options{.store_grant_ = false}},
                                    std::tuple{"a store that cannot be opened", bench_options{.store_reachable_ = false}}}) {
    CAPTURE(name);
    auto const space = chain_bench{bench};
    auto const ended = space.start(conductor_input("happy"));
    REQUIRE(status_of(ended) == "failed");
    CHECK(string_at(ended, "/error/code") == "store_unavailable");
    CHECK(string_at(ended, "/error/message").contains("the delivery request could not be recorded"));
    CHECK(string_at(ended, "/error/message").contains("Nothing was spent"));
    CHECK(space.pending(string_at(ended, "/id")).empty());
    CHECK(space.logged("[stage:spec]") == 0);
    CHECK(space.git("log --format=%s main") == "init");
  }
#endif
}

// The store is the record of the plan: when it cannot be written the run ends by name before the plan gate is asked, and nothing
// is built. The plan stage has spent by then, which the message says.
TEST_CASE("a conductor that cannot record the plan ends the run store_unavailable before the plan gate",
          "[delivery][chain][store]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{bench_options{.plan_grant_ = false}};
  auto const run   = string_at(space.start(conductor_input("happy")), "/id");
  auto const ended = space.answer(run, "spec", true);
  REQUIRE(status_of(ended) == "failed");
  CHECK(string_at(ended, "/error/code") == "store_unavailable");
  CHECK(string_at(ended, "/error/message").contains("plan revision 1 could not be recorded"));
  CHECK(string_at(ended, "/error/message").contains("nothing was built"));
  CHECK(space.pending(run).empty());
  CHECK(space.logged("[stage:plan]") == 1);
  CHECK(space.logged("[stage:build]") == 0);
  CHECK_FALSE(space.stored_plan(run).has_value());
#endif
}

// The store is the record of the review: other content under the round's key (a review the conductor did not write) ends the run
// by name, before the decide stage and with the work committed so far kept.
TEST_CASE("a conductor whose review conflicts with a recorded one ends the run record_conflict", "[delivery][chain][store]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  auto const run   = string_at(space.start(conductor_input("happy")), "/id");
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
  // Waiting at the plan gate: the store exists. Another content is recorded under round 1's review.
  space.plant_review(run, 1);
  auto const ended = space.answer(run, "plan", true);
  REQUIRE(status_of(ended) == "failed");
  CHECK(string_at(ended, "/error/code") == "record_conflict");
  CHECK(string_at(ended, "/error/message").contains("the review of round 1 could not be recorded"));
  CHECK(space.pending(run).empty());
  CHECK(space.logged("[stage:review]") == 3);
  // The decide stage never ran, and the planted review is still the record.
  CHECK(space.stored_decisions(run).empty());
  auto const reviews = space.stored_reviews(run);
  REQUIRE(reviews.size() == 1);
  CHECK(reviews[0].content_.actor_ == "someone-else@1");
#endif
}

TEST_CASE("a blocking finding sends the round back to the build, and the second round is clean and done",
          "[delivery][chain][rework]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  auto const run   = string_at(space.start(conductor_input("block-once")), "/id");
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
  REQUIRE(status_of(space.answer(run, "plan", true)) == "waiting_user");
  auto const pr_gate = space.only_gate(run, "pr");
  CHECK(pr_gate.summary_.contains("Verdict: done"));

  auto const finished = space.answer(run, "pr", true);
  REQUIRE(status_of(finished) == "completed");
  CHECK(string_at(finished, "/result/verdict") == "done");
  CHECK(int_at(finished, "/result/rounds") == 2);
  // Step one's review blocked once and a fix pass answered it; the full review blocked once and a second round built the
  // rework step, which the plan's checks and a clean review passed.
  CHECK(space.logged("[stage:build-fix]") == 1);
  CHECK(space.logged("step-id=rework") >= 2);
  CHECK(space.logged("[stage:review]") == 6);
  CHECK(
      space.git("log --format=%s feat/chain") ==
      "fix: address the review findings\nfeat: add the second file\nfeat: add the first file\ndocs: add the specification\ninit");
  CHECK(string_at(finished, "/result/pr_body").contains("- r2/rework: passed, commit "));
  // Each round has its review and its decision: the first sent the round back with its findings, the second is done.
  auto const reviews   = space.stored_reviews(run);
  auto const decisions = space.stored_decisions(run);
  REQUIRE(reviews.size() == 2);
  REQUIRE(decisions.size() == 2);
  CHECK(reviews[0].round_ == 1);
  REQUIRE_FALSE(reviews[0].content_.findings_.empty());
  CHECK(reviews[0].content_.findings_[0].severity_ == "blocking");
  CHECK(reviews[0].content_.findings_[0].title_ == "The file is wrong");
  CHECK(reviews[1].round_ == 2);
  CHECK(decisions[0].content_.action_ == "rework_build");
  CHECK(decisions[0].content_.blocking_ >= 1);
  REQUIRE(decisions[0].content_.rework_.has_value());
  CHECK(decisions[0].content_.rework_->findings_.at(0).title_ == "The file is wrong");
  CHECK(decisions[1].round_ == 2);
  CHECK(decisions[1].content_.action_ == "done");
  CHECK(decisions[1].content_.steps_.at(0).id_ == "rework");
  CHECK(space.git("log -1 --format=%B refs/heads/feat/chain").contains("Centurion-Step: feat/chain/p1/r2/rework"));
  check_no_network_git(space.effects());
#endif
}

TEST_CASE("a plan-scope finding sends the run back through the plan stage and a second plan gate", "[delivery][chain][replan]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  auto const run   = string_at(space.start(conductor_input("plan-scope-lens-once")), "/id");
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
  auto const first = space.only_gate(run, "plan");
  CHECK(first.summary_.contains("plan revision 1"));
  REQUIRE(status_of(space.answer(run, "plan", true)) == "waiting_user");

  // The full review found the plan wrong: the plan stage runs again with the finding, and the person is asked again.
  auto const second = space.only_gate(run, "plan");
  CHECK(second.summary_.contains("plan revision 2"));
  // Each revision is a row set of its own in Centurion's store, under the conductor's run.
  CHECK(second.summary_.contains(
      std::format("Recorded as plan revision 2 of run {}: centurion plan show {} --revision 2", run, run)));
  REQUIRE(space.stored_plan(run, 1).has_value());
  REQUIRE(space.stored_plan(run, 2).has_value());
  CHECK(space.stored_plan(run)->revision_ == 2);
  CHECK(space.logged("[stage:plan]") == 2);
  CHECK(space.logged("Why the plan is being made again") == 1);
  CHECK(space.logged("The plan misses a requirement") >= 1);
  REQUIRE(status_of(space.answer(run, "plan", true)) == "waiting_user");

  CHECK(space.only_gate(run, "pr").summary_.contains("Verdict: done"));
  auto const finished = space.answer(run, "pr", true);
  REQUIRE(status_of(finished) == "completed");
  CHECK(int_at(finished, "/result/rounds") == 2);
  CHECK(int_at(finished, "/result/plan_revisions") == 2);
  // The second plan's steps found their files already committed: its commits repeat the tree and add nothing.
  CHECK(space.git("rev-list --count feat/chain") == "4");
  CHECK(space.git("log -1 --format=%B refs/heads/feat/chain~0").contains("Centurion-Step: feat/chain/p1/r1/two"));
  check_no_network_git(space.effects());
#endif
}

TEST_CASE("when the rounds run out the chain escalates, and approve presents the branch with the verdict escalated",
          "[delivery][chain][escalate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  auto const run   = string_at(space.start(conductor_input("broken-forever")), "/id");
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
  // Round 1: step one never passes its check, the build stops, and the plan is made again.
  REQUIRE(status_of(space.answer(run, "plan", true)) == "waiting_user");
  CHECK(space.only_gate(run, "plan").summary_.contains("plan revision 2"));
  // Round 2 ends the same way, and there is no round left.
  REQUIRE(status_of(space.answer(run, "plan", true)) == "waiting_user");
  auto const gate = space.only_gate(run, "escalate");
  CHECK(gate.summary_.contains("The chain stops here"));
  CHECK(gate.summary_.contains("round 2 of 2 ends with rework_plan"));
  CHECK(gate.summary_.contains("failed step: one"));
  CHECK(gate.summary_.contains("failing check: files-exist"));
  // The decide stage's own escalation is the round's decision: recorded once, not again by the escalate gate.
  CHECK(gate.summary_.contains(
      std::format("Recorded as the decision of round 2 of run {}: centurion review show {} --round 2", run, run)));
  auto const decisions = space.stored_decisions(run);
  REQUIRE(decisions.size() == 2);
  CHECK(decisions[0].round_ == 1);
  CHECK(decisions[0].content_.action_ == "rework_plan");
  REQUIRE(decisions[0].content_.rework_.has_value());
  CHECK(decisions[0].content_.steps_.at(0).id_ == "one");
  CHECK_FALSE(decisions[0].content_.steps_.at(0).passed_);
  CHECK(decisions[0].content_.steps_.at(0).failure_.has_value());
  CHECK_FALSE(decisions[0].content_.acceptance_.at(0).passed_);
  CHECK(decisions[1].round_ == 2);
  CHECK(decisions[1].content_.action_ == "escalate");
  CHECK(decisions[1].content_.reason_.contains("round 2 of 2 ends with rework_plan"));

  REQUIRE(status_of(space.answer(run, "escalate", true)) == "waiting_user");
  auto const pr_gate = space.only_gate(run, "pr");
  CHECK(pr_gate.summary_.contains("Verdict: escalated"));
  auto const requests = space.stored_pull_requests(run);
  REQUIRE(requests.size() == 1);
  CHECK(requests[0].content_.verdict_ == "escalated");
  CHECK(requests[0].content_.body_.starts_with("## Escalated: the chain did not accept this change"));
  auto const finished = space.answer(run, "pr", true);
  REQUIRE(status_of(finished) == "completed");
  CHECK(string_at(finished, "/result/verdict") == "escalated");
  CHECK(int_at(finished, "/result/rounds") == 2);
  auto const body = string_at(finished, "/result/pr_body");
  CHECK(body.starts_with("## Escalated: the chain did not accept this change"));
  CHECK(body.contains("- failed step: r1/one"));
  CHECK(body.contains("- failing check: files-exist"));
  // Only the specification was committed: no step passed.
  CHECK(space.git("log --format=%s feat/chain") == "docs: add the specification\ninit");
  check_no_network_git(space.effects());
#endif
}

TEST_CASE("the keys and group names the engine stores for the chain hold no boundary word", "[delivery][chain][boundary]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  auto const run   = string_at(space.start(conductor_input("happy")), "/id");
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
  REQUIRE(status_of(space.answer(run, "plan", true)) == "waiting_user");
  static_cast<void>(space.only_gate(run, "pr"));
  auto const kept = space.histories() + space.effects();
  // The stage groups are numbered and the records and commits are named for what they hold, not for the application's words.
  CHECK(kept.contains("stage-1"));
  for (auto const* key : {"stage-1-spec", "stage-2-plan", "commit.spec", "plan-r1.store"}) {
    CAPTURE(key);
    CHECK_FALSE(kept.contains(key));
  }
#endif
}

TEST_CASE("a rejected escalation ends the run, and its reason stays in the store", "[delivery][chain][escalate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  auto const run   = string_at(space.start(conductor_input("broken-forever", R"(,"max_rounds":1)")), "/id");
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
  REQUIRE(status_of(space.answer(run, "plan", true)) == "waiting_user");
  static_cast<void>(space.only_gate(run, "escalate"));
  auto const ended = space.answer(run, "escalate", false, "not worth a branch");
  REQUIRE(status_of(ended) == "failed");
  CHECK(string_at(ended, "/error/code") == "escalation_rejected");
  // The reason is the person's, kept in Centurion's store; the engine's failure record names the gate and where to read it.
  CHECK_FALSE(space.engine_record(run).contains("not worth a branch"));
  CHECK(string_at(ended, "/error/message").contains("centurion gate list"));
  // Nor does the decision's own reason reach the engine's failure record or its log lines, which say what the decide stage did.
  CHECK(log_lines(ended).contains("round 1: escalate"));
  CHECK_FALSE(space.engine_record(run).contains("ends with"));
  CHECK(space.gate_reason(run, "escalate") == "not worth a branch");
#endif
}

TEST_CASE("a rejected spec gate ends the run, keeps its reason in the store and commits nothing", "[delivery][chain][gates]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  auto const run   = string_at(space.start(conductor_input("happy")), "/id");
  auto const ended = space.answer(run, "spec", false, "the spec misses the error cases");
  REQUIRE(status_of(ended) == "failed");
  CHECK(string_at(ended, "/error/code") == "spec_rejected");
  CHECK_FALSE(space.engine_record(run).contains("the spec misses the error cases"));
  CHECK(string_at(ended, "/error/message").contains("centurion gate list"));
  CHECK(space.gate_reason(run, "spec") == "the spec misses the error cases");
  CHECK(space.git("rev-list --count --all") == "1");
  CHECK(space.logged("[stage:plan]") == 0);
#endif
}

TEST_CASE("a rejected plan gate and a rejected pr gate end the run, and their reasons stay in the store",
          "[delivery][chain][gates]") {
#ifdef CENTURION_IMPULSOR_SESSION
  {
    auto const space = chain_bench{};
    auto const run   = string_at(space.start(conductor_input("happy")), "/id");
    REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
    auto const ended = space.answer(run, "plan", false, "too many steps");
    REQUIRE(status_of(ended) == "failed");
    CHECK(string_at(ended, "/error/code") == "plan_rejected");
    CHECK_FALSE(space.engine_record(run).contains("too many steps"));
    CHECK(string_at(ended, "/error/message").contains("centurion gate list"));
    CHECK(space.gate_reason(run, "plan") == "too many steps");
    CHECK(space.logged("[stage:build]") == 0);
  }
  {
    auto const space = chain_bench{};
    auto const run   = string_at(space.start(conductor_input("happy")), "/id");
    REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
    REQUIRE(status_of(space.answer(run, "plan", true)) == "waiting_user");
    auto const ended = space.answer(run, "pr", false, "needs a squash first");
    REQUIRE(status_of(ended) == "failed");
    CHECK(string_at(ended, "/error/code") == "pr_rejected");
    CHECK_FALSE(space.engine_record(run).contains("needs a squash first"));
    CHECK(string_at(ended, "/error/message").contains("centurion gate list"));
    CHECK(space.gate_reason(run, "pr") == "needs a squash first");
    // The branch stays for the person.
    CHECK(space.git("rev-list --count feat/chain") == "4");
  }
#endif
}

TEST_CASE("a malformed plan stops the run before the plan gate", "[delivery][chain][plan]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  auto const run   = string_at(space.start(conductor_input("bad-plan")), "/id");
  auto const ended = space.answer(run, "spec", true);
  REQUIRE(status_of(ended) == "failed");
  CHECK(string_at(ended, "/error/code") == "invalid_plan");
  CHECK(string_at(ended, "/error/message").contains("git"));
  CHECK(space.pending(run).empty());
  CHECK(space.logged("[stage:build]") == 0);
#endif
}

TEST_CASE("the spend bound escalates before a stage that might not fit, and the engine never fails the run",
          "[delivery][chain][bounds]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  // Eight build calls at up to 0.5 USD each cannot fit in a budget of 1 USD.
  auto const input = std::format(R"({{"prompt":"Add two files. @fake:happy","shape":{},"spec_path":"docs/spec.md",)"
                                 R"("branch":"feat/chain","acceptance_checks":{},"check_programs":["sh"],)"
                                 R"("budget_usd":1,"max_call_usd":0.5}})",
                                 shape, both_files);
  auto const run   = string_at(space.start(input), "/id");
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
  auto const escalated = space.answer(run, "plan", true);
  REQUIRE(status_of(escalated) == "waiting_user");
  auto const gate = space.only_gate(run, "escalate");
  CHECK(gate.summary_.contains("the build stage could cost up to 4 USD"));
  CHECK(gate.summary_.contains("over the budget of 1 USD"));
  CHECK(space.logged("[stage:build]") == 0);
  // An escalation before any decide stage is itself the round's decision: action escalate, the bound's reason, no outcomes yet.
  auto const decisions = space.stored_decisions(run);
  REQUIRE(decisions.size() == 1);
  CHECK(decisions[0].round_ == 1);
  CHECK(decisions[0].content_.action_ == "escalate");
  CHECK(decisions[0].content_.reason_.contains("the build stage could cost up to 4 USD"));
  CHECK(decisions[0].content_.acceptance_.empty());
  CHECK(decisions[0].content_.steps_.empty());
  CHECK_FALSE(decisions[0].content_.rework_.has_value());
  CHECK(space.stored_reviews(run).empty());
  auto const finished = space.answer(run, "escalate", true);
  REQUIRE(status_of(finished) == "waiting_user");
  REQUIRE(status_of(space.answer(run, "pr", true)) == "completed");
#endif
}

TEST_CASE("the attempt bound escalates before the round that would pass it", "[delivery][chain][bounds]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  // Round 1 reserves 69 of 81 attempts (spec 12 with the record of the request, the steering drain before it and the gate that
  // follows it, plan 12 with the same and the store write, build 26, acceptance 1, review 11 and decide 7 with the store writes
  // of their records); the rework build needs 18.
  auto const run = string_at(space.start(conductor_input("block-once", R"(,"attempt_budget":81)")), "/id");
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
  REQUIRE(status_of(space.answer(run, "plan", true)) == "waiting_user");
  auto const gate = space.only_gate(run, "escalate");
  CHECK(gate.summary_.contains("the build stage needs up to 18 attempts with 69 used, over the 81 the run may use"));
  CHECK(gate.summary_.contains("The file is wrong"));
  // Round 1 has its decision (sent back); the escalation before round 2's build is round 2's decision.
  auto const decisions = space.stored_decisions(run);
  REQUIRE(decisions.size() == 2);
  CHECK(decisions[0].content_.action_ == "rework_build");
  CHECK(decisions[1].round_ == 2);
  CHECK(decisions[1].content_.action_ == "escalate");
  CHECK(decisions[1].content_.reason_.contains("with 69 used, over the 81"));
  REQUIRE(status_of(space.answer(run, "escalate", true)) == "waiting_user");
  auto const finished = space.answer(run, "pr", true);
  REQUIRE(status_of(finished) == "completed");
  CHECK(string_at(finished, "/result/verdict") == "escalated");
  CHECK(string_at(finished, "/result/pr_body").contains("- open blocking finding [build]: The file is wrong"));
  CHECK(int_at(finished, "/result/rounds") == 1);
#endif
}

// The conductor reads the worktree before the escalate and pr gates. A reply of git_failed or no_worktree is no snapshot: after
// the specification was committed it must end the run by name, not render "No worktree yet" and ask a gate that names no path.
constexpr auto remove_git_then_fail =
    std::string_view{R"([{"name":"files-exist","argv":["sh","-c","rm -f .git; test -f one.txt"]}])"};

TEST_CASE("a worktree git cannot read before the escalate gate ends the run by name once the spec is committed",
          "[delivery][chain][paths]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  // The acceptance check removes the worktree's `.git`: the snapshot before the escalate gate replies git_failed.
  auto const run = string_at(space.start(conductor_input("broken-forever", R"(,"max_rounds":1)", remove_git_then_fail)), "/id");
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
  auto const ended = space.answer(run, "plan", true);
  REQUIRE(status_of(ended) == "failed");
  CHECK(string_at(ended, "/error/code") == "workspace_unavailable");
  CHECK(string_at(ended, "/error/message").contains("git_failed"));
  CHECK(string_at(ended, "/error/message").contains("feat/chain"));
  CHECK(space.pending(run).empty());
  CHECK(space.git("log --format=%s feat/chain") == "docs: add the specification\ninit");
#endif
}

TEST_CASE("a worktree git cannot read before the pr gate ends the run by name, with no pull request text that names no path",
          "[delivery][chain][paths]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  auto const run   = string_at(space.start(conductor_input("broken-forever", R"(,"max_rounds":1)")), "/id");
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
  REQUIRE(status_of(space.answer(run, "plan", true)) == "waiting_user");
  static_cast<void>(space.only_gate(run, "escalate"));
  // The person approves the escalation; by then the worktree can no longer be read, so the pr gate would show head none and no
  // paths.
  space.break_worktrees();
  auto const ended = space.answer(run, "escalate", true);
  REQUIRE(status_of(ended) == "failed");
  CHECK(string_at(ended, "/error/code") == "workspace_unavailable");
  CHECK(string_at(ended, "/error/message").contains("before the pr gate"));
  CHECK(space.pending(run).empty());
#endif
}

TEST_CASE("the last two gates and the reads that name the committed paths are held back from the attempt budget, so a run never "
          "passes it",
          "[delivery][chain][bounds]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  // A round reserves 69 attempts (spec 12 with the record of the request, plan 12, both with the steering drain before them, the
  // gate that follows each and, for the plan, the store write; build 26, acceptance 1, review 11, decide 7). The escalate and pr
  // gates (4 each), the two reads that name the committed paths before them (1 each), the decision an escalation records and the
  // pull request's record (1 each) come after it: 12 are held back from every stage. With a budget of 74 the review stage (51
  // used and 11 needed) fits, and the decide stage (62 used and 7 needed) fits the budget but not what is held, so the run
  // escalates before it, and the end of the run (4 + 1 + 1 + 4 + 1 + 1 more) fits.
  auto const run = string_at(space.start(conductor_input("happy", R"(,"attempt_budget":74)")), "/id");
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
  REQUIRE(status_of(space.answer(run, "plan", true)) == "waiting_user");
  auto const gate = space.only_gate(run, "escalate");
  CHECK(gate.summary_.contains("the decide stage needs up to 7 attempts with 62 used and 12 held for the escalate and pr gates, "
                               "their records and the reads of the committed paths, over the 74 the run may use"));
  REQUIRE(status_of(space.answer(run, "escalate", true)) == "waiting_user");
  auto const finished = space.answer(run, "pr", true);
  REQUIRE(status_of(finished) == "completed");
  CHECK(string_at(finished, "/result/verdict") == "escalated");
  // 62 reserved, then the escalate gate, its decision, a read, the pr record, the pr gate and a read: 74 of the 74.
  CHECK(count_of(space.effects(), "paths committed since the base") <= 2);
#endif
}

TEST_CASE("the review the conductor synthesizes for a failed step is reserved like the review stage's, so a run never passes the "
          "budget",
          "[delivery][chain][bounds]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  // Round 1 reserves 51 attempts before its review (spec 12, plan 12, build 26, acceptance 1). The step fails, so no review stage
  // runs and the conductor records the review it synthesizes: that is one more attempt (centurion.store@1), reserved before the
  // write. The decide stage (7) then needs 52 + 7 + 12 held = 71, over the 70: the run escalates before it. Without the
  // reservation the record is a 52nd attempt that nothing counted, and the decide stage fits at 51 + 7 + 12.
  auto const run = string_at(space.start(conductor_input("broken-forever", R"(,"attempt_budget":70)")), "/id");
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
  REQUIRE(status_of(space.answer(run, "plan", true)) == "waiting_user");
  auto const gate = space.only_gate(run, "escalate");
  CHECK(gate.summary_.contains("the decide stage needs up to 7 attempts with 52 used and 12 held for the escalate and pr gates, "
                               "their records and the reads of the committed paths, over the 70 the run may use"));
  // The synthesized review is recorded, and the escalation before the decide stage is round 1's decision.
  auto const decisions = space.stored_decisions(run);
  REQUIRE(decisions.size() == 1);
  CHECK(decisions[0].round_ == 1);
  CHECK(decisions[0].content_.action_ == "escalate");
#endif
}

// A run that was rejected or failed leaves its branch in the repository. The restart must say so before the first agent call, not
// at commit.spec after the specification stage has spent money.
TEST_CASE("a branch that already exists ends the run before any agent call", "[delivery][chain][branch]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  static_cast<void>(space.git("branch feat/chain"));
  auto const ended = space.start(conductor_input("happy"));
  REQUIRE(status_of(ended) == "failed");
  CHECK(string_at(ended, "/error/code") == "branch_exists");
  CHECK(string_at(ended, "/error/message").contains("feat/chain"));
  CHECK_FALSE(fs::exists(space.log()));
  CHECK(space.git("rev-list --count --all") == "1");
  CHECK(space.pending(string_at(ended, "/id")).empty());
#endif
}

// A branch the repository does not have is free: the probe says nothing about the branches that other runs hold.
TEST_CASE("a branch that does not exist does not stop the run, and the probe is one read that changes nothing",
          "[delivery][chain][branch]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  static_cast<void>(space.git("branch feat/other"));
  auto const started = space.start(conductor_input("happy"));
  REQUIRE(status_of(started) == "waiting_user");
  CHECK(count_of(space.effects(), "branch free") == 1);
  CHECK(space.git("branch --format='%(refname:short)'") == "feat/other\nmain");
#endif
}

TEST_CASE("a steering note reaches the next stage's prompt", "[delivery][chain][steering]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  auto const run   = string_at(space.start(conductor_input("happy")), "/id");
  REQUIRE(space.logged("steer the plan toward two small steps") == 0);
  auto const sent = space.cli({"steer", run, "steer the plan toward two small steps"});
  INFO(sent.out_ << sent.err_);
  REQUIRE(sent.code_ == 0);
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
  // The conductor drained the note before the plan stage, and the plan prompt carries it.
  CHECK(space.logged("## Notes from the person steering the run") >= 1);
  CHECK(space.logged("- steer the plan toward two small steps") >= 1);
#endif
}

// The engine charges a library call by the size of its string arguments, so text cleaned one byte at a time costs the square of
// its length and a text over about 4 KB used a whole evaluation's instruction budget (ADR-0091 section 7).
TEST_CASE("a steering note of 6 KB is cut and reaches the next stage's prompt", "[delivery][chain][steering][bounds]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  auto const run   = string_at(space.start(conductor_input("happy")), "/id");
  auto const note  = "tail-marker " + std::string(5988, 'n');
  REQUIRE(note.size() == 6000);
  auto const sent = space.cli({"steer", run, note});
  INFO(sent.out_ << sent.err_);
  REQUIRE(sent.code_ == 0);
  auto const planned = space.answer(run, "spec", true);
  REQUIRE(status_of(planned) == "waiting_user");
  // The plan prompt carries the note cut to 1000 bytes: its start, not its end.
  CHECK(space.logged("- tail-marker nnnn") >= 1);
  CHECK(space.logged(std::string(1001, 'n')) == 0);
  CHECK(space.logged(std::string(980, 'n')) >= 1);
#endif
}

TEST_CASE("a prompt of 40 KiB reaches the pr gate, with a title cut at 72 bytes and a body cut at 1500",
          "[delivery][chain][bounds]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space   = chain_bench{};
  auto const started = space.start(conductor_input("happy", "", both_files, 40000 - 26));
  REQUIRE(status_of(started) == "waiting_user");
  auto const run = string_at(started, "/id");
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
  REQUIRE(status_of(space.answer(run, "plan", true)) == "waiting_user");
  auto const pr_gate = space.only_gate(run, "pr");
  CHECK(pr_gate.summary_.contains("Verdict: done"));
  auto const finished = space.answer(run, "pr", true);
  REQUIRE(status_of(finished) == "completed");
  auto const title = string_at(finished, "/result/pr_title");
  CHECK(title.starts_with("Add two files. @fake:happy lorem"));
  CHECK(title.size() <= 72);
  CHECK(string_at(finished, "/result/pr_body").size() < 4000);
#endif
}

TEST_CASE("a gate text of 15,000 bytes is shown whole, and a text over its limit is cut", "[delivery][chain][bounds]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space   = chain_bench{};
  auto const started = space.start(conductor_input("long-spec"));
  REQUIRE(status_of(started) == "waiting_user");
  auto const run  = string_at(started, "/id");
  auto const gate = space.only_gate(run, "spec");
  CHECK(gate.summary_.size() > 8000);
  CHECK(gate.summary_.size() <= 15000);
  CHECK(gate.summary_.contains("Line 0 of the long specification"));
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
#endif
}

TEST_CASE("a spec gate that would hide a changed path is not asked: the run ends and commits nothing",
          "[delivery][chain][paths]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  // The spec stage left 66 paths in the worktree: the gate lists at most 64, so the person could not see all they approve.
  auto const started = space.start(conductor_input("spec-many"));
  REQUIRE(status_of(started) == "failed");
  CHECK(string_at(started, "/error/code") == "too_many_paths");
  CHECK(string_at(started, "/error/message").contains("64"));
  CHECK(space.git("rev-list --count --all") == "1");
  CHECK(space.logged("[stage:plan]") == 0);
#endif
}

TEST_CASE("every committed path is named in the gates and in the pull request text, at 60 paths of 100 bytes",
          "[delivery][chain][paths]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space   = chain_bench{};
  auto const started = space.start(conductor_input("wide-escalate"));
  REQUIRE(status_of(started) == "waiting_user");
  auto const run = string_at(started, "/id");
  // The spec gate names the specification and each of the 60 paths, the longest 100 bytes.
  auto const spec_gate = space.only_gate(run, "spec");
  CHECK(spec_gate.summary_.size() <= 15000);
  for (auto index = 1; index <= 60; ++index) {
    CAPTURE(index);
    CHECK(spec_gate.summary_.contains(wide_path(index)));
  }
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
  REQUIRE(status_of(space.answer(run, "plan", true)) == "waiting_user");
  REQUIRE(status_of(space.answer(run, "plan", true)) == "waiting_user");
  // The escalate gate carries a long account of what failed; the paths come before the diff and are never cut.
  auto const escalate_gate = space.only_gate(run, "escalate");
  CHECK(escalate_gate.summary_.size() <= 15000);
  for (auto index = 1; index <= 60; ++index) {
    CAPTURE(index);
    CHECK(escalate_gate.summary_.contains(wide_path(index)));
  }
  REQUIRE(status_of(space.answer(run, "escalate", true)) == "waiting_user");
  auto const pr_gate = space.only_gate(run, "pr");
  CHECK(pr_gate.summary_.size() <= 15000);
  for (auto index = 1; index <= 60; ++index) {
    CAPTURE(index);
    CHECK(pr_gate.summary_.contains(wide_path(index)));
  }
  auto const finished = space.answer(run, "pr", true);
  REQUIRE(status_of(finished) == "completed");
  auto const body = string_at(finished, "/result/pr_body");
  CHECK(body.size() <= 14000);
  for (auto index = 1; index <= 60; ++index) {
    CAPTURE(index);
    CHECK(body.contains(wide_path(index)));
    CHECK(string_at(finished, std::format("/result/files/{}", index)).size() > 0);
  }
  CHECK_FALSE(has(finished, "/result/files/61"));
#endif
}

TEST_CASE("build commits whose paths together pass what the pr gate lists end the run, and the last is not committed",
          "[delivery][chain][paths]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space   = chain_bench{};
  auto const started = space.start(conductor_input("build-wide"));
  REQUIRE(status_of(started) == "waiting_user");
  auto const run = string_at(started, "/id");
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
  // Step one adds 41 paths, 42 with the specification: it is committed. Step two would make 83: it is not.
  auto const ended = space.answer(run, "plan", true);
  REQUIRE(status_of(ended) == "failed");
  CHECK(string_at(ended, "/error/code") == "too_many_paths");
  CHECK(space.git("log --format=%s feat/chain") == "feat: add the first file\ndocs: add the specification\ninit");
  CHECK(space.pending(run).empty());
#endif
}

TEST_CASE("a build step that deletes a path an earlier step committed ends the run: the path would be in history and in no gate",
          "[delivery][chain][paths]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space   = chain_bench{};
  auto const started = space.start(conductor_input("build-drop"));
  REQUIRE(status_of(started) == "waiting_user");
  auto const run = string_at(started, "/id");
  REQUIRE(status_of(space.answer(run, "spec", true)) == "waiting_user");
  // Step one commits one.txt. Step two removes it: the net diff the pr gate and the pull request body list would not name
  // one.txt, though the branch holds it, so the second commit is refused and the run ends by name.
  auto const ended = space.answer(run, "plan", true);
  REQUIRE(status_of(ended) == "failed");
  CHECK(string_at(ended, "/error/code") == "path_dropped");
  // The error names the path, and the run ends before the escalate gate shows a list without it.
  CHECK(string_at(ended, "/error/message").contains("one.txt"));
  CHECK(space.git("log --format=%s feat/chain") == "feat: add the first file\ndocs: add the specification\ninit");
  CHECK(space.pending(run).empty());
#endif
}

TEST_CASE("the run continues under serve after a gate, with the commit and the plan stage in the serving runtime",
          "[delivery][chain][serve]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  auto const run   = string_at(space.start(conductor_input("happy")), "/id");
  auto const gate  = space.only_gate(run, "spec");
  REQUIRE(space.cli({"gate", "approve", run, "--key", "serve-1"}, true).code_ == 0);

  // `serve` opens a runtime from the application's base options, recovers and starts it.
  auto host = engine::runtime::runtime::open(space.options());
  REQUIRE(host.has_value());
  REQUIRE(host->recover().has_value());
  REQUIRE(host->start().has_value());
  auto reached = false;
  for (auto tries = 0; tries < 600 && !reached; ++tries) {
    auto const gates = space.pending(run, true);
    reached          = gates.size() == 1 && gates.front().gate_ == "plan";
    if (!reached) {
      std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }
  }
  static_cast<void>(host->stop());
  REQUIRE(reached);
  CHECK(space.git("log --format=%s feat/chain") == "docs: add the specification\ninit");
  CHECK(gate.summary_.contains("docs/spec.md"));
#endif
}

TEST_CASE("the conductor refuses an input outside its bounds before it starts a stage", "[delivery][chain][input]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space   = chain_bench{};
  auto const refused = [&](std::string const& input) {
    auto const ran = space.cli({"--json", "delivery", "start", "centurion-delivery-conductor", "--input", input, "--wait",
                                "--timeout", "60", "--local", "--key", "bad-" + std::to_string(std::hash<std::string>{}(input))});
    INFO(ran.out_ << ran.err_);
    return ran.out_ + ran.err_;
  };
  // No acceptance checks, a check that runs git, a program that is not granted, an unknown key and too many rounds.
  CHECK(refused(conductor_input("happy", "", "[]")).contains("invalid_input"));
  CHECK(refused(conductor_input("happy", "", R"([{"name":"g","argv":["git","status"]}])")).contains("invalid_input"));
  CHECK(refused(conductor_input("happy", "", R"([{"name":"g","argv":["make","test"]}])")).contains("invalid_input"));
  CHECK(refused(conductor_input("happy", R"(,"push":true)")).contains("invalid_input"));
  CHECK(refused(conductor_input("happy", R"(,"max_rounds":6)")).contains("invalid_input"));
  CHECK(space.logged("[stage:spec]") == 0);
  CHECK(space.git("rev-list --count --all") == "1");
#endif
}

// The authoring plugin's example of one stage on its own: an agent edit, wf.changes, one gate and the steering drain. It installs
// with its placeholders filled in, holds at the gate, and finishes with the files the agent changed and the note sent to it.
TEST_CASE("the hold-for-review example holds at its gate and finishes with the changes and the steering note",
          "[delivery][example]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  space.install_example("hold-for-review");
  auto const ran = space.cli({"--json", "delivery", "start", "example-hold-for-review", "--input", R"({"task":"edit-files"})",
                              "--wait", "--timeout", "60", "--local", "--key", "example-1"});
  INFO(ran.out_ << ran.err_);
  auto const waiting = parse(ran.out_);
  REQUIRE(status_of(waiting) == "waiting_user");
  auto const run  = string_at(waiting, "/id");
  auto const gate = space.only_gate(run, "review");
  CHECK(gate.summary_.contains("The agent changed 3 file(s):"));
  CHECK(gate.summary_.contains("M NOTES.md"));
  CHECK(gate.summary_.contains("? NEW.txt"));
  REQUIRE(space.cli({"steer", run, "keep it small"}).code_ == 0);
  auto const finished = space.answer(run, "review", true);
  REQUIRE(status_of(finished) == "completed");
  CHECK(string_at(finished, "/result/result/files/1") == "M NOTES.md");
  CHECK(string_at(finished, "/result/result/notes/0") == "keep it small");
  CHECK(number_at(finished, "/result/result/cost_usd") > 0);
  // The edit is in the run's worktree: the shared repository holds no commit of it.
  CHECK(space.git("rev-list --count --all") == "1");
#endif
}

// ---------------------------------------------------------------------------------------------------------------------
// The conductor's helpers in centurion.delivery, as tables of cases.
// ---------------------------------------------------------------------------------------------------------------------

namespace {

auto cases_of(std::initializer_list<std::string> cases) -> std::string {
  auto text = std::string{"["};
  for (auto const& one : cases) {
    text += (text.size() > 1 ? "," : "") + one;
  }
  return text + "]";
}

auto input_case(std::string_view mutate = "") -> std::string {
  return std::format(R"({{"a":{}}})", conductor_input("happy", mutate));
}

} // namespace

TEST_CASE("conductor_input normalizes the defaults and refuses what leaves its bounds", "[delivery][module]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  auto const doc   = space.module(
      "conductor_input",
      cases_of({
          input_case(),
          input_case(R"(,"max_rounds":5,"fix_rounds":0,"attempt_budget":100,"lenses":["risk"],"block_on_major":true)"),
          input_case(R"(,"max_rounds":0)"),
          input_case(R"(,"fix_rounds":4)"),
          input_case(R"(,"attempt_budget":5000)"),
          input_case(R"(,"lenses":[])"),
          input_case(R"(,"lenses":["style"])"),
          input_case(R"(,"unknown":1)"),
          input_case(R"(,"max_call_usd":30)"),
          R"({"a":"not an object"})",
          std::format(R"({{"a":{}}})",
                      conductor_input("happy", "", R"([{"name":"a","argv":["sh"]},{"name":"a","argv":["sh"]}])")),
          std::format(R"({{"a":{}}})", conductor_input("happy", "", R"([{"name":"a","argv":["/bin/sh"]}])")),
          std::format(R"({{"a":{}}})", conductor_input("happy", "", R"([{"name":"a","argv":["sh"],"extra":1}])")),
      }));
  auto const value = [&](int index, std::string_view tail) { return std::format("/result/results/{}/value{}", index, tail); };
  CHECK(int_at(doc, value(0, "/max_rounds")) == 2);
  CHECK(int_at(doc, value(0, "/fix_rounds")) == 1);
  CHECK(int_at(doc, value(0, "/attempt_budget")) == 4096);
  CHECK(string_at(doc, value(0, "/lenses/2")) == "risk");
  CHECK(string_at(doc, value(0, "/acceptance_checks/0/name")) == "files-exist");
  CHECK(int_at(doc, value(1, "/max_rounds")) == 5);
  CHECK(int_at(doc, value(1, "/fix_rounds")) == 0);
  CHECK(string_at(doc, value(1, "/lenses/0")) == "risk");
  for (auto index = 2; index <= 12; ++index) {
    CAPTURE(index);
    CHECK_FALSE(has(doc, value(index, "")));
    CHECK_FALSE(string_at(doc, std::format("/result/results/{}/message", index)).empty());
  }
  CHECK(string_at(doc, "/result/results/7/message").contains("unknown input key unknown"));
  CHECK(string_at(doc, "/result/results/10/message").contains("repeats the name a"));
  CHECK(string_at(doc, "/result/results/11/message").contains("bare program name"));
  CHECK(string_at(doc, "/result/results/12/message").contains("unknown key extra"));
#endif
}

TEST_CASE("stage_bounds, rework_findings, clean_text and render_pr keep to their bounds", "[delivery][module]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  auto const step  = R"({"id":"s","title":"T","instructions":"I","commit":"c","paths":[],"checks":[{"name":"n","argv":["sh"]}]})";
  auto const bounds =
      space.module("stage_bounds", cases_of({
                                       R"({"a":"spec"})",
                                       R"({"a":"plan"})",
                                       std::format(R"({{"a":"build","b":{{"steps":[{},{}],"fix_rounds":1}}}})", step, step),
                                       std::format(R"({{"a":"build","b":{{"steps":[{}],"fix_rounds":0}}}})", step),
                                       R"({"a":"review","b":{"lenses":3}})",
                                       R"({"a":"decide"})",
                                       R"({"a":"acceptance","b":{"acceptance":2}})",
                                       R"({"a":"unknown"})",
                                   }));
  auto const at = [&](int index, std::string_view field) {
    return int_at(bounds, std::format("/result/results/{}/value/{}", index, field));
  };
  CHECK(at(0, "calls") == 1);
  // The spec stage reserves the record of the request (1 attempt) that opens the run, the steering drain before it (2 attempts)
  // and the gate that follows it (4): ADR-0094 section 8, ADR-0096 section 4.
  CHECK(at(0, "attempts") == 5 + 1 + 2 + 4);
  // The plan stage also reserves the attempt that records each revision in Centurion's store, and its gate.
  CHECK(at(1, "attempts") == 6 + 2 + 4);
  CHECK(at(2, "calls") == 8);
  // Per step (1 check + 3) * 2 passes + 2 commit attempts = 10, twice, and 4 for the conductor's own and 2 for the drain.
  CHECK(at(2, "attempts") == 26);
  CHECK(at(3, "calls") == 2);
  CHECK(at(3, "attempts") == 4 + 2 + 6);
  CHECK(at(4, "children") == 4);
  // The review stage also reserves the store write of its review (ADR-0096).
  CHECK(at(4, "attempts") == 1 + 3 + 4 + 2 + 1);
  CHECK(at(5, "children") == 1);
  // The decide stage reserves the store write of its decision.
  CHECK(at(5, "attempts") == 4 + 2 + 1);
  CHECK(at(6, "attempts") == 2);
  CHECK(at(6, "children") == 0);
  CHECK_FALSE(has(bounds, "/result/results/7/value"));

  auto const rework = space.module(
      "rework_findings",
      cases_of({
          R"({"a":{"reason":"two checks failed","acceptance":[{"name":"build","passed":true},{"name":"test","passed":false,"detail":"exited 1:\nboom"}],"steps":[{"id":"one","passed":false,"failure":"checks_failed","detail":"check c exited 1"}],"blocking":[{"severity":"blocking","scope":"build","title":"Wrong","detail":"D","lens":"risk","path":"a.txt","line":3}]}})",
          R"({"a":{"reason":"","acceptance":[],"steps":[],"blocking":[]}})",
          R"({"a":{"acceptance":[{"name":"x","passed":false,"detail":"\u0001\u0002"}]}})",
      }));
  CHECK(string_at(rework, "/result/results/0/value/summary") == "two checks failed");
  CHECK(string_at(rework, "/result/results/0/value/findings/0/title") == "Wrong");
  CHECK_FALSE(has(rework, "/result/results/0/value/findings/0/lens"));
  CHECK(string_at(rework, "/result/results/0/value/findings/1/title") == "Acceptance check failed: test");
  CHECK(string_at(rework, "/result/results/0/value/findings/1/scope") == "build");
  CHECK(string_at(rework, "/result/results/0/value/findings/2/title") == "Step one failed: checks_failed");
  CHECK(string_at(rework, "/result/results/0/value/findings/2/scope") == "plan");
  // Nothing to say still gives one finding, so a rework never starts from nothing.
  CHECK(string_at(rework, "/result/results/1/value/findings/0/title") == "The round did not pass");
  CHECK(string_at(rework, "/result/results/2/value/findings/0/detail") == "The check did not pass.");

  // A long text is cut first and then cleaned: the cut falls on a character boundary, and a control character past the limit is
  // never looked at. The texts are far over the 4 KB a byte-by-byte loop could clean inside one evaluation.
  auto const big     = std::string(20000, 'b') + "\\u0001" + std::string(20000, 'c');
  auto const accents = [] {
    auto text = std::string{};
    for (auto index = 0; index < 4000; ++index) {
      text += "\xc3\xa9";
    }
    return text;
  }();
  auto const cleaned = space.module(
      "clean_text", cases_of({R"({"a":"a\u0000b\u001bc\td\ne","b":100})", R"({"a":"   ","b":10,"c":"x"})",
                              std::format(R"({{"a":"{}","b":10}})", std::string(50, 'y')),
                              std::format(R"({{"a":"{}","b":15000}})", big), std::format(R"({{"a":"{}","b":7999}})", accents),
                              std::format(R"({{"a":"\u0001{}","b":100}})", std::string(30000, 'z')),
                              // Not UTF-8: only the ASCII stays, in a text too long for a loop over its bytes.
                              std::format(R"({{"a":"{}\u0002y","b":12000,"raw":[255,254,65]}})", std::string(10000, 'q'))}));
  CHECK(string_at(cleaned, "/result/results/0/value") == "abc\td\ne");
  CHECK(string_at(cleaned, "/result/results/2/value") == std::string(10, 'y'));
  CHECK(string_at(cleaned, "/result/results/3/value") == std::string(15000, 'b'));
  CHECK(string_at(cleaned, "/result/results/4/value").size() == 7998);
  CHECK(string_at(cleaned, "/result/results/5/value") == std::string(99, 'z'));
  CHECK(string_at(cleaned, "/result/results/6/value") == std::string(10000, 'q') + "yA");

  auto const pr = space.module(
      "render_pr",
      cases_of({
          R"({"a":{"prompt":"Fix the thing\nwith details","branch":"b","head":"abc","verdict":"escalated","reason":"out of rounds","rounds":2,"spend_usd":0.1234567,"acceptance":[{"name":"t","passed":false}],"steps":[{"id":"r1/one","passed":false}],"blocking":[{"scope":"plan","title":"Bad plan"}],"files":["a","b"]}})",
          R"({"a":{"prompt":"Done","branch":"b","head":"abc","verdict":"done","rounds":1,"spend_usd":0,"acceptance":[{"name":"t","passed":true}],"steps":[{"id":"r1/one","passed":true,"commit":"c1"}]}})",
      }));
  CHECK(string_at(pr, "/result/results/0/message").starts_with("## Escalated"));
  CHECK(string_at(pr, "/result/results/0/value") == "Fix the thing");
  CHECK(string_at(pr, "/result/results/0/message").contains("- failing check: t"));
  CHECK(string_at(pr, "/result/results/0/message").contains("- open blocking finding [plan]: Bad plan"));
  CHECK(string_at(pr, "/result/results/0/message").contains("USD): 0.1235"));
  CHECK_FALSE(string_at(pr, "/result/results/1/message").contains("Escalated"));
  CHECK(string_at(pr, "/result/results/1/message").contains("- r1/one: passed, commit c1"));
#endif
}

// The title is the first line of the prompt in at most 72 bytes. A cut falls between words and never inside a character.
TEST_CASE("the records the conductor writes are plain copies of the closed rows of the store", "[delivery][module][store]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  auto const finding =
      R"({"severity":"blocking","scope":"build","title":"T","detail":"D","path":"a.txt","line":3,"lens":"risk","extra":1})";
  auto const records = space.module(
      "store_review",
      cases_of({
          std::format(R"({{"a":{{"actor":"r@1","summary":"S","findings":[{}],"lenses":["risk"],"junk":true}},"b":4}})", finding),
          R"({"a":{"actor":"c@1","summary":"No review.","findings":[]},"b":-1})",
      }));
  CHECK(string_at(records, "/result/results/0/value/actor") == "r@1");
  CHECK(string_at(records, "/result/results/0/value/lenses/0") == "risk");
  CHECK(string_at(records, "/result/results/0/value/findings/0/lens") == "risk");
  CHECK_FALSE(has(records, "/result/results/0/value/findings/0/extra"));
  CHECK_FALSE(has(records, "/result/results/0/value/junk"));
  CHECK(int_at(records, "/result/results/0/value/files_changed") == 4);
  CHECK_FALSE(has(records, "/result/results/1/value/files_changed"));
  CHECK(has(records, "/result/results/1/value/findings"));

  auto const decisions = space.module(
      "store_decision",
      cases_of({
          std::format(
              R"({{"a":{{"action":"rework_build","reason":"two\u0001 checks","blocking":[{0},{0}],"acceptance":[{{"name":"c","passed":false,"detail":"x"}}],"steps":[{{"id":"s","passed":false,"failure":"checks_failed","checks":[]}}],"rework":{{"summary":"R","findings":[{0}]}}}}}})",
              finding),
          R"({"a":{"action":"escalate","reason":"","blocking":0}})",
      }));
  CHECK(string_at(decisions, "/result/results/0/value/reason") == "two checks");
  CHECK(int_at(decisions, "/result/results/0/value/blocking") == 2);
  CHECK_FALSE(has(decisions, "/result/results/0/value/acceptance/0/detail"));
  CHECK(string_at(decisions, "/result/results/0/value/steps/0/failure") == "checks_failed");
  CHECK_FALSE(has(decisions, "/result/results/0/value/rework/findings/0/lens"));
  CHECK(string_at(decisions, "/result/results/1/value/reason") == "no reason given");
  CHECK_FALSE(has(decisions, "/result/results/1/value/rework"));
#endif
}

TEST_CASE("the request the conductor records is a plain copy of its input, with the money in whole micro-USD",
          "[delivery][module][store]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space   = chain_bench{};
  auto const request = space.module(
      "store_request",
      cases_of({
          R"({"a":{"prompt":"P","shape":{"name":"n","instructions":"i","template":"t"},"spec_path":"s.md","branch":"b","max_rounds":3,"fix_rounds":0,"attempt_budget":100,"budget_usd":1.25,"max_call_usd":0.1,"lenses":["risk"],"block_on_major":true,"model":"x","junk":1}})",
          R"({"a":{"prompt":"P","shape":{"name":"n","instructions":"i","template":"t"},"spec_path":"s.md","branch":"b","max_rounds":2,"fix_rounds":1,"attempt_budget":4096,"budget_usd":20,"max_call_usd":0.5,"lenses":["correctness","coverage","risk"],"block_on_major":false}})",
      }));
  CHECK(string_at(request, "/result/results/0/value/prompt") == "P");
  CHECK(string_at(request, "/result/results/0/value/shape_name") == "n");
  CHECK(int_at(request, "/result/results/0/value/max_rounds") == 3);
  CHECK(int_at(request, "/result/results/0/value/budget_micro_usd") == 1'250'000);
  CHECK(int_at(request, "/result/results/0/value/max_call_micro_usd") == 100'000);
  CHECK(string_at(request, "/result/results/0/value/lenses/0") == "risk");
  CHECK_FALSE(has(request, "/result/results/0/value/model"));
  CHECK_FALSE(has(request, "/result/results/0/value/junk"));
  CHECK(int_at(request, "/result/results/1/value/budget_micro_usd") == 20'000'000);
  CHECK(string_at(request, "/result/results/1/value/lenses/2") == "risk");
#endif
}

TEST_CASE("the pull request title is cut at a word boundary on a UTF-8 character", "[delivery][module][title]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  auto const state = [](std::string_view prompt) {
    return std::format(
        R"({{"a":{{"prompt":{},"branch":"b","head":"abc","verdict":"done","rounds":1,"spend_usd":0,"acceptance":[],"steps":[]}}}})",
        quote(prompt));
  };
  auto const repeat = [](std::string_view unit, int count) {
    auto text = std::string{};
    for (auto index = 0; index < count; ++index) {
      text += unit;
    }
    return text;
  };
  auto const e_acute = std::string_view{"\xc3\xa9"};
  auto const titles  = space.module(
      "render_pr", cases_of({
                       // 97 bytes; byte 72 falls inside "every".
                       state("Write a troubleshooting reference for the delivery chain that lists every end code with its cause"),
                       // 75 bytes: the cut falls just after a word, so the word stays.
                       state(std::string(35, 'a') + " " + std::string(36, 'b') + " cc"),
                       // Exactly 72 bytes: nothing is cut.
                       state(std::string(35, 'a') + " " + std::string(36, 'b')),
                       // Byte 72 is the middle of a two-byte character of the last word: that word goes, whole.
                       state(repeat("word ", 13) + "ab" + repeat(e_acute, 4)),
                       // One word has no boundary: it is cut at 72 bytes, or on the character boundary before it.
                       state(std::string(100, 'x')),
                       state("a" + repeat(e_acute, 50)),
                       // Punctuation the cut leaves at the end goes with it.
                       state(std::string(66, 'w') + ", abcdefgh"),
                   }));
  CHECK(string_at(titles, "/result/results/0/value") == "Write a troubleshooting reference for the delivery chain that lists");
  CHECK(string_at(titles, "/result/results/1/value") == std::string(35, 'a') + " " + std::string(36, 'b'));
  CHECK(string_at(titles, "/result/results/2/value") == std::string(35, 'a') + " " + std::string(36, 'b'));
  CHECK(string_at(titles, "/result/results/3/value") == repeat("word ", 12) + "word");
  CHECK(string_at(titles, "/result/results/4/value") == std::string(72, 'x'));
  CHECK(string_at(titles, "/result/results/5/value") == "a" + repeat(e_acute, 35));
  CHECK(string_at(titles, "/result/results/6/value") == std::string(66, 'w'));
#endif
}

TEST_CASE("the paths of a snapshot come before its diff in a gate text, and a snapshot a gate cannot list is named",
          "[delivery][module][paths]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = chain_bench{};
  auto const files = [](int count, std::size_t width) {
    auto text = std::string{"["};
    for (auto index = 0; index < count; ++index) {
      auto const name = std::format("dir/f{:03}-", index);
      text += std::format(R"({}{{"path":"{}","status":"A","added":1,"removed":0}})", index == 0 ? "" : ",",
                          name + std::string(width - name.size(), 'p'));
    }
    return text + "]";
  };
  auto const snapshot = [&](int count, std::size_t width, std::size_t diff) {
    return std::format(R"({{"base_commit":"{}","head":"{}","files":{},"diff":"{}","truncated":true}})", std::string(40, 'a'),
                       std::string(40, 'b'), files(count, width), std::string(diff, 'd'));
  };
  // 64 paths of 100 bytes with a 32 KiB diff and a 20,000-byte text before them, in a gate of 15,000 bytes.
  auto const gate = space.module(
      "render_gate", cases_of({std::format(R"({{"a":{{"before":"{}","snapshot":{}}},"b":15000}})", std::string(20000, 'w'),
                                           snapshot(64, 100, 32000)),
                               std::format(R"({{"a":{{"before":"Approve?","snapshot":{}}},"b":15000}})", snapshot(65, 20, 10))}));
  auto const text = string_at(gate, "/result/results/0/value");
  CHECK(text.size() <= 15000);
  for (auto index = 0; index < 64; ++index) {
    CAPTURE(index);
    CHECK(text.contains(std::format("dir/f{:03}-", index)));
  }
  CHECK(text.find("dir/f063-") < text.find("dddd"));
  CHECK_FALSE(has(gate, "/result/results/1/value"));
  CHECK(string_at(gate, "/result/results/1/message").contains("too_many_paths"));

  auto const problems = space.module("listing_problem", cases_of({std::format(R"({{"a":{}}})", snapshot(64, 100, 10)),
                                                                  std::format(R"({{"a":{}}})", snapshot(65, 20, 10)),
                                                                  std::format(R"({{"a":{}}})", snapshot(2, 101, 10))}));
  CHECK_FALSE(has(problems, "/result/results/0/value"));
  CHECK(string_at(problems, "/result/results/1/value") == "too_many_paths");
  CHECK(string_at(problems, "/result/results/2/value") == "path_not_listable");

  // The pull request text names every path, whatever the steps and findings before it hold.
  auto const names = [] {
    auto text = std::string{"["};
    for (auto index = 0; index < 64; ++index) {
      text += std::format("{}\"{}\"", index == 0 ? "" : ",", std::format("dir/f{:03}-", index) + std::string(88, 'p'));
    }
    return text + "]";
  }();
  auto const steps = [] {
    auto text = std::string{"["};
    for (auto index = 0; index < 64; ++index) {
      text += std::format(R"({}{{"id":"r1/{}","passed":false}})", index == 0 ? "" : ",",
                          std::string(60, 's') + std::to_string(index));
    }
    return text + "]";
  }();
  auto const pr = space.module(
      "render_pr",
      cases_of({std::format(
          R"({{"a":{{"prompt":"P","branch":"b","head":"abc","verdict":"escalated","reason":"{}","rounds":1,"spend_usd":0,"acceptance":[],"steps":{},"files":{},"plan_summary":"{}","review_summary":"{}"}}}})",
          std::string(900, 'r'), steps, names, std::string(1400, 'x'), std::string(1400, 'y'))}));
  auto const body = string_at(pr, "/result/results/0/message");
  CHECK(body.size() <= 14000);
  for (auto index = 0; index < 64; ++index) {
    CAPTURE(index);
    CHECK(body.contains(std::format("dir/f{:03}-", index)));
  }
#endif
}
