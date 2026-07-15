#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace centurion::service {

/** @brief Stable daemon-domain classification for console operation failures. */
enum class console_error_code {
  invalid_argument,
  not_found,
  conflict,
  failed_precondition,
  resource_exhausted,
  unavailable,
  cancelled,
  internal,
};

/** @brief Redacted failure returned by daemon-private console operations. */
class console_error {
  console_error_code _code;
  std::string        _message;

public:
  console_error(console_error_code code, std::string message);
  [[nodiscard]] auto code() const noexcept -> console_error_code;
  [[nodiscard]] auto message() const noexcept -> std::string_view;
};

/** @brief Transport-authenticated identity; caller payloads never populate it. */
struct console_principal {
  std::string id_;
};

/** @brief Durable daemon-domain console lifecycle. */
enum class console_status { open, closed };

/** @brief Authorized console projection returned by daemon operations. */
struct console_session_value {
  std::string                                                     id_;
  std::optional<std::string>                                      title_;
  console_status                                                  status_;
  std::uint64_t                                                   last_entry_sequence_;
  std::chrono::sys_time<std::chrono::milliseconds>                created_at_;
  std::chrono::sys_time<std::chrono::milliseconds>                updated_at_;
  std::optional<std::chrono::sys_time<std::chrono::milliseconds>> closed_at_;
};

/** @brief Domain request for idempotent console creation. */
struct create_console_request {
  std::string                request_id_;
  std::optional<std::string> title_;
};

/** @brief Domain request for one authorized console lookup. */
struct get_console_request {
  std::string console_session_id_;
};

/** @brief Domain request for one authorized console-list page. */
struct list_consoles_request {
  std::vector<console_status> statuses_;
  std::uint32_t               page_size_{};
  std::string                 page_token_;
};

/** @brief Authorized console-list page and opaque continuation token. */
struct console_session_page {
  std::vector<console_session_value> sessions_;
  std::string                        next_page_token_;
};

/** @brief Domain request for idempotently closing one authorized console. */
struct close_console_request {
  std::string request_id_;
  std::string console_session_id_;
};

/** @brief Durable console entry kind exposed by the daemon domain boundary. */
enum class console_entry_kind { user_input, assistant_output, command_request, command_result, daemon_notice };

/** @brief Durable console/run relationship exposed by submission results. */
enum class console_run_relationship { chat_turn, workflow_command };

/** @brief Durable console turn status exposed by submission results. */
enum class console_turn_status { accepted, running, waiting, completed, failed, cancelled };

/** @brief One linked run reference returned from submission. */
struct console_run_link_value {
  std::string                                      console_session_id_;
  std::string                                      run_id_;
  std::string                                      source_entry_id_;
  console_run_relationship                         relationship_;
  std::chrono::sys_time<std::chrono::milliseconds> created_at_;
};

/** @brief Conversational turn identity returned from admission. */
struct console_turn_value {
  std::string                                                     id_;
  std::string                                                     console_session_id_;
  std::string                                                     input_entry_id_;
  std::string                                                     run_id_;
  std::optional<std::string>                                      response_entry_id_;
  std::optional<std::string>                                      terminal_notice_entry_id_;
  console_turn_status                                             status_;
  std::chrono::sys_time<std::chrono::milliseconds>                created_at_;
  std::chrono::sys_time<std::chrono::milliseconds>                updated_at_;
  std::optional<std::chrono::sys_time<std::chrono::milliseconds>> completed_at_;
};

/** @brief One fully hydrated committed transcript entry. */
struct console_entry_value {
  std::string                                      id_;
  std::string                                      console_session_id_;
  std::uint64_t                                    sequence_{};
  console_entry_kind                               kind_;
  std::string                                      content_json_;
  std::chrono::sys_time<std::chrono::milliseconds> created_at_;
  std::optional<console_turn_value>                turn_;
  std::vector<console_run_link_value>              run_links_;
};

/** @brief Daemon-authoritative classification of submitted input. */
enum class console_input_disposition { no_op, conversational, command };

/** @brief Domain request carrying opaque console input. */
struct submit_console_request {
  std::string request_id_;
  std::string console_session_id_;
  std::string input_;
};

/** @brief Committed result of one console submission. */
struct submit_console_result {
  console_input_disposition           disposition_;
  std::optional<console_entry_value>  input_entry_;
  std::optional<console_entry_value>  result_entry_;
  std::optional<console_turn_value>   turn_;
  std::vector<console_run_link_value> run_links_;
};

/** @brief Domain request for replaying and optionally following a console. */
struct watch_console_request {
  std::string   console_session_id_;
  std::uint64_t after_sequence_{};
  bool          replay_only_{};
};

/** @brief Non-blocking consumer for one committed console entry. */
using console_entry_sink = std::function<bool(const console_entry_value&)>;

/**
 * @brief Daemon-private, Protobuf-free console lifecycle and query operations.
 *
 * Each invocation opens a short-lived SQLite handle so transport workers do
 * not share one connection. The authenticated principal is always supplied by
 * the adapter and is the sole ownership authority.
 */
class console_engine {
  struct notification_state;

public:
  using timestamp    = std::chrono::sys_time<std::chrono::milliseconds>;
  using clock_source = std::function<timestamp()>;

  static constexpr std::uint32_t default_page_size   = 50;
  static constexpr std::uint32_t maximum_page_size   = 100;
  static constexpr std::size_t   maximum_title_bytes = 256;
  static constexpr std::size_t   maximum_input_bytes = 64U * 1024U;
  static constexpr std::size_t   watch_page_size     = 128;
  static constexpr std::size_t   maximum_watchers    = 2;
  static constexpr std::size_t   maximum_entry_bytes = 128U * 1024U;

  explicit console_engine(std::filesystem::path database_path, clock_source clock = {});
  ~console_engine();

  auto create(const console_principal& principal, const create_console_request& request)
      -> std::expected<console_session_value, console_error>;
  [[nodiscard]] auto get(const console_principal& principal, const get_console_request& request) const
      -> std::expected<console_session_value, console_error>;
  [[nodiscard]] auto list(const console_principal& principal, const list_consoles_request& request) const
      -> std::expected<console_session_page, console_error>;
  auto close(const console_principal& principal, const close_console_request& request)
      -> std::expected<console_session_value, console_error>;
  auto submit(const console_principal& principal, const submit_console_request& request)
      -> std::expected<submit_console_result, console_error>;
  auto               reconcile() -> std::expected<void, console_error>;
  [[nodiscard]] auto watch(const console_principal& principal, const watch_console_request& request,
                           const console_entry_sink& sink, std::stop_token stop) const -> std::expected<void, console_error>;

private:
  std::filesystem::path               _database_path;
  clock_source                        _clock;
  std::unique_ptr<notification_state> _notifications;
  mutable std::atomic_size_t          _active_watchers{};
};

} // namespace centurion::service
