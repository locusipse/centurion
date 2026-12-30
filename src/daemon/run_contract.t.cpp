// The run contract other programs build against (docs/run-contract.md), over a served daemon's socket as such a program
// reaches it: the fields of `centurion.run.get` and of an answer, the error codes, a delegated actor's limits and a
// follow that resumes. A field added, removed or renamed fails here; change the document with it.

#include <catch2/catch_test_macros.hpp>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

import std;
import centurion.daemon;
import centurion.engine.client;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.wire;
import centurion.store;

namespace {

namespace daemon = centurion::daemon;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace json   = centurion::engine::json;
namespace store  = centurion::store;
namespace wire   = centurion::engine::wire;

using namespace std::chrono_literals;

/// A short directory for a database, so its socket path fits; no home or variable of the person's is read.
class space {
  fs::path _root;

public:
  space() {
    auto pattern = std::string{"/tmp/crc-XXXXXX"};
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    ::unsetenv("CENTURION_STORE");
  }
  space(space const&)                    = delete;
  auto operator=(space const&) -> space& = delete;
  ~space() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }
  [[nodiscard]] auto database() const -> fs::path {
    return _root / "c.db";
  }
};

auto run_daemon(fs::path const& database, std::vector<std::string> words) -> int {
  auto composed = daemon::compose(database);
  REQUIRE(composed.has_value());
  auto application = daemon::make_application(composed->options_);
  REQUIRE(application.has_value());
  words.insert(words.begin(), {"centuriond", "--database", database.string()});
  auto pointers = std::vector<char const*>{};
  for (auto const& word : words) {
    pointers.push_back(word.c_str());
  }
  auto out = std::ostringstream{};
  auto err = std::ostringstream{};
  return application->run(pointers, out, err);
}

/// One connection as a program that knows only the protocol holds it: frames in, messages out.
class peer {
  int                _descriptor{-1};
  wire::frame_reader _reader{};
  std::uint64_t      _next{1};

public:
  peer(fs::path const& database, std::string scope) {
    auto const socket = engine::client::daemon_socket(database);
    for (auto tries = 0; tries < 500; ++tries) {
      _descriptor = ::socket(AF_UNIX, SOCK_STREAM, 0);
      REQUIRE(_descriptor >= 0);
      auto address       = ::sockaddr_un{};
      address.sun_family = AF_UNIX;
      std::ranges::copy(socket.string(), address.sun_path);
      if (::connect(_descriptor, reinterpret_cast<::sockaddr const*>(&address), sizeof address) == 0) {
        send(wire::hello{.protocols_ = {1}, .client_ = "contract-test", .scope_ = std::move(scope)});
        auto const welcome = next();
        REQUIRE(welcome.has_value());
        REQUIRE(std::holds_alternative<wire::welcome>(*welcome));
        return;
      }
      ::close(_descriptor);
      std::this_thread::sleep_for(20ms);
    }
    FAIL("no daemon answered on " << socket);
  }
  peer(peer const&)                    = delete;
  auto operator=(peer const&) -> peer& = delete;
  ~peer() {
    ::close(_descriptor);
  }

  auto send(wire::client_message const& message) -> void {
    auto body = wire::encode(message);
    REQUIRE(body.has_value());
    auto frame = wire::encode_frame(*body);
    REQUIRE(frame.has_value());
    REQUIRE(::send(_descriptor, frame->data(), frame->size(), 0) == static_cast<::ssize_t>(frame->size()));
  }

  auto next(std::chrono::milliseconds wait = 30s) -> std::optional<wire::server_message> {
    auto const deadline = std::chrono::steady_clock::now() + wait;
    while (true) {
      auto body = _reader.next();
      REQUIRE(body.has_value());
      if (*body) {
        auto message = wire::parse_server_message(**body);
        REQUIRE(message.has_value());
        return std::move(*message);
      }
      auto const left =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
      auto ready = ::pollfd{.fd = _descriptor, .events = POLLIN, .revents = 0};
      if (left <= 0 || ::poll(&ready, 1, static_cast<int>(left)) <= 0) {
        return std::nullopt;
      }
      auto       buffer = std::array<char, 4096>{};
      auto const read   = ::read(_descriptor, buffer.data(), buffer.size());
      if (read <= 0) {
        return std::nullopt;
      }
      _reader.feed(std::string_view{buffer.data(), static_cast<std::size_t>(read)});
    }
  }

  auto request(std::string_view op, std::string args) -> std::uint64_t {
    auto const id = _next++;
    send(wire::request{.id_ = id, .op_ = std::string{op}, .args_json_ = std::move(args)});
    return id;
  }

  auto call(std::string_view op, std::string args) -> std::expected<std::string, wire::failure> {
    auto const id      = request(op, std::move(args));
    auto const message = next();
    REQUIRE(message.has_value());
    REQUIRE(std::holds_alternative<wire::response>(*message));
    auto const& response = std::get<wire::response>(*message);
    REQUIRE(response.id_ == id);
    return response.outcome_;
  }

  auto ok(std::string_view op, std::string args) -> std::string {
    auto reply = call(op, std::move(args));
    INFO(op << ": " << (reply ? *reply : reply.error().message_ + " " + reply.error().details_json_));
    REQUIRE(reply.has_value());
    return std::move(*reply);
  }

  /// The refusal's code and `details.reason`, as `code/reason`.
  auto refused(std::string_view op, std::string args) -> std::string {
    auto const reply = call(op, std::move(args));
    INFO(op << ": " << (reply ? *reply : reply.error().message_));
    REQUIRE_FALSE(reply.has_value());
    auto details = json::document::parse(reply.error().details_json_);
    REQUIRE(details.has_value());
    auto const found  = details->root().at_key("reason");
    auto const reason = found ? found->get<std::string>().value_or("") : std::string{};
    return std::format("{}/{}", wire::to_string(reply.error().code_), reason);
  }
};

auto parsed(std::string_view text) -> json::document {
  auto document = json::document::parse(text);
  REQUIRE(document.has_value());
  return std::move(*document);
}

auto string_at(std::string_view text, std::string_view pointer) -> std::string {
  auto const document = parsed(text);
  auto const found    = document.at_pointer(pointer);
  REQUIRE(found.has_value());
  return found->get<std::string>().value_or("");
}

auto number_at(std::string_view text, std::string_view pointer) -> std::uint64_t {
  auto const document = parsed(text);
  auto const found    = document.at_pointer(pointer);
  REQUIRE(found.has_value());
  return found->get<std::uint64_t>().value_or(0);
}

/// The object's keys at @p pointer, in the order sent.
auto keys_at(std::string_view text, std::string_view pointer) -> std::vector<std::string> {
  auto const document = parsed(text);
  auto const found    = document.at_pointer(pointer);
  REQUIRE(found.has_value());
  auto const members = found->get_object();
  REQUIRE(members.has_value());
  auto keys = std::vector<std::string>{};
  for (auto const member : *members) {
    keys.emplace_back(member.key_);
  }
  return keys;
}

/// A question with choices, one with free text, then an approval, then the result.
constexpr auto manifest = std::string_view{
    R"({"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{"required":{}},"options":{},"steps":[],"gates":[],"children":[],"effects":{"writes":[],"never":[]},"slots":[],"pools":{},"name":"contract-gates","version":1,"entry":"main.lua","lua_version":"5.5",)"
    R"("engine_version":"lua-5.5-v11","input_contract":{"schema_version":1,"additional_properties":false,"required":{}},)"
    R"("authorized_principals":["local"],)"
    R"("needs":[{"capability":"store.put","limits":{"records":["gate","gate_settlement"]}},)"
    R"({"capability":"store.read","limits":{"records":["gate_answer"]}}]})"};

constexpr auto script = std::string_view{R"lua(local wf = require("centurion.workflow")
local colour = wf.ask("colour", "Which colour?", { choices = { "red", "blue" } })
local why = wf.ask("why", "Why that one?")
local shipped = wf.gate("ship", "Ship it?")
return wf.finish({ colour = colour, why = why, shipped = shipped })
)lua"};

/// Installs the bundle into @p database before any daemon serves it: only an installed bundle may record a gate.
void install(fs::path const& database) {
  auto const folder = database.parent_path() / "bundles" / "contract-gates";
  fs::create_directories(folder);
  std::ofstream{folder / "bundle.json"} << manifest;
  std::ofstream{folder / "main.lua"} << script;
  auto composed = daemon::compose(database);
  REQUIRE(composed.has_value());
  auto opened = engine::runtime::runtime::open(composed->options_);
  REQUIRE(opened.has_value());
  REQUIRE(engine::runtime::install_bundles(
              opened->bundles(), folder.parent_path(), [&] { return opened->new_identifier(); }, engine::runtime::utc_now(),
              opened->lua_modules())
              .has_value());
}

auto start(peer& owner, std::string_view key) -> std::string {
  return string_at(owner.ok("run.start_bundle", std::format(R"({{"bundle":"contract-gates","request_key":"{}"}})", key)),
                   "/run/id");
}

auto view(peer& caller, std::string_view run) -> std::string {
  return caller.ok(daemon::run_get_operation, std::format(R"({{"run_id":"{}"}})", run));
}

/// Waits for the run to show the gate @p name and to wait for its answer. The reply is not one transaction: the run is
/// read before its gates, so one reply may show the gate beside the status the run had before it asked.
auto wait_for_gate(peer& caller, std::string_view run, std::string_view name) -> std::string {
  for (auto tries = 0; tries < 1500; ++tries) {
    auto seen = view(caller, run);
    if (seen.contains(std::format(R"("name":"{}")", name)) && string_at(seen, "/status") == "waiting_user") {
      return seen;
    }
    std::this_thread::sleep_for(20ms);
  }
  FAIL("the run never asked " << name << ": " << view(caller, run));
  std::unreachable();
}

auto wait_for_end(peer& caller, std::string_view run) -> std::string {
  for (auto tries = 0; tries < 1500; ++tries) {
    auto seen = view(caller, run);
    if (seen.contains(R"("ended":true)")) {
      return seen;
    }
    std::this_thread::sleep_for(20ms);
  }
  FAIL("the run never ended: " << view(caller, run));
  std::unreachable();
}

auto answer_args(std::string_view target, std::string_view member, std::string_view value, std::string_view key) -> std::string {
  return std::format(R"({{"target":"{}","{}":"{}","request_key":"{}"}})", target, member, value, key);
}

/// Follows @p run after @p after on a connection of its own, and returns the sequences of the next @p count events.
auto follow(fs::path const& database, std::string_view run, std::uint64_t after, std::size_t count)
    -> std::vector<std::uint64_t> {
  peer follower{database, "local"};
  follower.request("run.follow", std::format(R"({{"run_id":"{}","after_sequence":{},"until_settled":false}})", run, after));
  auto seen = std::vector<std::uint64_t>{};
  while (seen.size() < count) {
    auto const message = follower.next();
    REQUIRE(message.has_value());
    REQUIRE(std::holds_alternative<wire::event>(*message));
    seen.push_back(number_at(std::get<wire::event>(*message).data_json_, "/sequence"));
  }
  return seen;
}

/// Who gave the answer the gate @p key of the root run @p run was settled by, and from where, as `name delegated source`.
auto origin_of(fs::path const& database, std::string_view run, std::string_view key) -> std::string {
  auto const where = store::environment_location(database);
  REQUIRE(where.has_value());
  auto opened = store::open_reader(*where, store::identity_of(database));
  REQUIRE(opened.has_value());
  REQUIRE(opened->has_value());
  auto& connection = (*opened)->connection_;
  auto  settled    = store::get_gate_settlement(connection, run, run, key);
  REQUIRE(settled.has_value());
  REQUIRE(settled->has_value());
  auto const& answer = (**settled).content_.answer_id_;
  REQUIRE(answer.has_value());
  auto const origin = store::get_answer_origin(connection, run, run, key, *answer);
  REQUIRE(origin.has_value());
  REQUIRE(origin->has_value());
  return std::format("{} {} {}", (**origin).actor_name_, (**origin).delegated_, (**origin).source_);
}

/// Writes the progress row of a running model turn of the root run @p run, as a turn's capability does; @p running false
/// ends it.
void show_turn(fs::path const& database, std::string const& run, bool running) {
  auto const where = store::environment_location(database);
  REQUIRE(where.has_value());
  auto opened = store::open_writer(*where, store::identity_of(database));
  REQUIRE(opened.has_value());
  auto row           = store::turn_progress_row{};
  row.run_id_        = run;
  row.caller_run_id_ = run;
  row.activity_id_   = "activity-1";
  row.attempt_id_    = "attempt-1";
  row.model_         = "sonnet";
  row.vendor_        = "claude";
  row.output_tokens_ = 120;
  if (running) {
    REQUIRE(store::put_turn_progress(*opened, row).has_value());
  } else {
    REQUIRE(store::end_turn_progress(*opened, {.run_id_        = row.run_id_,
                                               .caller_run_id_ = row.caller_run_id_,
                                               .activity_id_   = row.activity_id_,
                                               .attempt_id_    = row.attempt_id_})
                .has_value());
  }
}

/// Serves a database until the end of the scope, then stops the daemon.
class serving {
  fs::path     _database;
  std::jthread _thread;

public:
  explicit serving(fs::path database)
      : _database(std::move(database)), _thread([this] { static_cast<void>(run_daemon(_database, {"serve"})); }) {
  }
  serving(serving const&)                    = delete;
  auto operator=(serving const&) -> serving& = delete;
  ~serving() {
    try {
      static_cast<void>(run_daemon(_database, {"serve", "stop", "--timeout", "20"}));
    } catch (...) { // NOLINT(bugprone-empty-catch): nothing more can be done for a daemon that did not stop.
    }
  }
};

} // namespace

TEST_CASE("the run contract: a run read by its id, answered by grant, and followed without a gap", "[daemon][contract]") {
  space const here;
  install(here.database());
  serving const daemon_up{here.database()};
  peer          owner{here.database(), "local"};
  peer          chat{here.database(), "chat"};
  peer          stranger{here.database(), "stranger"};
  owner.ok("centurion.actor.add",
           R"({"kind":"person","name":"chat","principal":"chat","acts_for":"local","request_key":"add-chat"})");
  // A delegated actor can hold nothing that gives authority.
  CHECK(owner.refused("centurion.actor.grant", R"({"name":"chat","actions":["gate.answer"],"request_key":"grant-none"})")
            .starts_with("invalid/"));

  auto const run   = start(owner, "start-1");
  auto const asked = wait_for_gate(owner, run, "colour");
  CHECK(keys_at(asked, "") == std::vector<std::string>{"format", "run_id", "root_run_id", "parent_run_id", "status", "ended",
                                                       "last_event_sequence", "step", "turns", "result", "error", "runs",
                                                       "gates"});
  CHECK(string_at(asked, "/format") == "centurion.run.v1");
  CHECK(string_at(asked, "/status") == "waiting_user");
  CHECK(keys_at(asked, "/step") == std::vector<std::string>{"key", "event"});
  CHECK(keys_at(asked, "/runs/0") == std::vector<std::string>{"run_id", "parent_run_id", "status", "last_event_sequence"});
  CHECK(keys_at(asked, "/gates/0") == std::vector<std::string>{"interaction_id", "run_id", "key", "name", "kind", "prompt",
                                                               "send", "choices", "publishes", "may_answer", "opened_at_ms"});
  CHECK(string_at(asked, "/gates/0/kind") == "question");
  CHECK(string_at(asked, "/gates/0/send") == "answer");
  CHECK(string_at(asked, "/gates/0/prompt") == "Which colour?");
  CHECK(string_at(asked, "/gates/0/choices/1") == "blue");
  CHECK(asked.contains(R"("may_answer":true)"));
  auto const question     = string_at(asked, "/gates/0/interaction_id");
  auto const question_key = string_at(asked, "/gates/0/key");
  show_turn(here.database(), run, true);
  auto const busy = view(owner, run);
  CHECK(keys_at(busy, "/turns/0") ==
        std::vector<std::string>{"run_id", "vendor", "model", "output_tokens", "started_at_ms", "last_event_at_ms"});
  CHECK(number_at(busy, "/turns/0/output_tokens") == 120);
  show_turn(here.database(), run, false);

  // A delegated actor without the grant, a principal with no actor, and the engine's own routes.
  CHECK(view(chat, run).contains(R"("may_answer":false)"));
  CHECK(chat.refused(daemon::gate_answer_operation, answer_args(question, "answer", "blue", "a-1")) == "invalid/not_granted");
  CHECK(
      stranger.refused(daemon::gate_answer_operation, answer_args(question, "answer", "blue", "s-1")).starts_with("not_found/"));
  CHECK(stranger.refused(daemon::run_get_operation, std::format(R"({{"run_id":"{}"}})", run)).starts_with("not_found/"));
  for (auto* caller : {&owner, &chat}) {
    CHECK(caller
              ->refused("interaction.answer",
                        std::format(R"({{"interaction_id":"{}","answer":"x","request_key":"e-1"}})", question))
              .starts_with("unsupported/"));
    CHECK(caller->refused("run.signal", std::format(R"({{"run_id":"{}","name":"spec.ready","request_key":"e-2"}})", run))
              .starts_with("unsupported/"));
  }

  owner.ok("centurion.actor.grant", R"({"name":"chat","actions":["question.answer"],"request_key":"grant-chat"})");
  CHECK(view(chat, run).contains(R"("may_answer":true)"));
  CHECK(chat.refused(daemon::gate_answer_operation, answer_args(question, "answer", "green", "a-2")) == "invalid/not_a_choice");
  CHECK(chat.refused(daemon::gate_answer_operation, answer_args(question, "decision", "approve", "a-3")) == "invalid/wrong_kind");

  auto const answered = chat.ok(daemon::gate_answer_operation, answer_args(question, "answer", "blue", "a-4"));
  CHECK(keys_at(answered, "") == std::vector<std::string>{"id", "run_id", "gate", "kind", "answer_id", "decision", "outcome",
                                                          "resolved", "released", "actor", "grant"});
  CHECK(keys_at(answered, "/actor") == std::vector<std::string>{"kind", "name"});
  CHECK(string_at(answered, "/actor/name") == "chat");
  CHECK(string_at(answered, "/grant") == "question.answer");
  CHECK(string_at(answered, "/outcome") == "answered");
  // A lost reply: the same request again. Another request is a second answer.
  auto const again = chat.ok(daemon::gate_answer_operation, answer_args(question, "answer", "blue", "a-4"));
  CHECK(string_at(again, "/outcome") == "replayed");
  CHECK(again.contains(R"("gate":null)"));
  CHECK(chat.refused(daemon::gate_answer_operation, answer_args(question, "answer", "red", "a-4")) == "conflict/record_conflict");
  CHECK(chat.refused(daemon::gate_answer_operation, answer_args(question, "answer", "red", "a-5")) ==
        "conflict/already_answered");
  CHECK(owner.refused(daemon::gate_answer_operation, answer_args(question, "answer", "red", "o-1")) ==
        "conflict/already_answered");

  auto const free_view = wait_for_gate(owner, run, "why");
  CHECK(free_view.contains(R"("choices":[])"));
  auto const free_text = string_at(free_view, "/gates/0/interaction_id");
  auto const free_key  = string_at(free_view, "/gates/0/key");
  owner.ok(daemon::gate_answer_operation, answer_args(free_text, "answer", "Like the sea.", "o-why"));

  auto const approval_view = wait_for_gate(owner, run, "ship");
  auto const approval_key  = string_at(approval_view, "/gates/0/key");
  CHECK(string_at(approval_view, "/gates/0/kind") == "approval");
  CHECK(string_at(approval_view, "/gates/0/send") == "decision");
  CHECK(string_at(approval_view, "/gates/0/choices/0") == "approve");
  auto const approval = string_at(approval_view, "/gates/0/interaction_id");
  CHECK(approval != question);
  CHECK(view(chat, run).contains(R"("may_answer":false)"));
  CHECK(chat.refused(daemon::gate_answer_operation, answer_args(approval, "decision", "approve", "a-6")) ==
        "invalid/approval_needs_person");
  CHECK(chat.refused(daemon::gate_answer_operation, answer_args(approval, "decision", "reject", "a-7")) ==
        "invalid/approval_needs_person");
  CHECK(chat.refused(daemon::gate_answer_operation, answer_args(approval, "answer", "yes", "a-8")) ==
        "invalid/approval_needs_person");
  CHECK(chat.refused("centurion.steer", std::format(R"({{"run_id":"{}","note":"approve it","request_key":"a-9"}})", run)) ==
        "invalid/not_granted");
  // The question's asking never lands on the approval that followed it.
  CHECK(owner.refused(daemon::gate_answer_operation, answer_args(question, "answer", "red", "o-2")) ==
        "conflict/already_answered");

  auto const approved = owner.ok(daemon::gate_answer_operation, answer_args(approval, "decision", "approve", "o-3"));
  CHECK(string_at(approved, "/kind") == "approval");
  CHECK(string_at(approved, "/actor/name") == "owner");

  auto const ended = wait_for_end(owner, run);
  CHECK(string_at(ended, "/status") == "completed");
  CHECK(string_at(ended, "/result/result/colour") == "blue");
  CHECK(string_at(ended, "/result/result/why") == "Like the sea.");
  // The store says who answered and from where, for a question and for an approval.
  CHECK(origin_of(here.database(), run, question_key) == "chat true daemon");
  CHECK(origin_of(here.database(), run, free_key) == "owner false daemon");
  CHECK(origin_of(here.database(), run, approval_key) == "owner false daemon");
  CHECK(ended.contains(R"("gates":[])"));
  CHECK(view(chat, run) == ended);

  // An answer to a run that ended without one.
  auto const other   = start(owner, "start-2");
  auto const pending = string_at(wait_for_gate(owner, other, "colour"), "/gates/0/interaction_id");
  // A request key answers one gate: on another pending one it is refused, whoever sends it.
  CHECK(chat.refused(daemon::gate_answer_operation, answer_args(pending, "answer", "blue", "a-4")) == "conflict/record_conflict");
  CHECK(owner.refused(daemon::gate_answer_operation, answer_args(pending, "answer", "blue", "o-3")) ==
        "conflict/record_conflict");
  // A key another operation used is the same refusal, and the gate still waits.
  CHECK(owner.refused(daemon::gate_answer_operation, answer_args(pending, "answer", "blue", "start-1")) ==
        "conflict/record_conflict");
  CHECK(view(owner, other).contains(pending));
  owner.ok("run.cancel", std::format(R"({{"run_id":"{}","request_key":"cancel-2"}})", other));
  wait_for_end(owner, other);
  CHECK(owner.refused(daemon::gate_answer_operation, answer_args(pending, "answer", "red", "o-4")) == "conflict/run_ended");

  // Following: stop part way, resume from the cursor on a new connection, and see every sequence once.
  auto const last = number_at(ended, "/last_event_sequence");
  REQUIRE(last > 3);
  auto       seen = follow(here.database(), run, 0, 3);
  auto const rest = follow(here.database(), run, seen.back(), static_cast<std::size_t>(last - seen.back()));
  seen.insert(seen.end(), rest.begin(), rest.end());
  CHECK(seen == std::ranges::to<std::vector<std::uint64_t>>(std::views::iota(std::uint64_t{1}, last + 1)));
}

namespace {

/// Installs a bundle that needs to read the folder `work` beside the database, which is a git work tree.
void install_reader(fs::path const& database) {
  auto const work = database.parent_path() / "work";
  fs::create_directories(work / ".git");
  auto const folder = database.parent_path() / "bundles" / "reads";
  fs::create_directories(folder);
  std::ofstream{folder / "bundle.json"}
      << R"({"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{"required":{}},"options":{},"steps":[],"gates":[],"children":[],"effects":{"writes":[],"never":[]},"slots":[],"pools":{},"name":"reads","version":1,"entry":"main.lua","lua_version":"5.5","engine_version":"lua-5.5-v11","input_contract":{"schema_version":1,"additional_properties":false,"required":{}},"authorized_principals":["local"],"needs":[{"capability":"workspace.read","limits":{"repository":")"
      << work.string() << R"("}}]})";
  std::ofstream{folder / "main.lua"} << "return require(\"centurion.workflow\").finish({ done = true })\n";
  auto composed = daemon::compose(database);
  REQUIRE(composed.has_value());
  auto opened = engine::runtime::runtime::open(composed->options_);
  REQUIRE(opened.has_value());
  REQUIRE(engine::runtime::install_bundles(
              opened->bundles(), folder.parent_path(), [&] { return opened->new_identifier(); }, engine::runtime::utc_now(),
              opened->lua_modules())
              .has_value());
}

void retire_reader(fs::path const& database) {
  auto composed = daemon::compose(database);
  REQUIRE(composed.has_value());
  auto opened = engine::runtime::runtime::open(composed->options_);
  REQUIRE(opened.has_value());
  REQUIRE(opened->bundles().retire("reads", 1, engine::runtime::utc_now()).has_value());
}

auto start_reader(peer& owner, std::string_view key) -> std::string {
  return string_at(owner.ok("run.start_bundle", std::format(R"({{"bundle":"reads","request_key":"{}"}})", key)), "/run/id");
}

auto text_of(fs::path const& file) -> std::string {
  auto in = std::ifstream{file};
  return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

} // namespace

TEST_CASE("a held start is shown as a gate and answered through the daemon", "[daemon][contract][grant_list]") {
  space const here;
  auto const  home   = here.database().parent_path();
  auto const  before = std::string{std::getenv("CENTURION_HOME") == nullptr ? "" : std::getenv("CENTURION_HOME")};
  ::setenv("CENTURION_HOME", home.c_str(), 1);
  auto const config = home / "config.toml";
  install_reader(here.database());
  {
    serving const daemon_up{here.database()};
    peer          owner{here.database(), "local"};
    peer          chat{here.database(), "chat"};
    owner.ok("centurion.actor.add",
             R"({"kind":"person","name":"chat","principal":"chat","acts_for":"local","request_key":"add-chat"})");

    // Refused first, so that nothing is listed yet.
    auto const refused = start_reader(owner, "start-1");
    auto const asked   = wait_for_gate(owner, refused, "grants");
    CHECK(string_at(asked, "/gates/0/key") == "start.grants");
    CHECK(string_at(asked, "/gates/0/kind") == "approval");
    CHECK(string_at(asked, "/gates/0/send") == "decision");
    CHECK(string_at(asked, "/gates/0/prompt").contains("  to work in the folder  " + (home / "work").string() + "\n"));
    auto const gate = string_at(asked, "/gates/0/interaction_id");
    CHECK(owner.refused("interaction.answer", std::format(R"({{"interaction_id":"{}","answer":"x","request_key":"e-1"}})", gate))
              .starts_with("unsupported/"));
    CHECK(chat.refused(daemon::gate_answer_operation, answer_args(gate, "decision", "approve", "c-1")) ==
          "invalid/approval_needs_person");
    owner.ok(daemon::gate_answer_operation, answer_args(gate, "decision", "reject", "a-1"));
    auto const failed = wait_for_end(owner, refused);
    CHECK(failed.contains("grant_refused"));
    CHECK_FALSE(fs::exists(config));

    auto const run      = start_reader(owner, "start-2");
    auto const question = string_at(wait_for_gate(owner, run, "grants"), "/gates/0/interaction_id");
    // A list that cannot be written approves nothing, and the question can be answered again.
    {
      std::ofstream{config};
    }
    fs::permissions(config, fs::perms::owner_read);
    CHECK(owner.refused(daemon::gate_answer_operation, answer_args(question, "decision", "approve", "a-ro")) ==
          "internal/list_not_written");
    CHECK(string_at(view(owner, run), "/status") == "waiting_user");
    CHECK(text_of(config).empty());
    fs::permissions(config, fs::perms::owner_read | fs::perms::owner_write);

    auto const answered = owner.ok(daemon::gate_answer_operation, answer_args(question, "decision", "approve", "a-2"));
    CHECK(string_at(answered, "/outcome") == "answered");
    CHECK(string_at(answered, "/run_id") == run);
    CHECK(wait_for_end(owner, run).contains(R"("status":"completed")"));
    CHECK(text_of(config).contains("[grant_folder.\"reads work\"]\npath = \"" + (home / "work").string() +
                                   "\"\nworkflow = \"reads@1\"\n"));
    // A lost reply, sent again.
    auto const again = owner.ok(daemon::gate_answer_operation, answer_args(question, "decision", "approve", "a-2"));
    CHECK(string_at(again, "/outcome") == "replayed");

    auto const next = start_reader(owner, "start-3");
    CHECK(wait_for_end(owner, next).contains(R"("status":"completed")"));

    // A run that cannot be admitted after the yes: the lines are in the list, and the answer says how to take them out.
    fs::remove(config);
    auto const late       = start_reader(owner, "start-4");
    auto const late_asked = string_at(wait_for_gate(owner, late, "grants"), "/gates/0/interaction_id");
    retire_reader(here.database());
    auto const kept = owner.call(daemon::gate_answer_operation, answer_args(late_asked, "decision", "approve", "a-4"));
    REQUIRE_FALSE(kept.has_value());
    INFO(kept.error().message_);
    CHECK(kept.error().details_json_.contains("still_held"));
    CHECK(kept.error().message_.contains("are in " + config.string()));
    CHECK(kept.error().message_.contains("centurion grant remove <label>"));
    CHECK(text_of(config).contains(" work\"]\n"));
  }
  before.empty() ? ::unsetenv("CENTURION_HOME") : ::setenv("CENTURION_HOME", before.c_str(), 1);
}
