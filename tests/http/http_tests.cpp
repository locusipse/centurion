#include <catch2/catch_test_macros.hpp>
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>

import centurion.async;
import centurion.http;
import std;

namespace {

class fake_server {
  std::filesystem::path _ready_path;
  pid_t                 _pid{-1};
  std::string           _base_url;

public:
  explicit fake_server(std::string_view fixture)
      : _ready_path(std::filesystem::temp_directory_path() /
                    std::format("centurion-fake-ready-{}-{}.json", static_cast<long>(::getpid()),
                                std::chrono::steady_clock::now().time_since_epoch().count())) {
    const auto scenario = std::filesystem::path(CENTURION_HTTP_FIXTURES) / fixture;
    _pid                = ::fork();
    if (_pid == 0) {
      ::execl(CENTURION_PYTHON_EXECUTABLE, CENTURION_PYTHON_EXECUTABLE, CENTURION_FAKE_CLIPROXYAPI, "--scenario",
              scenario.c_str(), "--ready-file", _ready_path.c_str(), static_cast<char*>(nullptr));
      std::_Exit(127);
    }
    if (_pid < 0) {
      throw std::runtime_error("failed to fork fake CLIProxyAPI");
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
}
