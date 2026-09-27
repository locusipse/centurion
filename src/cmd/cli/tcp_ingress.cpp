/**
 * @file
 * @brief Implements authenticated loopback TCP ingress for run operations.
 *
 * The adapter resolves the shared endpoint and bearer token, exchanges bounded framed requests with `centuriond`, and
 * maps protocol responses into transport-neutral CLI outcomes.
 * @see tcp_ingress.hpp
 * @see ingress.hpp
 */
#include "tcp_ingress.hpp"

#include "grpc_ingress.hpp"

#include <arpa/inet.h>
#include <array>
#include <centurion/v1/common.pb.h>
#include <centurion/v1/run.pb.h>
#include <cerrno>
#include <cstring>
#include <format>
#include <google/protobuf/util/json_util.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <utility>

import centurion.config;
import centurion.crypto;
import centurion.identity;

// Plain (non-module) translation unit: it may freely `import` project modules
// and `#include` generated Protobuf headers, which do not compile inside a
// named-module interface with the pinned toolchain (the same pattern
// the daemon's service listener uses). It independently implements the
// tech-spec 468 wire framing from the contract rather than sharing code with
// the server adapter, so a framing
// divergence between daemon and CLI surfaces as a failing round-trip.

namespace centurion::cli {
namespace {

constexpr std::size_t  frame_header_size          = 5;
constexpr std::uint8_t method_start_run           = 1;
constexpr std::uint8_t method_get_run             = 2;
constexpr std::uint8_t method_watch_run           = 3;
constexpr std::uint8_t method_prepare_run_follow  = 13;
constexpr std::uint8_t method_list_run_executions = 38;
constexpr std::uint8_t frame_message              = 1;
constexpr std::uint8_t frame_end                  = 2;
constexpr std::uint8_t frame_error                = 3;

// Unary calls get a generous fixed timeout; live `WatchRun` calls use a short
// timeout so the receive loop can observe the caller's stop token promptly
// (mirrors the daemon's SIGINT-watcher granularity in src/cmd/cli/app.cpp).
constexpr auto unary_timeout      = std::chrono::seconds(30);
constexpr auto watch_poll_timeout = std::chrono::milliseconds(200);

auto internal_error(std::string message) -> ingress_error {
  return ingress_error{.code_ = ingress_error_code::internal, .message_ = std::move(message)};
}

/** @brief Map a `centurion::config::error` onto the CLI's exit-code buckets. */
auto classify_config_error(const config::error& failure) -> ingress_error {
  switch (failure.code()) {
  case config::error_code::invalid_configuration:
    return ingress_error{.code_ = ingress_error_code::invalid_argument, .message_ = std::string(failure.message())};
  case config::error_code::io:
  case config::error_code::unresolved_home:
    return internal_error(std::string(failure.message()));
  }
  return internal_error(std::string(failure.message()));
}

/** @brief Map the wire `centurion.v1.ErrorCode` onto the CLI's exit-code buckets. */
auto classify_wire_error(::centurion::v1::ErrorCode code) noexcept -> ingress_error_code {
  switch (code) {
  case ::centurion::v1::ERROR_CODE_UNAUTHENTICATED:
    return ingress_error_code::unauthenticated;
  case ::centurion::v1::ERROR_CODE_PERMISSION_DENIED:
    return ingress_error_code::permission_denied;
  case ::centurion::v1::ERROR_CODE_INVALID_ARGUMENT:
    return ingress_error_code::invalid_argument;
  case ::centurion::v1::ERROR_CODE_NOT_FOUND:
    return ingress_error_code::not_found;
  case ::centurion::v1::ERROR_CODE_ALREADY_EXISTS:
    return ingress_error_code::already_exists;
  case ::centurion::v1::ERROR_CODE_CONFLICT:
    return ingress_error_code::conflict;
  case ::centurion::v1::ERROR_CODE_ABORTED:
    return ingress_error_code::aborted;
  case ::centurion::v1::ERROR_CODE_FAILED_PRECONDITION:
    return ingress_error_code::failed_precondition;
  case ::centurion::v1::ERROR_CODE_INTERNAL:
    return ingress_error_code::internal;
  case ::centurion::v1::ERROR_CODE_UNSPECIFIED:
    return ingress_error_code::internal;
  case ::centurion::v1::ERROR_CODE_RESOURCE_EXHAUSTED:
    return ingress_error_code::resource_exhausted;
  case ::centurion::v1::ERROR_CODE_UNAVAILABLE:
    return ingress_error_code::unavailable;
  case ::centurion::v1::ERROR_CODE_DEADLINE_EXCEEDED:
    return ingress_error_code::deadline_exceeded;
  case ::centurion::v1::ERROR_CODE_CANCELLED:
    return ingress_error_code::cancelled;
  default:
    // The wire enum can technically carry a value outside the declared set
    // (proto3 enums are open on the wire); an untrusted peer sending one is
    // not a reason to crash the CLI.
    return ingress_error_code::internal;
  }
}

/** @brief Generate a fresh UUIDv7 request id through the shared identity contract. */
auto generate_request_id() -> std::string {
  static crypto::uuid_v7_source identifiers;
  return identifiers();
}

/** @brief Serialize a Protobuf message to canonical single-line JSON with proto field names preserved (mirrors ingress.cpp). */
template <typename Message>
auto serialize_json(const Message& message) -> std::optional<std::string> {
  ::google::protobuf::util::JsonPrintOptions options;
  options.preserve_proto_field_names = true;
  std::string json;
  if (const auto status = ::google::protobuf::util::MessageToJsonString(message, &json, options); !status.ok()) {
    return std::nullopt;
  }
  return json;
}

/** @brief Stable event-type discriminator string for one committed RunEvent (mirrors ingress.cpp). */
auto event_type_name(const ::centurion::v1::RunEvent& event) -> std::expected<std::string_view, ingress_error> {
  switch (event.payload_case()) {
  case ::centurion::v1::RunEvent::kStarted:
    return "workflow.started";
  case ::centurion::v1::RunEvent::kStatusChanged:
    return "workflow.status_changed";
  case ::centurion::v1::RunEvent::kCompleted:
    return "workflow.completed";
  case ::centurion::v1::RunEvent::kFailed:
    return "workflow.failed";
  case ::centurion::v1::RunEvent::kCancelled:
    return "workflow.cancelled";
  case ::centurion::v1::RunEvent::kActivityScheduled:
    return "activity.scheduled";
  case ::centurion::v1::RunEvent::kActivityCompleted:
    return "activity.completed";
  case ::centurion::v1::RunEvent::kActivityRetryScheduled:
    return "activity.retry_scheduled";
  case ::centurion::v1::RunEvent::kActivityFailed:
    return "activity.failed";
  case ::centurion::v1::RunEvent::kActivityReconciliationRequired:
    return "activity.reconciliation_required";
  case ::centurion::v1::RunEvent::kActivityCancelled:
    return "activity.cancelled";
  case ::centurion::v1::RunEvent::kPauseRequested:
    return "workflow.pause_requested";
  case ::centurion::v1::RunEvent::kPaused:
    return "workflow.paused";
  case ::centurion::v1::RunEvent::kResumed:
    return "workflow.resumed";
  case ::centurion::v1::RunEvent::kCancelRequested:
    return "workflow.cancel_requested";
  case ::centurion::v1::RunEvent::kTimerCancelled:
    return "timer.cancelled";
  case ::centurion::v1::RunEvent::kInteractionRequested:
    return "interaction.requested";
  case ::centurion::v1::RunEvent::kInteractionAnswered:
    return "interaction.answered";
  case ::centurion::v1::RunEvent::kInteractionTerminal: {
    switch (event.interaction_terminal().status()) {
    case ::centurion::v1::INTERACTION_STATUS_EXPIRED:
      return "interaction.expired";
    case ::centurion::v1::INTERACTION_STATUS_CANCELLED:
      return "interaction.cancelled";
    case ::centurion::v1::INTERACTION_STATUS_UNSPECIFIED:
    case ::centurion::v1::INTERACTION_STATUS_PENDING:
    case ::centurion::v1::INTERACTION_STATUS_ANSWERED:
      return std::unexpected(internal_error("daemon returned a non-terminal interaction status in a terminal event"));
    case ::centurion::v1::InteractionStatus_INT_MIN_SENTINEL_DO_NOT_USE_:
    case ::centurion::v1::InteractionStatus_INT_MAX_SENTINEL_DO_NOT_USE_:
      return std::unexpected(internal_error("daemon returned an unknown interaction status in a terminal event"));
    }
    return std::unexpected(internal_error("daemon returned an unknown interaction status in a terminal event"));
  }
  case ::centurion::v1::RunEvent::PAYLOAD_NOT_SET:
    return "unknown";
  }
  return "unknown";
}

auto event_run_status(const ::centurion::v1::RunEvent& event) -> std::optional<std::string> {
  switch (event.payload_case()) {
  case ::centurion::v1::RunEvent::kStarted:
    return ::centurion::v1::RunStatus_Name(::centurion::v1::RUN_STATUS_PENDING);
  case ::centurion::v1::RunEvent::kStatusChanged:
    return ::centurion::v1::RunStatus_Name(event.status_changed().current_status());
  case ::centurion::v1::RunEvent::kCompleted:
    return ::centurion::v1::RunStatus_Name(::centurion::v1::RUN_STATUS_COMPLETED);
  case ::centurion::v1::RunEvent::kFailed:
    return ::centurion::v1::RunStatus_Name(::centurion::v1::RUN_STATUS_FAILED);
  case ::centurion::v1::RunEvent::kCancelled:
    return ::centurion::v1::RunStatus_Name(::centurion::v1::RUN_STATUS_CANCELLED);
  case ::centurion::v1::RunEvent::kPaused:
    return ::centurion::v1::RunStatus_Name(::centurion::v1::RUN_STATUS_PAUSED);
  case ::centurion::v1::RunEvent::kResumed:
    return ::centurion::v1::RunStatus_Name(::centurion::v1::RUN_STATUS_RUNNABLE);
  default:
    return std::nullopt;
  }
}

auto encode_length(std::uint32_t value, std::array<unsigned char, frame_header_size>& header) -> void {
  header[1] = static_cast<unsigned char>((value >> 24) & 0xFFU);
  header[2] = static_cast<unsigned char>((value >> 16) & 0xFFU);
  header[3] = static_cast<unsigned char>((value >> 8) & 0xFFU);
  header[4] = static_cast<unsigned char>(value & 0xFFU);
}

auto decode_length(const std::array<unsigned char, frame_header_size>& header) -> std::uint32_t {
  return (static_cast<std::uint32_t>(header[1]) << 24) | (static_cast<std::uint32_t>(header[2]) << 16) |
         (static_cast<std::uint32_t>(header[3]) << 8) | static_cast<std::uint32_t>(header[4]);
}

/** @brief Outcome of a stop-aware blocking receive. */
enum class recv_outcome { ok, stopped, failed };

/** @brief Block until exactly @p length bytes are read, observing @p stop between socket-timeout retries. */
auto recv_all(int fd, void* buffer, std::size_t length, const std::stop_token* stop) -> recv_outcome {
  auto*       cursor    = static_cast<unsigned char*>(buffer);
  std::size_t remaining = length;
  while (remaining > 0) {
    if (stop != nullptr && stop->stop_requested()) {
      return recv_outcome::stopped;
    }
    const auto read = ::recv(fd, cursor, remaining, 0);
    if (read == 0) {
      return recv_outcome::failed; // orderly peer shutdown mid-frame or at boundary
    }
    if (read < 0) {
      if (errno == EINTR) {
        continue;
      }
      if ((errno == EAGAIN || errno == EWOULDBLOCK) && stop != nullptr) {
        continue; // receive timeout: loop back around to re-check the stop token
      }
      return recv_outcome::failed;
    }
    cursor += read;
    remaining -= static_cast<std::size_t>(read);
  }
  return recv_outcome::ok;
}

auto send_all(int fd, const void* buffer, std::size_t length) -> bool {
  const auto* cursor    = static_cast<const unsigned char*>(buffer);
  std::size_t remaining = length;
  while (remaining > 0) {
    const auto written = ::send(fd, cursor, remaining, 0);
    if (written < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    cursor += written;
    remaining -= static_cast<std::size_t>(written);
  }
  return true;
}

struct framed_response {
  std::uint8_t kind_{};
  std::string  payload_;
};

/** @brief Connect to the daemon's loopback endpoint and set a receive timeout for stop-aware reads. */
auto connect_endpoint(const tcp_endpoint& endpoint, std::chrono::milliseconds receive_timeout)
    -> std::expected<int, ingress_error> {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return std::unexpected(internal_error(std::format("create TCP socket failed: {}", std::strerror(errno))));
  }
  const int enable = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enable, sizeof(enable));

  ::sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port   = htons(endpoint.port_);
  if (::inet_pton(AF_INET, endpoint.host_.c_str(), &address.sin_addr) != 1) {
    ::close(fd);
    return std::unexpected(internal_error(std::format("invalid loopback host {}", endpoint.host_)));
  }
  if (::connect(fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) != 0) {
    const auto message = std::strerror(errno);
    ::close(fd);
    return std::unexpected(internal_error(
        std::format("connect to daemon at {}:{} failed: {}; is centuriond running with the loopback listener enabled?",
                    endpoint.host_, endpoint.port_, message)));
  }
  const auto microseconds = std::chrono::duration_cast<std::chrono::microseconds>(receive_timeout).count();
  ::timeval  timeout{.tv_sec  = static_cast<time_t>(microseconds / 1'000'000),
                     .tv_usec = static_cast<suseconds_t>(microseconds % 1'000'000)};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  return fd;
}

/** @brief Frame and send one request: `[method][token][serialized request]`. */
auto send_request(int fd, std::uint8_t method, const tcp_endpoint& endpoint, std::string_view request_bytes) -> bool {
  std::array<unsigned char, frame_header_size> header{};
  header[0]         = method;
  const auto length = static_cast<std::uint32_t>(endpoint.token_.size() + request_bytes.size());
  encode_length(length, header);
  return send_all(fd, header.data(), header.size()) && send_all(fd, endpoint.token_.data(), endpoint.token_.size()) &&
         (request_bytes.empty() || send_all(fd, request_bytes.data(), request_bytes.size()));
}

/** @brief Read one framed response, observing @p stop between socket-timeout retries when non-null. */
auto read_frame(int fd, const std::stop_token* stop) -> std::expected<std::optional<framed_response>, ingress_error> {
  std::array<unsigned char, frame_header_size> header{};
  switch (recv_all(fd, header.data(), header.size(), stop)) {
  case recv_outcome::stopped:
    return std::optional<framed_response>{};
  case recv_outcome::failed:
    return std::unexpected(internal_error("connection to daemon closed unexpectedly"));
  case recv_outcome::ok:
    break;
  }
  framed_response frame{.kind_ = header[0], .payload_ = std::string(decode_length(header), '\0')};
  if (!frame.payload_.empty()) {
    switch (recv_all(fd, frame.payload_.data(), frame.payload_.size(), stop)) {
    case recv_outcome::stopped:
      return std::optional<framed_response>{};
    case recv_outcome::failed:
      return std::unexpected(internal_error("connection to daemon closed unexpectedly"));
    case recv_outcome::ok:
      break;
    }
  }
  return std::optional<framed_response>(std::move(frame));
}

/** @brief Parse a terminal `error` frame's payload into a classified `ingress_error`. */
auto wire_error(const std::string& payload) -> ingress_error {
  ::centurion::v1::ErrorDetail detail;
  if (!detail.ParseFromString(payload)) {
    return internal_error("daemon returned an unparsable error frame");
  }
  return ingress_error{.code_ = classify_wire_error(detail.code()), .message_ = detail.message()};
}

} // namespace

auto resolve_tcp_endpoint(std::optional<std::filesystem::path> config_directory_override)
    -> std::expected<tcp_endpoint, ingress_error> {
  auto layout = config::resolve_paths(config_directory_override);
  if (!layout) {
    return std::unexpected(classify_config_error(layout.error()));
  }
  if (auto ensured = config::ensure_directory(*layout); !ensured) {
    return std::unexpected(classify_config_error(ensured.error()));
  }
  auto port = config::resolve_endpoint_port(*layout);
  if (!port) {
    return std::unexpected(classify_config_error(port.error()));
  }
  auto token = config::ensure_bearer_token(*layout);
  if (!token) {
    return std::unexpected(classify_config_error(token.error()));
  }
  return tcp_endpoint{.port_ = *port, .token_ = std::move(*token)};
}

auto start_run_over_tcp(const tcp_endpoint& endpoint, const start_run_input& input)
    -> std::expected<start_run_outcome, ingress_error> {
  ::centurion::v1::StartRunRequest request;
  request.set_request_id(input.request_id_.value_or(generate_request_id()));
  request.set_workflow_definition_id(input.definition_id_.value_or(std::string(identity::builtin_workflow_definition_id)));
  request.set_auto_resume(true);
  if (const auto parsed = ::google::protobuf::util::JsonStringToMessage(input.input_json_, request.mutable_input());
      !parsed.ok()) {
    // The rejected text is not echoed into the message: input JSON may carry a
    // credential the caller intended to keep out of diagnostics, and a parse
    // failure is not license to place it in one anyway.
    return std::unexpected(ingress_error{
        .code_    = ingress_error_code::invalid_argument,
        .message_ = std::format("invalid --input JSON: {}", parsed.message()),
    });
  }
  std::string encoded;
  if (!request.SerializeToString(&encoded)) {
    return std::unexpected(internal_error("serialize StartRun request failed"));
  }

  auto fd = connect_endpoint(endpoint, unary_timeout);
  if (!fd) {
    return std::unexpected(std::move(fd.error()));
  }
  if (!send_request(*fd, method_start_run, endpoint, encoded)) {
    ::close(*fd);
    return std::unexpected(internal_error("send StartRun request failed"));
  }
  auto frame = read_frame(*fd, nullptr);
  ::close(*fd);
  if (!frame) {
    return std::unexpected(std::move(frame.error()));
  }
  if (!frame->has_value() || (*frame)->kind_ == frame_error) {
    return std::unexpected(frame->has_value() ? wire_error((*frame)->payload_) : internal_error("no response from daemon"));
  }
  if ((*frame)->kind_ != frame_message) {
    return std::unexpected(internal_error("daemon returned an unexpected frame kind for StartRun"));
  }
  ::centurion::v1::StartRunResponse response;
  if (!response.ParseFromString((*frame)->payload_)) {
    return std::unexpected(internal_error("daemon returned an unparsable StartRun response"));
  }
  return start_run_outcome{
      .run_id_              = response.run().id(),
      .status_              = ::centurion::v1::RunStatus_Name(response.run().status()),
      .last_event_sequence_ = response.run().last_event_sequence(),
  };
}

auto list_executions_over_tcp(const tcp_endpoint& endpoint, const show_run_input& input)
    -> std::expected<list_executions_outcome, ingress_error> {
  list_executions_outcome outcome;
  std::string             token;
  for (auto page = 0; page < 100; ++page) {
    ::centurion::v1::ListRunExecutionsRequest request;
    request.set_run_id(input.run_id_);
    request.mutable_page()->set_page_size(100);
    request.mutable_page()->set_page_token(token);
    std::string encoded;
    if (!request.SerializeToString(&encoded)) {
      return std::unexpected(internal_error("serialize ListRunExecutions request failed"));
    }
    auto fd = connect_endpoint(endpoint, unary_timeout);
    if (!fd) {
      return std::unexpected(std::move(fd.error()));
    }
    if (!send_request(*fd, method_list_run_executions, endpoint, encoded)) {
      ::close(*fd);
      return std::unexpected(internal_error("send ListRunExecutions request failed"));
    }
    auto frame = read_frame(*fd, nullptr);
    ::close(*fd);
    if (!frame) {
      return std::unexpected(std::move(frame.error()));
    }
    if (!frame->has_value() || (*frame)->kind_ == frame_error) {
      return std::unexpected(frame->has_value() ? wire_error((*frame)->payload_) : internal_error("no response from daemon"));
    }
    ::centurion::v1::ListRunExecutionsResponse response;
    if ((*frame)->kind_ != frame_message || !response.ParseFromString((*frame)->payload_)) {
      return std::unexpected(internal_error("daemon returned an unparsable ListRunExecutions response"));
    }
    for (const auto& row : response.executions()) {
      outcome.executions_.push_back(execution_summary_of(row));
    }
    token = response.page().next_page_token();
    if (token.empty()) {
      break;
    }
  }
  return outcome;
}

auto show_run_over_tcp(const tcp_endpoint& endpoint, const show_run_input& input)
    -> std::expected<show_run_outcome, ingress_error> {
  ::centurion::v1::GetRunRequest request;
  request.set_run_id(input.run_id_);
  std::string encoded;
  if (!request.SerializeToString(&encoded)) {
    return std::unexpected(internal_error("serialize GetRun request failed"));
  }

  auto fd = connect_endpoint(endpoint, unary_timeout);
  if (!fd) {
    return std::unexpected(std::move(fd.error()));
  }
  if (!send_request(*fd, method_get_run, endpoint, encoded)) {
    ::close(*fd);
    return std::unexpected(internal_error("send GetRun request failed"));
  }
  auto frame = read_frame(*fd, nullptr);
  ::close(*fd);
  if (!frame) {
    return std::unexpected(std::move(frame.error()));
  }
  if (!frame->has_value() || (*frame)->kind_ == frame_error) {
    return std::unexpected(frame->has_value() ? wire_error((*frame)->payload_) : internal_error("no response from daemon"));
  }
  if ((*frame)->kind_ != frame_message) {
    return std::unexpected(internal_error("daemon returned an unexpected frame kind for GetRun"));
  }
  ::centurion::v1::GetRunResponse response;
  if (!response.ParseFromString((*frame)->payload_)) {
    return std::unexpected(internal_error("daemon returned an unparsable GetRun response"));
  }

  const auto& run        = response.run();
  auto        input_json = serialize_json(run.input());
  if (!input_json) {
    return std::unexpected(internal_error("serialize run input to JSON failed"));
  }
  show_run_outcome outcome{
      .run_id_              = run.id(),
      .status_              = ::centurion::v1::RunStatus_Name(run.status()),
      .input_json_          = std::move(*input_json),
      .result_json_         = std::nullopt,
      .error_json_          = std::nullopt,
      .last_event_sequence_ = run.last_event_sequence(),
  };
  if (run.has_result()) {
    auto result_json = serialize_json(run.result());
    if (!result_json) {
      return std::unexpected(internal_error("serialize run result to JSON failed"));
    }
    outcome.result_json_ = std::move(*result_json);
  }
  if (run.has_error()) {
    auto error_json = serialize_json(run.error());
    if (!error_json) {
      return std::unexpected(internal_error("serialize run error to JSON failed"));
    }
    outcome.error_json_ = std::move(*error_json);
  }
  return outcome;
}

auto prepare_run_follow_over_tcp(const tcp_endpoint& endpoint, const prepare_run_follow_input& input)
    -> std::expected<prepare_run_follow_outcome, ingress_error> {
  ::centurion::v1::PrepareRunFollowRequest request;
  request.set_console_session_id(input.console_session_id_);
  request.set_run_id(input.run_id_);
  request.set_after_sequence(input.after_sequence_);
  std::string encoded;
  if (!request.SerializeToString(&encoded))
    return std::unexpected(internal_error("serialize PrepareRunFollow request failed"));
  auto fd = connect_endpoint(endpoint, unary_timeout);
  if (!fd)
    return std::unexpected(std::move(fd.error()));
  if (!send_request(*fd, method_prepare_run_follow, endpoint, encoded)) {
    ::close(*fd);
    return std::unexpected(internal_error("send PrepareRunFollow request failed"));
  }
  auto frame = read_frame(*fd, nullptr);
  ::close(*fd);
  if (!frame)
    return std::unexpected(std::move(frame.error()));
  if (!frame->has_value() || (*frame)->kind_ == frame_error)
    return std::unexpected(frame->has_value() ? wire_error((*frame)->payload_) : internal_error("no response from daemon"));
  if ((*frame)->kind_ != frame_message)
    return std::unexpected(internal_error("daemon returned an unexpected frame kind for PrepareRunFollow"));
  ::centurion::v1::PrepareRunFollowResponse response;
  if (!response.ParseFromString((*frame)->payload_) || !response.has_result())
    return std::unexpected(internal_error("daemon returned an unparsable PrepareRunFollow response"));
  return prepare_run_follow_outcome{.console_session_id_ = response.result().console_session_id(),
                                    .run_id_             = response.result().run_id(),
                                    .after_sequence_     = response.result().after_sequence(),
                                    .current_sequence_   = response.result().current_sequence()};
}

auto watch_run_over_tcp(const tcp_endpoint& endpoint, const watch_run_input& input, const watch_run_line_sink& sink,
                        std::stop_token stop) -> std::expected<void, ingress_error> {
  auto                             cursor = input.after_sequence_;
  ::centurion::v1::WatchRunRequest request;
  request.set_run_id(input.run_id_);
  request.set_after_sequence(input.after_sequence_);
  request.set_replay_only(false);
  request.set_include_keepalives(true);
  if (input.console_session_id_)
    request.set_console_session_id(*input.console_session_id_);
  std::string encoded;
  if (!request.SerializeToString(&encoded)) {
    return std::unexpected(internal_error("serialize WatchRun request failed"));
  }

  auto fd = connect_endpoint(endpoint, watch_poll_timeout);
  if (!fd) {
    return std::unexpected(std::move(fd.error()));
  }
  if (!send_request(*fd, method_watch_run, endpoint, encoded)) {
    ::close(*fd);
    return std::unexpected(internal_error("send WatchRun request failed"));
  }

  while (true) {
    if (stop.stop_requested()) {
      ::close(*fd);
      return {}; // Clean stop under the CLI watch cancellation contract.
    }
    auto frame = read_frame(*fd, &stop);
    if (!frame) {
      ::close(*fd);
      return std::unexpected(std::move(frame.error()));
    }
    if (!frame->has_value()) {
      // read_frame only returns an empty optional when the stop token fired
      // mid-read; loop back to the top, which observes the same stop request
      // and returns cleanly.
      continue;
    }
    if ((*frame)->kind_ == frame_error) {
      ::close(*fd);
      return std::unexpected(wire_error((*frame)->payload_));
    }
    if ((*frame)->kind_ == frame_end) {
      ::close(*fd);
      return {};
    }
    if ((*frame)->kind_ != frame_message) {
      ::close(*fd);
      return std::unexpected(internal_error("daemon returned an unexpected frame kind for WatchRun"));
    }
    ::centurion::v1::WatchRunResponse response;
    if (!response.ParseFromString((*frame)->payload_)) {
      ::close(*fd);
      return std::unexpected(internal_error("daemon returned an unparsable WatchRun response"));
    }
    if (response.has_keepalive()) {
      if (response.has_event() || response.keepalive().last_sequence() != cursor) {
        ::close(*fd);
        return std::unexpected(internal_error("daemon returned a WatchRun keepalive with a mismatched cursor"));
      }
      continue;
    }
    if (!response.has_event() || response.event().sequence() <= cursor) {
      ::close(*fd);
      return std::unexpected(internal_error("daemon returned an invalid WatchRun event cursor"));
    }
    const auto& event      = response.event();
    const auto  event_type = event_type_name(event);
    if (!event_type) {
      ::close(*fd);
      return std::unexpected(event_type.error());
    }
    auto accepted = sink(watch_run_line{
        .sequence_       = event.sequence(),
        .event_type_     = std::string(*event_type),
        .payload_json_   = serialize_json(event).value_or(std::string{}),
        .current_status_ = event_run_status(event),
    });
    if (!accepted) {
      ::close(*fd);
      return std::unexpected(std::move(accepted.error()));
    }
    cursor = event.sequence();
  }
}

} // namespace centurion::cli
