/// @file
/// @brief Read-only terminal discovery and attachment over the local session feed.
module;

#include <unistd.h>

module centurion.cmd.centurion.application;

import std;
import centurion.engine.commands;
import centurion.engine.json;
import centurion.capabilities.live_terminal_discovery;
import centurion.capabilities.live_terminal_socket;

namespace centurion::cmd::centurion {
namespace {

namespace json      = engine::json;
namespace socket    = capabilities::live_terminal_socket;
namespace discovery = capabilities::live_terminal_discovery;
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

auto error(engine::commands::context& io, std::string_view message) -> engine::commands::exit_code {
  io.err_ << "terminal: " << message << '\n';
  return engine::commands::exit_code::failure;
}

auto default_target() -> std::string {
  auto const* directory = std::getenv("CENTURION_TERMINALS_DIR");
  return directory ? directory : "";
}

} // namespace

/// @cond implementation
auto terminal_list(engine::commands::context& io, terminal_list_arguments const& args) -> engine::commands::exit_code {
  using engine::commands::exit_code;
  auto const target = std::string{args.target_.value_or(default_target())};
  if (target.empty()) {
    return error(io, "supply a socket or set CENTURION_TERMINALS_DIR");
  }
  auto const terminals = discovery::list(target);
  if (!terminals) {
    return error(io, terminals.error());
  }
  if (io.json_) {
    auto writer = json::writer{};
    writer.begin_object().key("terminals").begin_array();
    for (auto const& item : *terminals) {
      auto const& row = item.terminal_;
      writer.begin_object()
          .key("session_id")
          .value(row.session_)
          .key("run_id")
          .value(row.owner_.run_)
          .key("activity_id")
          .value(row.owner_.activity_)
          .key("attempt_id")
          .value(row.owner_.attempt_)
          .end_object();
    }
    auto encoded = writer.end_array().end_object().finish();
    if (!encoded) {
      return error(io, "could not encode the terminal list");
    }
    io.out_ << *encoded << '\n';
    return exit_code::ok;
  }
  if (terminals->empty()) {
    io.out_ << "No active terminals\n";
    return exit_code::ok;
  }
  io.out_ << "SESSION  RUN  ACTIVITY  ATTEMPT\n";
  for (auto const& item : *terminals) {
    auto const& row = item.terminal_;
    io.out_ << std::format("{:?}  {:?}  {:?}  {:?}\n", row.session_, row.owner_.run_, row.owner_.activity_, row.owner_.attempt_);
  }
  return exit_code::ok;
}

auto terminal_attach(engine::commands::context& io, terminal_attach_arguments const& args) -> engine::commands::exit_code {
  using engine::commands::exit_code;
  if (io.json_) {
    return error(io, "attach displays a terminal screen");
  }
  auto const first  = args.target_;
  auto const second = args.session_;
  auto const target = second ? std::string{first} : default_target();
  auto const id     = second.value_or(first);
  if (target.empty()) {
    return error(io, "supply a socket and session or set CENTURION_TERMINALS_DIR");
  }
  auto const path = discovery::locate(target, id);
  if (!path) {
    return error(io, path.error());
  }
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
    auto const response = socket::call(*path, "terminal.snapshot", *params);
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
        return exit_code::ok;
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
