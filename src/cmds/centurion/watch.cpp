/// @file
/// @brief The local run monitor. Both the overview and the event cursor belong to the daemon.
module;
#include <unistd.h>

module centurion.cmd.centurion.application;

import std;
import centurion.engine.client;
import centurion.engine.json;
import centurion.engine.transport;
import centurion.host.grant_list;
import centurion.store;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
using engine::json::value;

auto field(value object, std::string_view key) -> std::string {
  return object.at_key(key).and_then([](value item) { return item.get<std::string>(); }).value_or("");
}

// The vendor of an agent call, from the `activity.completed` event that carries its result: a result
// whose `implementation` is one of `agent.run`'s and whose `vendor` is set. Empty for any other event.
auto agent_vendor(value event) -> std::string {
  if (field(event, "type") != "activity.completed") {
    return {};
  }
  auto result = event.at_pointer("/payload/result");
  if (!result || result->type() != engine::json::value_type::object) {
    return {};
  }
  if (!field(*result, "implementation").starts_with("agent.run/")) {
    return {};
  }
  return field(*result, "vendor");
}

// The gates Centurion's store records under the root run @p root_run, oldest first. A store that cannot be read, or has
// none, gives none: the monitor shows the interaction as it is.
auto recorded_gates(engine::commands::context& invocation, std::string const& root_run) -> std::vector<store::stored_gate> {
  auto const where = store::environment_location(invocation.options_.database_.path_);
  if (!where) {
    return {};
  }
  auto opened = store::open_reader(*where, store::identity_of(invocation.options_.database_.path_));
  if (!opened || !*opened) {
    return {};
  }
  auto listed = store::list_gates((*opened)->connection_, root_run);
  return listed ? std::move(*listed) : std::vector<store::stored_gate>{};
}

// The gate a pending question is: the gate recorded for the run that opened it whose reference is exactly the prompt.
auto gate_of(std::vector<store::stored_gate> const& gates, std::string_view run, std::string_view prompt)
    -> store::stored_gate const* {
  auto const hit = std::ranges::find_if(gates, [&](store::stored_gate const& gate) {
    return gate.gate_run_id_ == run && gate_reference(gate.gate_key_) == prompt;
  });
  return hit == gates.end() ? nullptr : &*hit;
}

// The root run of @p run's tree, through the daemon: the run with no parent. A run that cannot be read is its own root.
auto root_of(engine::client::connection& daemon, std::string run) -> std::string {
  for (auto depth = 0; depth < 256; ++depth) {
    auto request = engine::json::writer{}.begin_object().key("run_id").value(run).end_object().finish();
    if (!request) {
      return run;
    }
    auto reply = daemon.call("run.get", *request);
    if (!reply) {
      return run;
    }
    auto doc = engine::json::document::parse(*reply);
    if (!doc) {
      return run;
    }
    auto parent = doc->at_pointer("/run/parent_run_id").and_then([](value v) { return v.get<std::string>(); });
    if (!parent || parent->empty()) {
      return run;
    }
    run = std::move(*parent);
  }
  return run;
}

// The pools a step of @p run waits for a slot of, as the daemon has them; none from a daemon that does not say.
auto waits_of(engine::client::connection& daemon, std::string_view run) -> std::vector<std::string> {
  auto out   = std::vector<std::string>{};
  auto reply = daemon.call("pool.list", "{}");
  if (!reply) {
    return out;
  }
  auto document = engine::json::document::parse(*reply);
  if (!document) {
    return out;
  }
  auto pools = document->at_key("pools").and_then([](value v) { return v.get_array(); });
  if (!pools) {
    return out;
  }
  for (auto const pool : *pools) {
    if (auto waiters = pool.at_key("waiters").and_then([](value v) { return v.get_array(); })) {
      for (auto const waiter : *waiters) {
        auto const slot = waiter.at_key("waits_for_slot").and_then([](value v) { return v.get<bool>(); });
        if (field(waiter, "run_id") == run && slot && *slot) {
          out.push_back(field(pool, "name"));
          break;
        }
      }
    }
  }
  return out;
}

auto summary(value root, std::string const& status, std::vector<store::stored_gate> const& gates,
             std::vector<std::string> const& waits) -> std::string {
  auto out = std::ostringstream{};
  out << "Status   " << display(status) << '\n';
  if (auto pending = root.at_key("interactions").and_then([](value v) { return v.get_array(); })) {
    for (auto interaction : *pending) {
      auto type   = field(interaction, "type");
      auto prompt = field(interaction, "prompt");
      if (auto const* gate = type == "question" || prompt == host::grant_list::gate_prompt
                                 ? gate_of(gates, field(interaction, "run_id"), prompt)
                                 : nullptr) {
        // A gate: its name and summary from the store, and the interaction id that `centurion gate approve|reject`
        // takes.
        out << "Awaiting gate " << display(gate->content_.name_) << " (" << display(field(interaction, "id")) << ")   "
            << display(gate->content_.summary_) << '\n';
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
  for (auto const& pool : waits) {
    out << "Waiting for a slot of pool " << display(pool) << '\n';
  }
  auto outcome = root.at_pointer(status == "completed" ? "/run/result" : "/run/error");
  if (outcome && outcome->type() != engine::json::value_type::null) {
    out << (status == "completed" ? "Result   " : "Error    ") << display(engine::json::minify(*outcome).value_or("?")) << '\n';
  }
  return std::move(out).str();
}
} // namespace

auto watch(engine::commands::context& invocation, run_argument const& args) -> engine::commands::exit_code {
  auto fail = [&](std::string_view message) {
    invocation.err_ << "watch: " << display(message) << '\n';
    return exit_code::failure;
  };
  if (invocation.json_) {
    invocation.err_ << "run watch displays terminal text; use run history --json for a snapshot\n";
    return exit_code::usage;
  }
  auto id      = args.run_;
  auto request = engine::json::writer{}.begin_object().key("run_id").value(id).end_object().finish();
  if (!request) {
    return fail(request.error().message());
  }
  auto daemon = engine::client::connection::open(engine::transport::socket_path(invocation.options_.database_.path_),
                                                 {.scope_ = invocation.principal_, .client_ = "centurion-watch"});
  if (!daemon) {
    return fail(daemon.error().message());
  }

  auto const  root_run = root_of(*daemon, std::string{id});
  auto const* term     = std::getenv("TERM");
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
        if (auto const vendor = agent_vendor(event->root()); !vendor.empty()) {
          line += std::format("   {}   vendor {}", display(field(event->root(), "command_key")), display(vendor));
        }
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
    // The store is read only while something waits: a finished run's overview needs no gate.
    auto waiting = false;
    if (auto list = doc->at_key("interactions").and_then([](value v) { return v.get_array(); })) {
      for (auto item : *list) {
        static_cast<void>(item);
        waiting = true;
        break;
      }
    }
    auto gates    = waiting ? recorded_gates(invocation, root_run) : std::vector<store::stored_gate>{};
    auto overview = summary(doc->root(), *status, gates, finished ? std::vector<std::string>{} : waits_of(*daemon, id));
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
