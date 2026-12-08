module centurion.host.session_stdout;

import std;
import centurion.engine.json;

namespace centurion::host::session_stdout {
namespace {

namespace json = centurion::engine::json;

constexpr std::size_t max_bytes  = 4 * 1024 * 1024;
constexpr std::size_t max_events = 65'536;

template <typename T> [[nodiscard]] auto field(json::value object, std::string_view key) -> std::expected<T, json::error> {
  return object.at_key(key).and_then([](json::value value) { return value.get<T>(); });
}

[[nodiscard]] auto has_text(json::value object, std::string_view key) -> bool {
  auto const value = field<std::string_view>(object, key);
  return value && !value->empty();
}

// The JSON reader keeps the last value for a repeated key. Compare the
// original and parsed top-level member counts before reading the envelope.
[[nodiscard]] auto envelope(std::string_view text) -> std::optional<json::document> {
  auto parsed = json::document::parse(text);
  if (!parsed) {
    return std::nullopt;
  }
  auto const root = parsed->root().get_object();
  if (!root) {
    return std::nullopt;
  }

  std::size_t members = 0;
  std::size_t depth   = 0;
  bool        quoted  = false;
  bool        escaped = false;
  for (auto const ch : text) {
    if (quoted) {
      if (escaped) {
        escaped = false;
      } else if (ch == '\\') {
        escaped = true;
      } else if (ch == '"') {
        quoted = false;
      }
      continue;
    }
    switch (ch) {
    case '"':
      quoted = true;
      break;
    case '{':
    case '[':
      ++depth;
      break;
    case '}':
    case ']':
      --depth;
      break;
    case ':':
      members += depth == 1;
      break;
    default:
      break;
    }
  }
  if (members != root->size()) {
    return std::nullopt;
  }
  return std::optional{std::move(*parsed)};
}

enum class codex_phase { awaiting_thread, awaiting_turn, active, completed, failed };

[[nodiscard]] auto usage_valid(json::value event) -> bool {
  auto const usage = event.at_key("usage");
  return usage && field<std::uint64_t>(*usage, "input_tokens") && field<std::uint64_t>(*usage, "cached_input_tokens") &&
         field<std::uint64_t>(*usage, "output_tokens");
}

[[nodiscard]] auto codex(std::string_view bytes, measurements& usage, std::string* thread) -> outcome {
  auto phase    = codex_phase::awaiting_thread;
  auto identity = std::string{};
  bool fatal    = false;

  for (std::size_t events = 0; !bytes.empty(); ++events) {
    if (events == max_events || phase == codex_phase::completed || phase == codex_phase::failed) {
      return outcome::invalid;
    }

    auto const newline = bytes.find('\n');
    auto const event   = envelope(bytes.substr(0, newline));
    bytes              = newline == std::string_view::npos ? std::string_view{} : bytes.substr(newline + 1);
    if (!event) {
      return outcome::invalid;
    }
    auto const root = event->root();
    auto const type = field<std::string_view>(root, "type");
    if (!type) {
      return outcome::invalid;
    }

    if (*type == "error" && has_text(root, "message")) {
      fatal = true;
    } else if (*type == "thread.started" && phase == codex_phase::awaiting_thread && !fatal && has_text(root, "thread_id")) {
      if (thread) {
        auto const value = *field<std::string_view>(root, "thread_id");
        if (value.size() == 36U && std::ranges::all_of(value, [](char ch) {
              return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || ch == '-';
            })) {
          identity = value;
        }
      }
      phase = codex_phase::awaiting_turn;
    } else if (*type == "turn.started" && phase == codex_phase::awaiting_turn && !fatal) {
      phase = codex_phase::active;
    } else if (*type == "turn.completed" && phase == codex_phase::active && !fatal && usage_valid(root)) {
      auto const values        = *root.at_key("usage");
      usage.input_tokens_      = *field<std::uint64_t>(values, "input_tokens");
      usage.output_tokens_     = *field<std::uint64_t>(values, "output_tokens");
      usage.cache_read_tokens_ = *field<std::uint64_t>(values, "cached_input_tokens");
      phase                    = codex_phase::completed;
    } else if (*type == "turn.failed" && phase == codex_phase::active) {
      auto const error = root.at_key("error");
      if (!error || !has_text(*error, "message")) {
        return outcome::invalid;
      }
      phase = codex_phase::failed;
    } else if (*type == "item.started" || *type == "item.updated" || *type == "item.completed") {
      auto const item = root.at_key("item");
      if (!item || !has_text(*item, "id") || !has_text(*item, "type")) {
        return outcome::invalid;
      }
      // Codex can emit nonfatal deprecation and configuration notices before the turn starts.
      auto const notice = *type == "item.completed" && field<std::string_view>(*item, "type") == "error";
      if (phase != codex_phase::active && !(notice && phase == codex_phase::awaiting_turn)) {
        return outcome::invalid;
      }
    } else {
      return outcome::invalid;
    }
  }

  if (phase == codex_phase::completed) {
    if (thread) {
      *thread = std::move(identity);
    }
    return outcome::completed;
  }
  return fatal || phase == codex_phase::failed ? outcome::failed : outcome::invalid;
}

[[nodiscard]] auto claude(std::string_view bytes, measurements& usage) -> outcome {
  auto const result = envelope(bytes);
  if (!result) {
    return outcome::invalid;
  }
  auto const root     = result->root();
  auto const subtype  = field<std::string_view>(root, "subtype");
  auto const is_error = field<bool>(root, "is_error");
  auto const denials  = root.at_key("permission_denials").and_then([](json::value value) { return value.get_array(); });
  if (field<std::string_view>(root, "type") != "result" || !has_text(root, "session_id") || !subtype || !is_error || !denials) {
    return outcome::invalid;
  }

  // Claude reports some failures as a success subtype with is_error set.
  if (*subtype == "success") {
    if (!field<std::string_view>(root, "result")) {
      return outcome::invalid;
    }
    if (denials->size() != 0) {
      return outcome::blocked;
    }
    if (*is_error) {
      return outcome::failed;
    }
    if (auto const values = root.at_key("usage")) {
      auto tokens = [&](std::string_view key) -> std::optional<std::uint64_t> {
        auto const number = field<std::uint64_t>(*values, key);
        return number ? std::optional{*number} : std::nullopt;
      };
      usage.input_tokens_       = tokens("input_tokens");
      usage.output_tokens_      = tokens("output_tokens");
      usage.cache_read_tokens_  = tokens("cache_read_input_tokens");
      usage.cache_write_tokens_ = tokens("cache_creation_input_tokens");
    }
    if (auto const cost = field<double>(root, "total_cost_usd"); cost && std::isfinite(*cost) && *cost >= 0) {
      usage.cost_usd_ = *cost;
    }
    return outcome::completed;
  }
  if (*subtype == "error_during_execution" || *subtype == "error_max_turns" || *subtype == "error_max_budget_usd" ||
      *subtype == "error_max_structured_output_retries") {
    return outcome::failed;
  }
  return outcome::invalid;
}

} // namespace

/// @cond implementation
auto strict_object(std::string_view text) -> std::optional<json::document> {
  return envelope(text);
}

auto classify(std::string_view vendor, std::string_view bytes, measurements* usage, std::string* codex_thread) -> outcome {
  if (usage) {
    *usage = {};
  }
  if (codex_thread) {
    codex_thread->clear();
  }
  if (bytes.empty() || bytes.size() > max_bytes) {
    return outcome::invalid;
  }
  measurements values;
  auto const   result = vendor == "codex"    ? codex(bytes, values, codex_thread)
                        : vendor == "claude" ? claude(bytes, values)
                                             : outcome::invalid;
  if (usage && result == outcome::completed) {
    *usage = values;
  }
  return result;
}
/// @endcond

} // namespace centurion::host::session_stdout
