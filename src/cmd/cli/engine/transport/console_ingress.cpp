/**
 * @file
 * @brief Implements the authenticated loopback console protocol client.
 *
 * The adapter frames console RPCs and watches over `tcp_ingress`, validates bounded responses, and translates wire
 * records into the private contracts consumed by the console controller.
 * @see console_ingress.hpp
 * @see tcp_ingress.hpp
 */
#include "console_ingress.hpp"

#include <arpa/inet.h>
#include <array>
#include <centurion/v1/common.pb.h>
#include <centurion/v1/console.pb.h>
#include <centurion/v1/health.pb.h>
#include <centurion/v1/model.pb.h>
#include <centurion/v1/workspace.pb.h>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <format>
#include <google/protobuf/util/json_util.h>
#include <google/protobuf/util/message_differencer.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <unordered_set>
#include <utility>

namespace centurion::cli {
namespace {

constexpr std::size_t  frame_header_size           = 5;
constexpr std::uint8_t method_create_console       = 4;
constexpr std::uint8_t method_get_console          = 5;
constexpr std::uint8_t method_list_consoles        = 6;
constexpr std::uint8_t method_close_console        = 7;
constexpr std::uint8_t method_submit_console       = 9;
constexpr std::uint8_t method_watch_console        = 10;
constexpr std::uint8_t method_command_catalog      = 11;
constexpr std::uint8_t method_refresh_models       = 12;
constexpr std::uint8_t method_list_models          = 24;
constexpr std::uint8_t method_get_model_selection  = 26;
constexpr std::uint8_t method_select_model         = 27;
constexpr std::uint8_t method_watch_models         = 28;
constexpr std::uint8_t method_check_health         = 8;
constexpr std::uint8_t method_register_workspace   = 19;
constexpr std::uint8_t method_unregister_workspace = 20;
constexpr std::uint8_t method_list_workspaces      = 21;
constexpr std::uint8_t method_select_workspace     = 23;
constexpr std::uint8_t frame_message               = 1;
constexpr std::uint8_t frame_end                   = 2;
constexpr std::uint8_t frame_error                 = 3;
constexpr auto         unary_timeout               = std::chrono::seconds(30);
constexpr auto         watch_poll_timeout          = std::chrono::milliseconds(200);
constexpr std::size_t  maximum_render_fields       = 256;
constexpr std::size_t  maximum_console_pages       = 1000;
constexpr std::size_t  maximum_workspace_pages     = 1000;

struct framed_response {
  std::uint8_t kind_{};
  std::string  payload_;
};

auto internal_error(std::string message) -> ingress_error {
  return ingress_error{.code_ = ingress_error_code::internal, .message_ = std::move(message)};
}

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
  case ::centurion::v1::ERROR_CODE_RESOURCE_EXHAUSTED:
    return ingress_error_code::resource_exhausted;
  case ::centurion::v1::ERROR_CODE_UNAVAILABLE:
    return ingress_error_code::unavailable;
  case ::centurion::v1::ERROR_CODE_DEADLINE_EXCEEDED:
    return ingress_error_code::deadline_exceeded;
  case ::centurion::v1::ERROR_CODE_CANCELLED:
    return ingress_error_code::cancelled;
  default:
    return ingress_error_code::internal;
  }
}

auto encode_length(std::uint32_t value, std::array<unsigned char, frame_header_size>& header) -> void {
  header[1] = static_cast<unsigned char>((value >> 24U) & 0xFFU);
  header[2] = static_cast<unsigned char>((value >> 16U) & 0xFFU);
  header[3] = static_cast<unsigned char>((value >> 8U) & 0xFFU);
  header[4] = static_cast<unsigned char>(value & 0xFFU);
}

auto decode_length(const std::array<unsigned char, frame_header_size>& header) -> std::uint32_t {
  return (static_cast<std::uint32_t>(header[1]) << 24U) | (static_cast<std::uint32_t>(header[2]) << 16U) |
         (static_cast<std::uint32_t>(header[3]) << 8U) | static_cast<std::uint32_t>(header[4]);
}

auto send_all(int fd, const void* buffer, std::size_t length) -> bool {
  const auto* cursor = static_cast<const unsigned char*>(buffer);
  while (length > 0) {
    const auto written = ::send(fd, cursor, length, 0);
    if (written < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    cursor += written;
    length -= static_cast<std::size_t>(written);
  }
  return true;
}

enum class receive_result { ok, stopped, failed };

auto receive_all(int fd, void* buffer, std::size_t length, const std::stop_token* stop) -> receive_result {
  auto* cursor = static_cast<unsigned char*>(buffer);
  while (length > 0) {
    if (stop != nullptr && stop->stop_requested()) {
      return receive_result::stopped;
    }
    const auto received = ::recv(fd, cursor, length, 0);
    if (received == 0) {
      return receive_result::failed;
    }
    if (received < 0) {
      if (errno == EINTR || ((errno == EAGAIN || errno == EWOULDBLOCK) && stop != nullptr)) {
        continue;
      }
      return receive_result::failed;
    }
    cursor += received;
    length -= static_cast<std::size_t>(received);
  }
  return receive_result::ok;
}

auto connect_endpoint(const tcp_endpoint& endpoint, std::chrono::milliseconds timeout) -> std::expected<int, ingress_error> {
  const auto fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return std::unexpected(internal_error(std::format("create TCP socket failed: {}", std::strerror(errno))));
  }
  const int enable = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enable, sizeof(enable));
  ::sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port   = htons(endpoint.port_);
  if (::inet_pton(AF_INET, endpoint.host_.c_str(), &address.sin_addr) != 1 ||
      ::connect(fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) != 0) {
    const auto message = std::strerror(errno);
    ::close(fd);
    return std::unexpected(internal_error(std::format("connect to daemon failed: {}", message)));
  }
  const auto microseconds = std::chrono::duration_cast<std::chrono::microseconds>(timeout).count();
  ::timeval  timeout_value{.tv_sec  = static_cast<time_t>(microseconds / 1'000'000),
                           .tv_usec = static_cast<suseconds_t>(microseconds % 1'000'000)};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout_value, sizeof(timeout_value));
  return fd;
}

auto send_request(int fd, std::uint8_t method, const tcp_endpoint& endpoint, std::string_view request) -> bool {
  std::array<unsigned char, frame_header_size> header{};
  header[0] = method;
  encode_length(static_cast<std::uint32_t>(endpoint.token_.size() + request.size()), header);
  return send_all(fd, header.data(), header.size()) && send_all(fd, endpoint.token_.data(), endpoint.token_.size()) &&
         (request.empty() || send_all(fd, request.data(), request.size()));
}

auto read_frame(int fd, const std::stop_token* stop) -> std::expected<std::optional<framed_response>, ingress_error> {
  std::array<unsigned char, frame_header_size> header{};
  const auto                                   header_result = receive_all(fd, header.data(), header.size(), stop);
  if (header_result == receive_result::stopped) {
    return std::optional<framed_response>{};
  }
  if (header_result == receive_result::failed) {
    return std::unexpected(internal_error("connection to daemon closed unexpectedly"));
  }
  framed_response frame{.kind_ = header[0], .payload_ = std::string(decode_length(header), '\0')};
  if (!frame.payload_.empty()) {
    const auto payload_result = receive_all(fd, frame.payload_.data(), frame.payload_.size(), stop);
    if (payload_result == receive_result::stopped) {
      return std::optional<framed_response>{};
    }
    if (payload_result == receive_result::failed) {
      return std::unexpected(internal_error("connection to daemon closed unexpectedly"));
    }
  }
  return std::optional<framed_response>(std::move(frame));
}

auto wire_error(const std::string& payload) -> ingress_error {
  ::centurion::v1::ErrorDetail detail;
  if (!detail.ParseFromString(payload)) {
    return internal_error("daemon returned an unparsable error frame");
  }
  return {.code_ = classify_wire_error(detail.code()), .message_ = detail.message()};
}

template <typename Request, typename Response>
auto unary(const tcp_endpoint& endpoint, std::uint8_t method, const Request& request) -> std::expected<Response, ingress_error> {
  std::string encoded;
  if (!request.SerializeToString(&encoded)) {
    return std::unexpected(internal_error("serialize console request failed"));
  }
  auto fd = connect_endpoint(endpoint, unary_timeout);
  if (!fd) {
    return std::unexpected(std::move(fd.error()));
  }
  if (!send_request(*fd, method, endpoint, encoded)) {
    ::close(*fd);
    return std::unexpected(internal_error("send console request failed"));
  }
  auto frame = read_frame(*fd, nullptr);
  ::close(*fd);
  if (!frame) {
    return std::unexpected(std::move(frame.error()));
  }
  if (!frame->has_value()) {
    return std::unexpected(internal_error("daemon returned no console response"));
  }
  if ((*frame)->kind_ == frame_error) {
    return std::unexpected(wire_error((*frame)->payload_));
  }
  if ((*frame)->kind_ != frame_message) {
    return std::unexpected(internal_error("daemon returned an unexpected console frame"));
  }
  Response response;
  if (!response.ParseFromString((*frame)->payload_)) {
    return std::unexpected(internal_error("daemon returned an unparsable console response"));
  }
  return response;
}

auto session_record(const ::centurion::v1::ConsoleSession& session) -> console_session_record {
  return {.id_                  = session.id(),
          .title_               = session.has_title() ? std::optional(session.title()) : std::nullopt,
          .status_              = ::centurion::v1::ConsoleSessionStatus_Name(session.status()),
          .last_entry_sequence_ = session.last_entry_sequence()};
}

auto model_state_name(::centurion::v1::ModelCatalogState state) -> std::optional<std::string_view> {
  switch (state) {
  case ::centurion::v1::MODEL_CATALOG_STATE_QUALIFIED:
    return "qualified";
  case ::centurion::v1::MODEL_CATALOG_STATE_UNAVAILABLE:
    return "unavailable";
  case ::centurion::v1::MODEL_CATALOG_STATE_INVENTORY_ONLY:
    return "inventory_only";
  case ::centurion::v1::MODEL_CATALOG_STATE_UNSUPPORTED:
    return "unsupported";
  case ::centurion::v1::MODEL_CATALOG_STATE_RETIRED:
    return "retired";
  default:
    return std::nullopt;
  }
}

auto evidence_name(::centurion::v1::ModelAvailabilityEvidence evidence) -> std::optional<std::string_view> {
  switch (evidence) {
  case ::centurion::v1::MODEL_AVAILABILITY_EVIDENCE_CURRENT:
    return "current";
  case ::centurion::v1::MODEL_AVAILABILITY_EVIDENCE_STALE:
    return "stale";
  case ::centurion::v1::MODEL_AVAILABILITY_EVIDENCE_NONE:
    return "none";
  default:
    return std::nullopt;
  }
}

auto selection_record(const ::centurion::v1::ConsoleModelSelection& selection)
    -> std::expected<console_model_selection_record, ingress_error> {
  const auto automatic = selection.mode() == ::centurion::v1::CONSOLE_MODEL_SELECTION_MODE_AUTO;
  const auto pinned    = selection.mode() == ::centurion::v1::CONSOLE_MODEL_SELECTION_MODE_PINNED;
  if (selection.console_session_id().empty() || selection.revision() == 0U || (!automatic && !pinned) ||
      (automatic && (selection.has_provider() || selection.has_model())) ||
      (pinned &&
       (!selection.has_provider() || selection.provider().empty() || !selection.has_model() || selection.model().empty()))) {
    return std::unexpected(internal_error("daemon returned an invalid console model selection"));
  }
  return console_model_selection_record{.console_session_id_ = selection.console_session_id(),
                                        .revision_           = selection.revision(),
                                        .mode_               = automatic ? "auto" : "pinned",
                                        .provider_ =
                                            selection.has_provider() ? std::optional(selection.provider()) : std::nullopt,
                                        .model_ = selection.has_model() ? std::optional(selection.model()) : std::nullopt};
}

auto workspace_record_from(const ::centurion::v1::Workspace& workspace) -> workspace_record {
  return {.id_                = workspace.id(),
          .revision_          = workspace.revision(),
          .display_name_      = workspace.has_display_name() ? std::optional(workspace.display_name()) : std::nullopt,
          .status_            = ::centurion::v1::WorkspaceStatus_Name(workspace.status()),
          .registration_mode_ = ::centurion::v1::WorkspaceRegistrationMode_Name(workspace.registration_mode()),
          .mount_mode_        = ::centurion::v1::WorkspaceMountMode_Name(workspace.mount_mode())};
}

auto flatten_content(std::string prefix, const ::google::protobuf::Value& value,
                     std::vector<std::pair<std::string, std::string>>& output) -> void {
  if (output.size() == maximum_render_fields) {
    return;
  }
  switch (value.kind_case()) {
  case ::google::protobuf::Value::kNullValue:
    output.emplace_back(std::move(prefix), "null");
    break;
  case ::google::protobuf::Value::kNumberValue:
    output.emplace_back(std::move(prefix), std::format("{}", value.number_value()));
    break;
  case ::google::protobuf::Value::kStringValue:
    output.emplace_back(std::move(prefix), value.string_value());
    break;
  case ::google::protobuf::Value::kBoolValue:
    output.emplace_back(std::move(prefix), value.bool_value() ? "true" : "false");
    break;
  case ::google::protobuf::Value::kStructValue:
    for (const auto& [key, child] : value.struct_value().fields()) {
      flatten_content(prefix.empty() ? key : std::format("{}.{}", prefix, key), child, output);
    }
    break;
  case ::google::protobuf::Value::kListValue:
    for (int index = 0; index < value.list_value().values_size(); ++index) {
      flatten_content(std::format("{}[{}]", prefix, index), value.list_value().values(index), output);
    }
    break;
  case ::google::protobuf::Value::KIND_NOT_SET:
    break;
  }
}

auto entry_record(const ::centurion::v1::ConsoleEntry& entry) -> std::expected<console_entry_record, ingress_error> {
  ::google::protobuf::util::JsonPrintOptions options;
  options.preserve_proto_field_names = true;
  std::string content;
  if (!::google::protobuf::util::MessageToJsonString(entry.content(), &content, options).ok()) {
    return std::unexpected(internal_error("serialize console entry content failed"));
  }
  auto string_content = [&entry](std::string_view key) -> std::optional<std::string> {
    const auto found = entry.content().fields().find(std::string(key));
    if (found == entry.content().fields().end() || found->second.kind_case() != ::google::protobuf::Value::kStringValue) {
      return std::nullopt;
    }
    return found->second.string_value();
  };
  auto normalized_text = string_content("text");
  if (!normalized_text) {
    normalized_text = string_content("message");
  }
  console_entry_record record{.id_                 = entry.id(),
                              .console_session_id_ = entry.console_session_id(),
                              .sequence_           = entry.sequence(),
                              .kind_               = ::centurion::v1::ConsoleEntryKind_Name(entry.kind()),
                              .content_json_       = std::move(content),
                              .turn_status_ = entry.has_turn()
                                                  ? std::optional(::centurion::v1::ConsoleTurnStatus_Name(entry.turn().status()))
                                                  : std::nullopt,
                              .run_links_   = {},
                              .text_        = std::move(normalized_text),
                              .status_      = string_content("status"),
                              .summary_     = string_content("summary"),
                              .run_id_      = string_content("run_id"),
                              .follow_directive_              = std::nullopt,
                              .shows_command_catalog_         = entry.content().fields().contains("catalog"),
                              .pending_interaction_count_     = std::nullopt,
                              .pending_interaction_ids_       = {},
                              .replaces_pending_interactions_ = false,
                              .resolved_interaction_id_       = string_content("resolved_interaction_id"),
                              .structured_fields_             = {},
                              .terminal_interaction_ids_      = {}};
  const auto           follow = entry.content().fields().find("follow");
  if (follow != entry.content().fields().end()) {
    if (follow->second.kind_case() != ::google::protobuf::Value::kStructValue)
      return std::unexpected(internal_error("daemon returned a malformed run follow directive"));
    const auto& fields     = follow->second.struct_value().fields();
    const auto  text_field = [&fields](std::string_view key) -> std::optional<std::string> {
      const auto found = fields.find(std::string(key));
      return found != fields.end() && found->second.kind_case() == ::google::protobuf::Value::kStringValue
                 ? std::optional{found->second.string_value()}
                 : std::nullopt;
    };
    auto          console = text_field("console_session_id");
    auto          run     = text_field("run_id");
    auto          after   = text_field("after_sequence");
    auto          current = text_field("current_sequence");
    std::uint64_t after_value{};
    std::uint64_t current_value{};
    const auto    parse = [](const std::string& value, std::uint64_t& output) {
      const auto [end, code] = std::from_chars(value.data(), value.data() + value.size(), output);
      return code == std::errc{} && end == value.data() + value.size();
    };
    if (!console || !run || !after || !current || !parse(*after, after_value) || !parse(*current, current_value) ||
        after_value > current_value)
      return std::unexpected(internal_error("daemon returned a malformed run follow directive"));
    record.follow_directive_ = console_follow_directive_record{.console_session_id_ = std::move(*console),
                                                               .run_id_             = std::move(*run),
                                                               .after_sequence_     = after_value,
                                                               .current_sequence_   = current_value};
  }
  const auto interactions               = entry.content().fields().find("interactions");
  record.replaces_pending_interactions_ = string_content("command_key") == std::optional<std::string>{"interaction.list"} &&
                                          string_content("interaction_status") == std::optional<std::string>{"pending"} &&
                                          string_content("pending_page_mode") == std::optional<std::string>{"replace"};
  if (interactions != entry.content().fields().end() &&
      interactions->second.kind_case() == ::google::protobuf::Value::kListValue) {
    record.pending_interaction_count_ = 0U;
    for (const auto& interaction : interactions->second.list_value().values()) {
      if (interaction.kind_case() == ::google::protobuf::Value::kStringValue) {
        record.pending_interaction_ids_.push_back(interaction.string_value());
        ++*record.pending_interaction_count_;
        continue;
      }
      if (interaction.kind_case() != ::google::protobuf::Value::kStructValue) {
        continue;
      }
      const auto& fields = interaction.struct_value().fields();
      const auto  status = fields.find("interaction_status");
      if (status != fields.end() && status->second.kind_case() == ::google::protobuf::Value::kStringValue &&
          status->second.string_value() != "pending") {
        const auto identifier = fields.find("id");
        if (identifier != fields.end() && identifier->second.kind_case() == ::google::protobuf::Value::kStringValue)
          record.terminal_interaction_ids_.push_back(identifier->second.string_value());
        continue;
      }
      const auto identifier = fields.find("id");
      if (identifier != interaction.struct_value().fields().end() &&
          identifier->second.kind_case() == ::google::protobuf::Value::kStringValue) {
        record.pending_interaction_ids_.push_back(identifier->second.string_value());
        ++*record.pending_interaction_count_;
      }
    }
  }
  for (const auto& [key, value] : entry.content().fields()) {
    if (key != "catalog" && key != "catalog_version" && key != "status" && key != "text" && key != "message" &&
        key != "summary" && key != "run_id" && key != "resolved_interaction_id") {
      flatten_content(key, value, record.structured_fields_);
    }
  }
  record.run_links_.reserve(static_cast<std::size_t>(entry.run_links_size()));
  for (const auto& link : entry.run_links()) {
    record.run_links_.push_back(
        {.run_id_ = link.run_id(), .relationship_ = ::centurion::v1::ConsoleRunRelationship_Name(link.relationship())});
  }
  return record;
}

} // namespace

auto console_content_equal(std::string_view left, std::string_view right) -> bool {
  ::google::protobuf::Struct left_content;
  ::google::protobuf::Struct right_content;
  if (!::google::protobuf::util::JsonStringToMessage(left, &left_content).ok() ||
      !::google::protobuf::util::JsonStringToMessage(right, &right_content).ok()) {
    return left == right;
  }
  return ::google::protobuf::util::MessageDifferencer::Equals(left_content, right_content);
}

auto get_linked_run_over_tcp(const tcp_endpoint& endpoint, std::string_view run_id)
    -> std::expected<console_run_record, ingress_error> {
  auto shown = show_run_over_tcp(endpoint, show_run_input{.run_id_ = std::string(run_id)});
  if (!shown) {
    return std::unexpected(std::move(shown.error()));
  }
  return console_run_record{.run_id_              = std::move(shown->run_id_),
                            .status_              = std::move(shown->status_),
                            .last_event_sequence_ = shown->last_event_sequence_};
}

auto watch_linked_run_over_tcp(const tcp_endpoint& endpoint, std::string_view run_id, std::uint64_t after_sequence,
                               const console_run_status_sink& sink, std::stop_token stop,
                               std::optional<std::string_view> console_session_id) -> std::expected<void, ingress_error> {
  return watch_run_over_tcp(
      endpoint,
      watch_run_input{.run_id_             = std::string(run_id),
                      .after_sequence_     = after_sequence,
                      .console_session_id_ = console_session_id ? std::optional<std::string>{*console_session_id} : std::nullopt},
      [&sink, run_id](const watch_run_line& event) {
        return sink(console_run_status_record{
            .run_id_ = std::string(run_id), .status_ = event.current_status_, .sequence_ = event.sequence_});
      },
      stop);
}

auto create_console_over_tcp(const tcp_endpoint& endpoint, std::string request_id, std::optional<std::string> title)
    -> std::expected<console_session_record, ingress_error> {
  ::centurion::v1::CreateConsoleSessionRequest request;
  request.set_request_id(std::move(request_id));
  if (title) {
    request.set_title(std::move(*title));
  }
  auto response = unary<::centurion::v1::CreateConsoleSessionRequest, ::centurion::v1::CreateConsoleSessionResponse>(
      endpoint, method_create_console, request);
  if (!response) {
    return std::unexpected(std::move(response.error()));
  }
  return session_record(response->session());
}

auto get_console_over_tcp(const tcp_endpoint& endpoint, std::string_view session_id)
    -> std::expected<console_session_record, ingress_error> {
  ::centurion::v1::GetConsoleSessionRequest request;
  request.set_console_session_id(session_id);
  auto response = unary<::centurion::v1::GetConsoleSessionRequest, ::centurion::v1::GetConsoleSessionResponse>(
      endpoint, method_get_console, request);
  if (!response) {
    return std::unexpected(std::move(response.error()));
  }
  return session_record(response->session());
}

auto list_consoles_over_tcp(const tcp_endpoint& endpoint, bool include_closed)
    -> std::expected<std::vector<console_session_record>, ingress_error> {
  std::vector<console_session_record> result;
  std::string                         page_token;
  for (std::size_t page = 0; page < maximum_console_pages; ++page) {
    ::centurion::v1::ListConsoleSessionsRequest request;
    request.mutable_page()->set_page_size(100);
    request.mutable_page()->set_page_token(page_token);
    if (!include_closed) {
      request.add_statuses(::centurion::v1::CONSOLE_SESSION_STATUS_OPEN);
    }
    auto response = unary<::centurion::v1::ListConsoleSessionsRequest, ::centurion::v1::ListConsoleSessionsResponse>(
        endpoint, method_list_consoles, request);
    if (!response) {
      return std::unexpected(std::move(response.error()));
    }
    result.reserve(result.size() + static_cast<std::size_t>(response->sessions_size()));
    for (const auto& session : response->sessions()) {
      result.push_back(session_record(session));
    }
    const auto& next = response->page().next_page_token();
    if (next.empty()) {
      return result;
    }
    if (next == page_token) {
      return std::unexpected(internal_error("daemon repeated a console-list page token"));
    }
    page_token = next;
  }
  return std::unexpected(internal_error("daemon console-list pagination exceeded the client bound"));
}

auto close_console_over_tcp(const tcp_endpoint& endpoint, std::string request_id, std::string_view session_id)
    -> std::expected<console_session_record, ingress_error> {
  ::centurion::v1::CloseConsoleSessionRequest request;
  request.set_request_id(std::move(request_id));
  request.set_console_session_id(session_id);
  auto response = unary<::centurion::v1::CloseConsoleSessionRequest, ::centurion::v1::CloseConsoleSessionResponse>(
      endpoint, method_close_console, request);
  if (!response) {
    return std::unexpected(std::move(response.error()));
  }
  return session_record(response->session());
}

auto get_console_command_catalog_over_tcp(const tcp_endpoint& endpoint)
    -> std::expected<console_command_catalog_record, ingress_error> {
  ::centurion::v1::GetConsoleCommandCatalogRequest request;
  auto response = unary<::centurion::v1::GetConsoleCommandCatalogRequest, ::centurion::v1::GetConsoleCommandCatalogResponse>(
      endpoint, method_command_catalog, request);
  if (!response) {
    return std::unexpected(std::move(response.error()));
  }
  console_command_catalog_record result{.version_ = response->catalog().version(), .commands_ = {}};
  result.commands_.reserve(static_cast<std::size_t>(response->catalog().commands_size()));
  for (const auto& command : response->catalog().commands()) {
    console_command_record converted{
        .key_                 = command.key(),
        .path_                = {},
        .summary_             = command.summary(),
        .usage_               = command.usage(),
        .mutating_            = command.mutating(),
        .available_           = command.available(),
        .required_capability_ = command.has_required_capability() ? std::optional(command.required_capability()) : std::nullopt,
        .arguments_           = {}};
    converted.path_.assign(command.path().begin(), command.path().end());
    converted.arguments_.reserve(static_cast<std::size_t>(command.arguments_size()));
    for (const auto& argument : command.arguments()) {
      console_command_argument_record converted_argument{
          .name_ = argument.name(), .required_ = argument.required(), .repeated_ = argument.repeated(), .candidates_ = {}};
      converted_argument.candidates_.assign(argument.candidates().begin(), argument.candidates().end());
      converted.arguments_.push_back(std::move(converted_argument));
    }
    result.commands_.push_back(std::move(converted));
  }
  return result;
}

auto list_model_completion_records_over_tcp(const tcp_endpoint& endpoint)
    -> std::expected<std::vector<model_catalog_completion_record>, ingress_error> {
  constexpr std::size_t                        maximum_model_pages = 32U;
  std::vector<model_catalog_completion_record> result;
  std::string                                  page_token;
  for (std::size_t page = 0; page < maximum_model_pages; ++page) {
    ::centurion::v1::ListModelsRequest request;
    request.mutable_page()->set_page_size(100);
    request.mutable_page()->set_page_token(page_token);
    auto response =
        unary<::centurion::v1::ListModelsRequest, ::centurion::v1::ListModelsResponse>(endpoint, method_list_models, request);
    if (!response) {
      return std::unexpected(std::move(response.error()));
    }
    result.reserve(result.size() + static_cast<std::size_t>(response->models_size()));
    for (const auto& model : response->models()) {
      if (model.provider().empty() || model.model().empty()) {
        return std::unexpected(internal_error("daemon returned a model completion entry without an exact identity"));
      }
      result.push_back(
          {.provider_ = model.provider(), .model_ = model.model(), .selection_eligible_ = model.selection_eligible()});
    }
    const auto& next = response->page().next_page_token();
    if (next.empty()) {
      return result;
    }
    if (next == page_token) {
      return std::unexpected(internal_error("daemon repeated a model-list page token"));
    }
    page_token = next;
  }
  return std::unexpected(internal_error("daemon model-list pagination exceeded the client bound"));
}

auto list_models_over_tcp(const tcp_endpoint& endpoint, std::string page_token)
    -> std::expected<model_catalog_page_record, ingress_error> {
  ::centurion::v1::ListModelsRequest request;
  request.mutable_page()->set_page_size(100U);
  request.mutable_page()->set_page_token(page_token);
  auto response =
      unary<::centurion::v1::ListModelsRequest, ::centurion::v1::ListModelsResponse>(endpoint, method_list_models, request);
  if (!response) {
    return std::unexpected(std::move(response.error()));
  }
  if (!response->has_snapshot() || response->models_size() > 100) {
    return std::unexpected(internal_error("daemon returned an invalid or unbounded model catalog page"));
  }
  const auto evidence = evidence_name(response->snapshot().availability_evidence());
  if (!evidence || response->snapshot().catalog_revision() == 0U) {
    return std::unexpected(internal_error("daemon returned an invalid model catalog snapshot"));
  }
  std::string snapshot_key;
  if (!response->snapshot().SerializeToString(&snapshot_key) || snapshot_key.empty()) {
    return std::unexpected(internal_error("daemon returned an unserializable model catalog snapshot"));
  }
  model_catalog_page_record result{.page_token_      = std::move(page_token),
                                   .next_page_token_ = response->page().next_page_token(),
                                   .models_          = {},
                                   .snapshot_        = {.key_                   = std::move(snapshot_key),
                                                        .catalog_revision_      = response->snapshot().catalog_revision(),
                                                        .availability_evidence_ = std::string(*evidence)}};
  if (!result.next_page_token_.empty() && result.next_page_token_ == result.page_token_) {
    return std::unexpected(internal_error("daemon repeated a model-list page token"));
  }
  result.models_.reserve(static_cast<std::size_t>(response->models_size()));
  for (const auto& model : response->models()) {
    const auto state = model_state_name(model.state());
    const auto reason =
        model.selection_reason().empty() ? std::string_view(model.reason()) : std::string_view(model.selection_reason());
    if (!state || model.provider().empty() || model.model().empty() || reason.empty()) {
      return std::unexpected(internal_error("daemon returned an invalid model catalog entry"));
    }
    result.models_.push_back({.provider_           = model.provider(),
                              .model_              = model.model(),
                              .state_              = std::string(*state),
                              .reason_             = std::string(reason),
                              .selection_eligible_ = model.selection_eligible()});
  }
  return result;
}

auto get_console_model_selection_over_tcp(const tcp_endpoint& endpoint, std::string_view session_id)
    -> std::expected<console_model_selection_record, ingress_error> {
  ::centurion::v1::GetConsoleModelSelectionRequest request;
  request.set_console_session_id(session_id);
  auto response = unary<::centurion::v1::GetConsoleModelSelectionRequest, ::centurion::v1::GetConsoleModelSelectionResponse>(
      endpoint, method_get_model_selection, request);
  if (!response) {
    return std::unexpected(std::move(response.error()));
  }
  if (!response->has_selection()) {
    return std::unexpected(internal_error("daemon returned no console model selection"));
  }
  return selection_record(response->selection());
}

auto select_console_model_over_tcp(const tcp_endpoint& endpoint, std::string request_id, std::string_view session_id,
                                   std::uint64_t expected_revision, std::optional<std::string> provider,
                                   std::optional<std::string> model)
    -> std::expected<console_model_selection_record, ingress_error> {
  ::centurion::v1::SelectConsoleModelRequest request;
  request.set_request_id(std::move(request_id));
  request.set_console_session_id(session_id);
  request.set_expected_revision(expected_revision);
  if (provider && model) {
    request.set_mode(::centurion::v1::CONSOLE_MODEL_SELECTION_MODE_PINNED);
    request.set_provider(std::move(*provider));
    request.set_model(std::move(*model));
  } else {
    request.set_mode(::centurion::v1::CONSOLE_MODEL_SELECTION_MODE_AUTO);
  }
  auto response = unary<::centurion::v1::SelectConsoleModelRequest, ::centurion::v1::SelectConsoleModelResponse>(
      endpoint, method_select_model, request);
  if (!response) {
    return std::unexpected(std::move(response.error()));
  }
  if (!response->has_selection()) {
    return std::unexpected(internal_error("daemon returned no committed console model selection"));
  }
  return selection_record(response->selection());
}

auto refresh_models_over_tcp(const tcp_endpoint& endpoint, std::string request_id)
    -> std::expected<model_refresh_record, ingress_error> {
  ::centurion::v1::RefreshModelsRequest request;
  request.set_request_id(std::move(request_id));
  auto response = unary<::centurion::v1::RefreshModelsRequest, ::centurion::v1::RefreshModelsResponse>(
      endpoint, method_refresh_models, request);
  if (!response) {
    return std::unexpected(std::move(response.error()));
  }
  if (!response->has_result() || !response->result().has_catalog_revision() || response->result().catalog_revision() == 0U) {
    return std::unexpected(internal_error("daemon returned refresh without a committed catalog revision"));
  }
  return model_refresh_record{.catalog_revision_ = response->result().catalog_revision()};
}

auto watch_models_over_tcp(const tcp_endpoint& endpoint, std::uint64_t after_revision, bool replay_only,
                           const model_catalog_revision_sink& sink, std::stop_token stop) -> std::expected<void, ingress_error> {
  ::centurion::v1::WatchModelsRequest request;
  request.set_after_revision(after_revision);
  request.set_replay_only(replay_only);
  request.set_include_keepalives(true);
  std::string encoded;
  if (!request.SerializeToString(&encoded)) {
    return std::unexpected(internal_error("serialize WatchModels request failed"));
  }
  auto fd = connect_endpoint(endpoint, watch_poll_timeout);
  if (!fd) {
    return std::unexpected(std::move(fd.error()));
  }
  if (!send_request(*fd, method_watch_models, endpoint, encoded)) {
    ::close(*fd);
    return std::unexpected(internal_error("send WatchModels request failed"));
  }
  auto cursor = after_revision;
  while (!stop.stop_requested()) {
    auto frame = read_frame(*fd, &stop);
    if (!frame) {
      ::close(*fd);
      return std::unexpected(std::move(frame.error()));
    }
    if (!frame->has_value()) {
      continue;
    }
    if ((*frame)->kind_ == frame_end) {
      ::close(*fd);
      return {};
    }
    if ((*frame)->kind_ == frame_error) {
      ::close(*fd);
      return std::unexpected(wire_error((*frame)->payload_));
    }
    if ((*frame)->kind_ != frame_message) {
      ::close(*fd);
      return std::unexpected(internal_error("daemon returned an unexpected WatchModels frame"));
    }
    ::centurion::v1::WatchModelsResponse response;
    if (!response.ParseFromString((*frame)->payload_)) {
      ::close(*fd);
      return std::unexpected(internal_error("daemon returned an unparsable model catalog response"));
    }
    if (response.has_keepalive()) {
      if (response.has_revision() || response.keepalive().last_sequence() != cursor) {
        ::close(*fd);
        return std::unexpected(internal_error("daemon returned a model keepalive with a mismatched cursor"));
      }
      continue;
    }
    if (!response.has_revision() || response.revision().sequence() != cursor + 1U) {
      ::close(*fd);
      return std::unexpected(internal_error("daemon returned a gapped model catalog revision"));
    }
    cursor = response.revision().sequence();
    if (auto applied = sink(model_catalog_revision_record{.sequence_ = cursor}); !applied) {
      ::close(*fd);
      return applied;
    }
  }
  ::close(*fd);
  return {};
}

auto submit_console_over_tcp(const tcp_endpoint& endpoint, std::string request_id, std::string_view session_id,
                             std::string_view input) -> std::expected<console_submission_record, ingress_error> {
  ::centurion::v1::SubmitConsoleInputRequest request;
  request.set_request_id(std::move(request_id));
  request.set_console_session_id(session_id);
  request.set_input(input);
  auto response = unary<::centurion::v1::SubmitConsoleInputRequest, ::centurion::v1::SubmitConsoleInputResponse>(
      endpoint, method_submit_console, request);
  if (!response) {
    return std::unexpected(std::move(response.error()));
  }
  if (!response->has_result()) {
    return std::unexpected(internal_error("daemon returned SubmitConsoleInput without a result"));
  }
  switch (response->result().disposition()) {
  case ::centurion::v1::CONSOLE_INPUT_DISPOSITION_NO_OP:
  case ::centurion::v1::CONSOLE_INPUT_DISPOSITION_CONVERSATIONAL:
  case ::centurion::v1::CONSOLE_INPUT_DISPOSITION_COMMAND:
    break;
  case ::centurion::v1::CONSOLE_INPUT_DISPOSITION_UNSPECIFIED:
  default:
    return std::unexpected(internal_error(std::format("daemon returned invalid SubmitConsoleInput disposition {}",
                                                      static_cast<int>(response->result().disposition()))));
  }
  console_submission_record result{
      .disposition_  = ::centurion::v1::ConsoleInputDisposition_Name(response->result().disposition()),
      .input_entry_  = std::nullopt,
      .result_entry_ = std::nullopt,
  };
  if (response->result().has_input_entry()) {
    auto converted = entry_record(response->result().input_entry());
    if (!converted) {
      return std::unexpected(std::move(converted.error()));
    }
    result.input_entry_ = std::move(*converted);
  }
  if (response->result().has_result_entry()) {
    auto converted = entry_record(response->result().result_entry());
    if (!converted) {
      return std::unexpected(std::move(converted.error()));
    }
    result.result_entry_ = std::move(*converted);
  }
  return result;
}

auto watch_console_over_tcp(const tcp_endpoint& endpoint, std::string_view session_id, std::uint64_t after_sequence,
                            bool replay_only, const console_entry_sink& sink, std::stop_token stop)
    -> std::expected<void, ingress_error> {
  ::centurion::v1::WatchConsoleRequest request;
  request.set_console_session_id(session_id);
  request.set_after_sequence(after_sequence);
  request.set_replay_only(replay_only);
  request.set_include_keepalives(true);
  std::string encoded;
  if (!request.SerializeToString(&encoded)) {
    return std::unexpected(internal_error("serialize WatchConsole request failed"));
  }
  auto fd = connect_endpoint(endpoint, watch_poll_timeout);
  if (!fd) {
    return std::unexpected(std::move(fd.error()));
  }
  if (!send_request(*fd, method_watch_console, endpoint, encoded)) {
    ::close(*fd);
    return std::unexpected(internal_error("send WatchConsole request failed"));
  }
  auto cursor = after_sequence;
  while (!stop.stop_requested()) {
    auto frame = read_frame(*fd, &stop);
    if (!frame) {
      ::close(*fd);
      return std::unexpected(std::move(frame.error()));
    }
    if (!frame->has_value()) {
      continue;
    }
    if ((*frame)->kind_ == frame_end) {
      ::close(*fd);
      return {};
    }
    if ((*frame)->kind_ == frame_error) {
      ::close(*fd);
      return std::unexpected(wire_error((*frame)->payload_));
    }
    if ((*frame)->kind_ != frame_message) {
      ::close(*fd);
      return std::unexpected(internal_error("daemon returned an unexpected WatchConsole frame"));
    }
    ::centurion::v1::WatchConsoleResponse response;
    if (!response.ParseFromString((*frame)->payload_)) {
      ::close(*fd);
      return std::unexpected(internal_error("daemon returned an unparsable WatchConsole response"));
    }
    if (response.has_keepalive()) {
      if (response.has_entry() || response.keepalive().last_sequence() != cursor) {
        ::close(*fd);
        return std::unexpected(internal_error("daemon returned a console keepalive with a mismatched cursor"));
      }
      continue;
    }
    if (!response.has_entry() || response.entry().sequence() <= cursor) {
      ::close(*fd);
      return std::unexpected(internal_error("daemon returned an invalid console entry cursor"));
    }
    auto converted = entry_record(response.entry());
    if (!converted) {
      ::close(*fd);
      return std::unexpected(std::move(converted.error()));
    }
    if (auto applied = sink(*converted); !applied) {
      ::close(*fd);
      return applied;
    }
    cursor = response.entry().sequence();
  }
  ::close(*fd);
  return {};
}

auto workspace_capabilities_over_tcp(const tcp_endpoint& endpoint) -> std::expected<workspace_capability_record, ingress_error> {
  ::centurion::v1::CheckRequest request;
  request.set_service("centurion.v1.WorkspaceService");
  auto response = unary<::centurion::v1::CheckRequest, ::centurion::v1::CheckResponse>(endpoint, method_check_health, request);
  if (!response) {
    return std::unexpected(std::move(response.error()));
  }
  const auto capability = [&response](std::string_view key) {
    const auto found = response->capabilities().find(std::string(key));
    return found == response->capabilities().end() ? 0U : found->second;
  };
  return workspace_capability_record{.serving_           = response->status() == ::centurion::v1::HEALTH_STATUS_SERVING,
                                     .registry_version_  = capability("centurion.workspace.registry"),
                                     .selection_version_ = capability("centurion.workspace.selection")};
}

auto list_workspaces_over_tcp(const tcp_endpoint& endpoint) -> std::expected<std::vector<workspace_record>, ingress_error> {
  std::vector<workspace_record>   result;
  std::string                     page_token;
  std::unordered_set<std::string> seen_page_tokens;
  for (std::size_t page = 0; page < maximum_workspace_pages; ++page) {
    ::centurion::v1::ListWorkspacesRequest request;
    request.mutable_page()->set_page_size(100);
    request.mutable_page()->set_page_token(page_token);
    auto response = unary<::centurion::v1::ListWorkspacesRequest, ::centurion::v1::ListWorkspacesResponse>(
        endpoint, method_list_workspaces, request);
    if (!response) {
      return std::unexpected(std::move(response.error()));
    }
    result.reserve(result.size() + static_cast<std::size_t>(response->workspaces_size()));
    for (const auto& workspace : response->workspaces()) {
      result.push_back(workspace_record_from(workspace));
    }
    const auto& next = response->page().next_page_token();
    if (next.empty()) {
      return result;
    }
    if (next == page_token || !seen_page_tokens.insert(next).second) {
      return std::unexpected(internal_error("daemon repeated a workspace-list page token"));
    }
    page_token = next;
  }
  return std::unexpected(internal_error("daemon workspace-list pagination exceeded the client bound"));
}

auto register_host_workspace_over_tcp(const tcp_endpoint& endpoint, std::string request_id, std::string_view canonical_root,
                                      std::optional<std::string> display_name) -> std::expected<workspace_record, ingress_error> {
  ::centurion::v1::RegisterWorkspaceRequest request;
  request.set_request_id(std::move(request_id));
  auto* registration = request.mutable_registration();
  registration->set_mode(::centurion::v1::WORKSPACE_REGISTRATION_MODE_HOST_NATIVE);
  registration->set_canonical_host_path(canonical_root);
  registration->set_daemon_path(canonical_root);
  registration->set_mount_mode(::centurion::v1::WORKSPACE_MOUNT_MODE_READ_WRITE);
  if (display_name) {
    request.set_display_name(std::move(*display_name));
  }
  auto response = unary<::centurion::v1::RegisterWorkspaceRequest, ::centurion::v1::RegisterWorkspaceResponse>(
      endpoint, method_register_workspace, request);
  if (!response) {
    return std::unexpected(std::move(response.error()));
  }
  return workspace_record_from(response->result().workspace());
}

auto register_installed_workspace_over_tcp(const tcp_endpoint& endpoint, std::string request_id, std::string_view workspace_id,
                                           std::string_view canonical_host_root, std::string_view daemon_root,
                                           std::optional<std::string> display_name)
    -> std::expected<workspace_record, ingress_error> {
  ::centurion::v1::RegisterWorkspaceRequest request;
  request.set_request_id(std::move(request_id));
  request.set_requested_workspace_id(workspace_id);
  auto* registration = request.mutable_registration();
  registration->set_mode(::centurion::v1::WORKSPACE_REGISTRATION_MODE_INSTALLED_STACK);
  registration->set_canonical_host_path(canonical_host_root);
  registration->set_daemon_path(daemon_root);
  registration->set_mount_mode(::centurion::v1::WORKSPACE_MOUNT_MODE_READ_WRITE);
  if (display_name) {
    request.set_display_name(std::move(*display_name));
  }
  auto response = unary<::centurion::v1::RegisterWorkspaceRequest, ::centurion::v1::RegisterWorkspaceResponse>(
      endpoint, method_register_workspace, request);
  if (!response) {
    return std::unexpected(std::move(response.error()));
  }
  return workspace_record_from(response->result().workspace());
}

auto unregister_workspace_over_tcp(const tcp_endpoint& endpoint, std::string request_id, std::string_view workspace_id,
                                   std::uint64_t expected_revision) -> std::expected<workspace_record, ingress_error> {
  ::centurion::v1::UnregisterWorkspaceRequest request;
  request.set_request_id(std::move(request_id));
  request.set_workspace_id(workspace_id);
  request.set_expected_revision(expected_revision);
  auto response = unary<::centurion::v1::UnregisterWorkspaceRequest, ::centurion::v1::UnregisterWorkspaceResponse>(
      endpoint, method_unregister_workspace, request);
  if (!response) {
    return std::unexpected(std::move(response.error()));
  }
  return workspace_record_from(response->result().workspace());
}

auto select_workspace_over_tcp(const tcp_endpoint& endpoint, std::string request_id, std::string_view console_session_id,
                               std::string_view workspace_id, std::uint64_t expected_revision)
    -> std::expected<workspace_selection_record, ingress_error> {
  ::centurion::v1::SelectWorkspaceRequest request;
  request.set_request_id(std::move(request_id));
  request.set_console_session_id(console_session_id);
  request.set_workspace_id(workspace_id);
  request.set_expected_workspace_revision(expected_revision);
  auto response = unary<::centurion::v1::SelectWorkspaceRequest, ::centurion::v1::SelectWorkspaceResponse>(
      endpoint, method_select_workspace, request);
  if (!response) {
    return std::unexpected(std::move(response.error()));
  }
  const auto& selection = response->result().selection();
  return workspace_selection_record{.console_session_id_ = selection.console_session_id(),
                                    .workspace_          = workspace_record_from(selection.workspace())};
}

} // namespace centurion::cli
