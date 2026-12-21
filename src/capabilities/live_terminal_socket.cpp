/// @file
/// @brief Implements a bounded, newline-framed local read-only service.
module;

#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

module centurion.capabilities.live_terminal_socket;

import std;
import centurion.engine.json;
import centurion.capabilities.live_terminal_feed;

namespace centurion::capabilities::live_terminal_socket {
namespace {

using namespace std::chrono_literals;
using clock_type                      = std::chrono::steady_clock;
namespace json                        = engine::json;
constexpr std::size_t request_limit   = 2048;
constexpr std::size_t reply_limit     = 256 * 1024;
constexpr auto        unavailable     = "the local terminal feed is unavailable";
constexpr auto        invalid_request = "invalid terminal feed request";

struct fd {
  int value_ = -1;
  explicit fd(int value) noexcept : value_(value) {
  }
  fd(fd const&)                    = delete;
  auto operator=(fd const&) -> fd& = delete;
  ~fd() {
    if (value_ >= 0) {
      ::close(value_);
    }
  }
};

auto configure(int socket) -> bool {
#ifdef SO_NOSIGPIPE
  auto const ignore_sigpipe = 1;
  if (::setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &ignore_sigpipe, sizeof(ignore_sigpipe)) != 0) {
    return false;
  }
#endif
  return ::fcntl(socket, F_SETFD, FD_CLOEXEC) == 0 && ::fcntl(socket, F_SETFL, O_NONBLOCK) == 0;
}

auto same_user(int socket) -> bool {
#ifdef __linux__
  auto peer   = ucred{};
  auto length = static_cast<socklen_t>(sizeof(peer));
  return ::getsockopt(socket, SOL_SOCKET, SO_PEERCRED, &peer, &length) == 0 && length == sizeof(peer) && peer.uid == ::geteuid();
#else
  auto uid = uid_t{};
  auto gid = gid_t{};
  return ::getpeereid(socket, &uid, &gid) == 0 && uid == ::geteuid();
#endif
}

auto address(std::filesystem::path const& path) -> std::optional<sockaddr_un> {
  auto        result = sockaddr_un{};
  auto const& text   = path.native();
  if (!path.is_absolute() || text.size() >= sizeof(result.sun_path) || text.contains('\0') || !path.has_filename()) {
    return std::nullopt;
  }
  result.sun_family = AF_UNIX;
  std::ranges::copy(text, result.sun_path);
  return result;
}

auto wait(int socket, short event, clock_type::time_point deadline) -> bool {
  for (;;) {
    auto const left = std::chrono::ceil<std::chrono::milliseconds>(deadline - clock_type::now());
    if (left <= 0ms) {
      return false;
    }
    auto       descriptor = pollfd{.fd = socket, .events = event, .revents = 0};
    auto const selected   = ::poll(&descriptor, 1, static_cast<int>(left.count()));
    if (selected < 0 && errno == EINTR) {
      continue;
    }
    return selected > 0 && (descriptor.revents & (event | POLLHUP | POLLERR));
  }
}

auto read_line(int socket, std::size_t limit, clock_type::time_point deadline) -> std::optional<std::string> {
  auto buffer = std::array<char, 4096>{};
  auto result = std::string{};
  while (wait(socket, POLLIN, deadline)) {
    auto count = ::recv(socket, buffer.data(), std::min(buffer.size(), limit + 1 - result.size()), 0);
    if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
      continue;
    }
    if (count <= 0) {
      break;
    }
    auto       chunk   = std::string_view(buffer.data(), static_cast<std::size_t>(count));
    auto const newline = chunk.find('\n');
    if (newline != chunk.npos) {
      if (newline != chunk.size() - 1) {
        return std::nullopt;
      }
      result.append(chunk.substr(0, newline));
      return result;
    }
    result.append(chunk);
    if (result.size() > limit) {
      break;
    }
  }
  return std::nullopt;
}

auto write_all(int socket, std::string_view bytes, clock_type::time_point deadline) -> bool {
#ifdef MSG_NOSIGNAL
  constexpr auto flags = MSG_NOSIGNAL;
#else
  constexpr auto flags = 0;
#endif
  while (!bytes.empty() && wait(socket, POLLOUT, deadline)) {
    auto const sent = ::send(socket, bytes.data(), bytes.size(), flags);
    if (sent < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
      continue;
    }
    if (sent <= 0) {
      return false;
    }
    bytes.remove_prefix(static_cast<std::size_t>(sent));
  }
  return bytes.empty();
}

auto respond(live_terminal::registry const& feed, std::string_view principal, std::string_view body) -> std::string {
  auto const parsed = json::document::parse(body);
  auto object = parsed ? parsed->root().get_object() : std::expected<json::object, json::error>{std::unexpected(parsed.error())};
  if (object && object->size() == 2) {
    auto const method = parsed->at_key("method").and_then([](json::value value) { return value.get<std::string_view>(); });
    auto const args   = parsed->at_key("arguments").and_then([](json::value value) { return json::minify(value); });
    if (method && args) {
      auto result = live_terminal_feed::call(feed, principal, *method, *args);
      if (result) {
        return "{\"result\":" + *result + "}\n";
      }
    }
  }
  return "{\"error\":\"invalid terminal feed request\"}\n";
}

auto connect(int socket, sockaddr_un const& peer, clock_type::time_point deadline) -> bool {
  if (::connect(socket, reinterpret_cast<sockaddr const*>(&peer), sizeof(peer)) == 0) {
    return true;
  }
  if (errno != EINPROGRESS || !wait(socket, POLLOUT, deadline)) {
    return false;
  }
  auto error = 0;
  auto size  = static_cast<socklen_t>(sizeof(error));
  return ::getsockopt(socket, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == 0;
}

} // namespace

/// @cond implementation
struct server::state {
  std::filesystem::path                    path_;
  fd                                       listener_;
  std::shared_ptr<live_terminal::registry> registry_;
  std::string                              principal_;
  struct stat                              endpoint_{};
  std::jthread                             worker_;

  state(std::filesystem::path path, std::shared_ptr<live_terminal::registry> registry, std::string principal)
      : path_(std::move(path)), listener_(::socket(AF_UNIX, SOCK_STREAM, 0)), registry_(std::move(registry)),
        principal_(std::move(principal)) {
  }

  ~state() {
    if (worker_.joinable()) {
      worker_.request_stop();
      worker_.join();
    }
    struct stat current{};
    if (endpoint_.st_ino && ::lstat(path_.c_str(), &current) == 0 && current.st_dev == endpoint_.st_dev &&
        current.st_ino == endpoint_.st_ino && S_ISSOCK(current.st_mode)) {
      ::unlink(path_.c_str());
    }
  }

  void serve(std::stop_token stop) {
    while (!stop.stop_requested()) {
      if (!wait(listener_.value_, POLLIN, clock_type::now() + 100ms)) {
        continue;
      }
      auto peer = fd(::accept(listener_.value_, nullptr, nullptr));
      if (peer.value_ < 0 || !configure(peer.value_) || !same_user(peer.value_)) {
        continue;
      }
      auto const deadline = clock_type::now() + 500ms;
      if (auto request = read_line(peer.value_, request_limit, deadline)) {
        auto const response = respond(*registry_, principal_, *request);
        if (response.size() <= reply_limit) {
          static_cast<void>(write_all(peer.value_, response, deadline));
        }
      }
    }
  }
};
/// @endcond

server::server(std::unique_ptr<state> active) noexcept : _state(std::move(active)) {
}
server::server(server&& other) noexcept = default;
server::~server()                       = default;

auto server::start(std::filesystem::path const& path, std::shared_ptr<live_terminal::registry> registry, std::string principal)
    -> std::expected<server, std::string> {
  auto const  local = address(path);
  struct stat parent{};
  if (!local || !registry || principal.empty() || ::lstat(path.parent_path().c_str(), &parent) != 0 || !S_ISDIR(parent.st_mode) ||
      parent.st_uid != ::geteuid() || (parent.st_mode & 077) != 0) {
    return std::unexpected("the local terminal feed requires a private socket directory");
  }
  auto       active = std::make_unique<state>(path, std::move(registry), std::move(principal));
  auto const socket = active->listener_.value_;
  if (socket < 0 || !configure(socket) || ::bind(socket, reinterpret_cast<sockaddr const*>(&*local), sizeof(*local)) != 0) {
    return std::unexpected("could not bind the local terminal feed socket");
  }
  if (::lstat(path.c_str(), &active->endpoint_) != 0 || ::chmod(path.c_str(), 0600) != 0 || ::listen(socket, 8) != 0) {
    return std::unexpected("could not start the local terminal feed socket");
  }
  active->worker_ = std::jthread([state = active.get()](std::stop_token stop) { state->serve(stop); });
  return server{std::move(active)};
}

/// @cond implementation
auto call(std::filesystem::path const& path, std::string_view method, std::string_view arguments)
    -> std::expected<std::string, std::string> {
  auto const peer = address(path);
  if (!peer || method.size() > 64 || arguments.size() > 1024) {
    return std::unexpected(invalid_request);
  }
  auto args = json::document::parse(arguments);
  if (!args || !args->root().get_object()) {
    return std::unexpected(invalid_request);
  }
  auto request =
      json::writer{}.begin_object().key("method").value(method).key("arguments").value(args->root()).end_object().finish();
  if (!request || request->size() > request_limit) {
    return std::unexpected(invalid_request);
  }
  auto       socket   = fd(::socket(AF_UNIX, SOCK_STREAM, 0));
  auto const deadline = clock_type::now() + 1s;
  if (socket.value_ < 0 || !configure(socket.value_) || !connect(socket.value_, *peer, deadline) || !same_user(socket.value_) ||
      !write_all(socket.value_, *request + "\n", deadline)) {
    return std::unexpected(unavailable);
  }
  auto const raw = read_line(socket.value_, reply_limit, deadline);
  if (!raw) {
    return std::unexpected(unavailable);
  }
  auto parsed = json::document::parse(*raw);
  if (parsed) {
    auto response = parsed->at_key("result").and_then([](json::value value) { return json::minify(value); });
    if (response) {
      return *response;
    }
  }
  return std::unexpected(invalid_request);
}
/// @endcond

} // namespace centurion::capabilities::live_terminal_socket
