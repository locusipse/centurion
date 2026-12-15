/// @file
/// @brief `centurion recording export` (ADR-0124 section 6): a run tree's model turns, from its effect log, as a recordings
/// file.
///
/// The command asks the engine, through the daemon that serves the database or in this process, for the runs of a root and
/// each run's effect log, keeps the finished `turn.call` rows and writes them with `recording::export_turns`. Only the
/// root's owner may export it: another principal's run is not found. A turn recorded without its payloads is refused by name.
/// The file holds prompts and replies, so the command writes it where the person says and logs nothing of it.
module centurion.cmd.centurion.application;

import std;
import centurion.engine.client;
import centurion.engine.commands;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.transport;
import centurion.host.recording;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
namespace json = engine::json;

constexpr auto page_size = std::size_t{1000};

/// Where the engine's runs and effect logs are read from: a daemon over its socket, or the runtime in this process.
class engine_reader {
public:
  virtual ~engine_reader() = default;
  /// Whether the invocation's principal owns @p run.
  virtual auto owns(std::string_view run) -> std::expected<bool, std::string> = 0;
  /// The ids of the runs whose root is @p root, oldest first.
  virtual auto tree(std::string_view root) -> std::expected<std::vector<std::string>, std::string> = 0;
  /// The run's effect log, as the protocol's `calls` array.
  virtual auto effects(std::string_view run) -> std::expected<std::string, std::string> = 0;
};

class local_reader final : public engine_reader {
  std::optional<engine::runtime::runtime> _owned;
  engine::runtime::runtime*               _host;
  std::string                             _principal;

public:
  /// A reader that owns the runtime it opened.
  local_reader(engine::runtime::runtime host, std::string principal)
      : _owned(std::move(host)), _host(&*_owned), _principal(std::move(principal)) {
  }
  /// A reader over a runtime that is open already, such as an eval's own.
  local_reader(engine::runtime::runtime* host, std::string principal) : _host(host), _principal(std::move(principal)) {
  }
  local_reader(local_reader const&)                    = delete;
  auto operator=(local_reader const&) -> local_reader& = delete;

  auto owns(std::string_view run) -> std::expected<bool, std::string> override {
    auto read = _host->workflows().run(run);
    if (!read) {
      return std::unexpected(std::string{read.error().message()});
    }
    if (!*read) {
      return false;
    }
    auto owners = _host->workflows().run_principals(run);
    if (!owners) {
      return std::unexpected(std::string{owners.error().message()});
    }
    return std::ranges::contains(*owners, _principal);
  }

  auto tree(std::string_view root) -> std::expected<std::vector<std::string>, std::string> override {
    auto found  = std::vector<std::string>{};
    auto before = std::optional<std::string>{};
    while (true) {
      auto page = _host->workflows().owned_runs_page(_principal, engine::store::run_filter{}, before, page_size);
      if (!page) {
        return std::unexpected(std::string{page.error().message()});
      }
      for (auto const& run : *page) {
        if (run.root_run_id_ == root) {
          found.push_back(run.id_);
        }
      }
      if (page->size() < page_size) {
        break;
      }
      before = page->back().id_;
    }
    std::ranges::reverse(found);
    return found;
  }

  auto effects(std::string_view run) -> std::expected<std::string, std::string> override {
    auto calls = _host->effects().calls(run);
    if (!calls) {
      return std::unexpected(std::string{calls.error().message()});
    }
    return engine::runtime::effects_json(*calls);
  }
};

class daemon_reader final : public engine_reader {
  engine::client::connection _daemon;

public:
  explicit daemon_reader(engine::client::connection daemon) : _daemon(std::move(daemon)) {
  }

  auto owns(std::string_view run) -> std::expected<bool, std::string> override {
    auto request = json::writer{}.begin_object().key("run_id").value(run).end_object().finish();
    auto reply   = _daemon.call("run.get", request.value_or("{}"));
    if (!reply) {
      if (reply.error().code() == engine::client::error_code::not_found) {
        return false;
      }
      return std::unexpected(std::string{reply.error().message()});
    }
    return true;
  }

  auto tree(std::string_view root) -> std::expected<std::vector<std::string>, std::string> override {
    auto found = std::vector<std::string>{};
    auto after = std::optional<std::string>{};
    while (true) {
      auto request = json::writer{};
      request.begin_object().key("status").value("all").key("limit").value(page_size);
      if (after) {
        request.key("after").value(std::string_view{*after});
      }
      auto reply = _daemon.call("run.list", request.end_object().finish().value_or("{}"));
      if (!reply) {
        return std::unexpected(std::string{reply.error().message()});
      }
      auto const doc = json::document::parse(*reply);
      auto const list =
          doc ? doc->at_key("runs").and_then([](json::value v) { return v.get_array(); }) : std::unexpected(doc.error());
      if (!list) {
        return std::unexpected("the daemon's run list is malformed");
      }
      auto last = std::string{};
      for (auto const run : *list) {
        auto const id   = run.at_key("id").and_then([](json::value v) { return v.get<std::string>(); }).value_or("");
        auto const home = run.at_key("root_run_id").and_then([](json::value v) { return v.get<std::string>(); }).value_or("");
        if (home == root) {
          found.push_back(id);
        }
        last = id;
      }
      if (list->size() < page_size || last.empty()) {
        break;
      }
      after = last;
    }
    std::ranges::reverse(found);
    return found;
  }

  auto effects(std::string_view run) -> std::expected<std::string, std::string> override {
    auto request = json::writer{}.begin_object().key("run_id").value(run).end_object().finish();
    auto reply   = _daemon.call("run.effects", request.value_or("{}"));
    if (!reply) {
      return std::unexpected(std::string{reply.error().message()});
    }
    auto const doc   = json::document::parse(*reply);
    auto const calls = doc ? doc->at_key("calls") : std::unexpected(doc.error());
    if (!calls) {
      return std::unexpected("the daemon's effect log is malformed");
    }
    return json::minify(*calls).value_or("[]");
  }
};

/// Opens a reader on the engine: the daemon that serves the database, else the database file in this process. Nothing here
/// creates the engine's file: a database that is not there has no run to export.
auto open_reader(engine::commands::context& invocation) -> std::expected<std::unique_ptr<engine_reader>, std::string> {
  auto const& database = invocation.options_.database_.path_;
  if (engine::transport::served_by(database)) {
    auto daemon = engine::client::connection::open(engine::transport::socket_path(database),
                                                   {.scope_ = invocation.principal_, .client_ = "centurion-recording"});
    if (!daemon) {
      return std::unexpected(std::string{daemon.error().message()});
    }
    return std::make_unique<daemon_reader>(std::move(*daemon));
  }
  auto const in_memory = database == ":memory:" || database.string().starts_with("file:");
  auto       error     = std::error_code{};
  if (in_memory || !std::filesystem::exists(database, error)) {
    return nullptr;
  }
  auto host = engine::runtime::runtime::open(invocation.options_);
  if (!host) {
    return std::unexpected(std::string{host.error().message()});
  }
  return std::make_unique<local_reader>(std::move(*host), invocation.principal_);
}

/// The finished `turn.call` rows of one run's effect log, as the protocol's array gives them.
auto turns_of(std::string_view run, std::string_view calls_json, std::vector<host::recording::logged_turn>& into)
    -> std::expected<void, std::string> {
  auto const doc  = json::document::parse(calls_json);
  auto const list = doc ? doc->root().get_array() : std::unexpected(doc.error());
  if (!list) {
    return std::unexpected("the effect log is malformed");
  }
  auto const text = [](json::value call, std::string_view key) {
    return call.at_key(key).and_then([](json::value v) { return v.get<std::string>(); }).value_or("");
  };
  for (auto const call : *list) {
    // A failed call returned no result, a started one none yet, and a memoized one is its earlier finished call's value.
    if (text(call, "capability") != "turn.call" || text(call, "state") != "finished") {
      continue;
    }
    auto turn         = host::recording::logged_turn{};
    turn.run_id_      = std::string{run};
    turn.activity_id_ = text(call, "activity_id");
    turn.capture_     = text(call, "capture");
    if (auto const input = call.at_key("input")) {
      turn.input_ = json::minify(*input).value_or("");
    }
    if (auto const output = call.at_key("output")) {
      turn.output_ = json::minify(*output).value_or("");
    }
    into.push_back(std::move(turn));
  }
  return {};
}

/// The finished `turn.call` rows of every run in @p root's tree, from the engine @p from reads.
auto collect_turns(engine_reader& from, std::string_view root)
    -> std::expected<std::vector<host::recording::logged_turn>, std::string> {
  auto runs = from.tree(root);
  if (!runs) {
    return std::unexpected(std::move(runs.error()));
  }
  auto turns = std::vector<host::recording::logged_turn>{};
  for (auto const& run : *runs) {
    auto calls = from.effects(run);
    if (!calls) {
      return std::unexpected(std::move(calls.error()));
    }
    if (auto read = turns_of(run, *calls, turns); !read) {
      return std::unexpected(std::move(read.error()));
    }
  }
  return turns;
}

} // namespace

auto local_turns(engine::runtime::runtime& host, std::string_view principal, std::string_view root)
    -> std::expected<std::vector<host::recording::logged_turn>, std::string> {
  auto from = local_reader{&host, std::string{principal}};
  return collect_turns(from, root);
}

auto recording_export(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code {
  auto const root = std::string{*args.value("run")};
  auto       from = open_reader(invocation);
  if (!from) {
    invocation.err_ << "error: " << display(from.error()) << '\n';
    return exit_code::failure;
  }
  // A run the principal does not own is absent, as the engine treats it everywhere; so is any run when there is no engine.
  auto const owned = *from ? (*from)->owns(root) : std::expected<bool, std::string>{false};
  if (!owned) {
    invocation.err_ << "error: " << display(owned.error()) << '\n';
    return exit_code::failure;
  }
  if (!*owned) {
    invocation.err_ << std::format("error: workflow run {} not found\n", display(root));
    return exit_code::failure;
  }
  auto found = collect_turns(**from, root);
  if (!found) {
    invocation.err_ << "error: " << display(found.error()) << '\n';
    return exit_code::failure;
  }
  auto       turns = std::move(*found);
  auto const done  = host::recording::export_turns(turns);
  if (!done) {
    invocation.err_ << "error: " << display(done.error()) << '\n';
    return exit_code::failure;
  }
  if (turns.empty()) {
    invocation.err_ << "warning: the run tree made no model turn, so the recordings file is empty\n";
  }
  if (done->repeated_ > 0) {
    invocation.err_ << std::format(
        "warning: {} turn{} repeated an input an earlier turn had; the first is kept{}\n", done->repeated_,
        done->repeated_ == 1 ? "" : "s",
        done->contradicting_ > 0 ? std::format(", and {} of them got a different result", done->contradicting_) : std::string{});
  }
  if (auto const out = args.value("out")) {
    auto const path = std::filesystem::path{*out};
    if (auto saved = host::recording::save(path, done->recordings_); !saved) {
      invocation.err_ << "error: " << display(saved.error()) << '\n';
      return exit_code::failure;
    }
    invocation.out_ << std::format("Wrote {} recording{} of run {} to {}\n", done->recordings_.entries_.size(),
                                   done->recordings_.entries_.size() == 1 ? "" : "s", display(root), display(*out));
    return exit_code::ok;
  }
  invocation.out_ << host::recording::render(done->recordings_);
  return exit_code::ok;
}

} // namespace centurion::cmd::centurion
