/**
 * @file
 * @brief Verifies bounded asynchronous HTTP transport and trust policy.
 *
 * The suite covers URL classification, headers and bodies, buffering, streaming, cancellation, timeouts, response limits,
 * executor behavior, and trusted-host restrictions in `centurion.http`.
 */
#include <catch2/catch_test_macros.hpp>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

import centurion.async;
import centurion.http;
import centurion.http.sse;
import std;

namespace {

class fake_server {
  std::filesystem::path _ready_path;
  pid_t                 _pid{-1};
  int                   _watchdog_writer{-1};
  std::string           _base_url;

public:
  explicit fake_server(std::string_view fixture, int extra_watchdog_fd = -1, int exit_notify_fd = -1)
      : _ready_path(std::filesystem::temp_directory_path() /
                    std::format("centurion-fake-ready-{}-{}.json", static_cast<long>(::getpid()),
                                std::chrono::steady_clock::now().time_since_epoch().count())) {
    const auto scenario = std::filesystem::path(CENTURION_HTTP_FIXTURES) / fixture;
    int        watchdog[2]{};
    if (::pipe(watchdog) != 0) {
      throw std::runtime_error("failed to create fake CLIProxyAPI watchdog pipe");
    }
    const auto reader_flags            = ::fcntl(watchdog[0], F_GETFD);
    const auto writer_flags            = ::fcntl(watchdog[1], F_GETFD);
    const auto configured_writer       = writer_flags >= 0 && ::fcntl(watchdog[1], F_SETFD, writer_flags | FD_CLOEXEC) == 0;
    const auto configured_writer_flags = configured_writer ? ::fcntl(watchdog[1], F_GETFD) : -1;
    if (reader_flags < 0 || writer_flags < 0 || (reader_flags & FD_CLOEXEC) != 0 || !configured_writer ||
        configured_writer_flags < 0 || (configured_writer_flags & FD_CLOEXEC) == 0) {
      ::close(watchdog[0]);
      ::close(watchdog[1]);
      throw std::runtime_error("failed to configure fake CLIProxyAPI watchdog descriptor inheritance");
    }
    _pid = ::fork();
    if (_pid == 0) {
      ::close(watchdog[1]);
      std::vector<std::string> arguments{CENTURION_PYTHON_EXECUTABLE,
                                         CENTURION_FAKE_CLIPROXYAPI,
                                         "--scenario",
                                         scenario.string(),
                                         "--ready-file",
                                         _ready_path.string(),
                                         "--watchdog-fd",
                                         std::to_string(watchdog[0])};
      if (extra_watchdog_fd >= 0) {
        arguments.insert(arguments.end(), {"--watchdog-fd", std::to_string(extra_watchdog_fd)});
      }
      if (exit_notify_fd >= 0) {
        arguments.insert(arguments.end(), {"--exit-notify-fd", std::to_string(exit_notify_fd)});
      }
      std::vector<char*> argv;
      argv.reserve(arguments.size() + 1);
      for (auto& argument : arguments) {
        argv.push_back(argument.data());
      }
      argv.push_back(nullptr);
      ::execv(CENTURION_PYTHON_EXECUTABLE, argv.data());
      std::_Exit(127);
    }
    if (_pid < 0) {
      ::close(watchdog[0]);
      ::close(watchdog[1]);
      throw std::runtime_error("failed to fork fake CLIProxyAPI");
    }
    ::close(watchdog[0]);
    _watchdog_writer = watchdog[1];
    if (extra_watchdog_fd >= 0) {
      ::close(extra_watchdog_fd);
    }
    if (exit_notify_fd >= 0) {
      ::close(exit_notify_fd);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
      std::ifstream input(_ready_path);
      if (input) {
        const auto document = std::string(std::istreambuf_iterator<char>(input), {});
        const auto marker   = document.find("\"base_url\": \"");
        if (marker != std::string::npos) {
          const auto begin = marker + std::string_view("\"base_url\": \"").size();
          const auto end   = document.find('"', begin);
          _base_url        = document.substr(begin, end - begin);
          return;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    stop();
    throw std::runtime_error("fake CLIProxyAPI did not become ready");
  }

  ~fake_server() {
    stop();
  }

  fake_server(const fake_server&)                    = delete;
  auto operator=(const fake_server&) -> fake_server& = delete;

  [[nodiscard]] auto base_url() const -> std::string_view {
    return _base_url;
  }

private:
  auto stop() noexcept -> void {
    if (_pid > 0) {
      ::kill(_pid, SIGTERM);
      static_cast<void>(::waitpid(_pid, nullptr, 0));
      _pid = -1;
    }
    if (_watchdog_writer >= 0) {
      ::close(_watchdog_writer);
      _watchdog_writer = -1;
    }
    std::error_code ignored;
    std::filesystem::remove(_ready_path, ignored);
  }
};

auto fetch(centurion::http::client& client, centurion::http::request request,
           std::optional<std::expected<centurion::http::response, centurion::http::error>>& result)
    -> centurion::async::task<void> {
  result = co_await client.fetch(std::move(request));
}

auto run_fetch(centurion::http::client& client, centurion::async::io_executor& executor, centurion::http::request request)
    -> std::expected<centurion::http::response, centurion::http::error> {
  centurion::async::task_scope                                                    scope(executor);
  std::optional<std::expected<centurion::http::response, centurion::http::error>> result;
  REQUIRE(scope.spawn(fetch(client, std::move(request), result)));
  CHECK(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

struct stream_capture {
  long                                  status_{};
  std::string                           body_;
  centurion::http::stream_metrics       metrics_{};
  std::optional<centurion::http::error> failure_;
};

auto consume_stream(centurion::http::client& client, centurion::http::request request, centurion::http::stream_options options,
                    stream_capture& capture) -> centurion::async::task<void> {
  auto opened = co_await client.stream(std::move(request), options);
  if (!opened) {
    capture.failure_ = std::move(opened.error());
    co_return;
  }
  auto stream     = std::move(*opened);
  capture.status_ = stream.head().status_;

  static_cast<void>(co_await centurion::async::sleep_for(std::chrono::milliseconds(20)));
  while (true) {
    auto chunk = co_await stream.next();
    if (!chunk) {
      capture.failure_ = std::move(chunk.error());
      co_return;
    }
    if (!*chunk) {
      break;
    }
    capture.body_.append(**chunk);
    co_await centurion::async::reschedule();
  }
  capture.metrics_ = stream.metrics();
}

auto await_cancelled_stream(centurion::http::client& client, centurion::http::request request, std::latch& opened,
                            std::optional<centurion::http::error>& failure) -> centurion::async::task<void> {
  auto result = co_await client.stream(std::move(request));
  if (!result) {
    failure = std::move(result.error());
    opened.count_down();
    co_return;
  }
  auto stream = std::move(*result);
  opened.count_down();
  auto chunk = co_await stream.next();
  if (!chunk) {
    failure = std::move(chunk.error());
  }
}

struct sse_capture {
  std::vector<centurion::http::sse::event>   events_;
  std::optional<centurion::http::error>      transport_failure_;
  std::optional<centurion::http::sse::error> framing_failure_;
};

auto consume_sse(centurion::http::client& client, centurion::http::request request, sse_capture& capture)
    -> centurion::async::task<void> {
  auto opened = co_await client.stream(std::move(request));
  if (!opened) {
    capture.transport_failure_ = std::move(opened.error());
    co_return;
  }
  auto                         stream = std::move(*opened);
  centurion::http::sse::parser parser;
  while (true) {
    auto chunk = co_await stream.next();
    if (!chunk) {
      capture.transport_failure_ = std::move(chunk.error());
      co_return;
    }
    if (!*chunk) {
      break;
    }
    auto events = parser.push(**chunk);
    if (!events) {
      capture.framing_failure_ = std::move(events.error());
      co_return;
    }
    std::ranges::move(*events, std::back_inserter(capture.events_));
  }
  auto final_events = parser.finish();
  if (!final_events) {
    capture.framing_failure_ = std::move(final_events.error());
    co_return;
  }
  std::ranges::move(*final_events, std::back_inserter(capture.events_));
}

auto fake_exited(int exit_notify_fd, std::chrono::milliseconds timeout) -> bool {
  pollfd descriptor{.fd = exit_notify_fd, .events = POLLIN, .revents = 0};
  if (::poll(std::addressof(descriptor), 1, static_cast<int>(timeout.count())) <= 0) {
    return false;
  }
  char byte{};
  return ::read(exit_notify_fd, std::addressof(byte), 1) == 0;
}

} // namespace

TEST_CASE("libcurl discovers models from the scripted CLIProxyAPI", "[http][model][discovery]") {
  fake_server                   server("models_and_stream.json");
  centurion::async::io_executor executor;
  centurion::http::client       client(executor);
  auto                          result = run_fetch(client, executor,
                                                   centurion::http::request{
                                                       .method_  = centurion::http::method::get,
                                                       .url_     = std::format("{}/models", server.base_url()),
                                                       .headers_ = {{.name_ = "Authorization", .value_ = "Bearer test-key"}},
                                                       .body_    = "",
                                                       .timeout_ = std::chrono::seconds(30),
                                                       .max_response_bytes_ = 1024U * 1024U,
                                                       .max_header_bytes_   = 64U * 1024U,
                                                   });
  REQUIRE(result.has_value());
  CHECK(result->status_ == 200);
  CHECK(result->body_.find("claude-opus-test") != std::string::npos);
  CHECK(result->body_.find("gpt-coder-test") != std::string::npos);
}

TEST_CASE("libcurl receives a fragmented CLIProxyAPI SSE response", "[http][model][sse]") {
  fake_server                   server("models_and_stream.json");
  centurion::async::io_executor executor;
  centurion::http::client       client(executor);
  auto                          result = run_fetch(client, executor,
                                                   centurion::http::request{
                                                       .method_  = centurion::http::method::post,
                                                       .url_     = std::format("{}/chat/completions", server.base_url()),
                                                       .headers_ = {{.name_ = "Authorization", .value_ = "Bearer test-key"},
                                                                    {.name_ = "Content-Type", .value_ = "application/json"}},
                                                       .body_    = R"json({"model":"gpt-coder-test","stream":true})json",
                                                       .timeout_ = std::chrono::seconds(30),
                                                       .max_response_bytes_ = 1024U * 1024U,
                                                       .max_header_bytes_   = 64U * 1024U,
                                                   });
  REQUIRE(result.has_value());
  CHECK(result->status_ == 200);
  CHECK(result->body_ == "data: {\"choices\":[{\"delta\":{\"content\":\"hello\"}}]}\n\ndata: [DONE]\n\n");
  CHECK_FALSE(result->chunks_.empty());
}

TEST_CASE("libcurl classifies a truncated fake response as transport failure", "[http][transport][disconnect]") {
  fake_server                   server("disconnect.json");
  centurion::async::io_executor executor;
  centurion::http::client       client(executor);
  auto                          result = run_fetch(client, executor,
                                                   centurion::http::request{
                                                       .method_             = centurion::http::method::get,
                                                       .url_                = std::format("{}/fail", server.base_url()),
                                                       .headers_            = {},
                                                       .body_               = "",
                                                       .timeout_            = std::chrono::seconds(30),
                                                       .max_response_bytes_ = 1024U * 1024U,
                                                       .max_header_bytes_   = 64U * 1024U,
                                                   });
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code_ == centurion::http::error_code::transport);
  CHECK(result.error().effect_ == centurion::http::external_effect::ambiguous);
}

TEST_CASE("HTTP connect failure proves that no request bytes were dispatched", "[http][transport][pre-effect]") {
  centurion::async::io_executor executor;
  centurion::http::client       client(executor);
  auto                          result = run_fetch(client, executor,
                                                   centurion::http::request{
                                                       .method_             = centurion::http::method::post,
                                                       .url_                = "http://127.0.0.1:1/v1/chat/completions",
                                                       .headers_            = {},
                                                       .body_               = "{}",
                                                       .timeout_            = std::chrono::seconds(1),
                                                       .max_response_bytes_ = 1024U,
                                                       .max_header_bytes_   = 1024U,
                                                   });
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code_ == centurion::http::error_code::transport);
  CHECK(result.error().effect_ == centurion::http::external_effect::not_dispatched);
}

TEST_CASE("HTTP transport rejects non-loopback endpoints before dispatch", "[http][policy]") {
  centurion::async::io_executor executor;
  centurion::http::client       client(executor);
  auto                          result = run_fetch(client, executor,
                                                   centurion::http::request{
                                                       .method_             = centurion::http::method::get,
                                                       .url_                = "http://example.com/v1/models",
                                                       .headers_            = {},
                                                       .body_               = "",
                                                       .timeout_            = std::chrono::seconds(30),
                                                       .max_response_bytes_ = 1024U * 1024U,
                                                       .max_header_bytes_   = 64U * 1024U,
                                                   });
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code_ == centurion::http::error_code::invalid_request);
  CHECK(result.error().effect_ == centurion::http::external_effect::not_dispatched);
}

TEST_CASE("HTTP transport resolves only explicitly trusted hostnames", "[http][policy][hostname]") {
  fake_server                   server("models_and_stream.json");
  centurion::async::io_executor executor;
  centurion::http::client       trusted_client(executor, centurion::http::trusted_hostname_profile{.hostnames_ = {"localhost"}});

  auto trusted_url = std::string(server.base_url());
  trusted_url.replace(trusted_url.find("127.0.0.1"), std::string_view("127.0.0.1").size(), "localhost");
  auto trusted = run_fetch(trusted_client, executor,
                           centurion::http::request{.method_  = centurion::http::method::get,
                                                    .url_     = std::format("{}/models", trusted_url),
                                                    .headers_ = {{.name_ = "Authorization", .value_ = "Bearer test-key"}},
                                                    .body_    = ""});
  REQUIRE(trusted.has_value());
  CHECK(trusted->status_ == 200);

  centurion::http::client default_client(executor);
  auto                    untrusted = run_fetch(
      default_client, executor,
      centurion::http::request{
          .method_ = centurion::http::method::get, .url_ = std::format("{}/models", trusted_url), .headers_ = {}, .body_ = ""});
  REQUIRE_FALSE(untrusted.has_value());
  CHECK(untrusted.error().code_ == centurion::http::error_code::invalid_request);
}

TEST_CASE("HTTP hostname trust is exact and never inferred from private naming", "[http][policy][hostname]") {
  centurion::async::io_executor executor;
  centurion::http::client client(executor, centurion::http::trusted_hostname_profile{.hostnames_ = {"centurion-cli-proxy-api"}});

  for (const auto url :
       {"http://private.internal/v1/models", "http://10.0.0.8/v1/models", "http://centurion-cli-proxy-api.example/v1/models"}) {
    auto result =
        run_fetch(client, executor,
                  centurion::http::request{.method_ = centurion::http::method::get, .url_ = url, .headers_ = {}, .body_ = ""});
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code_ == centurion::http::error_code::invalid_request);
  }
}

TEST_CASE("HTTP transport enforces response body and header limits", "[http][limits]") {
  fake_server                   server("models_and_stream.json");
  centurion::async::io_executor executor;
  centurion::http::client       client(executor);

  auto body_limited = run_fetch(client, executor,
                                centurion::http::request{
                                    .method_             = centurion::http::method::get,
                                    .url_                = std::format("{}/models", server.base_url()),
                                    .headers_            = {{.name_ = "Authorization", .value_ = "Bearer test-key"}},
                                    .body_               = "",
                                    .timeout_            = std::chrono::seconds(30),
                                    .max_response_bytes_ = 8U,
                                    .max_header_bytes_   = 64U * 1024U,
                                });
  REQUIRE_FALSE(body_limited.has_value());
  CHECK(body_limited.error().code_ == centurion::http::error_code::response_too_large);

  auto header_limited = run_fetch(client, executor,
                                  centurion::http::request{
                                      .method_             = centurion::http::method::get,
                                      .url_                = std::format("{}/models", server.base_url()),
                                      .headers_            = {{.name_ = "Authorization", .value_ = "Bearer test-key"}},
                                      .body_               = "",
                                      .timeout_            = std::chrono::seconds(30),
                                      .max_response_bytes_ = 1024U * 1024U,
                                      .max_header_bytes_   = 8U,
                                  });
  REQUIRE_FALSE(header_limited.has_value());
  CHECK(header_limited.error().code_ == centurion::http::error_code::response_too_large);
  CHECK(header_limited.error().effect_ == centurion::http::external_effect::ambiguous);
}

TEST_CASE("HTTP transport observes structured cancellation before dispatch", "[http][cancellation]") {
  centurion::async::io_executor executor;
  centurion::http::client       client(executor);
  std::latch                    loop_entered(1);
  std::latch                    release_loop(1);
  REQUIRE(executor.try_post([&] {
    loop_entered.count_down();
    release_loop.wait();
  }) == centurion::async::schedule_status::accepted);
  loop_entered.wait();

  centurion::async::task_scope                                                    scope(executor);
  std::optional<std::expected<centurion::http::response, centurion::http::error>> result;
  REQUIRE(scope.spawn(fetch(client,
                            centurion::http::request{
                                .method_             = centurion::http::method::get,
                                .url_                = "http://127.0.0.1:1/v1/models",
                                .headers_            = {},
                                .body_               = "",
                                .timeout_            = std::chrono::seconds(30),
                                .max_response_bytes_ = 1024U,
                                .max_header_bytes_   = 1024U,
                            },
                            result)));
  REQUIRE(scope.request_stop());
  release_loop.count_down();

  CHECK(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  REQUIRE_FALSE(result->has_value());
  CHECK(result->error().code_ == centurion::http::error_code::cancelled);
  CHECK(result->error().effect_ == centurion::http::external_effect::not_dispatched);
}

TEST_CASE("streamed HTTP responses pause and resume within their byte bound", "[http][stream][backpressure]") {
  fake_server                   server("generated_stream.json");
  centurion::async::io_executor executor;
  centurion::http::client       client(executor);
  centurion::async::task_scope  scope(executor);
  stream_capture                capture;
  constexpr std::size_t         buffer_capacity = 16U * 1024U;

  REQUIRE(scope.spawn(consume_stream(client,
                                     centurion::http::request{
                                         .method_             = centurion::http::method::get,
                                         .url_                = std::format("{}/large-stream", server.base_url()),
                                         .headers_            = {},
                                         .body_               = "",
                                         .timeout_            = std::chrono::seconds(30),
                                         .max_response_bytes_ = 512U * 1024U,
                                         .max_header_bytes_   = 64U * 1024U,
                                     },
                                     centurion::http::stream_options{
                                         .buffer_capacity_  = buffer_capacity,
                                         .resume_threshold_ = 4U * 1024U,
                                     },
                                     capture)));
  CHECK(scope.join().failures_.empty());

  CHECK_FALSE(capture.failure_.has_value());
  CHECK(capture.status_ == 200L);
  CHECK(capture.body_.size() == 64U * 4096U);
  CHECK(capture.body_.starts_with("0123456789abcdef"));
  CHECK(capture.body_.ends_with("0123456789abcdef"));
  CHECK(capture.metrics_.peak_buffered_bytes_ <= buffer_capacity);
  CHECK(capture.metrics_.pause_count_ > 0U);
}

TEST_CASE("streamed HTTP responses surface a mid-body disconnect", "[http][stream][disconnect]") {
  fake_server                   server("disconnect.json");
  centurion::async::io_executor executor;
  centurion::http::client       client(executor);
  centurion::async::task_scope  scope(executor);
  stream_capture                capture;

  REQUIRE(scope.spawn(consume_stream(client,
                                     centurion::http::request{
                                         .method_             = centurion::http::method::get,
                                         .url_                = std::format("{}/fail", server.base_url()),
                                         .headers_            = {},
                                         .body_               = "",
                                         .timeout_            = std::chrono::seconds(30),
                                         .max_response_bytes_ = 1024U * 1024U,
                                         .max_header_bytes_   = 64U * 1024U,
                                     },
                                     {}, capture)));
  CHECK(scope.join().failures_.empty());

  REQUIRE(capture.failure_.has_value());
  CHECK(capture.failure_->code_ == centurion::http::error_code::transport);
  CHECK(capture.body_.empty());
}

TEST_CASE("structured cancellation wakes a stream waiting for body bytes", "[http][stream][cancellation]") {
  fake_server                           server("cancel_stream.json");
  centurion::async::io_executor         executor;
  centurion::http::client               client(executor);
  centurion::async::task_scope          scope(executor);
  std::latch                            opened(1);
  std::optional<centurion::http::error> failure;

  REQUIRE(scope.spawn(await_cancelled_stream(client,
                                             centurion::http::request{
                                                 .method_             = centurion::http::method::get,
                                                 .url_                = std::format("{}/cancel-stream", server.base_url()),
                                                 .headers_            = {},
                                                 .body_               = "",
                                                 .timeout_            = std::chrono::seconds(30),
                                                 .max_response_bytes_ = 1024U * 1024U,
                                                 .max_header_bytes_   = 64U * 1024U,
                                             },
                                             opened, failure)));
  opened.wait();
  REQUIRE(scope.request_stop());
  CHECK(scope.join().failures_.empty());

  REQUIRE(failure.has_value());
  CHECK(failure->code_ == centurion::http::error_code::cancelled);
}

TEST_CASE("streamed HTTP responses reject a buffer smaller than one curl chunk", "[http][stream][limits]") {
  centurion::async::io_executor executor;
  centurion::http::client       client(executor);
  centurion::async::task_scope  scope(executor);
  stream_capture                capture;

  REQUIRE(scope.spawn(consume_stream(client,
                                     centurion::http::request{
                                         .method_             = centurion::http::method::get,
                                         .url_                = "http://127.0.0.1:1/v1/invalid-stream",
                                         .headers_            = {},
                                         .body_               = "",
                                         .timeout_            = std::chrono::seconds(30),
                                         .max_response_bytes_ = 1024U,
                                         .max_header_bytes_   = 1024U,
                                     },
                                     centurion::http::stream_options{
                                         .buffer_capacity_  = 1024U,
                                         .resume_threshold_ = 512U,
                                     },
                                     capture)));
  CHECK(scope.join().failures_.empty());

  REQUIRE(capture.failure_.has_value());
  CHECK(capture.failure_->code_ == centurion::http::error_code::invalid_request);
}

TEST_CASE("incremental SSE framing consumes a streamed CLIProxyAPI completion", "[http][sse][model][integration]") {
  fake_server                   server("models_and_stream.json");
  centurion::async::io_executor executor;
  centurion::http::client       client(executor);
  centurion::async::task_scope  scope(executor);
  sse_capture                   capture;

  REQUIRE(scope.spawn(consume_sse(client,
                                  centurion::http::request{
                                      .method_             = centurion::http::method::post,
                                      .url_                = std::format("{}/chat/completions", server.base_url()),
                                      .headers_            = {{.name_ = "Authorization", .value_ = "Bearer test-key"},
                                                              {.name_ = "Content-Type", .value_ = "application/json"}},
                                      .body_               = R"json({"model":"gpt-coder-test","stream":true})json",
                                      .timeout_            = std::chrono::seconds(30),
                                      .max_response_bytes_ = 1024U * 1024U,
                                      .max_header_bytes_   = 64U * 1024U,
                                  },
                                  capture)));
  CHECK(scope.join().failures_.empty());

  CHECK_FALSE(capture.transport_failure_.has_value());
  CHECK_FALSE(capture.framing_failure_.has_value());
  REQUIRE(capture.events_.size() == 2U);
  CHECK(capture.events_[0].data_ == R"json({"choices":[{"delta":{"content":"hello"}}]})json");
  CHECK(capture.events_[1].data_ == "[DONE]");
}

TEST_CASE("the CLIProxyAPI fake exits when its launcher crashes", "[http][lifecycle][crash]") {
  int cleanup_to_fake[2]{};
  int fake_to_test[2]{};
  REQUIRE(::pipe(cleanup_to_fake) == 0);
  REQUIRE(::pipe(fake_to_test) == 0);
  const auto launcher = ::fork();
  REQUIRE(launcher >= 0);
  if (launcher == 0) {
    ::close(cleanup_to_fake[1]);
    ::close(fake_to_test[0]);
    try {
      fake_server fake("models_and_stream.json", cleanup_to_fake[0], fake_to_test[1]);
      // SIGKILL models an abrupt launcher crash without invoking ASan's
      // SIGSEGV handler in this intentionally terminating child.
      ::raise(SIGKILL);
      std::_Exit(1);
    } catch (...) {
      std::_Exit(1);
    }
  }
  ::close(cleanup_to_fake[0]);
  ::close(fake_to_test[1]);

  int status{};
  REQUIRE(::waitpid(launcher, std::addressof(status), 0) == launcher);
  REQUIRE(WIFSIGNALED(status));
  CHECK(WTERMSIG(status) == SIGKILL);

  const auto exited_after_launcher_crash = fake_exited(fake_to_test[0], std::chrono::seconds(3));
  CHECK(exited_after_launcher_crash);
  if (!exited_after_launcher_crash) {
    ::close(cleanup_to_fake[1]);
    CHECK(fake_exited(fake_to_test[0], std::chrono::seconds(1)));
  } else {
    ::close(cleanup_to_fake[1]);
  }
  ::close(fake_to_test[0]);
}
