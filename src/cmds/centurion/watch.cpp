/// @file
/// @brief The local run monitor. Both the overview and the event cursor belong to the daemon.
module;
#include <unistd.h>

module centurion.cmd.centurion.application;

import std;
import centurion.engine.client;
import centurion.engine.json;
import centurion.engine.transport;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
using engine::json::value;

auto field(value object, std::string_view key) -> std::string {
  return object.at_key(key).and_then([](value item) { return item.get<std::string>(); }).value_or("");
}

auto summary(value root, std::string const& status) -> std::string {
  auto out = std::ostringstream{};
  out << "Status   " << display(status) << '\n';
  if (auto gates = root.at_key("interactions").and_then([](value v) { return v.get_array(); })) {
    for (auto gate : *gates) {
      auto type   = field(gate, "type");
      auto prompt = field(gate, "prompt");
      if (auto name = type == "question" ? gate_name(prompt) : std::nullopt) {
        // A gate (ADR-0089): its name and the interaction id that `centurion gate approve|reject` takes.
        out << "Awaiting gate " << display(*name) << " (" << display(field(gate, "id")) << ")   "
            << display(prompt.substr(name->size() + 8)) << '\n';
        continue;
      }
      out << (type == "approval" ? "Awaiting approval"
              : type == "choice" ? "Awaiting a choice"
                                 : "Awaiting a response")
          << "   " << display(prompt) << '\n';
    }
  }
  if (auto groups = root.at_key("activities").and_then([](value v) { return v.get_array(); })) {
    for (auto group : *groups) {
      auto served = group.at_key("served").and_then([](value v) { return v.get<bool>(); });
      out << (served && !*served ? "Waiting for a worker" : "Pending activity") << "   " << display(field(group, "type")) << '\n';
    }
  }
  auto outcome = root.at_pointer(status == "completed" ? "/run/result" : "/run/error");
  if (outcome && outcome->type() != engine::json::value_type::null) {
    out << (status == "completed" ? "Result   " : "Error    ") << display(engine::json::minify(*outcome).value_or("?")) << '\n';
  }
  return std::move(out).str();
}
} // namespace

auto watch(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code {
  auto fail = [&](std::string_view message) {
    invocation.err_ << "watch: " << display(message) << '\n';
    return exit_code::failure;
  };
  if (invocation.json_) {
    invocation.err_ << "run watch displays terminal text; use run history --json for a snapshot\n";
    return exit_code::usage;
  }
  auto id      = *args.value("run");
  auto request = engine::json::writer{}.begin_object().key("run_id").value(id).end_object().finish();
  if (!request) {
    return fail(request.error().message());
  }
  auto daemon = engine::client::connection::open(engine::transport::socket_path(invocation.options_.database_.path_),
                                                 {.scope_ = invocation.principal_, .client_ = "centurion-watch"});
  if (!daemon) {
    return fail(daemon.error().message());
  }

  auto const* term = std::getenv("TERM");
  auto screen   = &invocation.out_ == &std::cout && ::isatty(STDOUT_FILENO) != 0 && std::string_view{term ? term : ""} != "dumb";
  auto cursor   = std::uint64_t{};
  auto recent   = std::deque<std::string>{};
  auto previous = std::string{};
  for (;;) {
    auto reply = daemon->call("run.get", *request);
    if (!reply) {
      return fail(reply.error().message());
    }
    auto doc = engine::json::document::parse(*reply);
    if (!doc) {
      return fail("invalid run snapshot");
    }
    auto tail   = doc->at_pointer("/run/last_event_sequence").and_then([](value v) { return v.get<std::uint64_t>(); });
    auto status = doc->at_pointer("/run/status").and_then([](value v) { return v.get<std::string>(); });
    if (!tail || !status || *tail < cursor) {
      return fail("invalid run snapshot");
    }
    auto initial_cursor = cursor;
    if (cursor < *tail) {
      bool invalid  = false;
      auto followed = daemon->follow(id, cursor, false, [&](std::string_view raw) {
        auto event = engine::json::document::parse(raw);
        if (!event) {
          invalid = true;
          return false;
        }
        auto seq  = event->at_key("sequence").and_then([](value v) { return v.get<std::uint64_t>(); });
        auto type = field(event->root(), "type");
        if (!seq || *seq <= cursor || type.empty()) {
          invalid = true;
          return false;
        }
        cursor    = *seq;
        auto line = std::format("{:>6}  {}", cursor, display(type));
        if (!screen) {
          invocation.out_ << line << '\n';
        }
        recent.push_back(std::move(line));
        if (recent.size() > 12) {
          recent.pop_front();
        }
        return cursor < *tail;
      });
      if (invalid) {
        return fail("invalid event in run history");
      }
      if (!followed) {
        return fail(followed.error().message());
      }
    }
    auto finished = *status == "completed" || *status == "failed" || *status == "cancelled" || *status == "nondeterministic";
    auto overview = summary(doc->root(), *status);
    if (overview != previous || cursor != initial_cursor) {
      if (screen) {
        invocation.out_ << "\x1b[H\x1b[2J";
      }
      invocation.out_ << "CENTURION   Run " << display(id) << '\n' << overview;
      if (screen) {
        invocation.out_ << "\nSequence  Event\n";
        for (auto const& line : recent) {
          invocation.out_ << line << '\n';
        }
        if (!finished) {
          invocation.out_ << "\nCtrl-C to leave\n";
        }
      }
      invocation.out_ << std::flush;
      previous = std::move(overview);
    }
    if (cursor == *tail) {
      if (finished) {
        return *status == "completed" ? exit_code::ok : exit_code::run_failed;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{500});
    }
  }
}
} // namespace centurion::cmd::centurion
