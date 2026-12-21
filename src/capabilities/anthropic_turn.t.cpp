// The anthropic vendor of `turn.call`: the request body, the event stream, the
// assembled reply, the price table, and whole turns against a loopback fake of the Messages API that plays scripted
// event streams and failures. No model is called and no network is used.
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

import std;
import centurion.engine.async;
import centurion.engine.json;
import centurion.capabilities.anthropic_turn;
import centurion.capabilities.https;
import centurion.capabilities.turn_contract;

namespace {

namespace api   = centurion::capabilities::anthropic_turn;
namespace async = centurion::engine::async;
namespace json  = centurion::engine::json;
namespace turn  = centurion::capabilities::turn_contract;
using namespace std::chrono_literals;

#ifdef MSG_NOSIGNAL
constexpr auto send_flags = MSG_NOSIGNAL;
#else
constexpr auto send_flags = 0;
#endif

constexpr auto key = "sk-ant-test-0000";

constexpr auto grant =
    R"({"vendors":["anthropic"],"models":{"anthropic":["claude-opus-5-5","claude-test-unpriced"]},"efforts":{"anthropic":["low"]},"max_budget_usd":1,"max_deadline_ms":600000})";

constexpr auto lookup_tool =
    R"({"name":"lookup","description":"Looks a word up.","input_schema":{"type":"object","required":["word"],"additionalProperties":false,"properties":{"word":{"type":"string"}}}})";

// A fake Messages API on 127.0.0.1: one scripted response per connection, in order; it keeps each request.
class fake_api {
  int                      _listener{-1};
  int                      _port{};
  std::vector<std::string> _requests;
  std::mutex               _mutex;
  std::jthread             _thread;

public:
  explicit fake_api(std::vector<std::string> responses) {
    _listener               = ::socket(AF_INET, SOCK_STREAM, 0);
    auto address            = sockaddr_in{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(_listener, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0);
    REQUIRE(::listen(_listener, 4) == 0);
    auto length = socklen_t{sizeof address};
    REQUIRE(::getsockname(_listener, reinterpret_cast<sockaddr*>(&address), &length) == 0);
    _port   = ntohs(address.sin_port);
    _thread = std::jthread([this, responses = std::move(responses)] {
      for (auto const& response : responses) {
        auto const peer = ::accept(_listener, nullptr, nullptr);
        if (peer < 0) {
          return;
        }
#ifdef SO_NOSIGPIPE
        auto const on = 1;
        ::setsockopt(peer, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
        auto request = std::string{};
        auto buffer  = std::array<char, 4096>{};
        auto wanted  = std::string::npos;
        while (wanted == std::string::npos || request.size() < wanted) {
          auto const got = ::read(peer, buffer.data(), buffer.size());
          if (got <= 0) {
            break;
          }
          request.append(buffer.data(), static_cast<std::size_t>(got));
          auto const end = request.find("\r\n\r\n");
          if (wanted == std::string::npos && end != std::string::npos) {
            auto head = request.substr(0, end);
            std::ranges::transform(head, head.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            auto const at = head.find("content-length: ");
            wanted        = end + 4 + (at == std::string::npos ? 0 : std::stoul(head.substr(at + 16)));
          }
        }
        {
          auto const lock = std::scoped_lock{_mutex};
          _requests.push_back(std::move(request));
        }
        // A response that starts with "PAUSE" holds the connection open after its body, for the stall and cancel cases.
        auto       body  = std::string_view{response};
        auto const pause = body.starts_with("PAUSE");
        if (pause) {
          body.remove_prefix(5);
        }
        (void)::send(peer, body.data(), body.size(), send_flags);
        if (pause) {
          std::this_thread::sleep_for(3s);
        }
        ::close(peer);
      }
    });
  }
  ~fake_api() {
    ::shutdown(_listener, SHUT_RDWR);
    ::close(_listener);
  }
  fake_api(fake_api const&)                    = delete;
  auto operator=(fake_api const&) -> fake_api& = delete;

  [[nodiscard]] auto base_url() const -> std::string {
    return std::format("http://127.0.0.1:{}", _port);
  }
  [[nodiscard]] auto requests() -> std::vector<std::string> {
    auto const lock = std::scoped_lock{_mutex};
    return _requests;
  }
};

// An event-stream response: the events, each `event:` and `data:`.
auto stream(std::vector<std::string> events) -> std::string {
  auto out =
      std::string{"HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nRequest-Id: req_test_1\r\nConnection: close\r\n\r\n"};
  for (auto const& each : events) {
    auto const data = json::document::parse(each);
    REQUIRE(data);
    auto const name = data->root().at_key("type").and_then([](json::value v) { return v.get<std::string_view>(); });
    REQUIRE(name);
    out += std::format("event: {}\ndata: {}\n\n", *name, each);
  }
  return out;
}

auto failed(int status, std::string_view headers, std::string_view body) -> std::string {
  return std::format("HTTP/1.1 {} X\r\nContent-Type: application/json\r\n{}Content-Length: {}\r\nConnection: close\r\n\r\n{}",
                     status, headers, body.size(), body);
}

auto start(std::uint64_t input_tokens) -> std::string {
  return std::format(
      R"({{"type":"message_start","message":{{"id":"msg_1","type":"message","role":"assistant","model":"claude-opus-5-5","content":[],"usage":{{"input_tokens":{},"cache_creation_input_tokens":100,"cache_read_input_tokens":1000,"output_tokens":1}}}}}})",
      input_tokens);
}

auto stop(std::string_view reason, std::uint64_t output_tokens, std::string_view details = "") -> std::string {
  return std::format(R"({{"type":"message_delta","delta":{{"stop_reason":"{}"{}}},"usage":{{"output_tokens":{}}}}})", reason,
                     details, output_tokens);
}

constexpr auto ping         = R"({"type":"ping"})";
constexpr auto message_stop = R"({"type":"message_stop"})";

auto text_block(std::size_t index, std::string_view text) -> std::vector<std::string> {
  return {std::format(R"({{"type":"content_block_start","index":{},"content_block":{{"type":"text","text":""}}}})", index),
          std::format(R"({{"type":"content_block_delta","index":{},"delta":{{"type":"text_delta","text":"{}"}}}})", index, text),
          std::format(R"({{"type":"content_block_stop","index":{}}})", index)};
}

auto thinking_block(std::size_t index) -> std::vector<std::string> {
  return {std::format(
              R"({{"type":"content_block_start","index":{},"content_block":{{"type":"thinking","thinking":"","signature":""}}}})",
              index),
          std::format(R"({{"type":"content_block_delta","index":{},"delta":{{"type":"signature_delta","signature":"c2ln"}}}})",
                      index),
          std::format(R"({{"type":"content_block_stop","index":{}}})", index)};
}

auto tool_block(std::size_t index, std::string_view id, std::string_view input_json) -> std::vector<std::string> {
  auto quoted = std::string{};
  for (auto const c : input_json) {
    quoted += c == '"' ? std::string{"\\\""} : std::string{c};
  }
  return {
      std::format(
          R"({{"type":"content_block_start","index":{},"content_block":{{"type":"tool_use","id":"{}","name":"lookup","input":{{}}}}}})",
          index, id),
      std::format(R"({{"type":"content_block_delta","index":{},"delta":{{"type":"input_json_delta","partial_json":"{}"}}}})",
                  index, quoted),
      std::format(R"({{"type":"content_block_stop","index":{}}})", index)};
}

auto join(std::initializer_list<std::vector<std::string>> parts) -> std::vector<std::string> {
  auto out = std::vector<std::string>{};
  for (auto const& part : parts) {
    out.insert(out.end(), part.begin(), part.end());
  }
  return out;
}

auto turn_input(std::string_view extra    = "",
                std::string_view messages = R"([{"role":"user","content":[{"type":"text","text":"Hi"}]}])") -> turn::input {
  auto const limits = turn::validate_limits(grant);
  REQUIRE(limits);
  auto const text =
      std::format(R"({{"vendor":"anthropic","model":"claude-opus-5-5","effort":"low","messages":{},"deadline_ms":60000{}}})",
                  messages, extra);
  auto call = turn::validate_input(text, *limits);
  INFO(text);
  REQUIRE(call);
  return *call;
}

auto settings_for(fake_api const& server) -> api::settings {
  return api::settings{.api_key_ = std::string{key}, .base_url_ = server.base_url(), .stall_ = 2'000ms, .backoff_ = 10ms};
}

// Runs one turn on a thread executor and returns its result.
auto run_turn(turn::input call, api::settings with, std::chrono::steady_clock::duration deadline = 20s,
              api::progress_sink on_progress = {}) -> json::document {
  auto executor = async::thread_executor{};
  auto scope    = async::task_scope{executor};
  auto out      = std::string{};
  auto body     = [](turn::input c, api::settings w, std::chrono::steady_clock::time_point until, api::progress_sink p,
                     std::string& result) -> async::task<void> {
    result = co_await api::run(std::move(c), std::move(w), centurion::capabilities::https::shared_driver(),
                               api::turn_facts{.deadline_ = until, .call_id_ = "c0ffee"}, std::move(p));
  };
  REQUIRE(scope.spawn(
      body(std::move(call), std::move(with), std::chrono::steady_clock::now() + deadline, std::move(on_progress), out)));
  REQUIRE(scope.join().failures_.empty());
  INFO(out);
  CHECK_FALSE(out.contains(key));
  auto document = json::document::parse(out);
  REQUIRE(document);
  return std::move(*document);
}

auto field(json::document const& d, std::string_view pointer) -> std::string {
  auto const found = d.at_pointer(pointer);
  if (!found) {
    return "<missing>";
  }
  if (auto const text = found->get<std::string_view>()) {
    return std::string{*text};
  }
  return json::minify(*found).value_or("<unreadable>");
}

} // namespace

TEST_CASE("anthropic: the request carries the blocks, tools, schema, effort and caching", "[anthropic]") {
  auto const messages =
      R"([{"role":"user","content":[{"type":"text","text":"Look up cat"}]},{"role":"assistant","content":[{"type":"opaque","vendor":"anthropic","block":{"type":"thinking","thinking":"","signature":"c2ln"}},{"type":"tool_use","id":"toolu_01","name":"lookup","input":{"word":"cat"}}]},{"role":"user","content":[{"type":"tool_result","tool_use_id":"toolu_01","content":[{"type":"json","value":{"noun":true}}],"is_error":false}]}])";
  auto const call = turn_input(
      std::format(R"(,"system":"Be brief.","tools":[{}],"response_schema":{{"type":"object"}})", lookup_tool), messages);
  auto const body = api::request_body(call);
  REQUIRE(body);
  auto const d = json::document::parse(*body);
  REQUIRE(d);
  CHECK(field(*d, "/model") == "claude-opus-5-5");
  CHECK(field(*d, "/max_tokens") == "64000");
  CHECK(field(*d, "/stream") == "true");
  CHECK(field(*d, "/cache_control") == R"({"type":"ephemeral"})");
  CHECK(field(*d, "/system") == "Be brief.");
  CHECK(field(*d, "/messages/1/content/0") == R"({"type":"thinking","thinking":"","signature":"c2ln"})");
  CHECK(field(*d, "/messages/1/content/1") == R"({"type":"tool_use","id":"toolu_01","name":"lookup","input":{"word":"cat"}})");
  CHECK(
      field(*d, "/messages/2/content/0") ==
      R"({"type":"tool_result","tool_use_id":"toolu_01","content":[{"type":"text","text":"{\"noun\":true}"}],"is_error":false})");
  CHECK(field(*d, "/tools/0/name") == "lookup");
  CHECK(field(*d, "/tool_choice") == R"({"type":"auto"})");
  CHECK(field(*d, "/output_config") == R"({"effort":"low","format":{"type":"json_schema","schema":{"type":"object"}}})");
  CHECK_FALSE(d->at_key("thinking"));
  CHECK_FALSE(d->at_key("fallbacks"));
}

TEST_CASE("anthropic: the event stream is split across chunks, CRLF and comments", "[anthropic]") {
  auto       events = api::event_stream{};
  auto const text   = std::string{": comment\r\nevent: ping\r\ndata: {\"type\":\"ping\"}\r\n\r\nevent: x\ndata: a\ndata: b\n\n"};
  auto       got    = std::vector<api::event_stream::event>{};
  for (auto const c : text) {
    for (auto& each : events.feed(std::string_view{&c, 1})) {
      got.push_back(std::move(each));
    }
  }
  REQUIRE(got.size() == 2);
  CHECK(got[0].name_ == "ping");
  CHECK(got[0].data_ == R"({"type":"ping"})");
  CHECK(got[1].name_ == "x");
  CHECK(got[1].data_ == "a\nb");
}

TEST_CASE("anthropic: the reply keeps thinking as opaque, text, and tool calls with the API's ids", "[anthropic]") {
  auto reply = api::message{};
  for (auto const& each : join({{start(10)},
                                thinking_block(0),
                                text_block(1, "Let me look."),
                                tool_block(2, "toolu_9", R"({"word":"dog"})"),
                                {stop("tool_use", 42), message_stop}})) {
    auto const d = json::document::parse(each);
    REQUIRE(d);
    REQUIRE(reply.apply(*d->root().at_key("type")->get<std::string_view>(), each));
  }
  CHECK(reply.stopped());
  CHECK(reply.counts().output_tokens_ == 42);
  CHECK(
      reply.content_json() ==
      R"([{"type":"opaque","vendor":"anthropic","block":{"type":"thinking","thinking":"","signature":"c2ln"}},{"type":"text","text":"Let me look."},{"type":"tool_use","id":"toolu_9","name":"lookup","input":{"word":"dog"}}])");

  auto broken = api::message{};
  CHECK_FALSE(broken.apply("content_block_start", R"({"type":"content_block_start","index":0,"content_block":{"type":"text"}})"));
}

TEST_CASE("anthropic: list prices and cost", "[anthropic]") {
  auto const opus = api::price_of("claude-opus-5-5");
  REQUIRE(opus);
  auto const counts = api::usage{
      .input_tokens_ = 1'000'000, .output_tokens_ = 1'000'000, .cache_write_tokens_ = 1'000'000, .cache_read_tokens_ = 1'000'000};
  CHECK_THAT(api::cost_usd(*opus, counts), Catch::Matchers::WithinAbs(4.0 + 20.0 + 5.0 + 0.2, 1e-9));
  CHECK_FALSE(api::price_of("claude-haiku-5-5"));
  CHECK(api::base_url_allowed("https://api.anthropic.com"));
  CHECK(api::base_url_allowed("http://127.0.0.1:8080"));
  CHECK_FALSE(api::base_url_allowed("http://127.0.0.1.example.com"));
  CHECK_FALSE(api::base_url_allowed("https://example.com"));
}

TEST_CASE("anthropic: a text turn completes with usage, cost and the request id", "[anthropic]") {
  auto server = fake_api{
      {stream(join({{start(10)}, {ping}, thinking_block(0), text_block(1, "Hello"), {stop("end_turn", 20), message_stop}}))}};
  auto const result = run_turn(turn_input(), settings_for(server));
  CHECK(field(result, "/outcome") == "completed");
  CHECK(field(result, "/stop_reason") == "end_turn");
  CHECK(
      field(result, "/content") ==
      R"([{"type":"opaque","vendor":"anthropic","block":{"type":"thinking","thinking":"","signature":"c2ln"}},{"type":"text","text":"Hello"}])");
  CHECK(field(result, "/model_calls/0/vendor") == "anthropic");
  CHECK(field(result, "/model_calls/0/usage") ==
        R"({"input_tokens":10,"output_tokens":20,"cache_read_tokens":1000,"cache_write_tokens":100})");
  CHECK(field(result, "/model_calls/0/billing") == "api_list_price");
  CHECK(field(result, "/model_calls/0/backend_version") == "2026-10-21");
  CHECK(field(result, "/extras/request_id") == "req_test_1");
  auto const cost = result.at_pointer("/model_calls/0/cost_usd")->get<double>();
  REQUIRE(cost);
  CHECK_THAT(*cost, Catch::Matchers::WithinAbs((10 * 4.0 + 20 * 20.0 + 100 * 5.0 + 1000 * 0.2) / 1e6, 1e-12));

  auto const sent = server.requests();
  REQUIRE(sent.size() == 1);
  CHECK(sent[0].starts_with("POST /v1/messages HTTP/1.1\r\n"));
  CHECK(sent[0].contains(std::format("x-api-key: {}\r\n", key)));
  CHECK(sent[0].contains("anthropic-version: 2026-10-21\r\n"));
}

TEST_CASE("anthropic: a tool call keeps the API's id; a bad input is invalid_output", "[anthropic]") {
  auto good = fake_api{
      {stream(join({{start(10)}, tool_block(0, "toolu_01A", R"({"word":"cat"})"), {stop("tool_use", 5), message_stop}}))}};
  auto const result = run_turn(turn_input(std::format(R"(,"tools":[{}])", lookup_tool)), settings_for(good));
  CHECK(field(result, "/outcome") == "completed");
  CHECK(field(result, "/stop_reason") == "tool_use");
  CHECK(field(result, "/content") == R"([{"type":"tool_use","id":"toolu_01A","name":"lookup","input":{"word":"cat"}}])");

  // Two tool calls in one turn: both kept, in order, each with its own id and checked input.
  auto       two  = fake_api{{stream(join({{start(10)},
                                           tool_block(0, "toolu_02A", R"({"word":"cat"})"),
                                           tool_block(1, "toolu_02B", R"({"word":"dog"})"),
                                           {stop("tool_use", 9), message_stop}}))}};
  auto const both = run_turn(turn_input(std::format(R"(,"tools":[{}])", lookup_tool)), settings_for(two));
  CHECK(field(both, "/outcome") == "completed");
  CHECK(field(both, "/content") == R"([{"type":"tool_use","id":"toolu_02A","name":"lookup","input":{"word":"cat"}},)"
                                   R"({"type":"tool_use","id":"toolu_02B","name":"lookup","input":{"word":"dog"}}])");

  auto bad = fake_api{
      {stream(join({{start(10)}, tool_block(0, "toolu_01B", R"({"term":"cat"})"), {stop("tool_use", 5), message_stop}}))}};
  auto const broken = run_turn(turn_input(std::format(R"(,"tools":[{}])", lookup_tool)), settings_for(bad));
  CHECK(field(broken, "/outcome") == "invalid_output");
  CHECK(field(broken, "/reason") == "tool lookup input: /word breaks required");
  CHECK(field(broken, "/model_calls/0/usage/output_tokens") == "5");
}

TEST_CASE("anthropic: a response_schema answer becomes json; a mismatch is invalid_output", "[anthropic]") {
  auto const schema = R"(,"response_schema":{"type":"object","required":["n"],"properties":{"n":{"type":"integer"}}})";
  auto       good   = fake_api{{stream(join({{start(10)}, text_block(0, R"({\"n\":3})"), {stop("end_turn", 5), message_stop}}))}};
  auto const result = run_turn(turn_input(schema), settings_for(good));
  CHECK(field(result, "/outcome") == "completed");
  CHECK(field(result, "/content") == R"([{"type":"json","value":{"n":3}}])");
  CHECK(field(result, "/structured") == R"({"n":3})");

  auto bad = fake_api{{stream(join({{start(10)}, text_block(0, R"({\"n\":\"x\"})"), {stop("end_turn", 5), message_stop}}))}};
  auto const broken = run_turn(turn_input(schema), settings_for(bad));
  CHECK(field(broken, "/outcome") == "invalid_output");
  CHECK(field(broken, "/reason") == "the answer breaks the response schema: /n breaks type");
}

TEST_CASE("anthropic: stop reasons refusal, max_tokens and others", "[anthropic]") {
  auto refusal = fake_api{{stream(
      join({{start(10)}, {stop("refusal", 0, R"(,"stop_details":{"type":"refusal","category":"cyber"})"), message_stop}}))}};
  auto result  = run_turn(turn_input(), settings_for(refusal));
  CHECK(field(result, "/outcome") == "refused");
  CHECK(field(result, "/reason") == "cyber");
  CHECK(field(result, "/content") == "[]");

  auto limit = fake_api{{stream(join({{start(10)}, text_block(0, "Hel"), {stop("max_tokens", 64000), message_stop}}))}};
  result     = run_turn(turn_input(), settings_for(limit));
  CHECK(field(result, "/outcome") == "invalid_output");
  CHECK(field(result, "/reason") == "max_tokens");

  auto paused = fake_api{{stream(join({{start(10)}, {stop("pause_turn", 1), message_stop}}))}};
  result      = run_turn(turn_input(), settings_for(paused));
  CHECK(field(result, "/outcome") == "vendor_failed");
  CHECK(field(result, "/reason") == "stop_reason pause_turn");
}

TEST_CASE("anthropic: failures before the first event, and retries", "[anthropic]") {
  auto const ok = stream(join({{start(10)}, text_block(0, "Hi"), {stop("end_turn", 2), message_stop}}));
  auto const limited =
      failed(429, "Retry-After: 0\r\n", R"({"type":"error","error":{"type":"rate_limit_error","message":"slow down"}})");
  auto const overloaded = failed(529, "", R"({"type":"error","error":{"type":"overloaded_error","message":"busy"}})");

  auto retried = fake_api{{limited, overloaded, ok}};
  auto result  = run_turn(turn_input(), settings_for(retried));
  CHECK(field(result, "/outcome") == "completed");
  CHECK(field(result, "/extras/attempts") == "3");
  CHECK(retried.requests().size() == 3);

  auto three = fake_api{{limited, limited, limited}};
  result     = run_turn(turn_input(), settings_for(three));
  CHECK(field(result, "/outcome") == "rate_limited");
  CHECK(field(result, "/retry_after_ms") == "0");
  CHECK(field(result, "/model_calls") == "[]");

  auto denied = fake_api{{failed(401, "", R"({"type":"error","error":{"type":"authentication_error","message":"no"}})")}};
  result      = run_turn(turn_input(), settings_for(denied));
  CHECK(field(result, "/outcome") == "backend_unavailable");
  CHECK(field(result, "/reason") == "authentication");
  CHECK(denied.requests().size() == 1);

  auto invalid = fake_api{{failed(400, "", R"({"type":"error","error":{"type":"invalid_request_error","message":"bad"}})")}};
  result       = run_turn(turn_input(), settings_for(invalid));
  CHECK(field(result, "/outcome") == "vendor_failed");
  CHECK(field(result, "/reason") == "invalid_request_error");
}

TEST_CASE("anthropic: a turn that has begun streaming is never retried", "[anthropic]") {
  auto server = fake_api{
      {stream(join(
           {{start(10)}, text_block(0, "Hel"), {R"({"type":"error","error":{"type":"overloaded_error","message":"busy"}})"}})),
       stream(join({{start(10)}, text_block(0, "Hi"), {stop("end_turn", 2), message_stop}}))}};
  auto const result = run_turn(turn_input(), settings_for(server));
  CHECK(field(result, "/outcome") == "vendor_failed");
  CHECK(field(result, "/reason") == "overloaded_error");
  CHECK(field(result, "/model_calls/0/vendor") == "anthropic");
  CHECK(server.requests().size() == 1);
}

TEST_CASE("anthropic: the budget stops the stream when the running cost passes it", "[anthropic]") {
  // 200,000 input tokens at $4 per million is $0.80, and the output pushes it past a $0.81 budget.
  auto       server = fake_api{{"PAUSE" + stream(join({{start(200'000)}, text_block(0, std::string(40'000, 'x'))}))}};
  auto const call   = turn_input(R"(,"max_budget_usd":0.81)");
  auto const result = run_turn(call, settings_for(server));
  CHECK(field(result, "/outcome") == "budget_exceeded");
  CHECK(field(result, "/content") == "[]");
  CHECK(field(result, "/model_calls/0/vendor") == "anthropic");
}

TEST_CASE("anthropic: a stall, the deadline and progress", "[anthropic]") {
  auto stalled = fake_api{
      {"PAUSE" +
       stream(join({{start(10)}, {R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})"}}))}};
  auto with     = settings_for(stalled);
  with.stall_   = 300ms;
  auto reported = std::make_shared<std::vector<api::progress>>();
  auto mutex    = std::make_shared<std::mutex>();
  auto result   = run_turn(turn_input(), with, 20s, [reported, mutex](api::progress const& now) {
    auto const lock = std::scoped_lock{*mutex};
    reported->push_back(now);
  });
  CHECK(field(result, "/outcome") == "backend_unavailable");
  CHECK(field(result, "/reason") == "stalled");
  REQUIRE(reported->size() == 1);
  CHECK(reported->front().output_tokens_ == 1);
  CHECK(reported->front().block_type_ == "text");

  auto slow = fake_api{{"PAUSE" + stream(join({{start(10)}}))}};
  result    = run_turn(turn_input(), settings_for(slow), 400ms);
  CHECK(field(result, "/outcome") == "deadline_exceeded");
}

TEST_CASE("anthropic: no key, an unpriced budgeted model and a remote http URL end before any request", "[anthropic]") {
  auto server = fake_api{{}};
  auto with   = settings_for(server);
  with.api_key_.reset();
  auto result = run_turn(turn_input(), with);
  CHECK(field(result, "/outcome") == "backend_unavailable");
  CHECK(field(result, "/reason") == "no ANTHROPIC_API_KEY");

  auto const limits = turn::validate_limits(grant);
  REQUIRE(limits);
  auto const unpriced = turn::validate_input(
      R"({"vendor":"anthropic","model":"claude-test-unpriced","effort":"low","messages":[{"role":"user","content":[{"type":"text","text":"Hi"}]}],"max_budget_usd":0.5,"deadline_ms":60000})",
      *limits);
  REQUIRE(unpriced);
  result = run_turn(*unpriced, settings_for(server));
  CHECK(field(result, "/reason") == "unpriced_model");

  with.api_key_  = key;
  with.base_url_ = "http://example.com";
  result         = run_turn(turn_input(), with);
  CHECK(field(result, "/reason") == "base_url");
  CHECK(server.requests().empty());
}

TEST_CASE("anthropic: the live view keeps the text and the tool uses, never the thinking", "[anthropic]") {
  auto       reply    = api::message{};
  auto const thinking = std::vector<std::string>{
      R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":"","signature":""}})",
      R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"private reasoning"}})",
      R"({"type":"content_block_stop","index":0})"};
  auto const events =
      join({{start(10)}, thinking, text_block(1, "Let me look."), tool_block(2, "toolu_9", R"({"path":"README.md"})")});
  for (auto const& each : events) {
    auto const d = json::document::parse(each);
    REQUIRE(d);
    REQUIRE(reply.apply(*d->root().at_key("type")->get<std::string_view>(), each));
  }
  auto const live = reply.live();
  CHECK(live.text_ == "Let me look.");
  CHECK_FALSE(live.text_.contains("private"));
  REQUIRE(live.tools_.size() == 1);
  CHECK(live.tools_[0].tool_ == "lookup");
  CHECK(live.tools_[0].status_ == "asked");
  CHECK(live.tools_[0].fields_.path_ == "README.md");
  CHECK(live.usage_.input_tokens_ == 10);
  CHECK(live.usage_.output_tokens_.has_value());
}
