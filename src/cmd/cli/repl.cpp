module;

#include "ingress.hpp"

#include <cerrno>
#include <cstring>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#include <wchar.h>

module centurion.cli.repl;

import centurion.cli.console_controller;
import std;

namespace centurion::cli {
namespace {

constexpr std::string_view prompt = "centurion> ";

struct decoded_character {
  char32_t    value{};
  std::size_t bytes{1};
  bool        valid{};
};

auto decode_character(std::string_view text, std::size_t offset) -> decoded_character {
  const auto first = static_cast<unsigned char>(text[offset]);
  if (first < 0x80U) {
    return {.value = first, .bytes = 1, .valid = true};
  }
  std::size_t length{};
  char32_t    value{};
  if (first >= 0xc2U && first <= 0xdfU) {
    length = 2;
    value  = first & 0x1fU;
  } else if (first >= 0xe0U && first <= 0xefU) {
    length = 3;
    value  = first & 0x0fU;
  } else if (first >= 0xf0U && first <= 0xf4U) {
    length = 4;
    value  = first & 0x07U;
  } else {
    return {};
  }
  if (offset + length > text.size()) {
    return {};
  }
  for (std::size_t index = 1; index < length; ++index) {
    const auto byte = static_cast<unsigned char>(text[offset + index]);
    if ((byte & 0xc0U) != 0x80U) {
      return {};
    }
    value = (value << 6U) | (byte & 0x3fU);
  }
  if ((length == 3 && ((first == 0xe0U && value < 0x800U) || (first == 0xedU && value >= 0xd800U))) ||
      (length == 4 && ((first == 0xf0U && value < 0x10000U) || (first == 0xf4U && value > 0x10ffffU)))) {
    return {};
  }
  return {.value = value, .bytes = length, .valid = true};
}

auto is_zero_width(char32_t value) -> bool {
  return value == 0x200d || (value >= 0x0300 && value <= 0x036f) || (value >= 0x0483 && value <= 0x0489) ||
         (value >= 0x0591 && value <= 0x05bd) || (value >= 0x05bf && value <= 0x05c7) || (value >= 0x0610 && value <= 0x061a) ||
         (value >= 0x064b && value <= 0x065f) || (value >= 0x0670 && value <= 0x0670) || (value >= 0x06d6 && value <= 0x06ed) ||
         (value >= 0x0711 && value <= 0x0711) || (value >= 0x0730 && value <= 0x074a) || (value >= 0x07a6 && value <= 0x07b0) ||
         (value >= 0x07eb && value <= 0x07f3) || (value >= 0x0816 && value <= 0x082d) || (value >= 0x0859 && value <= 0x085b) ||
         (value >= 0x08d3 && value <= 0x0903) || (value >= 0x093a && value <= 0x094f) || (value >= 0x0951 && value <= 0x0957) ||
         (value >= 0x0962 && value <= 0x0963) || (value >= 0x1ab0 && value <= 0x1aff) || (value >= 0x1dc0 && value <= 0x1dff) ||
         (value >= 0x20d0 && value <= 0x20ff) || (value >= 0xfe00 && value <= 0xfe0f) || (value >= 0xfe20 && value <= 0xfe2f) ||
         (value >= 0x1f3fb && value <= 0x1f3ff) || (value >= 0xe0100 && value <= 0xe01ef);
}

auto is_wide(char32_t value) -> bool {
  return value >= 0x1100 &&
         (value <= 0x115f || value == 0x2329 || value == 0x232a || (value >= 0x2e80 && value <= 0xa4cf && value != 0x303f) ||
          (value >= 0xac00 && value <= 0xd7a3) || (value >= 0xf900 && value <= 0xfaff) || (value >= 0xfe10 && value <= 0xfe19) ||
          (value >= 0xfe30 && value <= 0xfe6f) || (value >= 0xff00 && value <= 0xff60) || (value >= 0xffe0 && value <= 0xffe6) ||
          (value >= 0x1f300 && value <= 0x1faff) || (value >= 0x20000 && value <= 0x3fffd));
}

auto character_width(const decoded_character& character) -> std::size_t {
  if (!character.valid) {
    return 1;
  }
  if (is_zero_width(character.value)) {
    return 0;
  }
  if (const auto system_width = ::wcwidth(static_cast<wchar_t>(character.value)); system_width >= 0) {
    return static_cast<std::size_t>(system_width);
  }
  return is_wide(character.value) ? 2 : 1;
}

struct grapheme {
  std::size_t end{};
  std::size_t columns{};
};

auto next_grapheme(std::string_view text, std::size_t begin) -> grapheme {
  auto first     = decode_character(text, begin);
  auto end       = begin + first.bytes;
  auto width     = character_width(first);
  auto join_next = first.valid && first.value == 0x200d;
  while (end < text.size()) {
    const auto next = decode_character(text, end);
    if (!join_next && (!next.valid || !is_zero_width(next.value))) {
      break;
    }
    width     = std::max(width, character_width(next));
    join_next = next.valid && next.value == 0x200d;
    end += next.bytes;
  }
  return {.end = end, .columns = width};
}

auto previous_character(std::string_view text, std::size_t cursor) -> std::size_t {
  std::size_t previous{};
  for (std::size_t offset = 0; offset < cursor;) {
    previous = offset;
    offset   = next_grapheme(text, offset).end;
  }
  return previous;
}

auto next_character(std::string_view text, std::size_t cursor) -> std::size_t {
  return cursor < text.size() ? next_grapheme(text, cursor).end : text.size();
}

struct visual_position {
  std::size_t row{};
  std::size_t column{};
};

auto position_after(std::string_view text, std::size_t columns) -> visual_position {
  visual_position position;
  for (std::size_t offset = 0; offset < text.size();) {
    const auto character = decode_character(text, offset);
    if (character.valid && character.value == U'\n') {
      ++position.row;
      position.column = 0;
      offset += character.bytes;
      continue;
    }
    const auto cluster = next_grapheme(text, offset);
    if (cluster.columns != 0 && position.column != 0 && position.column + cluster.columns > columns) {
      ++position.row;
      position.column = 0;
    }
    position.column += cluster.columns;
    if (position.column >= columns) {
      position.row += position.column / columns;
      position.column %= columns;
    }
    offset = cluster.end;
  }
  return position;
}

auto terminal_columns() -> std::size_t {
  winsize size{};
  return ::ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col != 0 ? size.ws_col : 80;
}

auto safe_text(std::string_view text) -> std::string {
  std::string result;
  result.reserve(text.size());
  for (const auto byte : text) {
    const auto value = static_cast<unsigned char>(byte);
    if (byte == '\n') {
      result.push_back(byte);
    } else if (value < 0x20U || value == 0x7fU) {
      result += std::format("\\x{:02x}", value);
    } else {
      result.push_back(byte);
    }
  }
  return result;
}

auto render_catalog(std::ostream& out, std::span<const console_command_view> commands) -> void {
  out << "local controls:\n"
         "  :close — close the selected daemon session and exit\n"
         "  :quit — detach this client without closing the daemon session\n"
         "daemon commands:\n";
  for (const auto& command : commands) {
    out << "  " << safe_text(command.usage_) << " — " << safe_text(command.summary_);
    if (!command.available_) {
      out << " [unavailable]";
    }
    out << '\n';
  }
}

class linked_run_observer_scope {
  static constexpr std::size_t maximum_observers = 16;

  struct completion_notifier {
    std::shared_ptr<std::atomic_bool> completed_;

    ~completion_notifier() {
      completed_->store(true, std::memory_order_release);
    }
  };

  struct worker {
    std::string                       run_id_;
    std::shared_ptr<std::atomic_bool> completed_;
    std::jthread                      thread_;
  };

  std::optional<std::filesystem::path>                        _config_directory;
  std::string                                                 _session_id;
  std::function<void(const console_run_status_view&)>         _status_sink;
  std::function<void(std::string_view, const ingress_error&)> _error_sink;
  std::mutex                                                  _mutex;
  std::vector<worker>                                         _workers;

  auto reap_completed() -> void {
    std::erase_if(_workers, [](const worker& active) { return active.completed_->load(std::memory_order_acquire); });
  }

public:
  linked_run_observer_scope(std::optional<std::filesystem::path> config_directory, std::string session_id,
                            std::function<void(const console_run_status_view&)>         status_sink,
                            std::function<void(std::string_view, const ingress_error&)> error_sink)
      : _config_directory(std::move(config_directory)), _session_id(std::move(session_id)), _status_sink(std::move(status_sink)),
        _error_sink(std::move(error_sink)) {
  }

  linked_run_observer_scope(const linked_run_observer_scope&)                    = delete;
  auto operator=(const linked_run_observer_scope&) -> linked_run_observer_scope& = delete;

  ~linked_run_observer_scope() {
    stop();
  }

  auto observe(const console_entry_view& entry) -> void {
    const std::scoped_lock lock(_mutex);
    reap_completed();
    for (const auto& linked : entry.run_links_) {
      if (std::ranges::any_of(_workers, [&linked](const worker& active) { return active.run_id_ == linked.run_id_; })) {
        continue;
      }
      if (_workers.size() >= maximum_observers) {
        _error_sink(linked.run_id_,
                    ingress_error{.code_    = ingress_error_code::internal,
                                  .message_ = "active linked-run observer limit reached; use /run follow <run-id>"});
        continue;
      }
      auto completed = std::make_shared<std::atomic_bool>(false);
      _workers.push_back(worker{
          .run_id_    = linked.run_id_,
          .completed_ = completed,
          .thread_    = std::jthread([this, run_id = linked.run_id_, completed](std::stop_token stop) {
            const completion_notifier completion{completed};
            console_controller        controller(_config_directory);
            if (auto connected = controller.connect(); !connected) {
              _error_sink(run_id, connected.error());
              return;
            }
            if (auto selected = controller.select_session(_session_id); !selected) {
              _error_sink(run_id, selected.error());
              return;
            }
            auto followed = controller.follow_linked_run(run_id, {}, stop, _status_sink);
            if (!followed && !stop.stop_requested()) {
              _error_sink(run_id, followed.error());
            }
          }),
      });
    }
  }

  auto stop() -> void {
    std::vector<std::jthread> workers;
    {
      const std::scoped_lock lock(_mutex);
      for (auto& worker : _workers) {
        worker.thread_.request_stop();
        workers.push_back(std::move(worker.thread_));
      }
      _workers.clear();
    }
    for (auto& worker : workers) {
      if (worker.joinable()) {
        worker.join();
      }
    }
  }
};

class terminal_mode {
  int     _fd;
  termios _original{};
  bool    _active{};

public:
  explicit terminal_mode(int fd) : _fd(fd) {
    if (::tcgetattr(_fd, &_original) != 0) {
      return;
    }
    auto raw = _original;
    raw.c_lflag &= static_cast<tcflag_t>(~(ICANON | ECHO | ISIG));
    raw.c_iflag &= static_cast<tcflag_t>(~(IXON | ICRNL));
    raw.c_cc[VMIN]  = 1;
    raw.c_cc[VTIME] = 0;
    _active         = ::tcsetattr(_fd, TCSAFLUSH, &raw) == 0;
  }

  terminal_mode(const terminal_mode&)                    = delete;
  auto operator=(const terminal_mode&) -> terminal_mode& = delete;

  ~terminal_mode() {
    if (_active) {
      static_cast<void>(::tcsetattr(_fd, TCSAFLUSH, &_original));
    }
  }

  [[nodiscard]] auto active() const noexcept -> bool {
    return _active;
  }
};

auto start_controller(console_controller& controller, const repl_options& options, std::ostream& out, std::ostream& err) -> int {
  if (auto connected = controller.connect(); !connected) {
    err << connected.error().message_ << '\n';
    return exit_code_for(connected.error().code_);
  }
  if (options.session_id_) {
    if (auto resumed = controller.select_session(*options.session_id_); !resumed) {
      err << resumed.error().message_ << '\n';
      return exit_code_for(resumed.error().code_);
    }
  } else {
    if (auto created = controller.create_session(); !created) {
      err << created.error().message_ << '\n';
      return exit_code_for(created.error().code_);
    }
  }
  out << "connected session " << *controller.state().session_id_ << '\n';
  return 0;
}

struct submit_failure {
  int         exit_code{};
  std::string diagnostic;
  bool        recoverable{};
};

auto recoverable_submission_error(const ingress_error& error) -> bool {
  switch (error.code_) {
  case ingress_error_code::invalid_argument:
    return !error.message_.contains("bearer token") && !error.message_.contains("authenticated principal");
  case ingress_error_code::not_found:
  case ingress_error_code::conflict:
  case ingress_error_code::failed_precondition:
  case ingress_error_code::resource_exhausted:
    return true;
  case ingress_error_code::unavailable:
  case ingress_error_code::cancelled:
  case ingress_error_code::internal:
    return false;
  }
  std::unreachable();
}

auto submit_line(console_controller& controller, std::string_view line) -> std::expected<void, submit_failure> {
  if (line.empty()) {
    return {};
  }
  if (auto submitted = controller.submit(line); !submitted) {
    std::string diagnostic = std::format("error: {}\n", safe_text(submitted.error().message_));
    if (line.starts_with('/')) {
      diagnostic += "hint: use /help to inspect daemon commands";
      const auto candidates = controller.completions(line);
      if (!candidates.empty()) {
        diagnostic += "; candidates:";
        for (const auto& candidate : candidates) {
          diagnostic += std::format(" {}", safe_text(candidate));
        }
      }
      diagnostic += '\n';
      std::ostringstream catalog;
      render_catalog(catalog, controller.state().commands_);
      diagnostic += catalog.str();
    }
    return std::unexpected(submit_failure{.exit_code   = exit_code_for(submitted.error().code_),
                                          .diagnostic  = std::move(diagnostic),
                                          .recoverable = recoverable_submission_error(submitted.error())});
  }
  return {};
}

auto close_selected_session(console_controller& controller) -> std::expected<std::string, std::string> {
  if (auto closed = controller.close_session(); !closed) {
    return std::unexpected(std::format("error: could not close selected session: {}\n"
                                       "hint: retry :close, or use :quit to detach without closing the daemon session\n",
                                       safe_text(closed.error().message_)));
  }
  return std::format("closed session {} ({})\n", safe_text(*controller.state().session_id_),
                     safe_text(controller.state().session_status_));
}

} // namespace

repl_line_editor::repl_line_editor(std::size_t history_limit) : _history_limit(history_limit) {
}

auto render_repl_text(std::ostream& out, std::string_view label, std::string_view text) -> void {
  const auto escaped = safe_text(text);
  text               = escaped;
  std::size_t begin  = 0;
  do {
    const auto end = text.find('\n', begin);
    out << label << text.substr(begin, end == std::string_view::npos ? text.size() - begin : end - begin) << '\n';
    label = "  ";
    if (end == std::string_view::npos) {
      break;
    }
    begin = end + 1;
  } while (begin <= text.size());
}

auto render_repl_entry(std::ostream& out, const console_entry_view& entry, std::span<const console_command_view> commands)
    -> void {
  if (entry.kind_ == "CONSOLE_ENTRY_KIND_COMMAND_REQUEST") {
    render_repl_text(out, std::format("[{}] command: ", entry.sequence_), entry.text_.value_or(""));
  } else if (entry.kind_ == "CONSOLE_ENTRY_KIND_USER_INPUT") {
    render_repl_text(out, std::format("[{}] you: ", entry.sequence_), entry.text_.value_or(""));
  } else if (entry.kind_ == "CONSOLE_ENTRY_KIND_ASSISTANT_OUTPUT") {
    render_repl_text(out, std::format("[{}] assistant: ", entry.sequence_), entry.text_.value_or(""));
  } else if (entry.kind_ == "CONSOLE_ENTRY_KIND_DAEMON_NOTICE") {
    const auto message = entry.text_.value_or(entry.summary_.value_or("daemon notice"));
    render_repl_text(out, std::format("[{}] notice: ", entry.sequence_), message);
  } else if (entry.kind_ == "CONSOLE_ENTRY_KIND_COMMAND_RESULT") {
    const auto status = entry.status_.value_or("result");
    if (entry.shows_command_catalog_) {
      render_catalog(out, commands);
    } else if (entry.run_id_) {
      out << '[' << entry.sequence_ << "] " << safe_text(status) << ": run " << safe_text(*entry.run_id_) << '\n';
    } else if (entry.summary_) {
      render_repl_text(out, std::format("[{}] {}: ", entry.sequence_, safe_text(status)), *entry.summary_);
    } else if (entry.pending_interaction_count_) {
      out << '[' << entry.sequence_ << "] " << safe_text(status) << ": " << *entry.pending_interaction_count_
          << " pending interaction(s)\n";
    } else if (!entry.structured_fields_.empty()) {
      out << '[' << entry.sequence_ << "] " << safe_text(status) << ":\n";
      for (const auto& [key, value] : entry.structured_fields_) {
        render_repl_text(out, std::format("  {}: ", safe_text(key)), value);
      }
    } else {
      render_repl_text(out, std::format("[{}] {}: ", entry.sequence_, safe_text(status)), entry.content_json_);
    }
  } else {
    render_repl_text(out, std::format("[{}] entry: ", entry.sequence_), entry.content_json_);
  }

  if (entry.turn_status_) {
    out << "  turn: " << safe_text(*entry.turn_status_) << '\n';
  }
  for (const auto& run : entry.run_links_) {
    out << "  run: " << safe_text(run.run_id_) << " (" << safe_text(run.relationship_) << ")\n";
  }
}

auto render_repl_run_status(std::ostream& out, const console_run_status_view& status) -> void {
  out << "run " << safe_text(status.run_id_) << ": " << safe_text(status.status_);
  if (status.actionable_) {
    out << " [action required]";
  }
  out << '\n';
}

auto repl_line_editor::recall(bool older) -> void {
  if (_history.empty()) {
    return;
  }
  if (!_history_index) {
    if (!older) {
      return;
    }
    _saved_line    = _line;
    _history_index = _history.size() - 1;
  } else if (older && *_history_index > 0) {
    --*_history_index;
  } else if (!older && *_history_index + 1 < _history.size()) {
    ++*_history_index;
  } else if (!older) {
    _history_index.reset();
    _line   = _saved_line;
    _cursor = _line.size();
    return;
  }
  _line   = _history[*_history_index];
  _cursor = _line.size();
}

auto repl_line_editor::feed(char byte) -> edit_result {
  if (!_escape.empty() || byte == '\x1b') {
    _escape.push_back(byte);
    if (_escape.size() == 1) {
      return edit_result::pending;
    }
    if (_escape.size() == 2 && byte != '[') {
      _escape.clear();
      return edit_result::pending;
    }
    if (_escape.size() < 3) {
      return edit_result::pending;
    }
    switch (byte) {
    case 'A':
      recall(true);
      break;
    case 'B':
      recall(false);
      break;
    case 'C':
      _cursor = next_character(_line, _cursor);
      break;
    case 'D':
      _cursor = previous_character(_line, _cursor);
      break;
    default:
      break;
    }
    _escape.clear();
    return edit_result::pending;
  }
  if (byte == '\r' || byte == '\n') {
    return edit_result::submitted;
  }
  if (byte == '\x03') {
    clear();
    return edit_result::interrupted;
  }
  if (byte == '\x04' && _line.empty()) {
    return edit_result::end_of_input;
  }
  if (byte == '\x7f' || byte == '\b') {
    if (_cursor != 0) {
      const auto previous = previous_character(_line, _cursor);
      _line.erase(previous, _cursor - previous);
      _cursor = previous;
    }
    return edit_result::pending;
  }
  const auto value = static_cast<unsigned char>(byte);
  if (value >= 0x20U && value != 0x7fU) {
    _line.insert(_cursor++, 1, byte);
    _history_index.reset();
  }
  return edit_result::pending;
}

auto repl_line_editor::line() const noexcept -> std::string_view {
  return _line;
}
auto repl_line_editor::cursor() const noexcept -> std::size_t {
  return _cursor;
}

auto repl_line_editor::take_line() -> std::string {
  auto result = std::move(_line);
  if (_history_limit != 0 && !result.empty() && (_history.empty() || _history.back() != result)) {
    _history.push_back(result);
    if (_history.size() > _history_limit) {
      _history.erase(_history.begin());
    }
  }
  _line.clear();
  _cursor = 0;
  _history_index.reset();
  _saved_line.clear();
  return result;
}

auto repl_line_editor::restore_line(std::string line, std::size_t cursor) -> void {
  _line   = std::move(line);
  _cursor = 0;
  while (_cursor < cursor && _cursor < _line.size()) {
    _cursor = next_character(_line, _cursor);
  }
  if (_cursor != cursor) {
    _cursor = _line.size();
  }
  _history_index.reset();
  _saved_line.clear();
  _escape.clear();
}

auto repl_line_editor::clear() -> void {
  _line.clear();
  _cursor = 0;
  _history_index.reset();
  _saved_line.clear();
  _escape.clear();
}

auto repl_line_editor::history_size() const noexcept -> std::size_t {
  return _history.size();
}

repl_terminal_renderer::repl_terminal_renderer(std::size_t columns) : _columns(std::max<std::size_t>(columns, 1)) {
}

auto repl_terminal_renderer::erase_locked(std::ostream& out) -> bool {
  if (!_visible) {
    return false;
  }
  out << '\r';
  if (_cursor_row != 0) {
    out << std::format("\033[{}A", _cursor_row);
  }
  out << "\033[0J";
  _visible = false;
  return true;
}

auto repl_terminal_renderer::finish_line_locked(std::ostream& out) -> void {
  if (!_visible) {
    return;
  }
  const auto prefix          = std::string(prompt);
  const auto end_position    = position_after(prefix + _line, _columns);
  const auto cursor_position = position_after(prefix + _line.substr(0, _cursor), _columns);
  out << '\r';
  if (end_position.row > cursor_position.row) {
    out << std::format("\033[{}B", end_position.row - cursor_position.row);
  }
  if (end_position.column != 0) {
    out << std::format("\033[{}C", end_position.column);
  }
  out << '\n';
  _visible    = false;
  _cursor_row = 0;
}

auto repl_terminal_renderer::redraw_locked(std::ostream& out) -> void {
  const auto prefix = std::string(prompt);
  out << prefix << _line;
  const auto end_position    = position_after(prefix + _line, _columns);
  const auto cursor_position = position_after(prefix + _line.substr(0, _cursor), _columns);
  out << '\r';
  if (end_position.row > cursor_position.row) {
    out << std::format("\033[{}A", end_position.row - cursor_position.row);
  }
  if (cursor_position.column != 0) {
    out << std::format("\033[{}C", cursor_position.column);
  }
  _cursor_row = cursor_position.row;
  _visible    = true;
  out.flush();
}

auto repl_terminal_renderer::redraw(std::ostream& out, const repl_line_editor& editor) -> void {
  const std::scoped_lock lock(_mutex);
  erase_locked(out);
  _line   = editor.line();
  _cursor = editor.cursor();
  redraw_locked(out);
}

auto repl_terminal_renderer::render_entries(std::ostream& out, std::span<const console_entry_view> entries,
                                            std::span<const console_command_view> commands) -> void {
  const std::scoped_lock lock(_mutex);
  const auto             restore_prompt = erase_locked(out);
  for (const auto& entry : entries) {
    render_repl_entry(out, entry, commands);
  }
  if (restore_prompt) {
    redraw_locked(out);
  } else {
    out.flush();
  }
}

auto repl_terminal_renderer::write(std::ostream& prompt_out, std::ostream& destination, std::string_view text,
                                   bool restore_prompt) -> void {
  const std::scoped_lock lock(_mutex);
  const auto             was_visible = erase_locked(prompt_out);
  destination << text;
  destination.flush();
  if (restore_prompt && was_visible) {
    redraw_locked(prompt_out);
  }
}

auto repl_terminal_renderer::interrupt(std::ostream& out, const repl_line_editor& editor) -> void {
  const std::scoped_lock lock(_mutex);
  finish_line_locked(out);
  out << "^C\n";
  _line   = editor.line();
  _cursor = editor.cursor();
  redraw_locked(out);
}

auto repl_terminal_renderer::finish_line(std::ostream& out) -> void {
  const std::scoped_lock lock(_mutex);
  finish_line_locked(out);
  out.flush();
}

auto run_repl(const repl_options& options, std::istream& in, std::ostream& out, std::ostream& err) -> int {
  console_controller controller(options.config_directory_);
  if (const auto code = start_controller(controller, options, out, err); code != 0) {
    return code;
  }
  console_controller follower(options.config_directory_);
  if (auto connected = follower.connect(); !connected) {
    err << connected.error().message_ << '\n';
    controller.stop();
    return exit_code_for(connected.error().code_);
  }
  if (auto selected = follower.select_session(*controller.state().session_id_); !selected) {
    err << selected.error().message_ << '\n';
    controller.stop();
    return exit_code_for(selected.error().code_);
  }

  std::mutex                                           output_mutex;
  bool                                                 prompt_visible{};
  std::uint64_t                                        last_rendered{};
  std::optional<ingress_error>                         follow_error;
  std::optional<std::string>                           close_outcome;
  const auto                                           commands = follower.state().commands_;
  std::unique_ptr<linked_run_observer_scope>           run_observers;
  const std::function<void(const console_entry_view&)> render_entry = [&](const console_entry_view& entry) {
    {
      const std::scoped_lock lock(output_mutex);
      if (entry.sequence_ <= last_rendered) {
        return;
      }
      if (prompt_visible) {
        out << '\n';
      }
      render_repl_entry(out, entry, commands);
      last_rendered = entry.sequence_;
      if (prompt_visible) {
        out << prompt;
        out.flush();
      }
    }
    if (run_observers) {
      run_observers->observe(entry);
    }
  };
  run_observers = std::make_unique<linked_run_observer_scope>(
      options.config_directory_, *controller.state().session_id_,
      [&](const console_run_status_view& status) {
        const std::scoped_lock lock(output_mutex);
        if (prompt_visible) {
          out << '\n';
        }
        render_repl_run_status(out, status);
        if (prompt_visible) {
          out << prompt;
          out.flush();
        }
      },
      [&](std::string_view run_id, const ingress_error& error) {
        const std::scoped_lock lock(output_mutex);
        err << "run " << safe_text(run_id) << " follow stopped: " << safe_text(error.message_) << '\n';
      });
  for (const auto& entry : follower.state().transcript_) {
    render_entry(entry);
  }
  std::jthread watch([&](std::stop_token stop) {
    auto followed = follower.follow({}, stop, render_entry);
    if (!followed) {
      follow_error = std::move(followed.error());
    }
  });

  std::string line;
  for (;;) {
    {
      const std::scoped_lock lock(output_mutex);
      prompt_visible = true;
      out << prompt;
      out.flush();
    }
    const auto has_line = static_cast<bool>(std::getline(in, line));
    {
      const std::scoped_lock lock(output_mutex);
      prompt_visible = false;
    }
    if (!has_line) {
      break;
    }
    if (line == ":quit") {
      break;
    }
    if (line == ":close") {
      auto closed = close_selected_session(controller);
      if (!closed) {
        err << closed.error();
        continue;
      }
      close_outcome = std::move(*closed);
      break;
    }
    if (auto submitted = submit_line(controller, line); !submitted) {
      err << submitted.error().diagnostic;
      if (!submitted.error().recoverable) {
        watch.request_stop();
        watch.join();
        controller.stop();
        return submitted.error().exit_code;
      }
      continue;
    }
    for (const auto& entry : controller.state().transcript_) {
      render_entry(entry);
    }
  }
  run_observers->stop();
  watch.request_stop();
  watch.join();
  if (follow_error) {
    err << "console follow stopped: " << safe_text(follow_error->message_) << '\n';
  }
  follower.stop();
  controller.stop();
  if (close_outcome) {
    out << *close_outcome;
  }
  return 0;
}

auto run_terminal_repl(const repl_options& options) -> int {
  return run_terminal_repl_io(options, STDIN_FILENO, std::cout, std::cerr, terminal_columns());
}

auto run_terminal_repl_io(const repl_options& options, int input_fd, std::ostream& out, std::ostream& err, std::size_t columns)
    -> int {
  terminal_mode          mode(input_fd);
  repl_line_editor       editor(options.history_limit_);
  repl_terminal_renderer renderer(columns);
  console_controller     controller(options.config_directory_);
  std::ostringstream     startup_output;
  std::ostringstream     startup_error;
  if (const auto code = start_controller(controller, options, startup_output, startup_error); code != 0) {
    renderer.write(out, err, startup_error.str(), false);
    return code;
  }
  renderer.write(out, out, startup_output.str(), false);
  console_controller follower(options.config_directory_);
  if (auto connected = follower.connect(); !connected) {
    renderer.write(out, err, std::format("{}\n", connected.error().message_), false);
    controller.stop();
    return exit_code_for(connected.error().code_);
  }
  if (auto selected = follower.select_session(*controller.state().session_id_); !selected) {
    renderer.write(out, err, std::format("{}\n", selected.error().message_), false);
    controller.stop();
    return exit_code_for(selected.error().code_);
  }
  const auto                                           commands = follower.state().commands_;
  std::mutex                                           sequence_mutex;
  std::uint64_t                                        last_rendered{};
  std::unique_ptr<linked_run_observer_scope>           run_observers;
  const std::function<void(const console_entry_view&)> render_entry = [&](const console_entry_view& entry) {
    {
      const std::scoped_lock lock(sequence_mutex);
      if (entry.sequence_ <= last_rendered) {
        return;
      }
      renderer.render_entries(out, std::span(&entry, 1), commands);
      last_rendered = entry.sequence_;
    }
    if (run_observers) {
      run_observers->observe(entry);
    }
  };
  run_observers = std::make_unique<linked_run_observer_scope>(
      options.config_directory_, *controller.state().session_id_,
      [&](const console_run_status_view& status) {
        std::ostringstream text;
        render_repl_run_status(text, status);
        renderer.write(out, out, text.str());
      },
      [&](std::string_view run_id, const ingress_error& error) {
        renderer.write(out, err, std::format("run {} follow stopped: {}\n", safe_text(run_id), safe_text(error.message_)), false);
      });
  for (const auto& entry : follower.state().transcript_) {
    render_entry(entry);
  }
  renderer.redraw(out, editor);
  std::optional<ingress_error> follow_error;
  std::optional<std::string>   close_outcome;
  std::jthread                 watch([&](std::stop_token stop) {
    auto followed = follower.follow({}, stop, render_entry);
    if (!followed) {
      follow_error = std::move(followed.error());
    }
  });
  for (;;) {
    char       byte{};
    const auto count = ::read(input_fd, &byte, 1);
    if (count == 0) {
      renderer.finish_line(out);
      break;
    }
    if (count < 0) {
      if (errno == EINTR) {
        continue;
      }
      renderer.write(out, err, std::format("terminal input failed: {}\n", std::strerror(errno)), false);
      watch.request_stop();
      watch.join();
      controller.stop();
      return 1;
    }
    if (byte == '\t') {
      const auto candidates = controller.completions(editor.line());
      if (!candidates.empty()) {
        std::string completion_text;
        for (const auto& candidate : candidates) {
          completion_text += std::format("  {}\n", safe_text(candidate));
        }
        renderer.write(out, out, completion_text);
      }
      continue;
    }
    const auto action = editor.feed(byte);
    if (action == edit_result::end_of_input) {
      renderer.finish_line(out);
      break;
    }
    if (action == edit_result::interrupted) {
      renderer.interrupt(out, editor);
      continue;
    }
    if (action == edit_result::submitted) {
      const auto cursor = editor.cursor();
      auto       line   = editor.take_line();
      renderer.finish_line(out);
      if (line == ":quit") {
        break;
      }
      if (line == ":close") {
        auto closed = close_selected_session(controller);
        if (!closed) {
          renderer.write(out, err, closed.error(), false);
          renderer.redraw(out, editor);
          continue;
        }
        close_outcome = std::move(*closed);
        break;
      }
      if (auto submitted = submit_line(controller, line); !submitted) {
        renderer.write(out, err, submitted.error().diagnostic, false);
        if (!submitted.error().recoverable) {
          watch.request_stop();
          watch.join();
          controller.stop();
          return submitted.error().exit_code;
        }
        editor.restore_line(std::move(line), cursor);
      }
      for (const auto& entry : controller.state().transcript_) {
        render_entry(entry);
      }
    }
    renderer.redraw(out, editor);
  }
  run_observers->stop();
  watch.request_stop();
  watch.join();
  if (follow_error) {
    renderer.write(out, err, std::format("console follow stopped: {}\n", safe_text(follow_error->message_)), false);
  }
  follower.stop();
  controller.stop();
  if (close_outcome) {
    renderer.write(out, out, *close_outcome, false);
  }
  return 0;
}

} // namespace centurion::cli
