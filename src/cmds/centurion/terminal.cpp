/// @file
/// @brief Read-only terminal discovery and attachment over the local session feed.
module;

#include <unistd.h>

module centurion.cmd.centurion.application;

import std;
import centurion.engine.cli;
import centurion.engine.json;
import centurion.host.live_terminal_socket;

namespace centurion::cmd::centurion {
namespace {

namespace json   = engine::json;
namespace socket = host::live_terminal_socket;
using namespace std::chrono_literals;

auto display_text(std::string_view text) -> std::string {
  auto safe = std::string{};
  for (std::size_t index = 0; index < text.size(); ++index) {
    auto const ch = static_cast<unsigned char>(text[index]);
    if (ch == 0xc2 && index + 1 < text.size()) {
      auto const next = static_cast<unsigned char>(text[index + 1]);
      if (next >= 0x80 && next <= 0x9f) {
        ++index;
        continue;
      }
    }
    if ((ch >= 0x20 || ch == '\n') && ch != 0x7f) {
      safe += text[index];
    }
  }
  return safe;
}

auto field(json::value value, std::string_view key) -> std::string_view {
  return value.at_key(key).and_then([](json::value item) { return item.get<std::string_view>(); }).value_or("");
}

auto error(engine::cli::streams& io, std::string_view message) -> int {
  io.err_ << "terminal: " << message << '\n';
  return 1;
}

} // namespace

/// @cond implementation
auto terminal_list(engine::cli::arguments const& args, engine::cli::streams& io) -> int {
  auto const response = socket::call(args.value("socket").value(), "terminal.list", "{}");
  if (!response) {
    return error(io, response.error());
  }
  if (args.flag("json")) {
    io.out_ << *response << '\n';
    return 0;
  }
  auto const parsed = json::document::parse(*response);
  if (!parsed) {
    return error(io, "invalid terminal list");
  }
  auto const terminals = parsed->at_key("terminals").and_then([](json::value value) { return value.get_array(); });
  if (!terminals) {
    return error(io, "invalid terminal list");
  }
  if (terminals->size() == 0) {
    io.out_ << "No active terminals\n";
    return 0;
  }
  io.out_ << "SESSION  RUN  ACTIVITY  ATTEMPT\n";
  for (auto item : *terminals) {
    for (auto const key : {"session_id", "run_id", "activity_id", "attempt_id"}) {
      io.out_ << std::format("{:?}  ", field(item, key));
    }
    io.out_ << '\n';
  }
  return 0;
}

auto terminal_attach(engine::cli::arguments const& args, engine::cli::streams& io) -> int {
  if (args.flag("json")) {
    return error(io, "attach displays a terminal screen");
  }
  auto const path     = std::filesystem::path(args.value("socket").value());
  auto const id       = args.value("session").value();
  auto const repaint  = &io.out_ == &std::cout && ::isatty(STDOUT_FILENO) != 0;
  auto       opened   = false;
  auto       revision = std::uint64_t{};
  auto       previous = std::string{};
  for (;;) {
    auto params =
        json::writer{}.begin_object().key("session_id").value(id).key("after_revision").value(revision).end_object().finish();
    if (!params) {
      return error(io, "invalid session identifier");
    }
    auto const response = socket::call(path, "terminal.snapshot", *params);
    if (!response) {
      return error(io, response.error());
    }
    auto const parsed = json::document::parse(*response);
    if (!parsed) {
      return error(io, "invalid terminal snapshot");
    }
    auto const state  = field(parsed->root(), "state");
    auto       screen = std::string{};
    if (state == "unavailable") {
      if (opened) {
        if (repaint) {
          io.out_ << "\x1b[H\x1b[2J";
        }
        io.out_ << "Terminal ended or became unavailable\n";
        return 0;
      }
      return error(io, "session is unavailable");
    }
    if (state == "ready") {
      auto const value =
          parsed->at_pointer("/screen/text").and_then([](json::value item) { return item.get<std::string_view>(); });
      auto const next = parsed->at_key("revision").and_then([](json::value item) { return item.get<std::uint64_t>(); });
      if (!value || !next || *next == 0) {
        return error(io, "invalid terminal snapshot");
      }
      revision = *next;
      screen   = display_text(*value);
    } else if (state == "waiting" || state == "withheld") {
      revision = 0;
      screen   = state == "waiting" ? "Waiting for the first screen" : "Screen content is withheld";
    } else if (state != "unchanged") {
      return error(io, "invalid terminal snapshot");
    }
    if (state != "unchanged" && (!opened || previous != screen)) {
      if (repaint) {
        io.out_ << "\x1b[H\x1b[2J";
      }
      io.out_ << screen << '\n' << std::flush;
      previous = std::move(screen);
    }
    opened = true;
    std::this_thread::sleep_for(200ms);
  }
}

} // namespace centurion::cmd::centurion
/// @endcond
