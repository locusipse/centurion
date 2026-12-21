module centurion.capabilities.session_claude_observer;

import centurion.engine.json;
import std;

namespace centurion::capabilities::session_claude_observer {
namespace {

namespace json = centurion::engine::json;
using session_turn::kind;

constexpr auto max_record_bytes  = std::size_t{512};
constexpr auto max_session_bytes = std::size_t{64};

constexpr auto max_screen_bytes = std::size_t{32 * 1024};
constexpr auto prompt_marker    = std::string_view{"\u276f"};
constexpr auto rule_marker      = std::string_view{"\u2500"};
constexpr auto minimum_rule     = 6 * rule_marker.size();

// The common overlay strings come from Impulsor's driver. Claude's capture fixtures also cover its proceed
// confirmation and auto-mode selection dialog.
constexpr auto permission_markers = std::array<std::string_view, 15>{
    "Would you like to run the following command?",
    "Would you like to make the following edits?",
    "Would you like to grant these permissions?",
    "Would you like to send input to",
    "Yes, just this once",
    "Yes, and don't ask again for",
    "No, and tell Codex what to do differently",
    "Do you want to proceed?",
    "Do you want to allow",
    "Do you want to make this edit",
    "Teach auto mode about your environment?",
    "to navigate",
    "Enter to select",
    "Space to toggle",
    "Esc to cancel",
};

[[nodiscard]] auto trim_end(std::string_view line) noexcept -> std::string_view {
  auto const last = line.find_last_not_of(" \r");
  return last == std::string_view::npos ? std::string_view{} : line.substr(0, last + 1);
}

[[nodiscard]] auto trim_start(std::string_view line) noexcept -> std::string_view {
  auto const first = line.find_first_not_of(' ');
  return first == std::string_view::npos ? std::string_view{} : line.substr(first);
}

[[nodiscard]] auto is_rule(std::string_view line) noexcept -> bool {
  if (line.size() < minimum_rule) {
    return false;
  }
  while (line.starts_with(rule_marker)) {
    line.remove_prefix(rule_marker.size());
  }
  return line.empty();
}

[[nodiscard]] auto is_numbered_selection(std::string_view line) noexcept -> bool {
  line = trim_start(line);
  if (!line.starts_with(prompt_marker)) {
    return false;
  }
  line              = trim_start(line.substr(prompt_marker.size()));
  auto const suffix = line.find_first_not_of("0123456789");
  return suffix != 0 && suffix != std::string_view::npos && line.substr(suffix).starts_with(". ");
}

template <typename T> [[nodiscard]] auto field(json::value root, std::string_view key) -> std::expected<T, json::error> {
  return root.at_key(key).and_then([](json::value value) { return value.get<T>(); });
}

[[nodiscard]] auto valid_session(std::string_view id) -> bool {
  return !id.empty() && id.size() <= max_session_bytes && std::ranges::all_of(id, [](char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
  });
}

[[nodiscard]] auto valid_digest(std::string_view digest) -> bool {
  return digest.size() == 64 &&
         std::ranges::all_of(digest, [](char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'); });
}

} // namespace

/// @cond implementation
auto classify_screen(std::string_view screen) noexcept -> screen_state {
  if (screen.size() > max_screen_bytes || screen.contains('\0') || screen.contains('\x1b')) {
    return screen_state::unverified;
  }
  if (screen.contains("Yes, I trust this folder") ||
      (screen.contains("Trust this folder?") && screen.contains("Trust and continue"))) {
    return screen_state::trust;
  }
  if (std::ranges::any_of(permission_markers, [screen](std::string_view marker) { return screen.contains(marker); })) {
    return screen_state::permission;
  }

  // Impulsor's Claude reader recognizes a prompt under a full rule. For input, also require an empty prompt,
  // a matching lower rule, and no unfamiliar rows below the box.
  auto tail = std::array<std::string_view, 4>{};
  for (auto const row : std::views::split(screen, '\n')) {
    auto const line = trim_end(std::string_view{row.begin(), row.end()});
    if (is_numbered_selection(line)) {
      return screen_state::permission;
    }
    if (!line.empty()) {
      tail = {tail[1], tail[2], tail[3], line};
    }
  }

  auto const last_border = trim_start(tail.back()) == "? for shortcuts" ? std::size_t{2} : std::size_t{3};
  if (tail[last_border - 1] == prompt_marker && is_rule(tail[last_border]) && tail[last_border - 2] == tail[last_border]) {
    return screen_state::composer_ready;
  }
  return screen_state::unverified;
}

auto event::observation(std::string_view local_turn) const noexcept -> session_turn::observation {
  auto const turn = kind_ == kind::prompt_submitted || kind_ == kind::stop ? local_turn : std::string_view{};
  return {.kind_ = kind_, .session_ = session_, .turn_ = turn, .prompt_sha256_ = prompt_sha256_};
}

auto decode(std::string_view sanitized_json, std::string_view expected_session) -> std::optional<event> {
  if (sanitized_json.empty() || sanitized_json.size() > max_record_bytes || sanitized_json.contains('\0') ||
      !valid_session(expected_session)) {
    return std::nullopt;
  }
  auto const document = json::document::parse(sanitized_json);
  if (!document) {
    return std::nullopt;
  }
  auto const root   = document->root();
  auto const object = root.get_object();
  if (!object) {
    return std::nullopt;
  }

  // The only allowed colons separate keys from values. The JSON reader keeps the last occurrence of a key, so
  // compare the raw count with the parsed member count to reject repeated keys before reading the envelope.
  auto const fields = object->size();
  if (static_cast<std::size_t>(std::ranges::count(sanitized_json, ':')) != fields ||
      field<std::string_view>(root, "session_id") != expected_session) {
    return std::nullopt;
  }

  auto const name    = field<std::string_view>(root, "hook_event_name");
  auto       session = std::string{expected_session};
  if (fields == 2 && name == "PermissionRequest") {
    return event{kind::permission, std::move(session), {}};
  }
  if (fields != 3) {
    return std::nullopt;
  }
  if (name == "SessionStart" && field<std::string_view>(root, "source") == "startup") {
    return event{kind::session_start, std::move(session), {}};
  }
  if (name == "UserPromptSubmit") {
    auto const digest = field<std::string_view>(root, "prompt_sha256");
    if (digest && valid_digest(*digest)) {
      return event{kind::prompt_submitted, std::move(session), std::string{*digest}};
    }
  }
  if (name == "Stop" && field<bool>(root, "stop_hook_active") == false) {
    return event{kind::stop, std::move(session), {}};
  }
  return std::nullopt;
}

/// @endcond

} // namespace centurion::capabilities::session_claude_observer
