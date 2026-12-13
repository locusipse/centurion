// The HTTPS module (ADR-0116 section 6) against a loopback server that plays a scripted response: the body reaches the
// sink in chunks, a failed status keeps its body and headers, a stall, a deadline, an aborting sink, a refused URL, a
// closed port, a self-signed TLS server trusted only through a CA bundle, and a coroutine that awaits a transfer and is
// cancelled through its stop token. No network is used.
#include <catch2/catch_test_macros.hpp>

#include <stdio.h>
#include <stdlib.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

import std;
import centurion.engine.async;
import centurion.host.https;

namespace {

namespace https = centurion::host::https;
namespace async = centurion::engine::async;
using namespace std::chrono_literals;

#ifdef MSG_NOSIGNAL
constexpr auto send_flags = MSG_NOSIGNAL;
#else
constexpr auto send_flags = 0;
#endif

// One step of a scripted response: bytes to write, then a pause.
struct step {
  std::string               bytes_;
  std::chrono::milliseconds pause_{};
};

// Serves one connection on 127.0.0.1: reads the request, then writes the steps.
class loopback {
  int          _listener{-1};
  int          _port{};
  std::string  _request;
  std::jthread _thread;

public:
  explicit loopback(std::vector<step> script) {
    _listener               = ::socket(AF_INET, SOCK_STREAM, 0);
    auto address            = sockaddr_in{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port        = 0;
    REQUIRE(::bind(_listener, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0);
    REQUIRE(::listen(_listener, 1) == 0);
    auto length = socklen_t{sizeof address};
    REQUIRE(::getsockname(_listener, reinterpret_cast<sockaddr*>(&address), &length) == 0);
    _port   = ntohs(address.sin_port);
    _thread = std::jthread([this, script = std::move(script)] {
      auto const peer = ::accept(_listener, nullptr, nullptr);
      if (peer < 0) {
        return;
      }
#ifdef SO_NOSIGPIPE
      auto const on = 1;
      ::setsockopt(peer, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
      // The whole request, headers and body, so closing never resets an unread request.
      auto buffer = std::array<char, 4096>{};
      auto wanted = std::string::npos;
      while (wanted == std::string::npos || _request.size() < wanted) {
        auto const got = ::read(peer, buffer.data(), buffer.size());
        if (got <= 0) {
          break;
        }
        _request.append(buffer.data(), static_cast<std::size_t>(got));
        auto const end = _request.find("\r\n\r\n");
        if (wanted == std::string::npos && end != std::string::npos) {
          auto const lower = std::string{"content-length: "};
          auto       head  = _request.substr(0, end);
          std::ranges::transform(head, head.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
          auto const at = head.find(lower);
          wanted        = end + 4 + (at == std::string::npos ? 0 : std::stoul(head.substr(at + lower.size())));
        }
      }
      for (auto const& each : script) {
        if (!each.bytes_.empty() && ::send(peer, each.bytes_.data(), each.bytes_.size(), send_flags) < 0) {
          break;
        }
        std::this_thread::sleep_for(each.pause_);
      }
      ::close(peer);
    });
  }
  ~loopback() {
    ::shutdown(_listener, SHUT_RDWR);
    ::close(_listener);
  }
  loopback(loopback const&)                    = delete;
  auto operator=(loopback const&) -> loopback& = delete;

  [[nodiscard]] auto url() const -> std::string {
    return std::format("http://127.0.0.1:{}/v1/messages", _port);
  }
  // The request as read; valid once the transfer has ended.
  [[nodiscard]] auto request() const -> std::string const& {
    return _request;
  }
};

auto call_to(std::string url) -> https::request {
  return https::request{.url_                 = std::move(url),
                        .headers_             = {"content-type: application/json", "x-test: one"},
                        .body_                = R"({"hello":true})",
                        .deadline_            = std::chrono::steady_clock::now() + 10s,
                        .stall_               = 5'000ms,
                        .allow_loopback_http_ = true};
}

// Runs one transfer on the shared driver and waits for it.
auto run(https::request call, https::sink body) -> https::response {
  auto ended = std::promise<https::response>{};
  auto got   = ended.get_future();
  https::shared_driver().start(std::move(call), std::move(body), [&](https::response out) { ended.set_value(std::move(out)); });
  return got.get();
}

constexpr auto sse_head = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nRequest-Id: req_1\r\nConnection: close\r\n\r\n";

} // namespace

TEST_CASE("https: the libcurl in use is new enough", "[https]") {
  CHECK(https::libcurl_usable());
}

TEST_CASE("https: a 2xx body reaches the sink in order, with the headers in lower case", "[https]") {
  auto server = loopback{{{sse_head, 0ms}, {"event: ping\ndata: {}\n\n", 50ms}, {"event: done\ndata: {}\n\n", 0ms}}};
  auto seen   = std::string{};
  auto out    = run(call_to(server.url()), [&](std::string_view chunk) {
    seen += chunk;
    return true;
  });
  CHECK_FALSE(out.failure_);
  CHECK(out.status_ == 200);
  CHECK(out.body_started_);
  CHECK(out.header("request-id") == "req_1");
  CHECK(seen == "event: ping\ndata: {}\n\nevent: done\ndata: {}\n\n");
  CHECK(server.request().starts_with("POST /v1/messages HTTP/1.1\r\n"));
  CHECK(server.request().contains("x-test: one\r\n"));
}

TEST_CASE("https: a failed status keeps its body and headers and never calls the sink", "[https]") {
  auto server = loopback{{{"HTTP/1.1 429 Too Many Requests\r\nRetry-After: 7\r\nContent-Length: 46\r\nConnection: close\r\n\r\n"
                           R"({"type":"error","error":{"type":"rate_limit"}})",
                           0ms}}};
  auto called = false;
  auto out    = run(call_to(server.url()), [&](std::string_view) {
    called = true;
    return true;
  });
  CHECK_FALSE(out.failure_);
  CHECK(out.status_ == 429);
  CHECK(out.header("retry-after") == "7");
  CHECK(out.error_body_ == R"({"type":"error","error":{"type":"rate_limit"}})");
  CHECK_FALSE(called);
  CHECK_FALSE(out.body_started_);
}

TEST_CASE("https: a response that stops sending is stalled", "[https]") {
  auto server = loopback{{{sse_head, 0ms}, {"event: ping\ndata: {}\n\n", 3'000ms}}};
  auto call   = call_to(server.url());
  call.stall_ = 300ms;
  auto out    = run(std::move(call), [](std::string_view) { return true; });
  REQUIRE(out.failure_);
  CHECK(*out.failure_ == https::failure::stalled);
  CHECK(out.body_started_);
}

TEST_CASE("https: a transfer past its deadline ends there", "[https]") {
  auto server =
      loopback{{{sse_head, 0ms}, {"event: ping\ndata: {}\n\n", 200ms}, {"event: ping\ndata: {}\n\n", 200ms}, {"", 3'000ms}}};
  auto call      = call_to(server.url());
  call.deadline_ = std::chrono::steady_clock::now() + 300ms;
  auto out       = run(std::move(call), [](std::string_view) { return true; });
  REQUIRE(out.failure_);
  CHECK(*out.failure_ == https::failure::deadline);
}

TEST_CASE("https: a sink that returns false aborts the transfer", "[https]") {
  auto server = loopback{{{sse_head, 0ms}, {"event: one\ndata: {}\n\n", 100ms}, {"event: two\ndata: {}\n\n", 3'000ms}}};
  auto chunks = 0;
  auto out    = run(call_to(server.url()), [&](std::string_view) { return ++chunks < 1; });
  REQUIRE(out.failure_);
  CHECK(*out.failure_ == https::failure::aborted);
  CHECK(chunks == 1);
}

TEST_CASE("https: only https, or plain http to loopback when asked, is allowed", "[https]") {
  auto remote = call_to("http://example.com/v1/messages");
  auto out    = run(std::move(remote), [](std::string_view) { return true; });
  REQUIRE(out.failure_);
  CHECK(*out.failure_ == https::failure::refused);

  auto unasked                 = call_to("http://127.0.0.1:9/v1/messages");
  unasked.allow_loopback_http_ = false;
  out                          = run(std::move(unasked), [](std::string_view) { return true; });
  REQUIRE(out.failure_);
  CHECK(*out.failure_ == https::failure::refused);

  auto lookalike = call_to("http://127.0.0.1.example.com/v1/messages");
  out            = run(std::move(lookalike), [](std::string_view) { return true; });
  REQUIRE(out.failure_);
  CHECK(*out.failure_ == https::failure::refused);
}

TEST_CASE("https: a closed port is a connection failure", "[https]") {
  auto port = 0;
  {
    auto server = loopback{{}};
    port        = std::stoi(server.url().substr(17, server.url().find('/', 17) - 17));
    (void)run(call_to(server.url()), [](std::string_view) { return true; });
  }
  auto out = run(call_to(std::format("http://127.0.0.1:{}/v1/messages", port)), [](std::string_view) { return true; });
  REQUIRE(out.failure_);
  CHECK(*out.failure_ == https::failure::connect);
}

TEST_CASE("https: a coroutine awaits a transfer without a thread and resumes on its executor", "[https][async]") {
  auto server   = loopback{{{sse_head, 0ms}, {"event: ping\ndata: {}\n\n", 0ms}}};
  auto executor = async::thread_executor{};
  auto scope    = async::task_scope{executor};
  auto seen     = std::string{};
  auto out      = https::response{};
  auto body     = [](std::string url, std::string& text, https::response& result) -> async::task<void> {
    result = co_await https::post(https::shared_driver(), call_to(std::move(url)), [&text](std::string_view chunk) {
      text += chunk;
      return true;
    });
  };
  REQUIRE(scope.spawn(body(server.url(), seen, out)));
  CHECK(scope.join().failures_.empty());
  CHECK_FALSE(out.failure_);
  CHECK(out.status_ == 200);
  CHECK(seen == "event: ping\ndata: {}\n\n");
}

TEST_CASE("https: the stop token of an awaiting coroutine cancels its transfer", "[https][async]") {
  auto server   = loopback{{{sse_head, 0ms}, {"event: ping\ndata: {}\n\n", 5'000ms}}};
  auto executor = async::thread_executor{};
  auto scope    = async::task_scope{executor};
  auto out      = https::response{};
  auto started  = std::promise<void>{};
  auto first    = started.get_future();
  auto body     = [](std::string url, https::response& result, std::promise<void>& go) -> async::task<void> {
    auto once = std::make_shared<std::once_flag>();
    result    = co_await https::post(https::shared_driver(), call_to(std::move(url)), [&go, once](std::string_view) {
      std::call_once(*once, [&go] { go.set_value(); });
      return true;
    });
  };
  auto const began = std::chrono::steady_clock::now();
  REQUIRE(scope.spawn(body(server.url(), out, started)));
  first.wait();
  REQUIRE(scope.request_stop());
  CHECK(scope.join().failures_.empty());
  REQUIRE(out.failure_);
  CHECK(*out.failure_ == https::failure::cancelled);
  CHECK(std::chrono::steady_clock::now() - began < 3s);
}

TEST_CASE("https: a self-signed server fails verification unless its certificate is the CA bundle", "[https][tls]") {
  if (std::system("command -v openssl >/dev/null 2>&1 && command -v python3 >/dev/null 2>&1") != 0) {
    SKIP("openssl and python3 make the test's server");
  }
  auto pattern = (std::filesystem::temp_directory_path() / "centurion-tls-XXXXXX").string();
  REQUIRE(::mkdtemp(pattern.data()) != nullptr);
  auto const dir  = std::filesystem::path{pattern};
  auto const cert = (dir / "cert.pem").string();
  auto const key  = (dir / "key.pem").string();
  REQUIRE(std::system(std::format("openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -days 1 "
                                  "-subj /CN=127.0.0.1 -addext subjectAltName=IP:127.0.0.1 -keyout '{}' -out '{}' "
                                  ">/dev/null 2>&1",
                                  key, cert)
                          .c_str()) == 0);
  // One POST is answered: the first transfer's handshake is refused by the client and never becomes a request.
  auto* server = ::popen(std::format("python3 '{}' '{}' '{}' 1", CENTURION_TLS_SERVER, cert, key).c_str(), "r");
  REQUIRE(server != nullptr);
  auto line = std::array<char, 32>{};
  REQUIRE(std::fgets(line.data(), line.size(), server) != nullptr);
  auto const url = std::format("https://127.0.0.1:{}/v1/messages", std::stoi(line.data()));

  auto untrusted                 = call_to(url);
  untrusted.allow_loopback_http_ = false;
  auto refused                   = run(untrusted, [](std::string_view) { return true; });
  REQUIRE(refused.failure_);
  CHECK(refused.status_ == 0);

  auto trusted                 = call_to(url);
  trusted.allow_loopback_http_ = false;
  trusted.ca_bundle_           = cert;
  auto seen                    = std::string{};
  auto ok                      = run(trusted, [&](std::string_view chunk) {
    seen += chunk;
    return true;
  });
  CHECK_FALSE(ok.failure_);
  CHECK(ok.status_ == 200);
  CHECK(seen == "event: ping\ndata: {}\n\n");

  CHECK(::pclose(server) == 0);
  std::filesystem::remove_all(dir);
}
