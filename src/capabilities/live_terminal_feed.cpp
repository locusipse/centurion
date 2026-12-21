/// @file
/// @brief Maps the native live registry to the shared feed's JSON reads.
module centurion.capabilities.live_terminal_feed;

import std;
import centurion.engine.json;
import centurion.capabilities.live_terminal;

namespace centurion::capabilities::live_terminal_feed {
namespace {

namespace json                          = engine::json;
using reply                             = std::expected<std::string, failure>;
constexpr std::size_t max_request_bytes = 1024;

auto identity(json::value value) -> std::optional<std::string_view> {
  auto text = value.get<std::string_view>();
  return text && !text->empty() && text->size() <= 128 ? std::optional{*text} : std::nullopt;
}

auto list(live_terminal::registry const& registry, std::string_view principal, json::object const& args) -> reply {
  auto filter = live_terminal::filter{};
  for (auto const& member : args) {
    auto text = identity(member.value_);
    if (!text) {
      return std::unexpected(failure::invalid_input);
    }
    if (member.key_ == "run_id") {
      filter.run_ = *text;
    } else if (member.key_ == "attempt_id") {
      filter.attempt_ = *text;
    } else {
      return std::unexpected(failure::invalid_input);
    }
  }
  auto writer = json::writer{};
  writer.begin_object().key("terminals").begin_array();
  for (auto const& item : registry.list(principal, filter)) {
    writer.begin_object()
        .key("session_id")
        .value(item.session_)
        .key("run_id")
        .value(item.owner_.run_)
        .key("activity_id")
        .value(item.owner_.activity_)
        .key("attempt_id")
        .value(item.owner_.attempt_)
        .end_object();
  }
  return writer.end_array().end_object().finish().transform_error([](auto const&) { return failure::encoding; });
}

auto name(live_terminal::availability state) -> std::string_view {
  using enum live_terminal::availability;
  switch (state) {
  case unavailable:
    return "unavailable";
  case withheld:
    return "withheld";
  case waiting:
    return "waiting";
  case unchanged:
    return "unchanged";
  case ready:
    return "ready";
  }
  std::unreachable();
}

auto snapshot(live_terminal::registry const& registry, std::string_view principal, json::object const& args) -> reply {
  auto id    = std::optional<std::string_view>{};
  auto after = std::uint64_t{};
  for (auto const& member : args) {
    if (member.key_ == "session_id") {
      id = identity(member.value_);
    } else if (member.key_ == "after_revision") {
      auto revision = member.value_.get<std::uint64_t>();
      if (!revision) {
        return std::unexpected(failure::invalid_input);
      }
      after = *revision;
    } else {
      return std::unexpected(failure::invalid_input);
    }
  }
  if (!id) {
    return std::unexpected(failure::invalid_input);
  }
  auto const read   = registry.read(principal, *id, after);
  auto       writer = json::writer{};
  writer.begin_object().key("state").value(name(read.state_));
  if (read.revision_) {
    writer.key("revision").value(read.revision_);
  }
  if (read.screen_) {
    writer.key("screen")
        .begin_object()
        .key("columns")
        .value(static_cast<std::uint64_t>(read.screen_->columns_))
        .key("rows")
        .value(static_cast<std::uint64_t>(read.screen_->rows_))
        .key("text")
        .value(read.screen_->text_)
        .end_object();
  }
  return writer.end_object().finish().transform_error([](auto const&) { return failure::encoding; });
}

} // namespace

/// @cond implementation
auto call(live_terminal::registry const& registry, std::string_view principal, std::string_view method,
          std::string_view arguments) -> std::expected<std::string, failure> {
  if (method != "terminal.list" && method != "terminal.snapshot") {
    return std::unexpected(failure::unknown_method);
  }
  if (arguments.size() > max_request_bytes) {
    return std::unexpected(failure::invalid_input);
  }
  auto const parsed = json::document::parse(arguments);
  if (!parsed) {
    return std::unexpected(failure::invalid_input);
  }
  auto const args = parsed->root().get_object();
  if (!args) {
    return std::unexpected(failure::invalid_input);
  }
  return method == "terminal.list" ? list(registry, principal, *args) : snapshot(registry, principal, *args);
}
/// @endcond

} // namespace centurion::capabilities::live_terminal_feed
