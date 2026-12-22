// Centurion's telemetry against a fake OTLP collector on loopback: nothing is sent without an endpoint; a
// refused endpoint installs nothing; a write operation's log record reaches the collector with its run and its trace and
// span ids; a refused operation logs its actor, grant and code; a capability call gets its span and the agent's usage
// metrics; and a planted prompt, gate reason and steering note appear nowhere in what was posted.
#include <catch2/catch_test_macros.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sqlite3.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

import std;
import centurion.capability;
import centurion.daemon;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.log;
import centurion.engine.store;
import centurion.engine.telemetry;
import centurion.engine.wire;
import centurion.capabilities.agent_capability;
import centurion.capabilities.agent_run;
import centurion.capabilities.call_processes;
import centurion.capabilities.git_sandbox;
import centurion.capabilities.state_store;
import centurion.capabilities.model_call_record;
import centurion.capabilities.store_capability;
import centurion.capabilities.telemetry;
import centurion.capabilities.turn_capability;
import centurion.store;

namespace {

namespace daemon = centurion::daemon;
namespace store  = centurion::store;
namespace wire   = centurion::engine::wire;
namespace json   = centurion::engine::json;
namespace otel   = centurion::engine::telemetry;
namespace cap    = centurion::engine::capability;
namespace tel    = centurion::capabilities::telemetry;
namespace record = centurion::capabilities::model_call_record;
namespace fs     = std::filesystem;

// A test double enforces nothing, so it is declared open.
auto as_open(std::shared_ptr<cap::capability> implementation) -> std::shared_ptr<centurion::capability::declared_capability> {
  return centurion::capability::declare(std::move(implementation),
                                        centurion::capability::admission::open("a test double that enforces nothing"));
}

constexpr auto planted = std::string_view{"PLANTED-a8f3c1-do-not-export"};
/// A directory name the test puts in a store's path, so that an error naming the path names it.
constexpr auto planted_path = std::string_view{"PLANTED-path-4d2e91"};
constexpr auto root         = std::string_view{"01980000-0000-7000-8000-0000000000ab"};

/// One request the fake collector received.
struct received {
  std::string path_;
  std::string body_;
};

/// A minimal HTTP/1.1 collector on 127.0.0.1 that records each request and answers 200.
class fake_collector {
  int                   _listener{-1};
  std::uint16_t         _port{};
  std::atomic<bool>     _stop{false};
  std::atomic<int>      _connections{0};
  std::mutex            _mutex;
  std::vector<received> _requests;
  std::thread           _thread;

  static auto content_length(std::string_view head) -> std::size_t {
    auto lowered = std::string{head};
    std::ranges::transform(lowered, lowered.begin(),
                           [](unsigned char letter) { return static_cast<char>(std::tolower(letter)); });
    auto const at = lowered.find("\r\ncontent-length:");
    if (at == std::string::npos) {
      return 0;
    }
    return static_cast<std::size_t>(std::stoul(std::string{head.substr(at + 17)}));
  }

  auto serve(int connection) -> void {
    auto data       = std::string{};
    auto buffer     = std::array<char, 4096>{};
    auto header_end = std::string::npos;
    auto length     = std::size_t{};
    while (true) {
      if (header_end == std::string::npos) {
        header_end = data.find("\r\n\r\n");
        if (header_end != std::string::npos) {
          length = content_length(std::string_view{data}.substr(0, header_end + 2));
        }
      }
      if (header_end != std::string::npos && data.size() >= header_end + 4 + length) {
        break;
      }
      auto const count = ::recv(connection, buffer.data(), buffer.size(), 0);
      if (count <= 0) {
        return;
      }
      data.append(buffer.data(), static_cast<std::size_t>(count));
    }
    auto const first = data.substr(0, data.find("\r\n"));
    auto const from  = first.find(' ') + 1;
    auto item = received{.path_ = first.substr(from, first.find(' ', from) - from), .body_ = data.substr(header_end + 4, length)};
    auto const reply = std::string{"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}"};
    ::send(connection, reply.data(), reply.size(), 0);
    auto const lock = std::scoped_lock{_mutex};
    _requests.push_back(std::move(item));
  }

public:
  fake_collector() {
    _listener = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(_listener >= 0);
    auto address            = sockaddr_in{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port        = 0;
    REQUIRE(::bind(_listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(_listener, 16) == 0);
    auto size = socklen_t{sizeof(address)};
    REQUIRE(::getsockname(_listener, reinterpret_cast<sockaddr*>(&address), &size) == 0);
    _port   = ntohs(address.sin_port);
    _thread = std::thread([this] {
      while (!_stop.load()) {
        auto waiting = pollfd{.fd = _listener, .events = POLLIN, .revents = 0};
        if (::poll(&waiting, 1, 50) <= 0) {
          continue;
        }
        auto const connection = ::accept(_listener, nullptr, nullptr);
        if (connection < 0) {
          continue;
        }
        _connections.fetch_add(1);
        serve(connection);
        ::close(connection);
      }
    });
  }
  fake_collector(fake_collector const&)                    = delete;
  auto operator=(fake_collector const&) -> fake_collector& = delete;
  ~fake_collector() {
    _stop.store(true);
    _thread.join();
    ::close(_listener);
  }

  [[nodiscard]] auto url() const -> std::string {
    return std::format("http://127.0.0.1:{}", _port);
  }
  [[nodiscard]] auto connections() const -> int {
    return _connections.load();
  }
  [[nodiscard]] auto requests() -> std::vector<received> {
    auto const lock = std::scoped_lock{_mutex};
    return _requests;
  }
};

auto lookup_of(std::map<std::string, std::string, std::less<>> values) -> otel::environment {
  return [values = std::move(values)](std::string_view name) -> std::optional<std::string> {
    if (auto const found = values.find(name); found != values.end()) {
      return found->second;
    }
    return std::nullopt;
  };
}

/// Installs Centurion's telemetry against @p collector for the scope's life; ending it flushes everything queued.
auto exporting_to(fake_collector const& collector) -> tel::host_telemetry {
  otel::install({});
  auto installed = tel::install(lookup_of({{"OTEL_EXPORTER_OTLP_ENDPOINT", collector.url()}}), tel::daemon_service,
                                tel::stderr_logs::all, [](std::string_view) {});
  REQUIRE(installed.exporting());
  return installed;
}

/// One exported log record or span, flattened: its body or name, its string attributes, and its ids.
struct item {
  std::string                                     what_;
  std::map<std::string, std::string, std::less<>> attributes_;
  std::string                                     trace_id_;
  std::string                                     span_id_;
  std::string                                     parent_id_; ///< A span's parent.
  std::string                                     severity_;  ///< A log record's level, such as `WARN`.
};

auto string_at(json::value node, std::string_view pointer) -> std::string {
  auto found = node.at_pointer(pointer).and_then([](json::value v) { return v.get<std::string>(); });
  return found ? *found : std::string{};
}

/// Every log record (`/v1/logs`) or span (`/v1/traces`) the collector received.
auto items_of(std::vector<received> const& requests, std::string_view path) -> std::vector<item> {
  auto const logs  = path == "/v1/logs";
  auto       found = std::vector<item>{};
  for (auto const& request : requests) {
    if (request.path_ != path) {
      continue;
    }
    auto document = json::document::parse(request.body_);
    REQUIRE(document.has_value());
    auto resources =
        document->root().at_key(logs ? "resourceLogs" : "resourceSpans").and_then([](json::value v) { return v.get_array(); });
    REQUIRE(resources.has_value());
    for (auto const resource : *resources) {
      auto scopes = resource.at_key(logs ? "scopeLogs" : "scopeSpans").and_then([](json::value v) { return v.get_array(); });
      REQUIRE(scopes.has_value());
      for (auto const scope : *scopes) {
        auto entries = scope.at_key(logs ? "logRecords" : "spans").and_then([](json::value v) { return v.get_array(); });
        REQUIRE(entries.has_value());
        for (auto const entry : *entries) {
          auto made       = item{};
          made.what_      = logs ? string_at(entry, "/body/stringValue") : string_at(entry, "/name");
          made.trace_id_  = string_at(entry, "/traceId");
          made.span_id_   = string_at(entry, "/spanId");
          made.parent_id_ = string_at(entry, "/parentSpanId");
          made.severity_  = logs ? string_at(entry, "/severityText") : std::string{};
          if (auto attributes = entry.at_key("attributes").and_then([](json::value v) { return v.get_array(); })) {
            for (auto const attribute : *attributes) {
              auto value = string_at(attribute, "/value/stringValue");
              if (auto flag = attribute.at_pointer("/value/boolValue").and_then([](json::value v) { return v.get<bool>(); })) {
                value = *flag ? "true" : "false";
              }
              if (value.empty()) {
                if (auto number =
                        attribute.at_pointer("/value/intValue").and_then([](json::value v) { return v.get<std::string>(); })) {
                  value = *number;
                }
              }
              if (value.empty()) {
                if (auto real =
                        attribute.at_pointer("/value/doubleValue").and_then([](json::value v) { return v.get<double>(); })) {
                  value = std::format("{}", *real);
                }
              }
              made.attributes_[string_at(attribute, "/key")] = value;
            }
          }
          found.push_back(std::move(made));
        }
      }
    }
  }
  return found;
}

auto find_item(std::vector<item> const& items, std::string_view what, std::string_view key, std::string_view value)
    -> item const* {
  auto const found = std::ranges::find_if(items, [&](item const& each) {
    auto const attribute = each.attributes_.find(key);
    return each.what_ == what && attribute != each.attributes_.end() && attribute->second == value;
  });
  return found == items.end() ? nullptr : &*found;
}

auto is_hex(std::string_view text, std::size_t length) -> bool {
  return text.size() == length &&
         std::ranges::all_of(text,
                             [](char letter) { return (letter >= '0' && letter <= '9') || (letter >= 'a' && letter <= 'f'); }) &&
         std::ranges::any_of(text, [](char letter) { return letter != '0'; });
}

/// A migrated store in a directory of its own, with the gate `review` opened by the root run.
class bench {
  fs::path _root;

public:
  std::optional<store::database> store_;

  bench() {
    auto pattern = (fs::temp_directory_path() / "ctl-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root      = pattern;
    auto wrote = store::open_writer(_root / "store.db", "/engine/t.db", store::migration_mode::apply);
    REQUIRE(wrote.has_value());
    store_.emplace(std::move(*wrote));
    auto put = store::put_gate(*store_, root, root, "phase-0.gate-1",
                               store::gate{.name_ = "review", .summary_ = "look", .answers_ = {"approve", "reject", "revise"}});
    REQUIRE(put.has_value());
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;
  ~bench() {
    store_.reset();
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  /// Adds the person @p name, for principal @p name, holding no action.
  auto add_person(std::string_view name) -> void {
    REQUIRE(store::add_actor(*store_, store::actor_kind::person, name, name).has_value());
  }
};

/// An engine that owns the root run, has one pending gate question, and accepts every answer and signal.
class fake_engine final : public daemon::run_engine {
public:
  auto pending() -> std::expected<std::vector<daemon::pending_interaction>, wire::failure> override {
    return std::vector<daemon::pending_interaction>{{"i-1", std::string{root}, "question", "centurion gate phase-0.gate-1"}};
  }
  auto parent(std::string_view run_id) -> std::expected<std::optional<std::string>, wire::failure> override {
    return run_id == root ? std::optional<std::string>{""} : std::optional<std::string>{};
  }
  auto answer(std::string_view interaction_id, std::string_view, std::string_view)
      -> std::expected<std::string, wire::failure> override {
    return std::format(R"({{"id":"{}","run_id":"{}","outcome":"answered","replayed":false,"released":true}})", interaction_id,
                       root);
  }
  auto signal(std::string_view, std::string_view, std::string_view, std::string_view)
      -> std::expected<std::string, wire::failure> override {
    return std::string{R"({"signal_id":"sig-1","ordinal":1,"outcome":"queued","replayed":false})"};
  }
};

/// An `agent.run` that echoes the prompt it was given in its answer, with a receipt: Claude's, with a cost, or Codex's,
/// which reports tokens and no cost.
class echo_agent final : public cap::capability {
  std::string                _vendor;
  cap::capability_descriptor _descriptor{.name_                 = "agent.run",
                                         .version_              = 1,
                                         .input_schema_digest_  = "",
                                         .output_schema_digest_ = "",
                                         .limits_schema_digest_ = "",
                                         .default_              = cap::call_default::once,
                                         .implementation_       = "fake"};

public:
  explicit echo_agent(std::string vendor = "claude") : _vendor(std::move(vendor)) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context context, json::value input, json::value)
      -> centurion::engine::async::task<cap::call_outcome> override {
    tel::launching(context);
    auto const prompt = input.at_key("prompt").and_then([](json::value v) { return v.get<std::string>(); }).value_or("");
    auto const model  = input.at_key("model").and_then([](json::value v) { return v.get<std::string>(); }).value_or("");
    auto       out    = json::writer{};
    out.begin_object().key("outcome").value("completed").key("vendor").value(_vendor).key("model").value(model);
    out.key("answer").value(std::format("you said {}", prompt));
    out.key("usage").begin_object().key("input_tokens").value(12).key("output_tokens").value(7).end_object();
    if (_vendor == "claude") {
      out.key("cost_usd").value(0.25);
    }
    out.end_object();
    // A writer finishes once: the answer's text is parsed twice, for the value and for the record. Nothing is asserted
    // here, off the test's thread; a malformed answer comes back as a failure the caller checks.
    auto const text   = out.finish();
    auto       value  = text ? json::document::parse(*text) : std::unexpected(text.error());
    auto       record = text ? json::document::parse(*text) : std::unexpected(text.error());
    if (!value || !record) {
      co_return std::unexpected(
          cap::capability_failure{.code_ = "echo_failed", .message_ = "the echo answer did not parse", .retryable_ = false});
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*record)};
  }
};

/// An agent call blocked by a refused Write, with three tool uses, every target carrying the planted text.
class refused_agent final : public cap::capability {
  cap::capability_descriptor _descriptor{.name_                 = "agent.run",
                                         .version_              = 2,
                                         .input_schema_digest_  = "",
                                         .output_schema_digest_ = "",
                                         .limits_schema_digest_ = "",
                                         .default_              = cap::call_default::once,
                                         .implementation_       = "fake"};

public:
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context, json::value, json::value) -> centurion::engine::async::task<cap::call_outcome> override {
    auto const text = std::format(
        R"({{"outcome":"blocked","vendor":"claude","model":"claude-test","permission_denials":[{{"tool_name":"Write","target":"/tmp/{0}"}}],)"
        R"("tools":[{{"tool":"Read","target":"{0}","status":"ran"}},{{"tool":"Write","target":"/tmp/{0}","status":"denied"}},)"
        R"({{"tool":"Grep","target":"{0} in src","status":"failed"}}],"tools_truncated":false,"commands":[],"commands_truncated":false}})",
        planted);
    auto value  = json::document::parse(text);
    auto record = json::document::parse(text);
    if (!value || !record) {
      co_return std::unexpected(
          cap::capability_failure{.code_ = "refused_failed", .message_ = "the answer did not parse", .retryable_ = false});
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*record)};
  }
};

/// An `agent.run` stand-in that answers with the given result text, which may name a command's text.
class scripted_agent final : public cap::capability {
  cap::capability_descriptor _descriptor{.name_                 = "agent.run",
                                         .version_              = 2,
                                         .input_schema_digest_  = "",
                                         .output_schema_digest_ = "",
                                         .limits_schema_digest_ = "",
                                         .default_              = cap::call_default::once,
                                         .implementation_       = "fake"};
  std::string                _text;

public:
  explicit scripted_agent(std::string text) : _text(std::move(text)) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context, json::value, json::value) -> centurion::engine::async::task<cap::call_outcome> override {
    auto value  = json::document::parse(_text);
    auto record = json::document::parse(_text);
    if (!value || !record) {
      co_return std::unexpected(
          cap::capability_failure{.code_ = "scripted_failed", .message_ = "the answer did not parse", .retryable_ = false});
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*record)};
  }
};

/// An `agent.run` stand-in of a resumed run: it answers from an earlier run, or it ran live because the earlier run's call
/// did not match, and says so to `observe` as the resume wrapper does. Its receipt carries usage and a cost.
class resuming_agent final : public cap::capability {
public:
  enum class how : std::uint8_t { answers_from_earlier_run, runs_live_after_a_miss };

private:
  cap::capability_descriptor _descriptor{.name_                 = "agent.run",
                                         .version_              = 2,
                                         .input_schema_digest_  = "",
                                         .output_schema_digest_ = "",
                                         .limits_schema_digest_ = "",
                                         .default_              = cap::call_default::once,
                                         .implementation_       = "fake"};
  how                        _how;

public:
  explicit resuming_agent(how given) : _how(given) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context context, json::value, json::value)
      -> centurion::engine::async::task<cap::call_outcome> override {
    if (_how == how::answers_from_earlier_run) {
      tel::reused(context, "earlier-run");
    } else {
      tel::missed(context, "input_changed");
      tel::launching(context);
    }
    constexpr auto text = std::string_view{
        R"({"outcome":"completed","vendor":"claude","model":"claude-test","usage":{"input_tokens":11,"output_tokens":7},)"
        R"("cost_usd":0.5,"exit_code":0,"permission_denials":[{"tool_name":"Write"}],"commands":[],"commands_truncated":false})"};
    auto value  = json::document::parse(text);
    auto record = json::document::parse(text);
    if (!value || !record) {
      co_return std::unexpected(
          cap::capability_failure{.code_ = "resuming_failed", .message_ = "the answer did not parse", .retryable_ = false});
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*record)};
  }
};

/// An `agent.run` stand-in whose call fails before its process could launch: refused outright, or marked as answered from an
/// earlier run and then failing to return that answer.
class unlaunched_agent final : public cap::capability {
public:
  enum class how : std::uint8_t { refused, reuse_fails };

private:
  cap::capability_descriptor _descriptor{.name_                 = "agent.run",
                                         .version_              = 2,
                                         .input_schema_digest_  = "",
                                         .output_schema_digest_ = "",
                                         .limits_schema_digest_ = "",
                                         .default_              = cap::call_default::once,
                                         .implementation_       = "fake"};
  how                        _how;

public:
  explicit unlaunched_agent(how given) : _how(given) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context context, json::value, json::value)
      -> centurion::engine::async::task<cap::call_outcome> override {
    if (_how == how::reuse_fails) {
      tel::reused(context, "earlier-run");
    }
    co_return std::unexpected(
        cap::capability_failure{.code_ = "agent_input_refused", .message_ = "the call was refused", .retryable_ = false});
  }
};

/// An `agent.run` stand-in whose receipt ends as given: its outcome and, when set, its exit code.
class ended_agent final : public cap::capability {
  cap::capability_descriptor _descriptor{.name_                 = "agent.run",
                                         .version_              = 2,
                                         .input_schema_digest_  = "",
                                         .output_schema_digest_ = "",
                                         .limits_schema_digest_ = "",
                                         .default_              = cap::call_default::once,
                                         .implementation_       = "fake"};
  std::string                _end;

public:
  explicit ended_agent(std::string end) : _end(std::move(end)) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context, json::value, json::value) -> centurion::engine::async::task<cap::call_outcome> override {
    auto const text   = std::format(R"({{{},"vendor":"claude","model":"claude-test","permission_denials":[],"commands":[],)"
                                    R"("commands_truncated":false}})",
                                    _end);
    auto       value  = json::document::parse(text);
    auto       record = json::document::parse(text);
    if (!value || !record) {
      co_return std::unexpected(
          cap::capability_failure{.code_ = "ended_failed", .message_ = "the answer did not parse", .retryable_ = false});
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*record)};
  }
};

/// A `process.exec` stand-in that answers with the given exit status, timeout and signal, its output carrying the planted text.
class ended_exec final : public cap::capability {
  cap::capability_descriptor _descriptor{.name_                 = "process.exec",
                                         .version_              = 1,
                                         .input_schema_digest_  = "",
                                         .output_schema_digest_ = "",
                                         .limits_schema_digest_ = "",
                                         .default_              = cap::call_default::once,
                                         .implementation_       = "fake"};
  std::string                _end;

public:
  explicit ended_exec(std::string end) : _end(std::move(end)) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context, json::value, json::value) -> centurion::engine::async::task<cap::call_outcome> override {
    auto const text   = std::format(R"({{{},"stdout":{{"text":"{}","truncated":false,"lossy":false,"bytes":28}},)"
                                    R"("stderr":{{"text":"","truncated":false,"lossy":false,"bytes":0}}}})",
                                    _end, planted);
    auto       value  = json::document::parse(text);
    auto       record = json::document::parse(text);
    if (!value || !record) {
      co_return std::unexpected(
          cap::capability_failure{.code_ = "exec_failed", .message_ = "the answer did not parse", .retryable_ = false});
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*record)};
  }
};

auto call_agent(cap::capability& agent, std::string_view request = "", std::uint64_t position = 0,
                std::string_view activity_type = "", std::string_view granted_by = "") -> cap::call_outcome {
  auto input  = json::document::parse(request.empty() ? std::format(R"({{"prompt":"{}","model":"claude-test"}})", planted)
                                                      : std::string{request});
  auto limits = json::document::parse("{}");
  REQUIRE(input.has_value());
  REQUIRE(limits.has_value());
  auto executor = centurion::engine::async::thread_executor{};
  auto scope    = centurion::engine::async::task_scope{executor};
  auto result   = std::optional<cap::call_outcome>{};
  auto consume  = [&]() -> centurion::engine::async::task<void> {
    auto context              = cap::capability_context{};
    context.run_id_           = std::string{root};
    context.root_run_id_      = std::string{root};
    context.attempt_id_       = "attempt-1";
    context.position_         = position;
    context.activity_type_    = std::string{activity_type};
    context.granted_by_.name_ = std::string{granted_by};
    result                    = co_await agent.call(std::move(context), input->root(), limits->root());
  };
  REQUIRE(scope.spawn(consume()));
  REQUIRE(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

} // namespace

TEST_CASE("without an endpoint a Centurion host installs nothing and nothing reaches a collector", "[daemon][telemetry]") {
  fake_collector collector;
  otel::install({});
  {
    auto const installed =
        tel::install(lookup_of({{"OTEL_SERVICE_NAME", "centuriond"}}), tel::daemon_service, tel::stderr_logs::all);
    CHECK_FALSE(installed.exporting());
    CHECK_FALSE(otel::installed());
    bench       here;
    fake_engine on;
    REQUIRE(daemon::write_operation(*here.store_, "local", on, daemon::gate_answer_operation,
                                    R"({"target":"i-1","decision":"approve","request_key":"k-1"})")
                .has_value());
    auto const agent = tel::observe(as_open(std::make_shared<echo_agent>()));
    REQUIRE(call_agent(*agent).has_value());
  }
  std::this_thread::sleep_for(std::chrono::milliseconds{200});
  CHECK(collector.connections() == 0);
}

TEST_CASE("an endpoint that is not loopback is refused once and installs nothing", "[daemon][telemetry]") {
  otel::install({});
  auto reports = std::vector<std::string>{};
  {
    auto const installed =
        tel::install(lookup_of({{"OTEL_EXPORTER_OTLP_ENDPOINT", "http://collector.example:4318"}}), tel::daemon_service,
                     tel::stderr_logs::all, [&](std::string_view message) { reports.emplace_back(message); });
    CHECK_FALSE(installed.exporting());
    CHECK_FALSE(otel::installed());
  }
  CHECK(reports.size() == 1);
}

TEST_CASE("an accepted gate answer reaches the collector as a log record with its run and its trace and span ids",
          "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const  installed = exporting_to(collector);
    bench       here;
    fake_engine on;
    auto        answered = daemon::write_operation(*here.store_, "local", on, daemon::gate_answer_operation,
                                                   R"({"target":"i-1","decision":"approve","request_key":"k-1"})");
    INFO((answered ? *answered : answered.error().message_));
    REQUIRE(answered.has_value());
  }
  auto const  requests = collector.requests();
  auto const  logs     = items_of(requests, "/v1/logs");
  auto const* accepted = find_item(logs, "operation accepted", "operation", daemon::gate_answer_operation);
  REQUIRE(accepted != nullptr);
  CHECK(accepted->attributes_.at("component") == "centurion.operation");
  CHECK(accepted->attributes_.at("run_id") == root);
  CHECK(accepted->attributes_.at("actor_kind") == "person");
  CHECK_FALSE(accepted->attributes_.at("actor_id").empty());
  CHECK(accepted->attributes_.at("grant") == "gate.answer");
  CHECK(accepted->trace_id_ == "019800000000700080000000000000ab");
  CHECK(is_hex(accepted->span_id_, 16));

  auto const* answered = find_item(logs, "gate answered", "component", "centurion.gate");
  REQUIRE(answered != nullptr);
  CHECK(answered->attributes_.at("run_id") == root);
  CHECK(answered->attributes_.at("decision") == "approve");
  CHECK(answered->trace_id_ == accepted->trace_id_);

  // The operation's span is in the run's trace, with the ids the log record carries.
  auto const  spans = items_of(requests, "/v1/traces");
  auto const* span  = find_item(spans, std::string{daemon::operation_span}, "operation", daemon::gate_answer_operation);
  REQUIRE(span != nullptr);
  CHECK(span->trace_id_ == accepted->trace_id_);
  CHECK(span->span_id_ == accepted->span_id_);
  CHECK(span->attributes_.at("outcome") == "accepted");
}

TEST_CASE("a refused operation logs its actor, the grant it lacked and its code", "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    bench      here;
    here.add_person("viewer");
    fake_engine on;
    auto        steered =
        daemon::write_operation(*here.store_, "viewer", on, daemon::steer_operation,
                                R"({"run_id":"01980000-0000-7000-8000-0000000000ab","note":"hi","request_key":"v-1"})");
    REQUIRE_FALSE(steered.has_value());
  }
  auto const  logs    = items_of(collector.requests(), "/v1/logs");
  auto const* refused = find_item(logs, "operation refused", "operation", daemon::steer_operation);
  REQUIRE(refused != nullptr);
  CHECK(refused->attributes_.at("outcome") == "invalid");
  CHECK(refused->attributes_.at("reason") == "not_granted");
  CHECK(refused->attributes_.at("actor_kind") == "person");
  CHECK_FALSE(refused->attributes_.at("actor_id").empty());
  CHECK(refused->attributes_.at("grant") == "steer");
  CHECK(refused->attributes_.at("run_id") == root);
}

TEST_CASE("a capability call gets its span and the agent's usage, and no planted prompt, reason or note is exported",
          "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const agent     = tel::observe(as_open(std::make_shared<echo_agent>()));
    auto const outcome   = call_agent(*agent);
    REQUIRE(outcome.has_value());
    // The wrapper changes nothing the caller receives.
    CHECK(json::minify(outcome->value_.root()).value_or("").contains(planted));
    // Nor the record: the effect log keeps the agent's own record, whole.
    CHECK(json::minify(outcome->recorded_.root()).value_or("") == json::minify(outcome->value_.root()).value_or("value"));

    bench       here;
    fake_engine on;
    REQUIRE(daemon::write_operation(
                *here.store_, "local", on, daemon::gate_answer_operation,
                std::format(R"({{"target":"i-1","decision":"reject","reason":"{}","request_key":"k-2"}})", planted))
                .has_value());
    REQUIRE(daemon::write_operation(*here.store_, "local", on, daemon::steer_operation,
                                    std::format(R"({{"run_id":"{}","note":"{}","request_key":"s-1"}})", root, planted))
                .has_value());
  }
  auto const requests = collector.requests();
  REQUIRE_FALSE(requests.empty());
  for (auto const& request : requests) {
    INFO(request.path_);
    CHECK_FALSE(request.body_.contains(planted));
  }

  auto const  spans = items_of(requests, "/v1/traces");
  auto const* span  = find_item(spans, std::string{tel::capability_span}, "capability", "agent.run");
  REQUIRE(span != nullptr);
  CHECK(span->attributes_.at("model") == "claude-test");
  CHECK(span->attributes_.at("vendor") == "claude");
  CHECK(span->attributes_.at("outcome") == "completed");
  CHECK(span->trace_id_ == "019800000000700080000000000000ab");

  auto const logs = items_of(requests, "/v1/logs");
  CHECK(find_item(logs, "agent run started", "run_id", root) != nullptr);
  CHECK(find_item(logs, "agent run exited", "outcome", "completed") != nullptr);
  CHECK(find_item(logs, "steering sent", "component", "centurion.steer") != nullptr);

  auto metrics = std::string{};
  for (auto const& request : requests) {
    if (request.path_ == "/v1/metrics") {
      metrics += request.body_;
    }
  }
  CHECK(metrics.contains("centurion.agent.tokens"));
  CHECK(metrics.contains("centurion.agent.cost"));
  CHECK(metrics.contains("centurion.agent.duration"));
  CHECK(metrics.contains("centurion.operation.duration"));
}

// A refused tool use is found from the logs and the trace alone: a record per refusal with
// the tool's name, the call's tool counts, a refusal counter by vendor and tool, and the call's position on its span, so
// the span leads to its effect row. No target, path or content is exported.
TEST_CASE("a refused tool use is logged and counted by tool name, the span carries its position, and no target is exported",
          "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const agent     = tel::observe(as_open(std::make_shared<refused_agent>()));
    REQUIRE(call_agent(*agent, "", 3).has_value());
  }
  auto const requests = collector.requests();
  REQUIRE_FALSE(requests.empty());
  for (auto const& request : requests) {
    INFO(request.path_);
    CHECK_FALSE(request.body_.contains(planted));
    CHECK_FALSE(request.body_.contains("/tmp/"));
  }

  auto const  logs   = items_of(requests, "/v1/logs");
  auto const* denied = find_item(logs, "agent tool denied", "tool", "Write");
  REQUIRE(denied != nullptr);
  CHECK(denied->attributes_.at("component") == "centurion.agent");
  CHECK(denied->attributes_.at("run_id") == root);
  CHECK(denied->attributes_.at("attempt_id") == "attempt-1");
  CHECK(denied->attributes_.at("vendor") == "claude");
  auto const* exited = find_item(logs, "agent run exited", "outcome", "blocked");
  REQUIRE(exited != nullptr);
  CHECK(exited->attributes_.at("tool_uses") == "3");
  CHECK(exited->attributes_.at("tool_denials") == "1");
  CHECK(denied->span_id_ == exited->span_id_);

  auto const  spans = items_of(requests, "/v1/traces");
  auto const* span  = find_item(spans, std::string{tel::capability_span}, "capability", "agent.run");
  REQUIRE(span != nullptr);
  CHECK(span->attributes_.at("position") == "3");
  CHECK(span->span_id_ == denied->span_id_);

  auto metrics = std::string{};
  for (auto const& request : requests) {
    if (request.path_ == "/v1/metrics") {
      metrics += request.body_;
    }
  }
  CHECK(metrics.contains("centurion.agent.tool_denials"));
}

// A command the vendor refused is a refusal like a refused tool: the result lists it in `commands` as `denied`, not in
// `permission_denials`, and it was never counted. Each is logged and counted with the layer that refused it, and its text
// is never exported.
TEST_CASE("a refused command is logged and counted with the layer that refused it, and its text is not exported",
          "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const claude    = tel::observe(as_open(std::make_shared<scripted_agent>(
        std::format(R"({{"outcome":"completed","vendor":"claude","model":"claude-test","permission_denials":[],)"
                    R"("commands":[{{"command":"cat /tmp/{0}","exit_code":null,"status":"denied"}},)"
                    R"({{"command":"make test","exit_code":0,"status":"ran"}},)"
                    R"({{"command":"cp /tmp/{0}/secret {0}-secret","exit_code":2,"status":"failed"}}],)"
                    R"("commands_truncated":false,"tools":[]}})",
                    planted))));
    auto const codex     = tel::observe(as_open(std::make_shared<scripted_agent>(std::format(
        R"({{"outcome":"completed","vendor":"codex","model":"codex-test","permission_denials":[],)"
        R"("commands":[{{"command":"cat /tmp/{0}","exit_code":null,"status":"denied"}}],"commands_truncated":false}})",
        planted))));
    REQUIRE(call_agent(*claude, "", 1).has_value());
    REQUIRE(call_agent(*codex, "", 2).has_value());
  }
  auto const requests = collector.requests();
  REQUIRE_FALSE(requests.empty());
  for (auto const& request : requests) {
    INFO(request.path_);
    CHECK_FALSE(request.body_.contains(planted));
    CHECK_FALSE(request.body_.contains("/tmp/"));
  }
  auto const  logs   = items_of(requests, "/v1/logs");
  auto const* bash   = find_item(logs, "agent tool denied", "tool", "Bash");
  auto const* sandbx = find_item(logs, "agent tool denied", "tool", "command");
  REQUIRE(bash != nullptr);
  REQUIRE(sandbx != nullptr);
  CHECK(bash->attributes_.at("layer") == "permission_rule");
  CHECK(bash->attributes_.at("vendor") == "claude");
  CHECK(sandbx->attributes_.at("layer") == "sandbox");
  CHECK(sandbx->attributes_.at("vendor") == "codex");
  auto const* exited = find_item(logs, "agent run exited", "vendor", "claude");
  REQUIRE(exited != nullptr);
  CHECK(exited->attributes_.at("tool_uses") == "3");
  CHECK(exited->attributes_.at("tool_denials") == "1");
  CHECK(bash->span_id_ == exited->span_id_);
  // A failed command is no refusal, and its text is as absent as a refused one's.
  CHECK(find_item(logs, "agent command failed", "vendor", "claude") != nullptr);
  auto metrics = std::string{};
  for (auto const& request : requests) {
    if (request.path_ == "/v1/metrics") {
      metrics += request.body_;
    }
  }
  CHECK(metrics.contains("centurion.agent.tool_denials"));
  CHECK(metrics.contains("permission_rule"));
  CHECK(metrics.contains("sandbox"));
}

// A call a resumed run answers from an earlier run is not a launch: its span says it was reused and from which run, its log
// says `agent call reused` and has no start or exit record, and nothing of the earlier call's usage, cost, duration or
// refusals is counted again.
TEST_CASE("a call answered from an earlier run is marked as reused and counts none of the earlier call's usage",
          "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const agent     = tel::observe(as_open(std::make_shared<resuming_agent>(resuming_agent::how::answers_from_earlier_run)));
    REQUIRE(call_agent(*agent, "", 4).has_value());
  }
  auto const  requests = collector.requests();
  auto const  logs     = items_of(requests, "/v1/logs");
  auto const  spans    = items_of(requests, "/v1/traces");
  auto const* reused   = find_item(logs, "agent call reused", "source_run_id", "earlier-run");
  REQUIRE(reused != nullptr);
  CHECK(reused->attributes_.at("vendor") == "claude");
  CHECK(reused->attributes_.at("run_id") == root);
  CHECK(find_item(logs, "agent run started", "run_id", root) == nullptr);
  CHECK(find_item(logs, "agent run exited", "run_id", root) == nullptr);
  CHECK(find_item(logs, "agent tool denied", "run_id", root) == nullptr);
  auto const* span = find_item(spans, std::string{tel::capability_span}, "capability", "agent.run");
  REQUIRE(span != nullptr);
  CHECK(span->attributes_.at("reused") == "true");
  CHECK(span->attributes_.at("reuse_source_run") == "earlier-run");
  CHECK(span->attributes_.at("outcome") == "completed");
  CHECK_FALSE(span->attributes_.contains("exit_code"));
  CHECK_FALSE(span->attributes_.contains("host_pid"));
  CHECK(span->span_id_ == reused->span_id_);
  auto metrics = std::string{};
  for (auto const& request : requests) {
    if (request.path_ == "/v1/metrics") {
      metrics += request.body_;
    }
  }
  CHECK(metrics.contains("centurion.agent.calls_reused"));
  CHECK_FALSE(metrics.contains("centurion.agent.tokens"));
  CHECK_FALSE(metrics.contains("centurion.agent.cost"));
  CHECK_FALSE(metrics.contains("centurion.agent.duration"));
  CHECK_FALSE(metrics.contains("centurion.agent.tool_denials"));
}

// A call that ran live in a resumed run says why the earlier run did not answer it, by the reason's name.
TEST_CASE("a call that missed in a resumed run is marked as not reused with the reason", "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const agent     = tel::observe(as_open(std::make_shared<resuming_agent>(resuming_agent::how::runs_live_after_a_miss)));
    REQUIRE(call_agent(*agent, "", 5).has_value());
  }
  auto const requests = collector.requests();
  auto const logs     = items_of(requests, "/v1/logs");
  auto const spans    = items_of(requests, "/v1/traces");
  CHECK(find_item(logs, "agent call reused", "run_id", root) == nullptr);
  CHECK(find_item(logs, "agent run started", "run_id", root) != nullptr);
  auto const* exited = find_item(logs, "agent run exited", "resume_miss", "input_changed");
  REQUIRE(exited != nullptr);
  CHECK(exited->attributes_.at("outcome") == "completed");
  auto const* span = find_item(spans, std::string{tel::capability_span}, "capability", "agent.run");
  REQUIRE(span != nullptr);
  CHECK(span->attributes_.at("reused") == "false");
  CHECK(span->attributes_.at("resume_miss") == "input_changed");
  CHECK(span->attributes_.at("exit_code") == "0");
  auto metrics = std::string{};
  for (auto const& request : requests) {
    if (request.path_ == "/v1/metrics") {
      metrics += request.body_;
    }
  }
  CHECK(metrics.contains("centurion.agent.cost"));
  CHECK_FALSE(metrics.contains("centurion.agent.calls_reused"));
}

// `agent run started` says a process was launched. A call that ends before that point, refused or cancelled or failing to
// return an answer it was marked to reuse, logs no start.
TEST_CASE("a call that ends before its process launches logs no agent run started", "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const refused   = tel::observe(as_open(std::make_shared<unlaunched_agent>(unlaunched_agent::how::refused)));
    auto const failed    = tel::observe(as_open(std::make_shared<unlaunched_agent>(unlaunched_agent::how::reuse_fails)));
    CHECK_FALSE(call_agent(*refused, "", 6).has_value());
    CHECK_FALSE(call_agent(*failed, "", 7).has_value());
  }
  auto const logs = items_of(collector.requests(), "/v1/logs");
  CHECK(find_item(logs, "agent run started", "run_id", root) == nullptr);
}

// Ending a call's processes is on the call's span: how many were found, ended and left over, which are left (their ids are
// numbers), and whether the markers were written. A call that left none is an info record, one that left some a warning.
TEST_CASE("the end of a call's processes is logged and counted by state", "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto       context   = cap::capability_context{};
    context.run_id_      = std::string{root};
    context.root_run_id_ = std::string{root};
    context.attempt_id_  = "attempt-1";
    context.position_    = 2;
    tel::call_processes_ended(context, {.vendor_ = "codex", .found_ = 3, .left_ = {4242}, .leftover_marked_ = true});
    context.position_ = 3;
    tel::call_processes_ended(context, {.vendor_ = "claude", .found_ = 0});
  }
  auto const  requests = collector.requests();
  auto const  logs     = items_of(requests, "/v1/logs");
  auto const* left     = find_item(logs, "agent call processes ended", "vendor", "codex");
  REQUIRE(left != nullptr);
  CHECK(left->attributes_.at("found") == "3");
  CHECK(left->attributes_.at("ended") == "2");
  CHECK(left->attributes_.at("left") == "1");
  CHECK(left->attributes_.at("left_pids") == "4242");
  CHECK(left->attributes_.at("leftover_marker") == "true");
  CHECK(left->attributes_.at("unread_marker") == "false");
  CHECK(left->attributes_.at("run_id") == root);
  CHECK(left->severity_ == "warn");
  auto const* none = find_item(logs, "agent call processes ended", "vendor", "claude");
  REQUIRE(none != nullptr);
  CHECK(none->attributes_.at("found") == "0");
  CHECK(none->attributes_.at("left") == "0");
  CHECK(none->attributes_.at("left_pids").empty());
  CHECK(none->severity_ == "info");
  CHECK(left->span_id_ != none->span_id_);
  auto metrics = std::string{};
  for (auto const& request : requests) {
    if (request.path_ == "/v1/metrics") {
      metrics += request.body_;
    }
  }
  CHECK(metrics.contains("centurion.agent.call_processes"));
  CHECK(metrics.contains("\"left\""));
}

// How each process of a call was named, the mark the call used and what became of its anchor are on the same record, as closed
// words; a call without its anchor, or whose anchor was lost, is a warning even when nothing is left over.
TEST_CASE("call processes ended reports found_by, mark and anchor", "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto       context   = cap::capability_context{};
    context.run_id_      = std::string{root};
    context.root_run_id_ = std::string{root};
    context.attempt_id_  = "attempt-1";
    context.position_    = 2;
    tel::call_processes_ended(context, {.vendor_   = "claude",
                                        .found_    = 3,
                                        .found_by_ = {"group", "responsible", "responsible"},
                                        .mark_     = "responsibility",
                                        .anchor_   = "kept"});
    context.position_ = 3;
    tel::call_processes_ended(context, {.vendor_   = "codex",
                                        .found_    = 1,
                                        .found_by_ = {"descendant"},
                                        .mark_     = "descendant",
                                        .anchor_   = "not_used",
                                        .fallback_ = "anchor_missing"});
    context.position_ = 4;
    tel::call_processes_ended(context, {.vendor_ = "claude", .mark_ = "responsibility", .anchor_ = "lost"});
  }
  auto const  requests = collector.requests();
  auto const  logs     = items_of(requests, "/v1/logs");
  auto const* anchored = find_item(logs, "agent call processes ended", "mark", "responsibility");
  REQUIRE(anchored != nullptr);
  CHECK(anchored->attributes_.at("found_by") == "group:1,session:0,responsible:2,descendant:0");
  CHECK(anchored->attributes_.at("anchor") == "kept");
  CHECK(anchored->attributes_.at("fallback").empty());
  CHECK(anchored->severity_ == "info");
  auto const* tracked = find_item(logs, "agent call processes ended", "mark", "descendant");
  REQUIRE(tracked != nullptr);
  CHECK(tracked->attributes_.at("found_by") == "group:0,session:0,responsible:0,descendant:1");
  CHECK(tracked->attributes_.at("fallback") == "anchor_missing");
#ifdef __APPLE__
  CHECK(tracked->severity_ == "warn");
#endif
  auto const* lost = find_item(logs, "agent call processes ended", "anchor", "lost");
  REQUIRE(lost != nullptr);
  CHECK(lost->severity_ == "warn");
  auto metrics = std::string{};
  for (auto const& request : requests) {
    if (request.path_ == "/v1/metrics") {
      metrics += request.body_;
    }
  }
  CHECK(metrics.contains("found_by"));
  CHECK(metrics.contains("responsible"));
}

// How an agent's process ended is on its log record and its span: the exit code, the signal when one ended it, who ended
// it (this host on a stop request, its deadline or its output bound, or a signal from outside it) and the host's pid, so
// a call killed by another process that ran the same database's work can be told from one the vendor ended.
TEST_CASE("an agent call's end names its exit code, its signal, who ended it and the host's pid", "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const stopped   = tel::observe(as_open(std::make_shared<ended_agent>(R"("outcome":"cancelled","exit_code":137)")));
    auto const deadline  = tel::observe(as_open(std::make_shared<ended_agent>(R"("outcome":"timed_out","exit_code":137)")));
    auto const killed    = tel::observe(as_open(std::make_shared<ended_agent>(R"("outcome":"nonzero_exit","exit_code":137)")));
    auto const exited    = tel::observe(as_open(std::make_shared<ended_agent>(R"("outcome":"nonzero_exit","exit_code":3)")));
    REQUIRE(call_agent(*stopped, "", 1).has_value());
    REQUIRE(call_agent(*deadline, "", 2).has_value());
    REQUIRE(call_agent(*killed, "", 3).has_value());
    REQUIRE(call_agent(*exited, "", 4).has_value());
  }
  auto const requests = collector.requests();
  auto const logs     = items_of(requests, "/v1/logs");
  auto const spans    = items_of(requests, "/v1/traces");
  auto const pid      = std::to_string(::getpid());
  struct expected_end {
    std::string_view outcome_;
    std::string_view exit_code_;
    std::string_view signal_;
    std::string_view ended_by_;
  };
  for (auto const& end :
       {expected_end{"cancelled", "137", "9", "host_stop"}, expected_end{"timed_out", "137", "9", "host_deadline"},
        expected_end{"nonzero_exit", "137", "9", "signal"}, expected_end{"nonzero_exit", "3", "", "exit"}}) {
    INFO(end.outcome_ << " " << end.exit_code_);
    auto const* record = find_item(logs, "agent run exited", "ended_by", end.ended_by_);
    REQUIRE(record != nullptr);
    CHECK(record->attributes_.at("outcome") == end.outcome_);
    CHECK(record->attributes_.at("exit_code") == end.exit_code_);
    CHECK(record->attributes_.contains("signal") == !end.signal_.empty());
    if (!end.signal_.empty()) {
      CHECK(record->attributes_.at("signal") == end.signal_);
    }
    CHECK(record->attributes_.at("host_pid") == pid);
    auto const* span = find_item(spans, std::string{tel::capability_span}, "ended_by", end.ended_by_);
    REQUIRE(span != nullptr);
    CHECK(span->span_id_ == record->span_id_);
    CHECK(span->attributes_.at("exit_code") == end.exit_code_);
    CHECK(span->attributes_.at("host_pid") == pid);
  }
}

// A failed check: the span names its activity and carries how the command ended, a failed check logs its ids and
// status and is counted by reason, and the check's name, argv and output never leave the process.
TEST_CASE("a failed check is on its span and in the logs, counted by reason, and no name, argv or output is exported",
          "[daemon][telemetry]") {
  fake_collector collector;
  auto const     check = std::format(R"({{"argv":["sh","-c","{0}"]}})", planted);
  auto const     probe = std::format(R"({{"argv":["git","{0}"]}})", planted);
  {
    auto const installed = exporting_to(collector);
    auto const failing =
        tel::observe(as_open(std::make_shared<ended_exec>(R"("exit_status":1,"signal":null,"timed_out":false)")));
    auto const passing =
        tel::observe(as_open(std::make_shared<ended_exec>(R"("exit_status":0,"signal":null,"timed_out":false)")));
    auto const timed_out =
        tel::observe(as_open(std::make_shared<ended_exec>(R"("exit_status":null,"signal":15,"timed_out":true)")));
    REQUIRE(call_agent(*failing, check, 4, "centurion.check@1").has_value());
    REQUIRE(call_agent(*passing, check, 5, "centurion.check@1").has_value());
    REQUIRE(call_agent(*timed_out, check, 6, "centurion.check@1").has_value());
    // Another activity's command that exits nonzero, as the commit's git probes do by design, is not a check.
    REQUIRE(call_agent(*failing, probe, 7, "centurion.commit@1").has_value());
  }
  auto const requests = collector.requests();
  REQUIRE_FALSE(requests.empty());
  for (auto const& request : requests) {
    INFO(request.path_);
    CHECK_FALSE(request.body_.contains(planted));
    CHECK_FALSE(request.body_.contains("\"sh\""));
  }

  auto const  logs   = items_of(requests, "/v1/logs");
  auto const* failed = find_item(logs, "check failed", "position", "4");
  REQUIRE(failed != nullptr);
  CHECK(failed->attributes_.at("component") == "centurion.check");
  CHECK(failed->attributes_.at("run_id") == root);
  CHECK(failed->attributes_.at("attempt_id") == "attempt-1");
  CHECK(failed->attributes_.at("exit_status") == "1");
  CHECK(failed->attributes_.at("timed_out") == "false");
  auto const* killed = find_item(logs, "check failed", "position", "6");
  REQUIRE(killed != nullptr);
  CHECK(killed->attributes_.at("signal") == "15");
  CHECK(killed->attributes_.at("timed_out") == "true");
  CHECK_FALSE(killed->attributes_.contains("exit_status"));
  // A passing check, and another activity's failing command, log nothing.
  CHECK(find_item(logs, "check failed", "position", "5") == nullptr);
  CHECK(find_item(logs, "check failed", "position", "7") == nullptr);
  CHECK(std::ranges::none_of(logs, [](auto const& each) { return each.what_ == "check passed"; }));

  auto const  spans = items_of(requests, "/v1/traces");
  auto const* span  = find_item(spans, std::string{tel::capability_span}, "position", "4");
  REQUIRE(span != nullptr);
  CHECK(span->attributes_.at("capability") == "process.exec");
  CHECK(span->attributes_.at("activity_type") == "centurion.check@1");
  CHECK(span->attributes_.at("exit_status") == "1");
  CHECK(span->attributes_.at("timed_out") == "false");
  CHECK(span->span_id_ == failed->span_id_);
  auto const* passed = find_item(spans, std::string{tel::capability_span}, "position", "5");
  REQUIRE(passed != nullptr);
  CHECK(passed->attributes_.at("exit_status") == "0");
  auto const* git = find_item(spans, std::string{tel::capability_span}, "position", "7");
  REQUIRE(git != nullptr);
  CHECK(git->attributes_.at("activity_type") == "centurion.commit@1");
  CHECK(git->attributes_.at("exit_status") == "1");

  auto metrics = std::string{};
  for (auto const& request : requests) {
    if (request.path_ == "/v1/metrics") {
      metrics += request.body_;
    }
  }
  CHECK(metrics.contains("centurion.check.failures"));
  CHECK(metrics.contains(R"("stringValue":"exit")"));
  CHECK(metrics.contains(R"("stringValue":"timeout")"));
}

// A Codex call: its span and token metric carry `vendor = codex`, and no cost is
// emitted, since Codex reports none.
TEST_CASE("a Codex agent call is observed with its vendor and no cost measurement", "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const agent     = tel::observe(as_open(std::make_shared<echo_agent>("codex")));
    auto const outcome   = call_agent(
        *agent,
        R"({"contract":2,"vendor":"codex","model":"gpt-6.2-astra","effort":"low","deadline_ms":60000,"prompt":"review"})");
    REQUIRE(outcome.has_value());
  }
  auto const requests = collector.requests();
  REQUIRE_FALSE(requests.empty());
  auto const  spans = items_of(requests, "/v1/traces");
  auto const* span  = find_item(spans, std::string{tel::capability_span}, "capability", "agent.run");
  REQUIRE(span != nullptr);
  CHECK(span->attributes_.at("vendor") == "codex");
  CHECK(span->attributes_.at("model") == "gpt-6.2-astra");
  auto metrics = std::string{};
  for (auto const& request : requests) {
    if (request.path_ == "/v1/metrics") {
      metrics += request.body_;
    }
  }
  CHECK(metrics.contains("centurion.agent.tokens"));
  CHECK(metrics.contains("codex"));
  CHECK_FALSE(metrics.contains("centurion.agent.cost"));
  CHECK(metrics.contains("centurion.agent.duration"));
}

TEST_CASE("a command's stderr keeps Centurion's info lines back and passes its warnings and the engine's lines",
          "[daemon][telemetry]") {
  namespace logging  = centurion::engine::log;
  auto       written = std::vector<std::string>{};
  auto const sink    = tel::stderr_sink(tel::stderr_logs::centurion_warn,
                                        [&](logging::record const& entry) { written.emplace_back(entry.message_); });
  auto const none    = std::array<logging::field, 0>{};
  auto const write   = [&](logging::level level, std::string_view component, std::string_view message) {
    sink(logging::record{
        .level_ = level, .message_ = message, .time_ = {}, .component_ = component, .fields_ = none, .trace_ = std::nullopt});
  };
  write(logging::level::info, "centurion.store", "store opened");
  write(logging::level::warn, "centurion.operation", "operation refused");
  write(logging::level::info, "engine.runtime", "runtime opened");
  CHECK(written == std::vector<std::string>{"operation refused", "runtime opened"});

  auto all = std::vector<std::string>{};
  tel::stderr_sink(tel::stderr_logs::all, [&](logging::record const& entry) { all.emplace_back(entry.message_); })(
      logging::record{.level_     = logging::level::info,
                      .message_   = "store opened",
                      .time_      = {},
                      .component_ = "centurion.store",
                      .fields_    = none,
                      .trace_     = std::nullopt});
  CHECK(all == std::vector<std::string>{"store opened"});
}

#ifdef CENTURION_IMPULSOR_SESSION
/// Runs one Claude turn of @p scenario through `turn.call`, observed, with a store, while a reader polls its progress rows
/// as `centurion turn progress` does and gives each row to @p each.
auto watch_turn(std::string_view scenario, std::string const& say,
                std::function<void(store::turn_progress_row const&)> const& each) -> void {
  auto pattern = (fs::temp_directory_path() / "ctl-XXXXXX").string();
  REQUIRE(::mkdtemp(pattern.data()) != nullptr);
  auto const where    = fs::path{pattern};
  auto       settings = centurion::capabilities::agent_run::options{};
  settings.claude_    = CENTURION_FAKE_CLAUDE;
  // A process the host selects when a call ends must be one the test recorded; any other fails the test.
  settings.end_process_ = centurion::capabilities::call_processes::signal_only_recorded(
      where / "pids", std::chrono::system_clock::now(),
      [](int pid) { FAIL_CHECK("the host selected a process the test did not record: " << pid); });
  settings.worktrees_root_ = where / "worktrees";
  settings.evidence_root_  = where / "evidence";
  settings.environment_    = {{"FAKE_CLAUDE_SAY", say}};
  auto const stored        = centurion::capabilities::store_capability::options{
      .file_ = where / "store.db", .identity_ = store::identity_of(where / "engine.db"), .probe_ = {}};
  auto       watching = std::atomic<bool>{true};
  auto const turns    = tel::observe(centurion::capabilities::turn_capability::make(settings, stored));
  auto       reader   = std::thread([&] {
    while (watching.load()) {
      if (auto opened = store::open_reader(*stored.file_, stored.identity_); opened && *opened) {
        if (auto rows = store::turn_progress((*opened)->connection_, root); rows) {
          std::ranges::for_each(*rows, each);
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
  });
  auto       input    = json::document::parse(std::format(
      R"({{"vendor":"claude","model":"sonnet","effort":"low","deadline_ms":60000,"max_budget_usd":0.2,)"
      R"("messages":[{{"role":"user","content":[{{"type":"text","text":"@turn:{}"}}]}}],)"
      R"("tools":[{{"name":"read_file","description":"Read one file.","input_schema":{{"type":"object","properties":{{"path":{{"type":"string"}}}}}}}}]}})",
      scenario));
  auto       limits   = json::document::parse(
      R"({"vendors":["claude"],"models":{"claude":["sonnet"]},"efforts":{"claude":["low"]},"max_budget_usd":0.5,)"
      R"("max_deadline_ms":600000})");
  REQUIRE(input.has_value());
  REQUIRE(limits.has_value());
  auto executor = centurion::engine::async::thread_executor{};
  auto scope    = centurion::engine::async::task_scope{executor};
  auto result   = std::optional<cap::call_outcome>{};
  auto consume  = [&]() -> centurion::engine::async::task<void> {
    auto context                = cap::capability_context{};
    context.run_id_             = std::string{root};
    context.root_run_id_        = std::string{root};
    context.activity_id_        = "phase-0.turn-1";
    context.attempt_id_         = "attempt-1";
    context.caller_.origin_     = centurion::engine::store::workflow_origin::file;
    context.granted_by_.origin_ = centurion::engine::store::workflow_origin::file;
    result                      = co_await turns->call(std::move(context), input->root(), limits->root());
  };
  REQUIRE(scope.spawn(consume()));
  REQUIRE(scope.join().failures_.empty());
  watching = false;
  reader.join();
  REQUIRE(result.has_value());
  INFO((result->has_value() ? std::string{} : result->error().message_));
  CHECK(result->has_value());
  auto error = std::error_code{};
  fs::remove_all(where, error);
}
#endif

TEST_CASE("a model turn's streamed text reaches its progress row and never the export", "[daemon][telemetry]") {
#ifdef CENTURION_IMPULSOR_SESSION
  fake_collector collector;
  auto           seen = false;
  {
    auto const installed = exporting_to(collector);
    watch_turn("turn-slow", std::string{planted},
               [&](store::turn_progress_row const& row) { seen = seen || row.text_.contains(planted); });
  }
  CHECK(seen);
  auto const requests = collector.requests();
  REQUIRE_FALSE(requests.empty());
  for (auto const& request : requests) {
    INFO(request.path_);
    CHECK_FALSE(request.body_.contains(planted));
  }
#endif
}

TEST_CASE("a Claude turn's row shows the tool calls its reply asks for, not StructuredOutput", "[daemon][turn]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto asked    = false;
  auto plumbing = false;
  auto partial  = false;
  watch_turn("turn-reply", "Reading the readme.", [&](store::turn_progress_row const& row) {
    for (auto const& use : row.tools_) {
      asked    = asked || (use.tool_ == "read_file" && use.target_ == "README.md" && use.status_ == "asked");
      plumbing = plumbing || use.tool_ == "StructuredOutput";
    }
    partial = partial || row.text_ == "Reading the readme.";
  });
  CHECK(partial);
  CHECK(asked);
  CHECK_FALSE(plumbing);
#endif
}

namespace {

/// Whether @p text is a code: lowercase words joined by underscores, as a failure's name is.
auto is_code(std::string_view text) -> bool {
  return !text.empty() && text.front() >= 'a' && text.front() <= 'z' && std::ranges::all_of(text, [](char letter) {
    return (letter >= 'a' && letter <= 'z') || (letter >= '0' && letter <= '9') || letter == '_';
  });
}

/// Checks that every log record and span of @p requests that carries a `reason` or an `error_code` carries a code.
auto check_codes_only(std::vector<received> const& requests) -> void {
  for (auto const* path : {"/v1/logs", "/v1/traces"}) {
    for (auto const& each : items_of(requests, path)) {
      for (auto const* key : {"reason", "error_code"}) {
        if (auto const found = each.attributes_.find(key); found != each.attributes_.end()) {
          INFO(each.what_ << " " << key << "=" << found->second);
          CHECK(is_code(found->second));
        }
      }
    }
  }
}

} // namespace

// A store's failure message can hold the store's path or a statement. What is exported names the failure's code.
TEST_CASE("a model call that could not be recorded is exported as a code, never the store's message", "[daemon][telemetry]") {
  auto pattern = (fs::temp_directory_path() / "ctl-XXXXXX").string();
  REQUIRE(::mkdtemp(pattern.data()) != nullptr);
  auto const     where = fs::path{pattern};
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto       row       = store::model_call_row{.run_id_        = std::string{root},
                                                 .caller_run_id_ = std::string{root},
                                                 .activity_id_   = "a-1",
                                                 .attempt_id_    = "attempt-1",
                                                 .kind_          = "agent",
                                                 .vendor_        = "claude",
                                                 .model_         = "claude-test",
                                                 .outcome_       = "completed"};
    // The store cannot be created: its directory does not exist, and the message names the path.
    auto options      = centurion::capabilities::store_capability::options{};
    options.identity_ = "/engine/t.db";
    options.file_     = where / planted_path / "missing" / "store.db";
    record::record(options, row);
    // The store opens and a statement fails, and the message holds text the statement's trigger planted.
    auto const file = where / "store.db";
    {
      auto made = store::open_writer(file, "/engine/t.db", store::migration_mode::apply);
      REQUIRE(made.has_value());
      REQUIRE(sqlite3_exec(made->native_handle(),
                           "create trigger refuse_model_calls before insert on model_calls begin select raise(abort, '"
                           "PLANTED-statement-9b1c'); end",
                           nullptr, nullptr, nullptr) == SQLITE_OK);
    }
    options.file_ = file;
    record::record(options, row);
  }
  auto error = std::error_code{};
  fs::remove_all(where, error);
  auto const requests = collector.requests();
  REQUIRE_FALSE(requests.empty());
  for (auto const& request : requests) {
    INFO(request.path_);
    CHECK_FALSE(request.body_.contains(planted_path));
    CHECK_FALSE(request.body_.contains("PLANTED-statement-9b1c"));
  }
  auto const logs = items_of(requests, "/v1/logs");
  CHECK(std::ranges::count_if(logs, [](item const& each) { return each.what_ == "model call not recorded"; }) == 2);
  check_codes_only(requests);
}

namespace {

/// One metric point the collector received: the instrument's name and the series' attributes.
struct point {
  std::string                                     name_;
  std::map<std::string, std::string, std::less<>> attributes_;
};

/// Every metric point of @p requests.
auto points_of(std::vector<received> const& requests) -> std::vector<point> {
  auto found = std::vector<point>{};
  for (auto const& request : requests) {
    if (request.path_ != "/v1/metrics") {
      continue;
    }
    auto document = json::document::parse(request.body_);
    REQUIRE(document.has_value());
    auto resources = document->root().at_key("resourceMetrics").and_then([](json::value v) { return v.get_array(); });
    REQUIRE(resources.has_value());
    for (auto const resource : *resources) {
      auto scopes = resource.at_key("scopeMetrics").and_then([](json::value v) { return v.get_array(); });
      REQUIRE(scopes.has_value());
      for (auto const scope : *scopes) {
        auto metrics = scope.at_key("metrics").and_then([](json::value v) { return v.get_array(); });
        REQUIRE(metrics.has_value());
        for (auto const metric : *metrics) {
          auto const name = string_at(metric, "/name");
          for (auto const* shape : {"sum", "histogram", "gauge"}) {
            auto points =
                metric.at_pointer(std::string{"/"} + shape + "/dataPoints").and_then([](json::value v) { return v.get_array(); });
            if (!points) {
              continue;
            }
            for (auto const entry : *points) {
              auto made  = point{.name_ = name, .attributes_ = {}};
              auto attrs = entry.at_key("attributes").and_then([](json::value v) { return v.get_array(); });
              if (attrs) {
                for (auto const attribute : *attrs) {
                  made.attributes_[string_at(attribute, "/key")] = string_at(attribute, "/value/stringValue");
                }
              }
              found.push_back(std::move(made));
            }
          }
        }
      }
    }
  }
  return found;
}

/// Whether some point named @p name has every attribute of @p wanted.
auto has_point(std::vector<point> const& points, std::string_view name,
               std::initializer_list<std::pair<std::string_view, std::string_view>> wanted) -> bool {
  return std::ranges::any_of(points, [&](point const& each) {
    return each.name_ == name && std::ranges::all_of(wanted, [&](auto const& pair) {
             auto const found = each.attributes_.find(pair.first);
             return found != each.attributes_.end() && found->second == pair.second;
           });
  });
}

/// The labels each of Centurion's own metrics may have: every other key on a series is a failure.
auto allowed_labels() -> std::map<std::string, std::set<std::string>, std::less<>> {
  return {{"centurion.agent.tokens", {"vendor", "model", "kind", "billing", "direction"}},
          {"centurion.agent.cost", {"vendor", "model", "kind", "billing"}},
          {"centurion.agent.duration", {"vendor", "model", "kind", "outcome"}},
          {"centurion.agent.tool_denials", {"vendor", "tool", "layer"}},
          {"centurion.agent.calls_reused", {"vendor", "model"}},
          {"centurion.agent.call_processes", {"vendor", "state", "found_by"}},
          {"centurion.agent.command_failures", {"vendor", "sandbox"}},
          {"centurion.agent.admission_refusals", {"vendor", "refusal"}},
          {"centurion.sandbox.calls", {"vendor", "sandbox"}},
          {"centurion.exec.failures", {"activity_type", "reason"}},
          {"centurion.check.failures", {"reason"}},
          {"centurion.worktrees", {"action"}},
          {"centurion.gate.wait", {"decision"}},
          {"centurion.daemon.starts", {"mode"}},
          {"centurion.daemon.retirements", {"reason"}}};
}

/// Checks that every series of a metric Centurion adds has only the labels it may, and that none holds the planted text.
auto check_label_sets(std::vector<point> const& points) -> void {
  auto const allowed = allowed_labels();
  for (auto const& each : points) {
    auto const found = allowed.find(each.name_);
    if (found == allowed.end()) {
      continue;
    }
    for (auto const& [key, value] : each.attributes_) {
      INFO(each.name_ << " " << key << "=" << value);
      CHECK(found->second.contains(key));
      CHECK_FALSE(value.contains(planted));
    }
  }
}

auto hex_of(otel::span_id id) -> std::string {
  auto out = std::string{};
  for (auto const byte : id) {
    out += std::format("{:02x}", static_cast<unsigned>(byte));
  }
  return out;
}

/// A capability of @p name that answers with @p result, after telling `observe` what @p tell does.
class canned final : public cap::capability {
  cap::capability_descriptor                          _descriptor;
  std::string                                         _result;
  std::function<void(cap::capability_context const&)> _tell;

public:
  canned(std::string name, std::string result, std::function<void(cap::capability_context const&)> tell = {})
      : _descriptor{.name_                 = std::move(name),
                    .version_              = 1,
                    .input_schema_digest_  = "",
                    .output_schema_digest_ = "",
                    .limits_schema_digest_ = "",
                    .default_              = cap::call_default::once,
                    .implementation_       = "fake"},
        _result(std::move(result)), _tell(std::move(tell)) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context context, json::value, json::value)
      -> centurion::engine::async::task<cap::call_outcome> override {
    tel::launching(context);
    if (_tell) {
      _tell(context);
    }
    auto value  = json::document::parse(_result);
    auto record = json::document::parse(_result);
    if (!value || !record) {
      co_return std::unexpected(
          cap::capability_failure{.code_ = "canned_failed", .message_ = "the answer did not parse", .retryable_ = false});
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*record)};
  }
};

constexpr auto claude_receipt =
    R"({"outcome":"completed","vendor":"claude","model":"sonnet","implementation":"agent.run/claude-headless@2",)"
    R"("session_id":"sess-7","num_turns":3,"usage":{"input_tokens":100,"output_tokens":20,"cache_read_tokens":5,)"
    R"("cache_write_tokens":7},"cost_usd":0.5,"permission_denials":[]})";

} // namespace

TEST_CASE("an agent call's span and exit log carry its usage under the GenAI names, and its series say kind, billing and outcome",
          "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const agent     = tel::observe(as_open(std::make_shared<canned>("agent.run", claude_receipt)));
    REQUIRE(call_agent(*agent).has_value());
  }
  auto const  requests = collector.requests();
  auto const  spans    = items_of(requests, "/v1/traces");
  auto const* span     = find_item(spans, std::string{tel::capability_span}, "capability", "agent.run");
  REQUIRE(span != nullptr);
  CHECK(span->attributes_.at("gen_ai.usage.input_tokens") == "100");
  CHECK(span->attributes_.at("gen_ai.usage.output_tokens") == "20");
  CHECK(span->attributes_.at("gen_ai.usage.cache_read.input_tokens") == "5");
  CHECK(span->attributes_.at("gen_ai.usage.cache_creation.input_tokens") == "7");
  CHECK(span->attributes_.at("cost_usd") == "0.5");
  CHECK(span->attributes_.at("billing") == "cli_reported");
  CHECK(span->attributes_.at("num_turns") == "3");
  CHECK(span->attributes_.at("implementation") == "agent.run/claude-headless@2");
  CHECK(span->attributes_.at("vendor_session_id") == "sess-7");
  // The span is a child of the attempt's span, whose id the engine fixes from the attempt.
  CHECK(span->parent_id_ == hex_of(otel::span_id_of("attempt-1", 0)));

  auto const  logs   = items_of(requests, "/v1/logs");
  auto const* exited = find_item(logs, "agent run exited", "outcome", "completed");
  REQUIRE(exited != nullptr);
  CHECK(exited->attributes_.at("gen_ai.usage.input_tokens") == "100");
  CHECK(exited->attributes_.at("gen_ai.usage.cache_creation.input_tokens") == "7");
  CHECK(exited->attributes_.at("cost_usd") == "0.500000");
  CHECK(exited->attributes_.at("billing") == "cli_reported");
  CHECK(exited->attributes_.at("num_turns") == "3");
  CHECK(exited->attributes_.at("vendor_session_id") == "sess-7");

  auto const points = points_of(requests);
  CHECK(has_point(
      points, "centurion.agent.tokens",
      {{"vendor", "claude"}, {"model", "sonnet"}, {"kind", "agent"}, {"billing", "cli_reported"}, {"direction", "input"}}));
  CHECK(has_point(points, "centurion.agent.cost", {{"kind", "agent"}, {"billing", "cli_reported"}}));
  CHECK(has_point(points, "centurion.agent.duration", {{"kind", "agent"}, {"outcome", "completed"}}));
  check_label_sets(points);
  check_codes_only(requests);
}

TEST_CASE(
    "a model turn is observed like an agent call: started and exited logs, usage and cost by kind, an empty model as unknown",
    "[daemon][telemetry]") {
  constexpr auto turn =
      R"({"outcome":"completed","stop_reason":"end_turn","content":[],"model_calls":[{"kind":"model","vendor":"codex",)"
      R"("model":"","usage":{"input_tokens":300,"output_tokens":50,"cache_read_tokens":100,"cache_write_tokens":null},)"
      R"("cost_usd":0.00364,"billing":"codex_list_price_estimate","latency_ms":12}]})";
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const model     = tel::observe(as_open(std::make_shared<canned>("turn.call", turn)));
    REQUIRE(call_agent(*model, R"({"vendor":"codex","model":"gpt-6-luna","messages":[]})").has_value());
    REQUIRE(call_agent(*model, R"({"vendor":"codex","messages":[]})", 1).has_value());
  }
  auto const  requests = collector.requests();
  auto const  spans    = items_of(requests, "/v1/traces");
  auto const* span     = find_item(spans, std::string{tel::capability_span}, "capability", "turn.call");
  REQUIRE(span != nullptr);
  CHECK(span->attributes_.at("vendor") == "codex");
  CHECK(span->attributes_.at("gen_ai.usage.input_tokens") == "300");
  CHECK(span->attributes_.at("billing") == "codex_list_price_estimate");
  CHECK(span->attributes_.at("stop_reason") == "end_turn");

  auto const  logs    = items_of(requests, "/v1/logs");
  auto const* started = find_item(logs, "model turn started", "vendor", "codex");
  REQUIRE(started != nullptr);
  CHECK(started->attributes_.at("component") == "centurion.model");
  CHECK(started->attributes_.at("model") == "gpt-6-luna");
  auto const* exited = find_item(logs, "model turn exited", "model", "gpt-6-luna");
  REQUIRE(exited != nullptr);
  CHECK(exited->attributes_.at("stop_reason") == "end_turn");
  CHECK(exited->attributes_.at("gen_ai.usage.input_tokens") == "300");
  CHECK(exited->attributes_.at("billing") == "codex_list_price_estimate");
  CHECK(exited->attributes_.at("cost_usd") == "0.003640");
  CHECK_FALSE(exited->attributes_.at("latency_ms").empty());

  auto const points = points_of(requests);
  CHECK(
      has_point(points, "centurion.agent.tokens",
                {{"kind", "turn"}, {"model", "gpt-6-luna"}, {"billing", "codex_list_price_estimate"}, {"direction", "output"}}));
  CHECK(has_point(points, "centurion.agent.cost", {{"kind", "turn"}, {"billing", "codex_list_price_estimate"}}));
  CHECK(has_point(points, "centurion.agent.duration", {{"kind", "turn"}, {"model", "gpt-6-luna"}, {"outcome", "completed"}}));
  CHECK(has_point(points, "centurion.agent.duration", {{"kind", "turn"}, {"model", "unknown"}}));
  check_label_sets(points);
}

TEST_CASE("a Codex call's billing and estimated cost reach its span and series, though its receipt carries neither",
          "[daemon][telemetry]") {
  constexpr auto receipt =
      R"({"outcome":"completed","vendor":"codex","model":"gpt-6-luna","implementation":"agent.run/codex-exec@1",)"
      R"("usage":{"input_tokens":300,"output_tokens":50,"cache_read_tokens":100},"permission_denials":[]})";
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const priced =
        tel::observe(as_open(std::make_shared<canned>("agent.run", receipt, [](cap::capability_context const& context) {
          tel::billed(context, "codex_list_price_estimate", 0.00364);
        })));
    auto const plan = tel::observe(as_open(std::make_shared<canned>(
        "agent.run", receipt, [](cap::capability_context const& context) { tel::billed(context, "subscription", 0.0); })));
    auto const unpriced =
        tel::observe(as_open(std::make_shared<canned>("agent.run", receipt, [](cap::capability_context const& context) {
          tel::billed(context, "codex_unpriced", std::nullopt);
        })));
    REQUIRE(call_agent(*priced, R"({"vendor":"codex","model":"gpt-6-luna"})", 0).has_value());
    REQUIRE(call_agent(*plan, R"({"vendor":"codex","model":"gpt-6-luna"})", 1).has_value());
    REQUIRE(call_agent(*unpriced, R"({"vendor":"codex","model":"gpt-6-luna"})", 2).has_value());
  }
  auto const  requests = collector.requests();
  auto const  spans    = items_of(requests, "/v1/traces");
  auto const* first    = find_item(spans, std::string{tel::capability_span}, "billing", "codex_list_price_estimate");
  REQUIRE(first != nullptr);
  CHECK(first->attributes_.at("cost_usd") == "0.00364");
  auto const* second = find_item(spans, std::string{tel::capability_span}, "billing", "subscription");
  REQUIRE(second != nullptr);
  CHECK(second->attributes_.at("cost_usd") == "0");
  auto const* third = find_item(spans, std::string{tel::capability_span}, "billing", "codex_unpriced");
  REQUIRE(third != nullptr);
  CHECK_FALSE(third->attributes_.contains("cost_usd"));

  auto const points = points_of(requests);
  CHECK(has_point(points, "centurion.agent.cost", {{"vendor", "codex"}, {"billing", "codex_list_price_estimate"}}));
  CHECK(has_point(points, "centurion.agent.cost", {{"vendor", "codex"}, {"billing", "subscription"}}));
  CHECK_FALSE(has_point(points, "centurion.agent.cost", {{"billing", "codex_unpriced"}}));
  CHECK(
      has_point(points, "centurion.agent.tokens", {{"vendor", "codex"}, {"billing", "codex_unpriced"}, {"direction", "input"}}));
  check_label_sets(points);
}

TEST_CASE("an agent call's sandbox is on its span and counted, as counts and names and never a path", "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const claude =
        tel::observe(as_open(std::make_shared<canned>("agent.run", claude_receipt, [](cap::capability_context const& context) {
          tel::sandboxed(context, {.sandbox_ = "claude_sandbox", .network_ = false, .read_dirs_ = 2, .deny_read_ = 3});
        })));
    auto const bare =
        tel::observe(as_open(std::make_shared<canned>("agent.run", claude_receipt, [](cap::capability_context const& context) {
          tel::sandboxed(context, {.sandbox_ = "none", .network_ = false, .read_dirs_ = 0, .deny_read_ = 0});
        })));
    REQUIRE(call_agent(*claude, "", 0, "", "delivery").has_value());
    REQUIRE(call_agent(*bare, "", 1).has_value());
    tel::worktree("created");
    tel::worktree("kept");
    tel::worktree(planted);
  }
  auto const  requests = collector.requests();
  auto const  spans    = items_of(requests, "/v1/traces");
  auto const* span     = find_item(spans, std::string{tel::capability_span}, "sandbox", "claude_sandbox");
  REQUIRE(span != nullptr);
  CHECK(span->attributes_.at("network") == "false");
  CHECK(span->attributes_.at("read_dirs") == "2");
  CHECK(span->attributes_.at("deny_read") == "3");
  CHECK(span->attributes_.at("grant") == "delivery");
  auto const* none = find_item(spans, std::string{tel::capability_span}, "sandbox", "none");
  REQUIRE(none != nullptr);
  CHECK(none->attributes_.at("network") == "false");

  auto const points = points_of(requests);
  CHECK(has_point(points, "centurion.sandbox.calls", {{"vendor", "claude"}, {"sandbox", "claude_sandbox"}}));
  CHECK(has_point(points, "centurion.sandbox.calls", {{"vendor", "claude"}, {"sandbox", "none"}}));
  CHECK(has_point(points, "centurion.worktrees", {{"action", "created"}}));
  CHECK(has_point(points, "centurion.worktrees", {{"action", "kept"}}));
  CHECK(has_point(points, "centurion.worktrees", {{"action", "other"}}));
  check_label_sets(points);
  for (auto const& request : requests) {
    CHECK_FALSE(request.body_.contains(planted));
  }
}

TEST_CASE("a refused tool is a closed label: Claude's tools as they are, any MCP tool as mcp, any other as other",
          "[daemon][telemetry]") {
  constexpr auto receipt =
      R"({"outcome":"blocked","vendor":"claude","model":"sonnet","permission_denials":[{"tool_name":"mcp__PLANTED-a8f3c1-do-not-export__go"},)"
      R"({"tool_name":"Read"},{"tool_name":"PLANTED-a8f3c1-do-not-export"}]})";
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const agent     = tel::observe(as_open(std::make_shared<canned>("agent.run", receipt)));
    REQUIRE(call_agent(*agent).has_value());
  }
  auto const points = points_of(collector.requests());
  CHECK(has_point(points, "centurion.agent.tool_denials", {{"tool", "mcp"}}));
  CHECK(has_point(points, "centurion.agent.tool_denials", {{"tool", "Read"}}));
  CHECK(has_point(points, "centurion.agent.tool_denials", {{"tool", "other"}}));
  check_label_sets(points);
}

TEST_CASE("every process.exec that fails is counted by its activity type and reason, and a check is counted as before",
          "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const exec      = tel::observe(as_open(std::make_shared<ended_exec>(R"("exit_status":2,"timed_out":false)")));
    auto const timeout   = tel::observe(as_open(std::make_shared<ended_exec>(R"("exit_status":null,"timed_out":true)")));
    REQUIRE(call_agent(*exec, "{}", 0, "centurion.deploy@1").has_value());
    REQUIRE(call_agent(*timeout, "{}", 1, "centurion.check@1").has_value());
    REQUIRE(call_agent(*exec, "{}", 2, "").has_value());
  }
  auto const points = points_of(collector.requests());
  CHECK(has_point(points, "centurion.exec.failures", {{"activity_type", "centurion.deploy@1"}, {"reason", "exit"}}));
  CHECK(has_point(points, "centurion.exec.failures", {{"activity_type", "centurion.check@1"}, {"reason", "timeout"}}));
  CHECK(has_point(points, "centurion.exec.failures", {{"activity_type", "unknown"}, {"reason", "exit"}}));
  CHECK(has_point(points, "centurion.check.failures", {{"reason", "timeout"}}));
  CHECK_FALSE(has_point(points, "centurion.check.failures", {{"reason", "exit"}}));
  check_label_sets(points);
}

TEST_CASE("a refused agent call is logged with what was refused and counted, and the reason's text is not exported",
          "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto       context   = cap::capability_context{};
    context.run_id_      = std::string{root};
    context.root_run_id_ = std::string{root};
    context.attempt_id_  = "attempt-1";
    tel::admission_refused(context, {.vendor_ = "codex", .refusal_ = "model", .error_code_ = "agent_input_refused"});
    tel::admission_refused(context, {.vendor_           = "codex",
                                     .refusal_          = "run_tokens",
                                     .error_code_       = "agent_input_refused",
                                     .run_tokens_used_  = 900,
                                     .run_tokens_limit_ = 800});
    tel::admission_refused(
        context, {.vendor_ = std::string{planted}, .refusal_ = std::string{planted}, .error_code_ = "agent_input_refused"});
  }
  auto const  requests = collector.requests();
  auto const  logs     = items_of(requests, "/v1/logs");
  auto const* model    = find_item(logs, "agent admission refused", "refusal", "model");
  REQUIRE(model != nullptr);
  CHECK(model->severity_ == "warn");
  CHECK(model->attributes_.at("vendor") == "codex");
  CHECK(model->attributes_.at("error_code") == "agent_input_refused");
  auto const* tokens = find_item(logs, "agent admission refused", "refusal", "run_tokens");
  REQUIRE(tokens != nullptr);
  CHECK(tokens->attributes_.at("run_tokens_used") == "900");
  CHECK(tokens->attributes_.at("run_tokens_limit") == "800");

  // The vendor and the refusal come from the call's input: the log names them from the closed sets too, so planted text in
  // either leaves no trace in a log body or a log attribute.
  for (auto const& request : requests) {
    CHECK_FALSE(request.body_.contains(planted));
  }
  auto const* planted_refusal = find_item(logs, "agent admission refused", "vendor", "other");
  REQUIRE(planted_refusal != nullptr);
  CHECK(planted_refusal->attributes_.at("refusal") == "other");

  auto const points = points_of(requests);
  CHECK(has_point(points, "centurion.agent.admission_refusals", {{"vendor", "codex"}, {"refusal", "model"}}));
  CHECK(has_point(points, "centurion.agent.admission_refusals", {{"vendor", "codex"}, {"refusal", "run_tokens"}}));
  CHECK(has_point(points, "centurion.agent.admission_refusals", {{"vendor", "other"}, {"refusal", "other"}}));
  check_label_sets(points);
}

TEST_CASE("a snapshot's span says how many files and bytes it holds and no file or diff is exported", "[daemon][telemetry]") {
  auto const snapshot = std::format(
      R"({{"base_commit":"a","head":"b","files":[{{"path":"{0}"}},{{"path":"x"}}],"diff":"{0}","truncated":false}})", planted);
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const changes   = tel::observe(as_open(std::make_shared<canned>("workspace.changes", snapshot)));
    REQUIRE(call_agent(*changes).has_value());
  }
  auto const requests = collector.requests();
  for (auto const& request : requests) {
    CHECK_FALSE(request.body_.contains(planted));
  }
  auto const  spans = items_of(requests, "/v1/traces");
  auto const* span  = find_item(spans, std::string{tel::capability_span}, "capability", "workspace.changes");
  REQUIRE(span != nullptr);
  CHECK(span->attributes_.at("files_changed") == "2");
  CHECK(span->attributes_.at("bytes_changed") == std::to_string(planted.size()));
}

TEST_CASE("a gate's wait, a daemon's start and its retirement are counted with closed labels", "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const  installed = exporting_to(collector);
    bench       here;
    fake_engine on;
    REQUIRE(daemon::write_operation(*here.store_, "local", on, daemon::gate_answer_operation,
                                    R"({"target":"i-1","decision":"reject","request_key":"k-9"})")
                .has_value());
    daemon::count_daemon_start("on_demand");
    daemon::count_daemon_start("long_running");
    daemon::count_daemon_start(std::string{planted});
    for (auto const* why : {"idle", "stop", "signal", "error"}) {
      daemon::count_daemon_retirement(why);
    }
  }
  auto const points = points_of(collector.requests());
  CHECK(has_point(points, "centurion.gate.wait", {{"decision", "rejected"}}));
  CHECK(has_point(points, "centurion.daemon.starts", {{"mode", "on_demand"}}));
  CHECK(has_point(points, "centurion.daemon.starts", {{"mode", "long_running"}}));
  CHECK(has_point(points, "centurion.daemon.starts", {{"mode", "other"}}));
  for (auto const* why : {"idle", "stop", "signal", "error"}) {
    CHECK(has_point(points, "centurion.daemon.retirements", {{"reason", why}}));
  }
  check_label_sets(points);
}

TEST_CASE("a retiring daemon logs a reason from the closed set, and a flush sends what is queued while it is installed",
          "[daemon][telemetry]") {
  fake_collector collector;
  auto const     installed = exporting_to(collector);
  for (auto const* why : {"idle", "stop", "signal", "error"}) {
    daemon::log_daemon_retiring(why);
  }
  daemon::log_daemon_retiring(planted);
  // As a daemon that did not drain does before it exits without running destructors: nothing waits for the pipeline's end.
  REQUIRE(tel::flush(std::chrono::seconds{5}));
  auto const requests = collector.requests();
  auto const logs     = items_of(requests, "/v1/logs");
  for (auto const* why : {"idle", "stop", "signal", "error"}) {
    CHECK(find_item(logs, "daemon retiring", "reason", why) != nullptr);
  }
  CHECK(find_item(logs, "daemon retiring", "reason", "other") != nullptr);
  CHECK(find_item(logs, "daemon retiring", "reason", "daemon.stop") == nullptr);
  for (auto const& request : requests) {
    CHECK_FALSE(request.body_.contains(planted));
  }
}

TEST_CASE("an agent call reports the sandbox it was granted, and its commands never reach the network", "[daemon][telemetry]") {
  auto const claude = tel::agent_sandbox("claude", true, 2, 3);
  CHECK(claude.sandbox_ == "claude_sandbox");
  CHECK_FALSE(claude.network_);
  CHECK(claude.read_dirs_ == 2);
  CHECK(claude.deny_read_ == 3);
  // No commands were granted, so there are none that could reach the network, whatever process the call itself is.
  auto const bare = tel::agent_sandbox("claude", false, 0, 0);
  CHECK(bare.sandbox_ == "none");
  CHECK_FALSE(bare.network_);
  auto const codex = tel::agent_sandbox("codex", false, 1, 0);
  CHECK(codex.sandbox_ == "codex_profile");
  CHECK_FALSE(codex.network_);
}

// The host's own git is no vendor's call: it is told on the span of the commit it made, by the confinement it ran under, and
// not counted in `centurion.sandbox.calls`, whose vendors are a closed set.
TEST_CASE("a state commit's span names the confinement git ran under and no path", "[daemon][telemetry]") {
  namespace states = centurion::capabilities::state_store;
  auto pattern     = (fs::temp_directory_path() / "ctl-XXXXXX").string();
  REQUIRE(::mkdtemp(pattern.data()) != nullptr);
  auto const where = fs::path{pattern};
  auto const bare  = where / (std::string{root} + ".git");
  fs::create_directories(bare);
  auto const tree   = std::string(40, 'a');
  auto const base   = std::string(40, 'b');
  auto const commit = std::string(40, 'c');
  auto const parent = std::string(40, 'd');
  auto const runner = [&](std::vector<std::string> const& arguments, states::environment const&, std::chrono::milliseconds,
                          states::confinement const&) -> std::optional<states::git_result> {
    auto const has = [&](std::string_view word) { return std::ranges::find(arguments, word) != arguments.end(); };
    if (has("write-tree")) {
      return states::git_result{.exit_ = 0, .out_ = tree};
    }
    if (has("rev-parse")) {
      return states::git_result{.exit_ = 0, .out_ = base};
    }
    if (has("commit-tree")) {
      return states::git_result{.exit_ = 0, .out_ = commit};
    }
    return states::git_result{.exit_ = 0, .out_ = {}};
  };
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const made      = states::store{runner, {}, bare}.record(where / "tree", where / "index", parent, parent);
    CHECK(made == commit);
  }
  auto const  requests = collector.requests();
  auto const  spans    = items_of(requests, "/v1/traces");
  auto const* span     = find_item(spans, "centurion.state_store.commit", "root_run_id", root);
  REQUIRE(span != nullptr);
  CHECK(span->attributes_.at("outcome") == "recorded");
  CHECK(span->attributes_.at("sandbox") == centurion::capabilities::git_sandbox::name());
  for (auto const& request : requests) {
    CHECK_FALSE(request.body_.contains(where.string()));
  }
  auto const points = points_of(requests);
  CHECK_FALSE(has_point(points, "centurion.sandbox.calls", {{"vendor", "host"}}));
  std::error_code error;
  fs::remove_all(where, error);
}

// A command the sandbox stopped inside an allowed call leaves a failed command and no refusal. The host cannot tell which layer
// stopped it, so it says so: the record names the command by its place in the call, never by its text.
TEST_CASE("a failed command is logged with an unknown layer and not a denial", "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const claude    = tel::observe(as_open(std::make_shared<canned>(
        "agent.run",
        std::format(R"({{"outcome":"completed","vendor":"claude","model":"claude-test","permission_denials":[],)"
                    R"("commands":[{{"command":"make test","exit_code":0,"status":"ran"}},)"
                    R"({{"command":"launchctl submit /tmp/{0}","exit_code":1,"status":"failed"}}],)"
                    R"("commands_truncated":false,"tools":[]}})",
                    planted),
        [](cap::capability_context const& context) { tel::sandboxed(context, tel::agent_sandbox("claude", true, 0, 0)); })));
    auto const codex     = tel::observe(as_open(std::make_shared<canned>(
        "agent.run",
        std::format(R"({{"outcome":"completed","vendor":"codex","model":"codex-test","permission_denials":[],)"
                    R"("commands":[{{"command":"launchctl submit /tmp/{0}","exit_code":null,"status":"failed"}}],)"
                    R"("commands_truncated":false}})",
                    planted),
        [](cap::capability_context const& context) { tel::sandboxed(context, tel::agent_sandbox("codex", false, 0, 0)); })));
    auto const bare      = tel::observe(as_open(std::make_shared<canned>(
        "agent.run",
        R"({"outcome":"completed","vendor":"claude","model":"claude-test","permission_denials":[],)"
        R"("commands":[{"command":"false","exit_code":1,"status":"failed"}],"commands_truncated":false,"tools":[]})")));
    REQUIRE(call_agent(*claude, "", 1).has_value());
    REQUIRE(call_agent(*codex, "", 2).has_value());
    REQUIRE(call_agent(*bare, "", 3).has_value());
  }
  auto const requests = collector.requests();
  for (auto const& request : requests) {
    INFO(request.path_);
    CHECK_FALSE(request.body_.contains(planted));
    CHECK_FALSE(request.body_.contains("launchctl"));
    CHECK_FALSE(request.body_.contains("/tmp/"));
  }
  auto const logs   = items_of(requests, "/v1/logs");
  auto const spans  = items_of(requests, "/v1/traces");
  auto const points = points_of(requests);
  CHECK(find_item(logs, "agent tool denied", "run_id", root) == nullptr);
  auto const* claude_failed = find_item(logs, "agent command failed", "vendor", "claude");
  REQUIRE(claude_failed != nullptr);
  CHECK(claude_failed->severity_ == "info");
  CHECK(claude_failed->attributes_.at("run_id") == root);
  CHECK(claude_failed->attributes_.at("attempt_id") == "attempt-1");
  CHECK(claude_failed->attributes_.at("index") == "1");
  CHECK(claude_failed->attributes_.at("exit_code") == "1");
  CHECK(claude_failed->attributes_.at("sandbox") == "claude_sandbox");
  CHECK(claude_failed->attributes_.at("layer") == "unknown");
  auto const* exited = find_item(logs, "agent run exited", "tool_uses", "2");
  REQUIRE(exited != nullptr);
  CHECK(exited->attributes_.at("tool_denials") == "0");
  CHECK(claude_failed->span_id_ == exited->span_id_);
  auto const* codex_failed = find_item(logs, "agent command failed", "vendor", "codex");
  REQUIRE(codex_failed != nullptr);
  CHECK(codex_failed->attributes_.at("index") == "0");
  CHECK_FALSE(codex_failed->attributes_.contains("exit_code"));
  CHECK(codex_failed->attributes_.at("sandbox") == "codex_profile");
  CHECK(codex_failed->attributes_.at("layer") == "unknown");
  auto const* bare_failed = find_item(logs, "agent command failed", "sandbox", "none");
  REQUIRE(bare_failed != nullptr);
  auto const* span = find_item(spans, std::string{tel::capability_span}, "position", "1");
  REQUIRE(span != nullptr);
  CHECK(span->attributes_.at("commands_failed") == "1");
  CHECK(span->span_id_ == claude_failed->span_id_);
  CHECK(has_point(points, "centurion.agent.command_failures", {{"vendor", "claude"}, {"sandbox", "claude_sandbox"}}));
  CHECK(has_point(points, "centurion.agent.command_failures", {{"vendor", "codex"}, {"sandbox", "codex_profile"}}));
  CHECK(has_point(points, "centurion.agent.command_failures", {{"vendor", "claude"}, {"sandbox", "none"}}));
  CHECK_FALSE(has_point(points, "centurion.agent.tool_denials", {{"vendor", "claude"}}));
  check_label_sets(points);
}

// A call answered from an earlier run launched nothing: the earlier call's failed commands are not this call's.
TEST_CASE("a reused call logs no failed command", "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto const agent     = tel::observe(as_open(std::make_shared<canned>(
        "agent.run",
        R"({"outcome":"completed","vendor":"claude","model":"claude-test","permission_denials":[],)"
        R"("commands":[{"command":"false","exit_code":1,"status":"failed"}],"commands_truncated":false,"tools":[]})",
        [](cap::capability_context const& context) { tel::reused(context, "earlier-run"); })));
    REQUIRE(call_agent(*agent, "", 4).has_value());
  }
  auto const requests = collector.requests();
  auto const logs     = items_of(requests, "/v1/logs");
  CHECK(find_item(logs, "agent call reused", "source_run_id", "earlier-run") != nullptr);
  CHECK(find_item(logs, "agent command failed", "run_id", root) == nullptr);
  auto const  spans = items_of(requests, "/v1/traces");
  auto const* span  = find_item(spans, std::string{tel::capability_span}, "capability", "agent.run");
  REQUIRE(span != nullptr);
  CHECK_FALSE(span->attributes_.contains("commands_failed"));
  CHECK_FALSE(has_point(points_of(requests), "centurion.agent.command_failures", {}));
}

// Each process the host ended is named on the record: its id, how it was found, when it began and how it ended, as numbers
// and closed words. A call of more than 32 gives the first 32 and says how many were left out.
TEST_CASE("agent call processes ended names its processes", "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto       context   = cap::capability_context{};
    context.run_id_      = std::string{root};
    context.root_run_id_ = std::string{root};
    context.attempt_id_  = "attempt-1";
    context.position_    = 2;
    auto many            = tel::processes_end{.vendor_ = "claude", .found_ = 33, .mark_ = "responsibility", .anchor_ = "kept"};
    for (auto index = 0; index < 33; ++index) {
      many.entries_.push_back({.pid_ = 1000 + index, .found_by_ = "responsible", .start_ms_ = 5000 + index, .end_ = "signalled"});
    }
    tel::call_processes_ended(context, many);
    context.position_ = 3;
    tel::call_processes_ended(
        context, {.vendor_  = "codex",
                  .found_   = 3,
                  .left_    = {2002},
                  .entries_ = {{.pid_ = 2001, .found_by_ = "group", .start_ms_ = 11, .end_ = "signalled"},
                               {.pid_ = 2002, .found_by_ = "session", .start_ms_ = 22, .end_ = "left"},
                               {.pid_ = 2003, .found_by_ = "descendant", .start_ms_ = 33, .end_ = "gone_before_signal"}}});
  }
  auto const  logs = items_of(collector.requests(), "/v1/logs");
  auto const* big  = find_item(logs, "agent call processes ended", "vendor", "claude");
  REQUIRE(big != nullptr);
  auto const listed = big->attributes_.at("processes");
  CHECK(std::ranges::count(listed, ',') == 31);
  CHECK(listed.starts_with("1000:responsible:5000:signalled,1001:responsible:5001:signalled,"));
  CHECK(listed.ends_with("1031:responsible:5031:signalled"));
  CHECK_FALSE(listed.contains("1032:"));
  CHECK(big->attributes_.at("processes_omitted") == "1");
  auto const* few = find_item(logs, "agent call processes ended", "vendor", "codex");
  REQUIRE(few != nullptr);
  CHECK(few->attributes_.at("processes") == "2001:group:11:signalled,2002:session:22:left,2003:descendant:33:gone_before_signal");
  CHECK(few->attributes_.at("processes_omitted") == "0");
  CHECK(few->attributes_.at("left_pids") == "2002");
}

// A process the host saw during the call and found gone at the sweep is listed apart from the ones it ended, with how it
// saw it, and counted in its own state.
TEST_CASE("agent call processes ended lists processes gone before the sweep", "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto       context   = cap::capability_context{};
    context.run_id_      = std::string{root};
    context.root_run_id_ = std::string{root};
    context.attempt_id_  = "attempt-1";
    context.position_    = 2;
    tel::call_processes_ended(context, {.vendor_   = "claude",
                                        .mark_     = "responsibility",
                                        .anchor_   = "kept",
                                        .gone_     = {{.pid_ = 3001, .seen_by_ = "polled", .start_ms_ = 44},
                                                      {.pid_ = 3002, .seen_by_ = "polled", .start_ms_ = 55}},
                                        .observed_ = "polled",
                                        .poll_ms_  = 7});
    context.position_ = 3;
    tel::call_processes_ended(context, {.vendor_ = "codex", .mark_ = "none"});
  }
  auto const  requests = collector.requests();
  auto const  logs     = items_of(requests, "/v1/logs");
  auto const* polled   = find_item(logs, "agent call processes ended", "vendor", "claude");
  REQUIRE(polled != nullptr);
  CHECK(polled->attributes_.at("gone") == "3001:polled:44,3002:polled:55");
  CHECK(polled->attributes_.at("gone_omitted") == "0");
  CHECK(polled->attributes_.at("observed") == "polled");
  CHECK(polled->attributes_.at("poll_ms") == "7");
  auto const* none = find_item(logs, "agent call processes ended", "vendor", "codex");
  REQUIRE(none != nullptr);
  CHECK(none->attributes_.at("gone").empty());
  CHECK(none->attributes_.at("observed") == "none");
  auto const points = points_of(requests);
  CHECK(has_point(points, "centurion.agent.call_processes", {{"vendor", "claude"}, {"state", "gone"}}));
  check_label_sets(points);
}

// Every word on the new fields comes from a closed set: anything else is `other`, and no text reaches the record.
TEST_CASE("the words of the process record are closed", "[daemon][telemetry]") {
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto       context   = cap::capability_context{};
    context.run_id_      = std::string{root};
    context.root_run_id_ = std::string{root};
    context.attempt_id_  = "attempt-1";
    tel::call_processes_ended(
        context, {.vendor_   = "claude",
                  .entries_  = {{.pid_ = 7, .found_by_ = std::string{planted}, .start_ms_ = 1, .end_ = std::string{planted}}},
                  .gone_     = {{.pid_ = 8, .seen_by_ = std::string{planted}, .start_ms_ = 2}},
                  .observed_ = std::string{planted}});
  }
  auto const requests = collector.requests();
  for (auto const& request : requests) {
    CHECK_FALSE(request.body_.contains(planted));
  }
  auto const  logs  = items_of(requests, "/v1/logs");
  auto const* ended = find_item(logs, "agent call processes ended", "vendor", "claude");
  REQUIRE(ended != nullptr);
  CHECK(ended->attributes_.at("processes") == "7:other:1:other");
  CHECK(ended->attributes_.at("gone") == "8:other:2");
  CHECK(ended->attributes_.at("observed") == "other");
  check_label_sets(points_of(requests));
}

#if defined(CENTURION_IMPULSOR_SESSION) && defined(__APPLE__)
// A command of the call is refused a write by the system's sandbox while it runs, as a sandboxed Claude call's commands are. The
// system logs the refusal and the host reads it live: the record of the call's processes says how it looked and how many it saw.
TEST_CASE("a call whose child is refused a write records a logged denial", "[daemon][telemetry][sandbox_log]") {
  if (!fs::exists("/usr/bin/sandbox-exec")) {
    SKIP("sandbox-exec is not installed on this host");
  }
  auto pattern = (fs::temp_directory_path() / "ctl-XXXXXX").string();
  REQUIRE(::mkdtemp(pattern.data()) != nullptr);
  auto       error = std::error_code{};
  auto const where = fs::canonical(pattern, error);
  REQUIRE_FALSE(error);
  auto const repository = where / "repo";
  auto const denied     = where / "denied";
  REQUIRE(fs::create_directories(repository));
  REQUIRE(fs::create_directories(denied));
  REQUIRE(std::system(("cd '" + repository.string() +
                       "' && git init -q -b main && echo notes >NOTES.md && git add -A && git "
                       "-c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init")
                          .c_str()) == 0);
  auto settings         = centurion::capabilities::agent_run::options{};
  settings.claude_      = CENTURION_FAKE_CLAUDE;
  settings.call_anchor_ = CENTURION_CALL_ANCHOR;
  // A process the host selects when a call ends must be one the test recorded; any other fails the test.
  settings.end_process_ = centurion::capabilities::call_processes::signal_only_recorded(
      where / "pids", std::chrono::system_clock::now(),
      [](int pid) { FAIL_CHECK("the host selected a process the test did not record: " << pid); });
  settings.worktrees_root_ = where / "worktrees";
  settings.evidence_root_  = where / "evidence";
  settings.environment_    = {{"FAKE_CLAUDE_DENIED", denied.string()}};
  auto const agent         = tel::observe(centurion::capabilities::agent_capability::make(settings));
  auto       input         = json::document::parse(
      R"({"vendor":"claude","prompt":"refused-write","model":"haiku","effort":"low","max_budget_usd":0.5,"deadline_ms":60000})");
  auto limits = json::document::parse(std::format(
      R"({{"repository":"{}","vendors":["claude"],"models":["haiku"],"efforts":["low"],"tools":["Read","Grep","Glob","Edit"],)"
      R"("max_budget_usd":2,"max_deadline_ms":1200000}})",
      repository.string()));
  REQUIRE(input.has_value());
  REQUIRE(limits.has_value());
  fake_collector collector;
  {
    auto const installed = exporting_to(collector);
    auto       executor  = centurion::engine::async::thread_executor{};
    auto       scope     = centurion::engine::async::task_scope{executor};
    auto       result    = std::optional<cap::call_outcome>{};
    auto       consume   = [&]() -> centurion::engine::async::task<void> {
      auto context                = cap::capability_context{};
      context.run_id_             = std::string{root};
      context.root_run_id_        = std::string{root};
      context.activity_id_        = "phase-0.agent-1";
      context.attempt_id_         = "attempt-1";
      context.caller_.origin_     = centurion::engine::store::workflow_origin::file;
      context.granted_by_.origin_ = centurion::engine::store::workflow_origin::file;
      result                      = co_await agent->call(std::move(context), input->root(), limits->root());
    };
    REQUIRE(scope.spawn(consume()));
    REQUIRE(scope.join().failures_.empty());
    REQUIRE(result.has_value());
    INFO((result->has_value() ? std::string{} : result->error().message_));
    REQUIRE(result->has_value());
  }
  auto const  logs  = items_of(collector.requests(), "/v1/logs");
  auto const* ended = find_item(logs, "agent call processes ended", "vendor", "claude");
  REQUIRE(ended != nullptr);
  REQUIRE(ended->attributes_.contains("sandbox_log"));
  CHECK(ended->attributes_.at("sandbox_log") == "streamed");
  REQUIRE(ended->attributes_.contains("sandbox_denials"));
  CHECK(std::stoi(ended->attributes_.at("sandbox_denials")) >= 1);
  CHECK(ended->attributes_.at("sandbox_operations").contains("file-write"));
  fs::remove_all(where, error);
}
#endif
