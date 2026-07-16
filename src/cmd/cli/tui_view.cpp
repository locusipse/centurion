module;

#include <ftxui/component/app.hpp>
#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>

module centurion.cli.tui_view;

import centurion.cli.console_controller;
import centurion.cli.tui_controls;
import std;

namespace centurion::cli {
namespace {

using ftxui::Element;
using ftxui::Elements;

constexpr std::size_t maximum_untrusted_bytes = 16U * 1024U;
constexpr std::size_t maximum_pending_intents = 64;

class intent_queue final {
public:
  auto push(tui_controller_intent intent) -> bool {
    const std::scoped_lock lock(_mutex);
    if (!_accepting || _intents.size() >= maximum_pending_intents) {
      return false;
    }
    _intents.push_back(std::move(intent));
    _ready.notify_one();
    return true;
  }

  auto pop(std::stop_token stop) -> std::optional<tui_controller_intent> {
    std::unique_lock lock(_mutex);
    _ready.wait(lock, stop, [&] { return !_accepting || !_intents.empty(); });
    if (_intents.empty()) {
      return std::nullopt;
    }
    auto intent = std::move(_intents.front());
    _intents.pop_front();
    return intent;
  }

  auto close() -> void {
    const std::scoped_lock lock(_mutex);
    _accepting = false;
    _intents.clear();
    _ready.notify_all();
  }

private:
  std::mutex                        _mutex;
  std::condition_variable_any       _ready;
  std::deque<tui_controller_intent> _intents;
  bool                              _accepting{true};
};

auto connection_name(console_connection_state state) -> std::string_view {
  switch (state) {
  case console_connection_state::disconnected:
    return "disconnected";
  case console_connection_state::connecting:
    return "connecting";
  case console_connection_state::connected:
    return "connected";
  case console_connection_state::stopped:
    return "stopped";
  }
  std::unreachable();
}

struct decoded_code_point {
  char32_t    value_{};
  std::size_t length_{1};
  bool        valid_{};
};

auto decode_utf8(std::string_view value, std::size_t offset) -> decoded_code_point {
  const auto first = static_cast<unsigned char>(value[offset]);
  if (first < 0x80U) {
    return {.value_ = first, .length_ = 1, .valid_ = true};
  }
  std::size_t length{};
  char32_t    code_point{};
  char32_t    minimum{};
  if ((first & 0xe0U) == 0xc0U) {
    length     = 2;
    code_point = first & 0x1fU;
    minimum    = 0x80U;
  } else if ((first & 0xf0U) == 0xe0U) {
    length     = 3;
    code_point = first & 0x0fU;
    minimum    = 0x800U;
  } else if ((first & 0xf8U) == 0xf0U) {
    length     = 4;
    code_point = first & 0x07U;
    minimum    = 0x10000U;
  } else {
    return {.value_ = first, .length_ = 1, .valid_ = false};
  }
  if (offset + length > value.size()) {
    return {.value_ = first, .length_ = 1, .valid_ = false};
  }
  for (std::size_t index = 1; index < length; ++index) {
    const auto continuation = static_cast<unsigned char>(value[offset + index]);
    if ((continuation & 0xc0U) != 0x80U) {
      return {.value_ = first, .length_ = 1, .valid_ = false};
    }
    code_point = (code_point << 6U) | (continuation & 0x3fU);
  }
  const auto surrogate = code_point >= 0xd800U && code_point <= 0xdfffU;
  if (code_point < minimum || code_point > 0x10ffffU || surrogate) {
    return {.value_ = first, .length_ = 1, .valid_ = false};
  }
  return {.value_ = code_point, .length_ = length, .valid_ = true};
}

auto escaped_unicode(char32_t value) -> std::string {
  return std::format("\\u{{{:04x}}}", static_cast<std::uint32_t>(value));
}

auto unicode_control(char32_t value) -> bool {
  return (value >= 0x80U && value <= 0x9fU) || (value >= 0x202aU && value <= 0x202eU) || (value >= 0x2066U && value <= 0x2069U);
}

auto display_text(std::string_view value) -> std::string {
  return terminal_safe_text(value);
}

auto normalized_event(const ftxui::Event& event) -> std::optional<tui_input_event> {
  if (const auto binding = normalize_tui_terminal_input(event.input())) {
    return binding;
  }
  if (event == ftxui::Event::ArrowLeft) {
    return tui_input_event(tui_key::left);
  }
  if (event == ftxui::Event::ArrowRight) {
    return tui_input_event(tui_key::right);
  }
  if (event == ftxui::Event::ArrowUp) {
    return tui_input_event(tui_key::up);
  }
  if (event == ftxui::Event::ArrowDown) {
    return tui_input_event(tui_key::down);
  }
  if (event == ftxui::Event::Backspace) {
    return tui_input_event(tui_key::backspace);
  }
  if (event == ftxui::Event::Delete) {
    return tui_input_event(tui_key::delete_forward);
  }
  if (event == ftxui::Event::Home) {
    return tui_input_event(tui_key::home);
  }
  if (event == ftxui::Event::End) {
    return tui_input_event(tui_key::end);
  }
  if (event == ftxui::Event::PageUp) {
    return tui_input_event(tui_key::page_up);
  }
  if (event == ftxui::Event::PageDown) {
    return tui_input_event(tui_key::page_down);
  }
  if (event == ftxui::Event::TabReverse) {
    return tui_input_event(tui_key::previous_focus);
  }
  if (event == ftxui::Event::Return) {
    return tui_input_event(tui_key::enter);
  }
  if (event == ftxui::Event::CtrlP) {
    return tui_input_event(tui_key::run_pause);
  }
  if (event == ftxui::Event::CtrlR) {
    return tui_input_event(tui_key::run_resume);
  }
  if (event == ftxui::Event::CtrlK) {
    return tui_input_event(tui_key::run_cancel);
  }
  if (event.is_character()) {
    return tui_input_event(tui_key::character, event.character());
  }
  return std::nullopt;
}

auto transcript_view(const tui_state& state, std::size_t maximum_entries) -> Element {
  Elements rows;
  if (state.daemon_.console_.transcript_.empty()) {
    rows.push_back(ftxui::text("No committed entries"));
  }
  const auto transcript_size = state.daemon_.console_.transcript_.size();
  const auto scroll          = std::min(state.presentation_.transcript_scroll_, transcript_size);
  const auto end             = transcript_size - scroll;
  const auto begin           = end > maximum_entries ? end - maximum_entries : 0;
  if (begin != 0) {
    rows.push_back(ftxui::text(std::format("... {} earlier entries", begin)));
  }
  for (const auto& entry : std::span(state.daemon_.console_.transcript_).subspan(begin, end - begin)) {
    rows.push_back(
        ftxui::text(std::format("#{} {} entry={}", entry.sequence_, display_text(entry.kind_), display_text(entry.id_))));
    rows.push_back(ftxui::paragraph(render_tui_entry_text(entry, state.daemon_.console_.commands_)));
    for (const auto& run : entry.run_links_) {
      rows.push_back(
          ftxui::text(std::format("  run={} relationship={}", display_text(run.run_id_), display_text(run.relationship_))));
    }
  }
  if (end != transcript_size) {
    rows.push_back(ftxui::text(std::format("... {} newer entries", transcript_size - end)));
  }
  return ftxui::window(ftxui::text(" Transcript "), ftxui::vbox(std::move(rows))) | ftxui::flex;
}

auto status_for(const tui_state& state, std::string_view run_id) -> const console_run_status_view* {
  const auto found = std::ranges::find(state.daemon_.run_statuses_, run_id, &console_run_status_view::run_id_);
  return found == state.daemon_.run_statuses_.end() ? nullptr : &*found;
}

auto linked_runs_view(const tui_state& state) -> Element {
  Elements rows;
  if (state.daemon_.console_.linked_runs_.empty()) {
    rows.push_back(ftxui::text("No linked runs"));
  }
  for (const auto& run : state.daemon_.console_.linked_runs_) {
    const auto selected = state.presentation_.selected_run_id_ == run.run_id_ ? "> " : "  ";
    rows.push_back(ftxui::text(std::format("{}run={}", selected, display_text(run.run_id_))));
    if (const auto* status = status_for(state, run.run_id_); status != nullptr) {
      rows.push_back(ftxui::text(std::format("  {} seq={}{}{}", display_text(status->status_), status->sequence_,
                                             status->actionable_ ? " actionable" : "", status->terminal_ ? " terminal" : "")));
    } else {
      rows.push_back(ftxui::text(std::format("  {} awaiting status", display_text(run.relationship_))));
    }
  }
  return ftxui::window(ftxui::text(" Linked runs "), ftxui::vbox(std::move(rows))) | ftxui::flex;
}

auto sessions_view(const tui_state& state) -> Element {
  Elements    rows;
  const auto& sessions = state.daemon_.console_.sessions_;
  if (sessions.empty()) {
    rows.push_back(ftxui::text("No authorized sessions"));
  }
  const auto selected_index = sessions.empty() ? 0 : std::min(state.presentation_.selected_session_index_, sessions.size() - 1);
  for (std::size_t index = 0; index < sessions.size(); ++index) {
    const auto& session = sessions[index];
    rows.push_back(
        ftxui::text(std::format("{}session={} status={} seq={}", index == selected_index ? "> " : "  ", display_text(session.id_),
                                display_text(session.status_), session.last_entry_sequence_)));
    if (session.title_) {
      rows.push_back(ftxui::text(std::format("  title={}", display_text(*session.title_))));
    }
  }
  return ftxui::window(ftxui::text(" Sessions "), ftxui::vbox(std::move(rows))) | ftxui::flex;
}

auto pending_interactions_view(const tui_state& state) -> Element {
  Elements rows;
  for (const auto& entry : state.daemon_.console_.transcript_) {
    if (entry.pending_interaction_count_.value_or(0) == 0) {
      continue;
    }
    rows.push_back(ftxui::text(std::format("entry={} pending={}", display_text(entry.id_), *entry.pending_interaction_count_)));
    for (const auto& identifier : entry.pending_interaction_ids_) {
      const auto selected = state.presentation_.selected_interaction_id_ == identifier ? "> " : "  ";
      rows.push_back(ftxui::text(std::format("{}interaction={}", selected, display_text(identifier))));
    }
    if (entry.run_id_) {
      rows.push_back(ftxui::text(std::format("  run={}", display_text(*entry.run_id_))));
    }
  }
  for (const auto& status : state.daemon_.run_statuses_) {
    if (status.actionable_) {
      rows.push_back(ftxui::text(std::format("run={} actionable seq={}", display_text(status.run_id_), status.sequence_)));
    }
  }
  if (rows.empty()) {
    rows.push_back(ftxui::text("No pending interactions"));
  }
  return ftxui::window(ftxui::text(" Pending interactions "), ftxui::vbox(std::move(rows))) | ftxui::flex;
}

auto daemon_status_view(const tui_state& state) -> Element {
  const auto& console = state.daemon_.console_;
  Elements    rows;
  rows.push_back(ftxui::text(std::format("daemon={}", connection_name(console.connection_))));
  rows.push_back(
      ftxui::text(std::format("session={} status={}", console.session_id_ ? display_text(*console.session_id_) : "none",
                              console.session_status_.empty() ? "unknown" : display_text(console.session_status_))));
  rows.push_back(ftxui::text(std::format("cursor={}/{}", console.cursor_, console.session_last_entry_sequence_)));
  rows.push_back(ftxui::text(
      std::format("active-turn={}", console.active_turn_status_ ? display_text(*console.active_turn_status_) : "none")));
  if (console.last_error_) {
    rows.push_back(ftxui::text(std::format("daemon-error={}", display_text(*console.last_error_))));
  }
  if (state.presentation_.transient_error_) {
    rows.push_back(ftxui::text(std::format("client-error={}", display_text(*state.presentation_.transient_error_))));
  }
  return ftxui::window(ftxui::text(" Connection / daemon "), ftxui::vbox(std::move(rows)));
}

auto input_editor_view(const tui_state& state) -> Element {
  const auto cursor = std::min(state.presentation_.input_cursor_, state.presentation_.input_.size());
  Elements   rows{ftxui::paragraph(std::format("> {}", display_text(state.presentation_.input_))),
                  ftxui::text(std::format("cursor={} bytes={}", cursor, state.presentation_.input_.size()))};
  for (std::size_t index = 0; index < state.presentation_.completions_.size(); ++index) {
    rows.push_back(ftxui::text(std::format("{}{}", index == state.presentation_.completion_index_ ? "> " : "  ",
                                           display_text(state.presentation_.completions_[index]))));
  }
  return ftxui::window(ftxui::text(" Input editor "), ftxui::vbox(std::move(rows)));
}

auto compact_layout(const tui_state& state, std::size_t rows) -> Element {
  const auto& console = state.daemon_.console_;
  const auto  session = console.session_id_ ? display_text(*console.session_id_) : "none";
  const auto  run     = state.presentation_.selected_run_id_
                            ? display_text(*state.presentation_.selected_run_id_)
                            : (console.linked_runs_.empty() ? "none" : display_text(console.linked_runs_.front().run_id_));
  return ftxui::vbox(
      {ftxui::text("Compact terminal — Ctrl-F/Ctrl-B: panes  Tab: complete  Enter: submit/select"),
       ftxui::text("Ctrl-L/O/G: run list/show/follow  Ctrl-U: interactions"), ftxui::text("Local detach: /quit /exit :quit"),
       ftxui::text(std::format("daemon={} session={} run={}", connection_name(console.connection_), session, run)),
       transcript_view(state, std::max<std::size_t>(1, rows > 6 ? rows - 6 : 1)) | ftxui::flex,
       ftxui::text(std::format(
           "linked-runs={} pending-entries={}", console.linked_runs_.size(),
           std::ranges::count_if(console.transcript_,
                                 [](const auto& entry) { return entry.pending_interaction_count_.value_or(0) != 0; }))),
       input_editor_view(state)});
}

auto layout(const tui_state& state, std::size_t columns, std::size_t rows) -> Element {
  if (columns < 80 || rows < 18) {
    return compact_layout(state, rows);
  }
  const auto transcript_entries = std::max<std::size_t>(1, rows > 8 ? (rows - 8) / 3 : 1);
  auto       sidebar =
      ftxui::vbox({daemon_status_view(state), sessions_view(state), linked_runs_view(state), pending_interactions_view(state)});
  return ftxui::vbox({ftxui::text("Ctrl-L/O/G: run list/show/follow  Ctrl-P/R/K: pause/resume/cancel  Ctrl-U: interactions"),
                      ftxui::text("Local detach: /quit /exit :quit"),
                      ftxui::hbox({transcript_view(state, transcript_entries) | ftxui::flex, sidebar | ftxui::flex}),
                      input_editor_view(state)});
}

} // namespace

auto render_tui_entry_text(const console_entry_view& entry, std::span<const console_command_view> commands) -> std::string {
  if (entry.text_) {
    return display_text(*entry.text_);
  }

  const auto  status = display_text(entry.status_.value_or("result"));
  std::string result;
  if (entry.shows_command_catalog_) {
    result = "daemon commands:";
    for (const auto& command : commands) {
      result += std::format("\n{} — {}", display_text(command.usage_), display_text(command.summary_));
      if (!command.available_) {
        result += command.required_capability_
                      ? std::format(" [unavailable: requires {}]", display_text(*command.required_capability_))
                      : " [unavailable]";
      }
    }
    return result;
  }
  if (entry.run_id_) {
    result = std::format("{}: run {}", status, display_text(*entry.run_id_));
  } else if (entry.summary_) {
    result = std::format("{}: {}", status, display_text(*entry.summary_));
  } else if (entry.pending_interaction_count_) {
    result = std::format("{}: {} pending interaction(s)", status, *entry.pending_interaction_count_);
  } else if (!entry.structured_fields_.empty()) {
    result = std::format("{}:", status);
  } else if (entry.status_) {
    result = std::format("{}: {}", status, display_text(entry.content_json_));
  } else {
    result = display_text(entry.content_json_);
  }
  for (const auto& [key, value] : entry.structured_fields_) {
    result += std::format("\n{}: {}", display_text(key), display_text(value));
  }
  return result;
}

auto render_tui_frame(const tui_state& state, const tui_viewport& viewport) -> std::string {
  const auto columns = std::clamp<std::size_t>(viewport.columns_, 1, static_cast<std::size_t>(std::numeric_limits<int>::max()));
  const auto rows    = std::clamp<std::size_t>(viewport.rows_, 1, static_cast<std::size_t>(std::numeric_limits<int>::max()));
  auto       screen =
      ftxui::Screen::Create(ftxui::Dimension::Fixed(static_cast<int>(columns)), ftxui::Dimension::Fixed(static_cast<int>(rows)));
  ftxui::Render(screen, layout(state, columns, rows));
  return screen.ToString();
}

auto terminal_safe_text(std::string_view value) -> std::string {
  const auto  bounded_size = std::min(value.size(), maximum_untrusted_bytes);
  const auto  bounded      = value.substr(0, bounded_size);
  std::string result;
  result.reserve(std::min<std::size_t>(bounded_size * 2U, maximum_untrusted_bytes * 4U));
  for (std::size_t offset = 0; offset < bounded_size;) {
    const auto decoded = decode_utf8(bounded, offset);
    const auto byte    = static_cast<unsigned char>(bounded[offset]);
    if (!decoded.valid_) {
      result += std::format("\\x{:02x}", byte);
      ++offset;
      continue;
    }
    if (decoded.value_ < 0x20U || decoded.value_ == 0x7fU) {
      result += std::format("\\x{:02x}", static_cast<unsigned int>(decoded.value_));
    } else if (unicode_control(decoded.value_)) {
      result += escaped_unicode(decoded.value_);
    } else {
      result.append(bounded.substr(offset, decoded.length_));
    }
    offset += decoded.length_;
  }
  if (bounded_size != value.size()) {
    result += std::format("...[{} bytes truncated]", value.size() - bounded_size);
  }
  return result;
}

auto run_tui_event_loop(tui_state state, const tui_loop_options& options) -> tui_loop_exit_reason {
  auto                             focus    = tui_focus::input;
  auto                             reason   = std::atomic{tui_loop_exit_reason::normal};
  auto                             finished = std::atomic{false};
  std::mutex                       event_mutex;
  std::deque<tui_controller_event> controller_events;
  std::mutex                       wake_mutex;
  std::function<void()>            wake_ui;
  intent_queue                     intents;
  auto                             publish_state = [&] {
    if (options.state_sink_) {
      options.state_sink_(state);
    }
  };
  const auto publish_controller_event = [&](tui_controller_event event) {
    {
      const std::scoped_lock lock(event_mutex);
      controller_events.push_back(std::move(event));
    }
    const std::scoped_lock lock(wake_mutex);
    if (wake_ui) {
      wake_ui();
    }
  };
  std::jthread intent_worker([&](std::stop_token stop) {
    while (!stop.stop_requested()) {
      auto intent = intents.pop(stop);
      if (!intent) {
        return;
      }
      try {
        options.intent_sink_(*intent);
      } catch (const std::exception& error) {
        publish_controller_event(tui_controller_error_event{.message_ = error.what()});
      } catch (...) {
        publish_controller_event(tui_controller_error_event{.message_ = "controller intent failed"});
      }
    }
  });

  {
    auto app = ftxui::App::FullscreenAlternateScreen();
    app.TrackMouse(false);
    app.HandlePipedInput(false);
    app.ForceHandleCtrlC(true);
    {
      const std::scoped_lock lock(wake_mutex);
      wake_ui = [&app] { app.PostEvent(ftxui::Event::Custom); };
    }

    auto renderer  = ftxui::Renderer([&] {
      const auto columns = std::max(app.dimx(), 1);
      const auto rows    = std::max(app.dimy(), 1);
      auto       resized = reduce_tui_input(
          state, focus, tui_input_event(tui_key::resize, {}, static_cast<std::size_t>(columns), static_cast<std::size_t>(rows)));
      state = std::move(resized.state_);
      return layout(state, static_cast<std::size_t>(columns), static_cast<std::size_t>(rows));
    });
    auto component = ftxui::CatchEvent(renderer, [&](const ftxui::Event& event) {
      if (event == ftxui::Event::Custom) {
        std::deque<tui_controller_event> pending;
        {
          const std::scoped_lock lock(event_mutex);
          pending.swap(controller_events);
        }
        for (const auto& controller_event : pending) {
          state = reduce_tui_state(state, controller_event);
        }
        publish_state();
        return true;
      }
      if (event == ftxui::Event::Escape || event == ftxui::Event::CtrlQ) {
        reason.store(tui_loop_exit_reason::normal);
        app.Exit();
        return true;
      }
      if (event == ftxui::Event::CtrlC) {
        reason.store(tui_loop_exit_reason::cancellation);
        app.Exit();
        return true;
      }
      const auto input = normalized_event(event);
      if (!input) {
        return false;
      }
      auto reduced = reduce_tui_input(state, focus, *input);
      state        = std::move(reduced.state_);
      if (reduced.intent_.kind_ == tui_intent_kind::local_detach) {
        reason.store(tui_loop_exit_reason::local_detach);
        app.Exit();
        publish_state();
        return true;
      }
      if (reduced.intent_.kind_ != tui_intent_kind::none && options.intent_sink_ && !intents.push(reduced.intent_)) {
        state = reduce_tui_state(state, tui_controller_error_event{.message_ = "controller intent queue is full"});
      }
      publish_state();
      return true;
    });

    const auto   interval = std::max(options.monitor_interval_, std::chrono::milliseconds(1));
    std::jthread monitor([&](std::stop_token stop) {
      while (!stop.stop_requested() && !finished.load()) {
        if (options.cancellation_.stop_requested()) {
          if (reason.load() != tui_loop_exit_reason::local_detach)
            reason.store(tui_loop_exit_reason::cancellation);
          app.Exit();
          return;
        }
        if (options.connection_alive_) {
          auto alive = false;
          try {
            alive = options.connection_alive_();
          } catch (...) {
            alive = false;
          }
          if (!alive) {
            if (reason.load() != tui_loop_exit_reason::local_detach)
              reason.store(tui_loop_exit_reason::connection_lost);
            app.Exit();
            return;
          }
        }
        if (options.controller_event_source_) {
          try {
            if (auto event = options.controller_event_source_()) {
              publish_controller_event(std::move(*event));
            }
          } catch (const std::exception& error) {
            publish_controller_event(tui_controller_error_event{.message_ = error.what()});
          } catch (...) {
            publish_controller_event(tui_controller_error_event{.message_ = "controller event source failed"});
          }
        }
        std::this_thread::sleep_for(interval);
      }
    });
    app.Loop(std::move(component));
    finished.store(true);
    monitor.request_stop();
    monitor.join();
    {
      const std::scoped_lock lock(wake_mutex);
      wake_ui = {};
    }
  }
  intents.close();
  intent_worker.request_stop();
  return reason.load();
}

} // namespace centurion::cli
