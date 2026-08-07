/**
 * @file
 * @brief Implements TUI frame rendering and the terminal event-loop adapter.
 *
 * The view projects immutable TUI state into ANSI output, translates terminal callbacks into intents, and leaves all
 * durable console mutations to the runtime and controller.
 * @see centurion.cli.tui_view
 * @see centurion.cli.tui_state
 */
module;

#include <ftxui/component/app.hpp>
#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>

module centurion.cli.tui_view;

import centurion.cli.console_controller;
import centurion.cli.tui_controls;
import centurion.cli.tui_theme;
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
    return tui_input_event(tui_key::complete_previous);
  }
  if (event == ftxui::Event::ArrowRightCtrl) {
    return tui_input_event(tui_key::next_tab);
  }
  if (event == ftxui::Event::ArrowLeftCtrl) {
    return tui_input_event(tui_key::previous_tab);
  }
  if (event == ftxui::Event::F1) {
    return tui_input_event(tui_key::chat_tab);
  }
  if (event == ftxui::Event::F2) {
    return tui_input_event(tui_key::runs_tab);
  }
  if (event == ftxui::Event::Return) {
    return tui_input_event(tui_key::enter);
  }
  if (event == ftxui::Event::CtrlP) {
    return tui_input_event(tui_key::model_picker);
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

auto status_for(const tui_state& state, std::string_view run_id) -> const console_run_status_view* {
  const auto found = std::ranges::find(state.daemon_.run_statuses_, run_id, &console_run_status_view::run_id_);
  return found == state.daemon_.run_statuses_.end() ? nullptr : &*found;
}

auto color(tui_rgb value) -> ftxui::Color {
  return ftxui::Color::RGB(value.red_, value.green_, value.blue_);
}

auto modern_tab(std::string_view label, bool active, const tui_theme& theme) -> Element {
  auto chip = ftxui::text(std::format(" {} ", label));
  if (active) {
    return chip | ftxui::bold | ftxui::color(color(theme.secondary_)) | ftxui::bgcolor(color(theme.elevated_));
  }
  return chip | ftxui::color(color(theme.muted_));
}

auto modern_header(const tui_state& state) -> Element {
  const auto  connected = state.daemon_.console_.connection_ == console_connection_state::connected;
  const auto& theme     = resolve_tui_theme(state.presentation_.theme_id_);
  return ftxui::hbox(
             {ftxui::text(" CENTURION ") | ftxui::bold | ftxui::color(color(theme.primary_)), ftxui::text("  "),
              modern_tab("Chat", state.presentation_.active_tab_ == tui_tab::chat, theme), ftxui::text(" "),
              modern_tab("Runs", state.presentation_.active_tab_ == tui_tab::runs, theme), ftxui::filler(),
              ftxui::text(std::format("{} {} ", connected ? "●" : "○", connection_name(state.daemon_.console_.connection_))) |
                  ftxui::color(color(connected ? theme.success_ : theme.error_))}) |
         ftxui::bgcolor(color(theme.header_));
}

auto modern_transcript_entry(const tui_state& state, const console_entry_view& entry) -> Element {
  const auto  content      = render_tui_entry_text(entry, state.daemon_.console_.commands_);
  const auto& theme        = resolve_tui_theme(state.presentation_.theme_id_);
  const auto  is_user      = entry.kind_ == "CONSOLE_ENTRY_KIND_USER_INPUT";
  const auto  is_assistant = entry.kind_ == "CONSOLE_ENTRY_KIND_ASSISTANT_OUTPUT";
  if (is_user) {
    return ftxui::vbox({ftxui::text(std::format(" › you  #{}", entry.sequence_)) | ftxui::color(color(theme.muted_)),
                        ftxui::paragraph(std::format("   {}", content)) | ftxui::color(color(theme.text_))}) |
           ftxui::bgcolor(color(theme.surface_));
  }
  if (is_assistant) {
    return ftxui::vbox(
        {ftxui::text(std::format(" ◆ centurion  #{}", entry.sequence_)) | ftxui::bold | ftxui::color(color(theme.primary_)),
         ftxui::paragraph(content) | ftxui::color(color(theme.text_))});
  }
  const auto label = entry.kind_ == "CONSOLE_ENTRY_KIND_DAEMON_NOTICE" ? "notice" : "command";
  return ftxui::vbox({ftxui::text(std::format(" · {}  #{}", label, entry.sequence_)) | ftxui::color(color(theme.muted_)),
                      ftxui::paragraph(content) | ftxui::color(color(theme.text_))});
}

auto modern_transcript(const tui_state& state, std::size_t maximum_entries) -> Element {
  Elements    rows;
  const auto& theme      = resolve_tui_theme(state.presentation_.theme_id_);
  const auto& transcript = state.daemon_.console_.transcript_;
  if (transcript.empty()) {
    return ftxui::vbox({ftxui::filler(), ftxui::text("Start a conversation with Centurion") | ftxui::bold | ftxui::center,
                        ftxui::text("Messages and commands are executed by the daemon.") | ftxui::color(color(theme.muted_)) |
                            ftxui::center,
                        ftxui::filler()}) |
           ftxui::flex;
  }
  const auto scroll = std::min(state.presentation_.transcript_scroll_, transcript.size());
  const auto end    = transcript.size() - scroll;
  const auto begin  = end > maximum_entries ? end - maximum_entries : 0;
  if (begin != 0) {
    rows.push_back(ftxui::text(std::format("  ↑ {} earlier entries", begin)) | ftxui::color(color(theme.muted_)));
  }
  for (const auto& entry : std::span(transcript).subspan(begin, end - begin)) {
    rows.push_back(modern_transcript_entry(state, entry));
    rows.push_back(ftxui::text(""));
  }
  if (end != transcript.size()) {
    rows.push_back(ftxui::text(std::format("  ↓ {} newer entries", transcript.size() - end)) | ftxui::color(color(theme.muted_)));
  }
  return ftxui::vbox(std::move(rows)) | ftxui::flex;
}

auto pending_count(const tui_state& state) -> std::size_t {
  std::size_t result{};
  for (const auto& entry : state.daemon_.console_.transcript_) {
    result += entry.pending_interaction_count_.value_or(entry.pending_interaction_ids_.size());
  }
  return result;
}

auto modern_chat_context(const tui_state& state) -> Element {
  const auto& console = state.daemon_.console_;
  const auto& theme   = resolve_tui_theme(state.presentation_.theme_id_);
  const auto  session =
      console.title_ ? display_text(*console.title_) : (console.session_id_ ? display_text(*console.session_id_) : "new session");
  const auto workspace =
      console.selected_workspace_
          ? std::format("workspace {} r{} {}", display_text(console.selected_workspace_->id_),
                        console.selected_workspace_->revision_, display_text(console.selected_workspace_->status_))
          : "workspace none (explicit selection required)";
  return ftxui::hbox({ftxui::text(std::format(" {}  ·  {}", session, workspace)) | ftxui::color(color(theme.muted_)),
                      ftxui::filler(),
                      ftxui::text(std::format("cursor {}  ·  {} runs  ·  {} pending ", console.cursor_,
                                              console.linked_runs_.size(), pending_count(state))) |
                          ftxui::color(color(theme.muted_))});
}

auto modern_turn_status(const tui_state& state) -> Element {
  const auto& console = state.daemon_.console_;
  const auto& theme   = resolve_tui_theme(state.presentation_.theme_id_);
  if (console.last_error_ || state.presentation_.transient_error_) {
    const auto& error = console.last_error_ ? *console.last_error_ : *state.presentation_.transient_error_;
    return ftxui::text(std::format(" ! {}", display_text(error))) | ftxui::color(color(theme.error_));
  }
  if (console.active_turn_status_) {
    return ftxui::text(std::format(" ✦ {}", display_text(*console.active_turn_status_))) | ftxui::color(color(theme.primary_));
  }
  return ftxui::text(" ready") | ftxui::color(color(theme.muted_));
}

auto modern_input(const tui_state& state) -> Element {
  Elements    rows;
  const auto& theme = resolve_tui_theme(state.presentation_.theme_id_);
  for (std::size_t index = 0; index < state.presentation_.completions_.size(); ++index) {
    const auto selected = index == state.presentation_.completion_index_;
    rows.push_back(
        ftxui::text(std::format(" {} {}", selected ? "›" : " ", display_text(state.presentation_.completions_[index]))) |
        ftxui::color(color(selected ? theme.secondary_ : theme.muted_)));
  }
  const auto empty  = state.presentation_.input_.empty();
  const auto prompt = empty ? "Type a message or /command…" : display_text(state.presentation_.input_);
  rows.push_back(ftxui::hbox({ftxui::text(" › ") | ftxui::bold | ftxui::color(color(theme.primary_)),
                              ftxui::paragraph(prompt) | ftxui::color(color(empty ? theme.subtle_ : theme.text_)),
                              ftxui::filler(), ftxui::text(" Enter send ") | ftxui::color(color(theme.muted_))}) |
                 ftxui::borderRounded | ftxui::color(color(theme.border_)));
  return ftxui::vbox(std::move(rows));
}

auto modern_footer(std::string_view shortcuts, const tui_theme& theme) -> Element {
  return ftxui::text(std::format(" {}", shortcuts)) | ftxui::color(color(theme.muted_));
}

auto modern_run_status(const console_run_status_view* status, const tui_theme& theme) -> Element {
  if (status == nullptr) {
    return ftxui::text("● DISCOVERING") | ftxui::color(color(theme.muted_));
  }
  const auto tone = status->terminal_ ? theme.muted_ : status->actionable_ ? theme.warning_ : theme.success_;
  return ftxui::text(std::format("● {}", display_text(status->status_))) | ftxui::color(color(tone));
}

auto modern_activity_context(const tui_state& state) -> Element {
  Elements    rows;
  const auto& theme = resolve_tui_theme(state.presentation_.theme_id_);
  if (!state.daemon_.console_.sessions_.empty()) {
    Elements    sessions{ftxui::text(" sessions  ") | ftxui::color(color(theme.muted_))};
    const auto  selected = std::min(state.presentation_.selected_session_index_, state.daemon_.console_.sessions_.size() - 1);
    const auto& session  = state.daemon_.console_.sessions_[selected];
    const auto  label    = session.title_ ? std::format("{} ({})", display_text(session.id_), display_text(*session.title_))
                                          : display_text(session.id_);
    sessions.push_back(ftxui::text(std::format("› {}  ·  {} total", label, state.daemon_.console_.sessions_.size())) |
                       ftxui::color(color(theme.secondary_)));
    rows.push_back(ftxui::hbox(std::move(sessions)));
  }
  for (const auto& run : state.daemon_.console_.linked_runs_) {
    rows.push_back(ftxui::hbox({ftxui::text(" run       ") | ftxui::color(color(theme.muted_)),
                                modern_run_status(status_for(state, run.run_id_), theme), ftxui::text("  "),
                                ftxui::text(display_text(run.run_id_)) | ftxui::color(color(theme.text_))}));
  }
  Elements interactions;
  for (const auto& entry : state.daemon_.console_.transcript_) {
    for (const auto& identifier : entry.pending_interaction_ids_) {
      interactions.push_back(ftxui::text(std::format("{}{}", interactions.empty() ? "" : "  ·  ", display_text(identifier))) |
                             ftxui::color(color(theme.warning_)));
    }
  }
  if (!interactions.empty()) {
    interactions.insert(interactions.begin(), ftxui::text(" pending   ") | ftxui::color(color(theme.muted_)));
    rows.push_back(ftxui::hbox(std::move(interactions)));
  }
  return rows.empty() ? ftxui::text("") : ftxui::vbox(std::move(rows));
}

auto modern_runs_section(const tui_state& state, bool terminal) -> Element {
  Elements    rows;
  const auto& theme = resolve_tui_theme(state.presentation_.theme_id_);
  for (const auto& run : state.daemon_.console_.linked_runs_) {
    const auto* status = status_for(state, run.run_id_);
    if ((status != nullptr && status->terminal_) != terminal || (status == nullptr && terminal)) {
      continue;
    }
    const auto selected   = state.presentation_.selected_run_id_ == run.run_id_;
    auto       identifier = ftxui::text(display_text(run.run_id_));
    if (selected) {
      identifier = identifier | ftxui::bold;
    }
    auto row = ftxui::hbox(
        {ftxui::text(selected ? " › " : "   ") | ftxui::color(color(theme.secondary_)), modern_run_status(status, theme),
         ftxui::text("  "), std::move(identifier), ftxui::filler(),
         ftxui::text(display_text(run.relationship_)) | ftxui::color(color(theme.muted_)),
         ftxui::text(status == nullptr ? " " : std::format("  seq {} ", status->sequence_)) | ftxui::color(color(theme.muted_))});
    if (selected) {
      row = row | ftxui::bgcolor(color(theme.surface_));
    }
    rows.push_back(std::move(row));
  }
  if (rows.empty()) {
    rows.push_back(ftxui::text(terminal ? "  No historical runs in this session" : "  No active runs in this session") |
                   ftxui::color(color(theme.muted_)));
  }
  return ftxui::vbox(std::move(rows));
}

auto modern_runs(const tui_state& state) -> Element {
  const auto& theme = resolve_tui_theme(state.presentation_.theme_id_);
  const auto  active =
      static_cast<std::size_t>(std::ranges::count_if(state.daemon_.console_.linked_runs_, [&state](const auto& run) {
        const auto* status = status_for(state, run.run_id_);
        return status == nullptr || !status->terminal_;
      }));
  const auto history = state.daemon_.console_.linked_runs_.size() - active;
  return ftxui::vbox(
      {ftxui::hbox(
           {ftxui::text(" Workflow runs") | ftxui::bold, ftxui::filler(),
            ftxui::text(std::format("{} active  ·  {} historical ", active, history)) | ftxui::color(color(theme.muted_))}),
       ftxui::separator(), ftxui::text(" Running") | ftxui::bold | ftxui::color(color(theme.success_)),
       modern_runs_section(state, false), ftxui::text(""),
       ftxui::text(" History") | ftxui::bold | ftxui::color(color(theme.secondary_)),
       modern_runs_section(state, true) | ftxui::flex, ftxui::separator(),
       modern_footer("Ctrl-P models  ·  ↑/↓ select  ·  Enter inspect  ·  Ctrl-T themes  ·  Ctrl-[ / Ctrl-] tabs", theme)});
}

auto modern_chat(const tui_state& state, std::size_t rows) -> Element {
  const auto& theme              = resolve_tui_theme(state.presentation_.theme_id_);
  const auto  transcript_entries = std::max<std::size_t>(1, rows > 10 ? (rows - 10) / 3 : 1);
  return ftxui::vbox(
      {modern_chat_context(state), ftxui::separator(), modern_transcript(state, transcript_entries) | ftxui::flex,
       modern_activity_context(state), modern_turn_status(state), modern_input(state),
       modern_footer(
           "Tab complete  ·  Ctrl-P models  ·  Ctrl-T themes  ·  Ctrl-[ / Ctrl-] tabs  ·  Shift-Tab previous  ·  Ctrl-Q quit",
           theme)});
}

auto model_picker_choice_label(const tui_model_picker_choice& choice) -> std::string {
  return choice.provider_ ? std::format("{}/{}", display_text(*choice.provider_), display_text(*choice.model_)) : "Auto";
}

auto model_picker_status_text(tui_model_picker_status status) -> std::string_view {
  switch (status) {
  case tui_model_picker_status::idle:
    return "idle";
  case tui_model_picker_status::loading:
    return "loading";
  case tui_model_picker_status::refreshing:
    return "refreshing";
  case tui_model_picker_status::selecting:
    return "applying";
  case tui_model_picker_status::ready:
    return "ready";
  case tui_model_picker_status::error:
    return "error";
  }
  std::unreachable();
}

auto model_picker(const tui_state& state, std::size_t columns, std::size_t terminal_rows) -> Element {
  const auto& theme          = resolve_tui_theme(state.presentation_.theme_id_);
  const auto& view           = state.presentation_;
  const auto& picker         = state.daemon_.model_picker_;
  const auto  choices        = tui_model_picker_choices(state);
  const auto  compact        = columns < 80U || terminal_rows < 18U;
  const auto  selected_index = choices.empty() ? 0U : std::min(view.model_picker_index_, choices.size() - 1U);
  const auto  visible_count  = compact ? std::clamp<std::size_t>(terminal_rows > 8U ? terminal_rows - 8U : 1U, 1U, 4U)
                                       : std::clamp<std::size_t>(terminal_rows > 11U ? terminal_rows - 11U : 3U, 3U, 12U);
  const auto  begin          = choices.size() <= visible_count
                                   ? 0U
                                   : std::min(selected_index > visible_count / 2U ? selected_index - visible_count / 2U : 0U,
                                              choices.size() - visible_count);
  const auto  end            = std::min(choices.size(), begin + visible_count);

  Elements list_rows;
  if (choices.empty()) {
    list_rows.push_back(ftxui::text(" No matching models") | ftxui::color(color(theme.warning_)));
  }
  for (std::size_t index = begin; index < end; ++index) {
    const auto& choice      = choices[index];
    const auto  highlighted = index == selected_index;
    const auto  marker      = choice.selected_ ? "●" : choice.selection_eligible_ ? " " : "×";
    auto        row = ftxui::hbox({ftxui::text(highlighted ? " › " : "   ") | ftxui::color(color(theme.secondary_)),
                                   ftxui::text(std::format("{} {}", marker, model_picker_choice_label(choice))) |
                                       ftxui::color(color(choice.selection_eligible_ ? theme.text_ : theme.muted_)),
                                   ftxui::filler(),
                                   ftxui::text(std::format(" {} ", display_text(choice.state_))) |
                                       ftxui::color(color(choice.selection_eligible_ ? theme.success_ : theme.warning_))});
    if (highlighted) {
      row = row | ftxui::bold | ftxui::bgcolor(color(theme.elevated_));
    }
    list_rows.push_back(std::move(row));
  }

  const auto provider     = view.model_picker_provider_filter_.empty() ? "all" : display_text(view.model_picker_provider_filter_);
  const auto state_filter = view.model_picker_state_filter_.empty() ? "all" : display_text(view.model_picker_state_filter_);
  auto       search       = ftxui::hbox(
      {ftxui::text(" Search: ") | ftxui::color(color(theme.muted_)),
       ftxui::text(view.model_picker_search_.empty() ? "type to filter…" : display_text(view.model_picker_search_)) |
           ftxui::color(color(view.model_picker_search_.empty() ? theme.subtle_ : theme.text_)),
       ftxui::filler(),
       ftxui::text(std::format("provider={}  state={} ", provider, state_filter)) | ftxui::color(color(theme.muted_))});
  auto list = ftxui::vbox(std::move(list_rows)) | ftxui::borderRounded | ftxui::color(color(theme.border_)) | ftxui::flex;

  Element content = std::move(list);
  if (!choices.empty() && (!compact || view.model_picker_detail_open_)) {
    const auto& choice = choices[selected_index];
    auto        details =
        ftxui::vbox(
            {ftxui::text(" Details") | ftxui::bold | ftxui::color(color(theme.primary_)), ftxui::separator(),
             ftxui::paragraph(model_picker_choice_label(choice)),
             ftxui::text(std::format(" state: {}", display_text(choice.state_))) | ftxui::color(color(theme.muted_)),
             ftxui::paragraph(std::format(" reason: {}", display_text(choice.reason_))) | ftxui::color(color(theme.text_)),
             ftxui::text(choice.selection_eligible_ ? " selectable" : " disabled — explanation only") |
                 ftxui::color(color(choice.selection_eligible_ ? theme.success_ : theme.warning_))}) |
        ftxui::borderRounded | ftxui::color(color(theme.border_));
    content = compact ? std::move(details) : ftxui::hbox({std::move(content) | ftxui::flex, std::move(details) | ftxui::flex});
  }

  Elements footer;
  if (compact) {
    footer = {ftxui::text(" ↑/↓ choose  Enter apply  → details  Esc cancel") | ftxui::color(color(theme.muted_)),
              ftxui::text(" Ctrl-V provider  Ctrl-N state  Ctrl-D refresh") | ftxui::color(color(theme.muted_))};
  } else {
    footer = {ftxui::text(" ↑/↓ choose  ·  Enter apply  ·  → details  ·  Esc cancel") | ftxui::color(color(theme.muted_)),
              ftxui::text(" Ctrl-V provider  ·  Ctrl-N state  ·  Ctrl-D refresh") | ftxui::color(color(theme.muted_))};
  }
  const auto revision = picker.selection_ ? std::format("selection r{}", picker.selection_->revision_) : "selection unavailable";
  Elements   overlay{ftxui::hbox({ftxui::text(" Models ") | ftxui::bold | ftxui::color(color(theme.primary_)), ftxui::filler(),
                                  ftxui::text(std::format("{} · {} ", revision, model_picker_status_text(picker.status_))) |
                                      ftxui::color(color(theme.muted_))}),
                     std::move(search), std::move(content)};
  if (picker.error_) {
    overlay.push_back(ftxui::text(std::format(" ! {}", display_text(*picker.error_))) | ftxui::color(color(theme.error_)));
  }
  overlay.insert(overlay.end(), std::make_move_iterator(footer.begin()), std::make_move_iterator(footer.end()));
  const auto width = std::max<std::size_t>(1U, std::min<std::size_t>(92U, columns > 2U ? columns - 2U : columns));
  return ftxui::vbox(std::move(overlay)) | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, static_cast<int>(width)) |
         ftxui::borderRounded | ftxui::color(color(theme.border_)) | ftxui::bgcolor(color(theme.surface_));
}

auto theme_picker(const tui_state& state) -> Element {
  const auto&      theme   = resolve_tui_theme(state.presentation_.theme_id_);
  const auto       catalog = tui_theme_catalog();
  Elements         rows;
  std::string_view previous_family;
  for (std::size_t index = 0; index < catalog.size(); ++index) {
    const auto& candidate = catalog[index];
    if (candidate.family_ != previous_family) {
      if (!rows.empty()) {
        rows.push_back(ftxui::separator());
      }
      rows.push_back(ftxui::text(std::format(" {}", candidate.family_)) | ftxui::bold | ftxui::color(color(theme.primary_)));
      previous_family = candidate.family_;
    }
    const auto selected = index == state.presentation_.theme_picker_index_;
    auto       row = ftxui::hbox({ftxui::text(selected ? " › " : "   ") | ftxui::color(color(theme.secondary_)),
                                  ftxui::text(std::string(candidate.name_)) | ftxui::color(color(theme.text_)), ftxui::filler(),
                                  ftxui::text(candidate.light_ ? " light " : " dark ") | ftxui::color(color(theme.muted_))});
    if (selected) {
      row = row | ftxui::bold | ftxui::bgcolor(color(theme.elevated_));
    }
    rows.push_back(std::move(row));
  }
  rows.push_back(ftxui::separator());
  rows.push_back(ftxui::text(" ↑/↓ or j/k preview  ·  Enter apply  ·  Esc cancel ") | ftxui::color(color(theme.muted_)));
  return ftxui::vbox(std::move(rows)) | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, 44) | ftxui::borderRounded |
         ftxui::color(color(theme.border_)) | ftxui::bgcolor(color(theme.surface_));
}

auto modern_layout(const tui_state& state, std::size_t columns, std::size_t rows) -> Element {
  const auto& theme  = resolve_tui_theme(state.presentation_.theme_id_);
  auto        body   = state.presentation_.active_tab_ == tui_tab::chat ? modern_chat(state, rows) : modern_runs(state);
  auto        layout = ftxui::vbox({modern_header(state), std::move(body) | ftxui::flex}) | ftxui::color(color(theme.text_)) |
                       ftxui::bgcolor(color(theme.background_));
  if (state.presentation_.theme_picker_open_) {
    layout = ftxui::dbox({std::move(layout), theme_picker(state) | ftxui::clear_under | ftxui::center});
  }
  if (state.presentation_.model_picker_open_) {
    layout = ftxui::dbox({std::move(layout), model_picker(state, columns, rows) | ftxui::clear_under | ftxui::center});
  }
  return layout;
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
  ftxui::Render(screen, modern_layout(state, columns, rows));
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
      return modern_layout(state, static_cast<std::size_t>(columns), static_cast<std::size_t>(rows));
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
        const auto& picker = state.daemon_.model_picker_;
        if (state.presentation_.model_picker_open_ && picker.catalog_reload_required_ && picker.active_operation_id_ == 0U) {
          auto reload = request_tui_model_catalog(state, picker.latest_operation_id_ + 1U, false);
          state       = std::move(reload.state_);
          if (reload.intent_.kind_ != tui_intent_kind::none && options.intent_sink_ && !intents.push(reload.intent_)) {
            state = reduce_tui_state(state, tui_model_operation_error_event{.operation_id_ = reload.intent_.operation_id_,
                                                                            .message_      = "controller intent queue is full"});
          }
        }
        publish_state();
        return true;
      }
      if (event == ftxui::Event::CtrlQ) {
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
