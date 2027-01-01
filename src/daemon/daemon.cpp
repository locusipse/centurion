/// @file
/// @brief Implements `centuriond`'s composition and its `serve` commands.
module;

#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

module centurion.daemon;

import std;
import etcli;
import etcli.run;
import centurion.capability;
import centurion.config;
import centurion.engine.async;
import centurion.engine.client;
import centurion.engine.commands;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.log;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.pool_lease;
import centurion.engine.transport;
import centurion.engine.wire;
import centurion.host;
import centurion.host.database_copy;
import centurion.capabilities.agent_run;
import centurion.capabilities.anthropic_turn;
import centurion.capabilities.codex_cost;
import centurion.host.model_override;
import centurion.host.recording;
import centurion.host.resume;
import centurion.capabilities.store_capability;
import centurion.capabilities.telemetry;
import centurion.process.install;
import centurion.store;

namespace centurion::daemon {

namespace {

using engine::commands::exit_code;

/// `centuriond`'s own log records: started, recovered, retiring and why. They name no file path.
constexpr engine::log::logger daemon_log{"centurion.daemon"};

std::atomic_bool stop_requested{false};

extern "C" auto centurion_daemon_request_stop(int) -> void {
  stop_requested.store(true);
}

// How often `serve` checks for an interrupt, and `serve stop` whether the daemon has exited.
constexpr auto poll = std::chrono::milliseconds{20};

/// The longest the exporter is given to send what is queued before a daemon that did not drain exits without destructors.
constexpr auto retire_flush_deadline = std::chrono::seconds{2};

// The global options that take a value, as `engine::commands::add_globals` declares them.
constexpr auto valued_globals = std::array<std::string_view, 4>{"--database", "--principal", "--daemon", "--daemon-wait"};

/// The pool every database has, with capacity 1 unless `config.toml` says otherwise.
constexpr auto heavy_pool = std::string_view{"heavy"};

// Ends a command that failed: the stderr line is left for the session's failure hook, which writes it and gives @p code.
auto failed(engine::commands::context& invocation, std::string_view message, exit_code code = exit_code::failure) -> exit_code {
  invocation.failure_ = std::format("error: {}", message);
  return code;
}

auto socket_options(engine::commands::context const& invocation) -> engine::client::connect_options {
  return engine::client::connect_options{.scope_ =
                                             engine::wire::valid_scope(invocation.principal_) ? invocation.principal_ : "default",
                                         .client_  = std::string{program},
                                         .timeout_ = std::chrono::seconds{5}};
}

// Connects to the daemon that holds the database's lock, waiting up to `--daemon-wait` for one that is starting. None when
// no daemon holds the lock.
auto connect_served(engine::commands::context& invocation)
    -> std::expected<std::optional<engine::client::connection>, exit_code> {
  auto const database = std::filesystem::path{invocation.options_.database_.path_};
  auto const deadline = std::chrono::steady_clock::now() + invocation.daemon_.wait_;
  while (true) {
    if (!engine::transport::served_by(database)) {
      return std::optional<engine::client::connection>{};
    }
    auto joined = engine::client::connection::open(engine::client::daemon_socket(database), socket_options(invocation));
    if (joined) {
      return std::optional{std::move(*joined)};
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return std::unexpected(failed(invocation, std::format("unavailable: the daemon serving {} doesn't answer: {}",
                                                            database.string(), joined.error().message())));
    }
    std::this_thread::sleep_for(poll);
  }
}

auto not_served(engine::commands::context& invocation, std::string_view json_text) -> exit_code {
  if (invocation.json_) {
    invocation.out_ << json_text << '\n';
  } else {
    invocation.out_ << std::format("no daemon serves {}\n", invocation.options_.database_.path_.string());
  }
  return exit_code::ok;
}

} // namespace

// ---------------------------------------------------------------------------
// the work lock

work_lock::work_lock(int descriptor) noexcept : _descriptor(descriptor) {
}

work_lock::work_lock(work_lock&& other) noexcept : _descriptor(std::exchange(other._descriptor, -1)) {
}

work_lock::~work_lock() {
  if (_descriptor >= 0) {
    ::close(_descriptor);
  }
}

auto work_lock::holder(std::filesystem::path const& database) -> std::optional<std::string> {
  auto const path       = std::filesystem::path{database.string() + ".centuriond.lock"};
  auto const descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (descriptor < 0) {
    return std::nullopt;
  }
  auto       text  = std::string(256, '\0');
  auto const count = ::pread(descriptor, text.data(), text.size(), 0);
  ::close(descriptor);
  if (count <= 0) {
    return std::nullopt;
  }
  text.resize(static_cast<std::size_t>(count));
  if (auto const newline = text.find('\n'); newline != std::string::npos) {
    text.resize(newline);
  }
  // Only what a holder writes: `pid N (what)`, printable.
  if (!text.starts_with("pid ") || !std::ranges::all_of(text, [](char c) { return c >= ' ' && c <= '~'; })) {
    return std::nullopt;
  }
  return text;
}

auto work_lock::take(std::filesystem::path const& database, std::string_view holder) -> std::expected<work_lock, std::string> {
  auto const path       = std::filesystem::path{database.string() + ".centuriond.lock"};
  auto const descriptor = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (descriptor < 0) {
    return std::unexpected(std::format("cannot open the work lock {}: {}", path.string(), std::strerror(errno)));
  }
  if (::flock(descriptor, LOCK_EX | LOCK_NB) != 0) {
    auto const failure = errno;
    ::close(descriptor);
    if (failure != EWOULDBLOCK) {
      return std::unexpected(std::format("cannot lock {}: {}", path.string(), std::strerror(failure)));
    }
    auto const named = work_lock::holder(database);
    // The holder's note is written just after its lock, so a holder that is still starting may name none yet.
    if (holder == program && (!named || named->ends_with(std::format("({})", program)))) {
      return std::unexpected(std::format("conflict: another centuriond is starting or serving {}", database.string()));
    }
    return std::unexpected(std::format(
        "conflict: {} runs the work of {}; one process runs a database's work at a time, so wait for it to end or start "
        "the run through the daemon (without --local)",
        named.value_or("another process (a centuriond, or an in-process start that waits)"), database.string()));
  }
  // Who holds it, for the message of the one refused. A failed write leaves the lock held and only the name missing.
  auto const note = std::format("pid {} ({})\n", ::getpid(), holder);
  if (::ftruncate(descriptor, 0) == 0) {
    static_cast<void>(::pwrite(descriptor, note.data(), note.size(), 0));
  }
  return work_lock{descriptor};
}

// ---------------------------------------------------------------------------
// handlers

namespace {

/// Writes this version into the store of @p named, unless it is there; gives why it could not be.
auto record(std::filesystem::path const& named) -> std::optional<std::string>;

} // namespace

/// @cond implementation
// `serve`: take the start lock, migrate the store, take the daemon lock, recover, serve
// until stopped or idle.
auto serve(engine::commands::context& invocation, serve_values const& values) -> exit_code {
  auto const database = invocation.options_.database_.path_;
  auto       options  = serve_options(database);
  if (!invocation.daemon_.server_.empty()) {
    options.server_ = invocation.daemon_.server_;
  }
  if (values.socket_) {
    options.socket_ = *values.socket_;
  }
  options.max_frame_bytes_ = static_cast<std::size_t>(values.max_frame_bytes_);
  if (values.idle_exit_) {
    options.idle_exit_ = *values.idle_exit_;
  }
  // One centuriond per database from its first step, before the store migration that precedes the daemon lock. A
  // centuriond still migrating is invisible to a client, which starts another after half a second; with this lock the
  // second exits at once with `conflict`, having opened nothing but its lock files, as the engine asks of the losers of
  // a start race. It is the work lock, so no in-process start that waits runs work beside a daemon either.
  auto const starting = work_lock::take(database, program);
  if (!starting) {
    return failed(invocation, starting.error());
  }
  // Asked again under the lock: a restore may have been killed since the command line was looked at.
  if (database != ":memory:") {
    auto const owed = host::database_copy::unfinished(std::filesystem::absolute(database).lexically_normal());
    if (!owed || *owed) {
      return failed(invocation,
                    "unfinished: " + (owed ? host::database_copy::advice(**owed, named_option()) : owed.error().message_));
    }
  }
  // Recorded before anything is migrated, so that a daemon that dies part of the way leaves no older version named, and
  // before a database that is not there yet exists.
  if (database != ":memory:" && !database.string().starts_with("file:")) {
    if (auto const failure = record(std::filesystem::absolute(database).lexically_normal())) {
      return failed(invocation, failure->substr(std::string_view{"error: "}.size()));
    }
  }
  // The store first: a served database always has a current store, so a CLI writer,
  // which may not migrate under a daemon, finds one. A store this binary may not use stops the daemon before it serves.
  if (auto prepared = host::migrate_store(database); !prepared) {
    return failed(invocation, prepared.error(), exit_code::usage);
  }
  // One daemon per database: take the lock before opening the runtime.
  auto lock = engine::transport::daemon_lock::acquire(database);
  if (!lock) {
    auto const conflict = lock.error().code() == engine::transport::error_code::conflict;
    return failed(invocation, std::format("{}{}", conflict ? "conflict: " : "", lock.error().message()));
  }
  // The pools are set here and by a command that runs work in this process: a changed capacity takes effect at the next
  // daemon's start.
  auto serving   = invocation.options_;
  serving.pools_ = configured_pools();
  auto host      = engine::runtime::runtime::open(serving);
  if (!host) {
    return failed(invocation, host.error().message());
  }
  // A reviewer workflow's `spec.review` calls act through this runtime, until the binding is released
  // before the runtime is destroyed.
  auto const starts = bind_starts(*host, database);
  auto       review = bind_review(*host);
  if (!review) {
    return failed(invocation, review.error());
  }
  auto recovered = host->recover();
  if (!recovered) {
    return failed(invocation, recovered.error().message());
  }
  invocation.err_ << std::format("recovered {} run(s): {} interrupted, {} resumed, {} admitted\n", recovered->scanned_,
                                 recovered->interrupted_, recovered->resumed_, recovered->admitted_);
  daemon_log.info("runs recovered", {{"scanned", recovered->scanned_},
                                     {"interrupted", recovered->interrupted_},
                                     {"resumed", recovered->resumed_},
                                     {"admitted", recovered->admitted_}});
  stop_requested.store(false);
  std::signal(SIGINT, centurion_daemon_request_stop);
  std::signal(SIGTERM, centurion_daemon_request_stop);
  if (auto started = host->start(); !started) {
    return failed(invocation, started.error().message());
  }
  auto const idle_exit      = options.idle_exit_;
  auto const options_server = options.server_;
  auto       listening      = engine::transport::server::start(*host, *lock, std::move(options));
  if (!listening) {
    static_cast<void>(host->stop());
    return failed(invocation, listening.error().message());
  }
  invocation.err_ << std::format("serving {} on {}; {}\n", database.string(), listening->socket().string(),
                                 idle_exit ? std::format("retiring after {} idle, or when interrupted", *idle_exit)
                                           : std::string{"interrupt to stop"});
  invocation.err_.flush();
  count_daemon_start(idle_exit ? "on_demand" : "long_running");
  daemon_log.info("daemon started", {{"pid", static_cast<std::int64_t>(::getpid())},
                                     {"server", options_server},
                                     {"mode", idle_exit ? std::string_view{"on_demand"} : std::string_view{"long_running"}},
                                     {"idle_exit_ms", idle_exit ? idle_exit->count() : std::int64_t{0}}});
  while (!stop_requested.load() && !listening->wait_retiring(std::chrono::milliseconds{100})) {
  }
  // As in the engine's retiring and stopping: an interrupt goes through the same sequence as an idle retirement. Stop
  // accepting and refuse new requests as retiring; drain the scheduler, bounded; then exit, which releases the lock.
  // Read once: the line, the log and the count say the same. A server retires by itself when it is idle, and when its
  // scheduler ended on an error.
  auto const interrupted = stop_requested.load();
  auto const asked       = listening->stop_requested();
  auto const scheduling  = host->running();
  invocation.err_ << (interrupted  ? "stopping\n"
                      : asked      ? "stopping: daemon.stop\n"
                      : scheduling ? "retiring: idle\n"
                                   : "stopping: the scheduler ended on an error\n");
  auto const retired_for = interrupted ? "signal" : asked ? "stop" : scheduling ? "idle" : "error";
  log_daemon_retiring(retired_for);
  invocation.err_.flush();
  listening->retire();
  static_cast<void>(listening->wait_retiring(std::chrono::seconds{1}));
  auto drained = std::async(std::launch::async, [&host] { return host->stop(); });
  if (drained.wait_for(engine::transport::retire_drain_deadline) != std::future_status::ready) {
    // Work still running is abandoned: its leases expire, and the next daemon's recovery takes it over.
    count_daemon_retirement("error");
    invocation.err_ << std::format("error: the scheduler did not drain within {}; exiting with work abandoned\n",
                                   engine::transport::retire_drain_deadline);
    invocation.err_.flush();
    // The exit skips every destructor, so the exporter's queue, with the retirement just counted, is sent first.
    static_cast<void>(capabilities::telemetry::flush(retire_flush_deadline));
    std::_Exit(static_cast<int>(exit_code::failure));
  }
  listening->stop();
  if (auto stopped = drained.get(); !stopped) {
    count_daemon_retirement("error");
    return failed(invocation, stopped.error().message());
  }
  count_daemon_retirement(retired_for);
  daemon_log.info("daemon retired", {});
  return exit_code::ok;
}

// `serve status`: why the daemon is still up (`daemon.status`).
auto serve_status(engine::commands::context& invocation) -> exit_code {
  auto daemon = connect_served(invocation);
  if (!daemon) {
    return daemon.error();
  }
  if (!*daemon) {
    return not_served(invocation, R"({"served":false})");
  }
  auto status = (*daemon)->call("daemon.status");
  if (!status) {
    return failed(invocation, status.error().message());
  }
  auto document = engine::json::document::parse(*status);
  if (!document) {
    return failed(invocation, "the daemon's daemon.status result is not JSON");
  }
  if (invocation.json_) {
    auto out = engine::json::writer{};
    out.begin_object().key("served").value(true).key("daemon").value(document->root()).end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  auto const& root = document->root();
  auto const  text = [&](std::string_view key) {
    return root.at_key(key).and_then([](engine::json::value found) { return found.get<std::string>(); }).value_or("?");
  };
  auto const number = [&](std::string_view key) {
    return root.at_key(key).and_then([](engine::json::value found) { return found.get<std::int64_t>(); });
  };
  auto const idle = number("idle_exit_ms");
  invocation.out_ << std::format("pid {}  {}  {}{}  up {}ms\n", number("pid").value_or(0), text("server"), text("mode"),
                                 idle ? std::format(" (idle exit {}ms)", *idle) : std::string{}, number("uptime_ms").value_or(0));
  auto const retires = number("retires_in_ms");
  invocation.out_ << std::format("  staying up: {}{}\n", text("reason"),
                                 retires ? std::format(", retires in {}ms", *retires) : std::string{});
  if (auto holds = root.at_key("holds").and_then([](engine::json::value found) { return found.get_array(); })) {
    for (auto const held : *holds) {
      auto const field = [&](std::string_view key) {
        return held.at_key(key).and_then([](engine::json::value found) { return found.get<std::string>(); }).value_or("?");
      };
      invocation.out_ << std::format("  hold {}  {}  since {}  {}\n", field("id"), field("principal"), field("since"),
                                     field("reason"));
    }
  }
  return exit_code::ok;
}

// `serve stop`: `daemon.stop`, then wait for the daemon to exit, which releases its lock.
auto serve_stop(engine::commands::context& invocation, serve_stop_values const& values) -> exit_code {
  auto const database = std::filesystem::path{invocation.options_.database_.path_};
  auto const pid      = engine::transport::served_by(database);
  auto       daemon   = connect_served(invocation);
  if (!daemon) {
    return daemon.error();
  }
  if (!*daemon) {
    return not_served(invocation, R"({"stopped":false})");
  }
  // A daemon already retiring answers `unavailable`; either way it is on its way out.
  if (auto stopped = (*daemon)->call("daemon.stop"); !stopped &&
                                                     stopped.error().code() != engine::client::error_code::unavailable &&
                                                     stopped.error().code() != engine::client::error_code::closed) {
    return failed(invocation, stopped.error().message());
  }
  daemon->reset();
  auto const seconds  = std::clamp<std::uint64_t>(values.timeout_, 1, 31'536'000);
  auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{static_cast<std::int64_t>(seconds)};
  while (engine::transport::served_by(database)) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return failed(invocation, std::format("the daemon serving {} is still stopping", database.string()));
    }
    std::this_thread::sleep_for(poll);
  }
  if (invocation.json_) {
    invocation.out_ << std::format(R"({{"stopped":true,"pid":{}}})", pid.value_or(0)) << '\n';
  } else {
    invocation.out_ << std::format("stopped pid {}\n", pid.value_or(0));
  }
  return exit_code::ok;
}

/// @endcond

namespace {

// Whether @p word is a global option, and whether its value is the next word.
auto global_option(std::string_view word) -> std::optional<bool> {
  if (word == "--json") {
    return false;
  }
  for (auto const name : valued_globals) {
    if (word == name) {
      return true;
    }
    if (word.starts_with(name) && word.size() > name.size() && word[name.size()] == '=') {
      return false;
    }
  }
  return std::nullopt;
}

} // namespace

namespace {

// The commands to paste name the database when the command line or its step did.
auto database_option(std::span<char const* const> argv) -> std::string {
  auto const chosen = choose_database(argv);
  if (chosen.source_ != database_source::flag && chosen.source_ != database_source::step) {
    return {};
  }
  auto word = chosen.path_;
  if (word.find_first_of(" \t'\"\\$`;&|<>()*?[]{}#~") != std::string::npos) {
    for (auto at = word.find('\''); at != std::string::npos; at = word.find('\'', at + 4)) {
      word.replace(at, 1, "'\\''");
    }
    word = "'" + word + "'";
  }
  return std::format("--database {} ", word);
}

} // namespace

auto refusal_of(std::span<char const* const> argv, std::string_view command) -> std::optional<std::string> {
  if (command.empty() || command == "db restore" || command == "version" || command == "serve status" ||
      command == "serve stop") {
    return std::nullopt;
  }
  auto const database = resolve_database(argv);
  if (database == ":memory:") {
    return std::nullopt;
  }
  auto const owed = host::database_copy::unfinished(std::filesystem::absolute(database).lexically_normal());
  if (owed && !*owed) {
    return std::nullopt;
  }
  return "error: unfinished: " + (owed ? host::database_copy::advice(**owed, database_option(argv)) : owed.error().message_);
}

namespace {

/// Whether a daemon serves @p database and answers.
auto answered(std::filesystem::path const& database) -> bool {
  // The lock alone does not say it: a backup holds it too, and so does a daemon that is still starting.
  return engine::transport::served_by(database) &&
         engine::client::connection::open(engine::client::daemon_socket(database),
                                          {.scope_ = "default", .client_ = std::string{program}})
             .has_value();
}

} // namespace

namespace {

constexpr auto uses = std::array{
    command_use{"actor add", database_use::writes, run_use::changes},
    command_use{"actor grant", database_use::writes, run_use::changes},
    command_use{"actor list", database_use::reads, run_use::leaves},
    command_use{"actor revoke", database_use::writes, run_use::changes},
    command_use{"annotate add", database_use::none, run_use::leaves},
    command_use{"annotate drop", database_use::none, run_use::leaves},
    command_use{"annotate history", database_use::none, run_use::leaves},
    command_use{"annotate list", database_use::reads, run_use::leaves},
    command_use{"annotate send", database_use::writes, run_use::changes},
    command_use{"annotate show", database_use::none, run_use::leaves},
    command_use{"bundle install", database_use::writes, run_use::leaves},
    command_use{"bundle list", database_use::reads, run_use::leaves},
    command_use{"bundle publish", database_use::writes, run_use::leaves},
    command_use{"bundle retire", database_use::writes, run_use::leaves},
    command_use{"colours inspect", database_use::none, run_use::leaves},
    command_use{"colours preflight", database_use::none, run_use::leaves},
    command_use{"db backup", database_use::none, run_use::leaves},
    command_use{"db migrate", database_use::writes, run_use::leaves},
    command_use{"db rejoin", database_use::none, run_use::leaves},
    command_use{"db restore", database_use::none, run_use::leaves},
    command_use{"db status", database_use::none, run_use::leaves},
    command_use{"definition modules", database_use::reads, run_use::leaves},
    command_use{"delivery start", database_use::writes, run_use::changes},
    command_use{"eval", database_use::none, run_use::leaves},
    command_use{"gate answer", database_use::writes, run_use::changes},
    command_use{"gate approve", database_use::writes, run_use::changes},
    command_use{"gate list", database_use::reads, run_use::leaves},
    command_use{"gate reject", database_use::writes, run_use::changes},
    command_use{"grant list", database_use::none, run_use::leaves},
    command_use{"grant carry", database_use::writes, run_use::leaves},
    command_use{"grant remove", database_use::writes, run_use::leaves},
    command_use{"interaction answer", database_use::writes, run_use::changes},
    command_use{"interaction list", database_use::reads, run_use::leaves},
    command_use{"plan show", database_use::none, run_use::leaves},
    command_use{"pr show", database_use::none, run_use::leaves},
    command_use{"recording export", database_use::reads, run_use::leaves},
    command_use{"request show", database_use::none, run_use::leaves},
    command_use{"review show", database_use::none, run_use::leaves},
    command_use{"run cancel", database_use::writes, run_use::leaves},
    command_use{"run effects", database_use::reads, run_use::leaves},
    command_use{"run export", database_use::reads, run_use::leaves},
    command_use{"run history", database_use::reads, run_use::leaves},
    command_use{"run list", database_use::reads, run_use::leaves},
    command_use{"run metrics", database_use::reads, run_use::leaves},
    command_use{"run pause", database_use::writes, run_use::changes},
    command_use{"run prune-effects", database_use::writes, run_use::leaves},
    command_use{"run replay", database_use::reads, run_use::leaves},
    command_use{"run resume", database_use::writes, run_use::changes},
    command_use{"run show", database_use::reads, run_use::leaves},
    command_use{"run signal", database_use::writes, run_use::changes},
    command_use{"run start", database_use::writes, run_use::changes},
    command_use{"run watch", database_use::reads, run_use::leaves},
    command_use{"script check", database_use::reads, run_use::leaves},
    command_use{"script run", database_use::writes, run_use::changes},
    command_use{"serve status", database_use::none, run_use::leaves},
    command_use{"serve stop", database_use::none, run_use::leaves},
    command_use{"spec ready", database_use::writes, run_use::changes},
    command_use{"steer", database_use::writes, run_use::changes},
    command_use{"terminal attach", database_use::none, run_use::leaves},
    command_use{"terminal list", database_use::none, run_use::leaves},
    command_use{"turn progress", database_use::reads, run_use::leaves},
    command_use{"version", database_use::none, run_use::leaves},
    command_use{"workspace history", database_use::reads, run_use::leaves},
    command_use{"workflow list", database_use::none, run_use::leaves},
    command_use{"workflow install", database_use::writes, run_use::leaves},
    command_use{"workflow rehearse", database_use::none, run_use::leaves},
    command_use{"workflow convert", database_use::none, run_use::leaves},
    command_use{"workflow digest", database_use::none, run_use::leaves},
    command_use{"workflow changes", database_use::none, run_use::leaves},
    command_use{"workflow check", database_use::none, run_use::leaves},
    command_use{"pool list", database_use::reads, run_use::leaves},
    command_use{"pool run", database_use::writes, run_use::leaves},
};
} // namespace

auto command_uses() -> std::span<command_use const> {
  return uses;
}

namespace {

auto database_named(std::span<char const* const> argv) -> std::optional<std::filesystem::path> {
  auto const database = resolve_database(argv);
  if (database == ":memory:" || database.starts_with("file:")) {
    return std::nullopt;
  }
  return std::filesystem::absolute(database).lexically_normal();
}

} // namespace

namespace {

std::string naming{};        // `database_option` of the command that runs.
bool        reading_now{};   // Whether the command that runs only reads; one command runs at a time in a process.
std::string reading_older{}; // What it says of an older database, when it names one.

// What a person is told when a command that only reads finds the database of an earlier Centurion.
auto older_words(std::span<char const* const> argv, std::filesystem::path const& named) -> std::string {
  auto const with = database_option(argv);
  return std::format("older_database: {0} was last written by an earlier Centurion, and reading it would change it. "
                     "Nothing was changed. Run `centurion {1}db backup`, then `centurion {1}db migrate`",
                     named.string(), with);
}

} // namespace

auto other_store_refusal(std::span<char const* const> argv, std::string_view command) -> std::optional<store_refusal> {
  auto const found = std::ranges::find(uses, command, &command_use::command_);
  auto const named = found != uses.end() && found->runs_ == run_use::changes ? database_named(argv) : std::nullopt;
  auto const store = named ? store::environment_location(*named) : std::nullopt;
  // A daemon that serves the database was started beside a store of its own, and refuses `--local` itself.
  if (!store || answered(*named)) {
    return std::nullopt;
  }
  auto const taken = store::refuses_writer(*store, store::identity_of(*named));
  if (taken) {
    return std::nullopt;
  }
  auto const code = taken.error().code();
  return store_refusal{
      .words_ = std::format("error: {}: {}", store::code_name(code), taken.error().message()),
      .usage_ = code == store::error_code::store_mismatch || code == store::error_code::version_skew,
  };
}

auto record_of(std::span<char const* const> argv, std::string_view command) -> std::optional<std::string> {
  auto const found = std::ranges::find(uses, command, &command_use::command_);
  if (found == uses.end() || (found->use_ != database_use::writes && found->use_ != database_use::reads)) {
    return std::nullopt;
  }
  auto const named = database_named(argv);
  if (!named) {
    return std::nullopt;
  }
  auto error = std::error_code{};
  if (found->use_ == database_use::writes) {
    // The actor commands open the store alone, and on a new home one refused for its arguments must not create it.
    auto const store = store::environment_location(*named);
    if (command.starts_with("actor ") && !std::filesystem::exists(*named, error) && store &&
        !std::filesystem::exists(*store, error)) {
      return std::nullopt;
    }
    return record(*named);
  }
  // A reader writes nothing, and one that would have to bring the database to this version is refused: that writes it.
  if (std::filesystem::is_regular_file(*named, error)) {
    auto const behind = host::database_copy::behind(*named);
    if (!behind) {
      return std::format("error: unreadable_database: {}. Nothing was changed", behind.error().message_);
    }
    if (*behind) {
      return "error: " + older_words(argv, *named);
    }
  }
  // `actor list` on a home with no store makes one, so it is labelled like a new database.
  if (auto const store = store::environment_location(*named);
      command == "actor list" && store && !std::filesystem::exists(*store, error)) {
    return record(*named);
  }
  return std::nullopt;
}

reading_scope::reading_scope(std::span<char const* const> argv, std::string_view command) {
  auto const found = std::ranges::find(uses, command, &command_use::command_);
  naming           = database_option(argv);
  reading_now      = found != uses.end() && found->use_ == database_use::reads;
  auto const named = reading_now ? database_named(argv) : std::nullopt;
  reading_older    = named ? older_words(argv, *named) : std::string{};
}

reading_scope::~reading_scope() {
  naming.clear();
  reading_now = false;
  reading_older.clear();
}

auto named_option() -> std::string {
  return naming;
}

auto opening(engine::runtime::runtime_options options) -> engine::runtime::runtime_options {
  auto error = std::error_code{};
  // One that is not there is made, as a reader always has; one that is there it may only read.
  if (reading_now && std::filesystem::is_regular_file(options.database_.path_, error)) {
    options.read_only_ = true;
  }
  return options;
}

auto older_refusal(std::filesystem::path const& database) -> std::optional<std::string> {
  if (!reading_now || reading_older.empty()) {
    return std::nullopt;
  }
  auto const behind = host::database_copy::behind(database);
  return behind && *behind ? std::optional{reading_older} : std::nullopt;
}

auto open_runtime(engine::runtime::runtime_options const& options)
    -> std::expected<engine::runtime::runtime, engine::runtime::error> {
  auto host = engine::runtime::runtime::open(opening(options));
  if (!host && host.error().code() == engine::runtime::error_code::schema_older) {
    if (auto said = older_refusal(options.database_.path_)) {
      return std::unexpected(engine::runtime::error(host.error().code(), std::move(*said)));
    }
  }
  return host;
}

auto hold_database(std::span<char const* const> argv, std::string_view command)
    -> std::expected<std::shared_ptr<void>, std::string> {
  auto const found = std::ranges::find(uses, command, &command_use::command_);
  if (found == uses.end() || found->use_ == database_use::none) {
    return std::shared_ptr<void>{};
  }
  auto const database = resolve_database(argv);
  if (database.starts_with("file:") && !database.starts_with("file::memory:") && !database.contains("mode=memory")) {
    return std::unexpected(std::string{"error: database_uri: give the database as a path, not a file: URI, which cannot be "
                                       "guarded against a restore or labelled"});
  }
  auto const named = database_named(argv);
  if (!named || found->use_ == database_use::serves) {
    return std::shared_ptr<void>{}; // The daemon holds the locks a restore asks for.
  }
  auto held = host::database_copy::hold_use(*named, false, std::chrono::seconds{5});
  if (!held) {
    return std::unexpected(std::format("error: busy: {}", held.error().message_));
  }
  return std::move(held->held_);
}

auto database_absent(std::span<char const* const> argv) -> bool {
  auto const named = database_named(argv);
  auto       error = std::error_code{};
  return named && !std::filesystem::exists(*named, error);
}

auto record_made(std::span<char const* const> argv, std::string_view command) -> std::optional<std::string> {
  auto const found = std::ranges::find(uses, command, &command_use::command_);
  auto const named = database_named(argv);
  auto       error = std::error_code{};
  if (found == uses.end() || found->use_ == database_use::none || !named) {
    return std::nullopt;
  }
  auto const store = store::environment_location(*named);
  if (!std::filesystem::is_regular_file(*named, error) &&
      !(command.starts_with("actor ") && found->use_ == database_use::writes && store &&
        std::filesystem::is_regular_file(*store, error))) {
    return std::nullopt;
  }
  return record(*named);
}

namespace {

// Writes this version into one store.
auto record_in(std::filesystem::path const& store, std::filesystem::path const& named) -> std::optional<std::string> {
  auto error = std::error_code{};
  // No Centurion writes into a store whose folder is not there, so there is nothing to record in it.
  if (!std::filesystem::is_directory(store.parent_path(), error)) {
    return std::nullopt;
  }
  // The daemon is looked for only when there is something to write, since looking connects to it.
  if (store::recorded(store, CENTURION_VERSION) || answered(named)) {
    return std::nullopt;
  }
  auto const written = store::record_use(store, store::identity_of(named), CENTURION_VERSION);
  // A store a newer Centurion wrote already names a newer one. One of another database says nothing about this one.
  if (written || written.error().code() == store::error_code::version_skew ||
      written.error().code() == store::error_code::store_mismatch) {
    return std::nullopt;
  }
  return std::format("error: cannot write into {} which Centurion uses the database: {}", store.string(),
                     written.error().message());
}

auto record(std::filesystem::path const& named) -> std::optional<std::string> {
  auto const configured = store::environment_location(named);
  if (configured) {
    if (auto failed = record_in(*configured, named)) {
      return failed;
    }
  }
  // With `CENTURION_STORE` naming another file, the store beside the database is the one a backup made without it takes:
  // it must not be left with an older version.
  auto       error  = std::error_code{};
  auto const beside = store::location(named, "");
  if (beside && beside != configured && std::filesystem::is_regular_file(*beside, error)) {
    return record_in(*beside, named);
  }
  return std::nullopt;
}

} // namespace

auto server_name() -> std::string {
  return std::format("centurion {}", CENTURION_VERSION);
}

auto load_settings() -> std::expected<settings, std::string> {
  auto const home     = config::home();
  auto const path     = home / config::file_name;
  auto       document = config::read(path);
  if (!document) {
    return std::unexpected(std::move(document.error()));
  }
  auto loaded = settings{.home_       = home,
                         .database_   = (home / "data" / "centurion.db").string(),
                         .configured_ = false,
                         .idle_exit_  = on_demand_idle_exit};
  // A `[daemon]` value of the wrong kind is reported with its line, like a construct the reader does not support.
  auto const text = [&](std::string_view key) -> std::expected<config::value const*, std::string> {
    auto const* found = document->find("daemon", key);
    if (found != nullptr && found->kind_ != config::value_kind::string) {
      return std::unexpected(std::format("{}:{}: [daemon] {} is a string", path.string(), found->line_, key));
    }
    return found;
  };
  auto database = text("database");
  if (!database) {
    return std::unexpected(std::move(database.error()));
  }
  if (*database != nullptr) {
    if ((*database)->string_.empty()) {
      return std::unexpected(std::format("{}:{}: [daemon] database is empty", path.string(), (*database)->line_));
    }
    loaded.database_   = (home / (*database)->string_).string();
    loaded.configured_ = true;
  }
  auto idle = text("idle_exit");
  if (!idle) {
    return std::unexpected(std::move(idle.error()));
  }
  if (*idle != nullptr) {
    auto const parsed = etcli::convert_duration((*idle)->string_);
    if (!parsed) {
      return std::unexpected(std::format("{}:{}: [daemon] idle_exit is not a duration such as 0, 500ms, 60s or 5m: {}",
                                         path.string(), (*idle)->line_, (*idle)->string_));
    }
    loaded.idle_exit_ = std::chrono::duration_cast<std::chrono::milliseconds>(*parsed);
  }
  // `[anthropic]`: where the vendor of `turn.call` sends its requests, for tests, and the CA bundle it trusts.
  for (auto const key : {std::string_view{"base_url"}, std::string_view{"ca_bundle"}}) {
    auto const* found = document->find("anthropic", key);
    if (found == nullptr) {
      continue;
    }
    if (found->kind_ != config::value_kind::string || found->string_.empty()) {
      return std::unexpected(std::format("{}:{}: [anthropic] {} is a non-empty string", path.string(), found->line_, key));
    }
    if (key == "base_url") {
      if (!capabilities::anthropic_turn::base_url_allowed(found->string_)) {
        return std::unexpected(std::format("{}:{}: [anthropic] base_url is {} or a loopback http:// server", path.string(),
                                           found->line_, capabilities::anthropic_turn::default_base_url));
      }
      loaded.anthropic_base_url_ = found->string_;
    } else {
      loaded.anthropic_ca_bundle_ = (home / found->string_).string();
    }
  }
  // `[codex] billing` says how Codex is signed in, so that `codex login status` is not asked; `[codex_price."MODEL"]` replaces
  // or adds a model's rates, in US dollars per million tokens.
  if (auto const* found = document->find("codex", "billing")) {
    if (found->kind_ != config::value_kind::string || (found->string_ != "api" && found->string_ != "subscription")) {
      return std::unexpected(std::format("{}:{}: [codex] billing is \"api\" or \"subscription\"", path.string(), found->line_));
    }
    loaded.codex_.billing_ =
        found->string_ == "api" ? capabilities::codex_cost::sign_in::api : capabilities::codex_cost::sign_in::subscription;
  }
  for (auto const& model : document->names_under("codex_price")) {
    auto rates = capabilities::codex_cost::rates{};
    for (auto const& [key, slot] : {std::pair{"input", &rates.input_}, std::pair{"cached_input", &rates.cached_input_},
                                    std::pair{"output", &rates.output_}}) {
      auto const* found = document->find_under("codex_price", model, key);
      if (found == nullptr) {
        return std::unexpected(std::format("{}: [codex_price.\"{}\"] has no {}", path.string(), model, key));
      }
      auto const number = found->kind_ == config::value_kind::decimal   ? found->decimal_
                          : found->kind_ == config::value_kind::integer ? static_cast<double>(found->integer_)
                                                                        : -1.0;
      if (!(number >= 0.0)) {
        return std::unexpected(
            std::format("{}:{}: [codex_price.\"{}\"] {} is a non-negative number of US dollars per million tokens", path.string(),
                        found->line_, model, key));
      }
      *slot = number;
    }
    if (auto const* day = document->find_under("codex_price", model, "as_of")) {
      if (day->kind_ != config::value_kind::string) {
        return std::unexpected(std::format("{}:{}: [codex_price.\"{}\"] as_of is a string", path.string(), day->line_, model));
      }
      rates.as_of_ = day->string_;
    }
    loaded.codex_.prices_.insert_or_assign(model, std::move(rates));
  }
  // `[pools]`: how much of each kind of work the machine carries at once.
  for (auto const& name : document->keys("pools")) {
    auto const* found = document->find("pools", name);
    if (!engine::store::valid_pool_name(name)) {
      return std::unexpected(std::format("{}:{}: [pools] {} is not a pool's name: 1 to 64 characters of a-z, 0-9, '_' and '-'",
                                         path.string(), found->line_, name));
    }
    if (found->kind_ != config::value_kind::integer || found->integer_ < 1 ||
        found->integer_ > static_cast<std::int64_t>(engine::store::max_pool_slots)) {
      return std::unexpected(std::format("{}:{}: [pools] {} is a capacity from 1 to {}", path.string(), found->line_, name,
                                         engine::store::max_pool_slots));
    }
    loaded.pools_.push_back({.name_ = name, .capacity_ = static_cast<std::uint32_t>(found->integer_)});
  }
  if (!std::ranges::contains(loaded.pools_, heavy_pool, &engine::store::pool_definition::name_)) {
    loaded.pools_.push_back({.name_ = std::string{heavy_pool}, .capacity_ = 1});
  }
  return loaded;
}

namespace {

// The settings, or the standard ones when `config.toml` cannot be read.
auto settings_or_standard() -> settings {
  if (auto loaded = load_settings()) {
    return std::move(*loaded);
  }
  auto const home = config::home();
  return settings{.home_       = home,
                  .database_   = (home / "data" / "centurion.db").string(),
                  .configured_ = false,
                  .idle_exit_  = on_demand_idle_exit,
                  .pools_      = {{.name_ = std::string{heavy_pool}, .capacity_ = 1}}};
}

// The database a `pool` command inside a run's step uses, when nothing else names one: the step's environment is
// closed, so its `HOME` holds no `config.toml` and no database of the daemon that runs it.
auto step_database(std::span<char const* const> argv) -> std::optional<std::string> {
  auto const set = [](char const* name) {
    auto const* value = std::getenv(name);
    return value != nullptr && *value != '\0';
  };
  auto index = std::size_t{1};
  while (index < argv.size()) {
    auto const valued = global_option(argv[index]);
    if (!valued) {
      break;
    }
    index += *valued ? 2 : 1;
  }
  auto const* named = std::getenv(std::string{pool_lease::database_variable}.c_str());
  if (index >= argv.size() || std::string_view{argv[index]} != "pool" || named == nullptr || *named == '\0' ||
      set("CENTURION_DATABASE") || set("CENTURION_HOME")) {
    return std::nullopt;
  }
  return std::string{named};
}

// Gives each call of a step the variables its commands need to take part in the pools of @p database: its name, and, for
// a step that holds slots, a lease of them. A call is never failed for them: one whose lease cannot be had goes on
// without, with a warning in the daemon's log.
auto pool_provider(std::filesystem::path const& database) -> pool_lease::provider {
  if (database == ":memory:") {
    return {};
  }
  return [path = std::filesystem::absolute(database).lexically_normal()](std::string_view activity_id) -> pool_lease::step {
    auto out           = pool_lease::step{};
    out.environment_   = {{std::string{pool_lease::database_variable}, path.string()}};
    auto const without = [](std::string_view why) {
      daemon_log.warn("a step has no pool lease", {engine::log::field::local("reason", why)});
    };
    auto opened = engine::store::database::open({.path_ = path, .create_ = false});
    if (!opened) {
      without(opened.error().message());
      return out;
    }
    auto const now   = std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
    auto       pools = engine::store::pool_repository{*opened}.list(now);
    if (!pools) {
      without(pools.error().message());
      return out;
    }
    auto what = pool_lease::record{.database_ = path.string(), .holdings_ = {}};
    for (auto const& pool : *pools) {
      auto slots = std::uint32_t{0};
      for (auto const& holder : pool.holders_) {
        if (holder.activity_id_ == activity_id) {
          slots += holder.slots_;
        }
      }
      if (slots != 0) {
        what.holdings_.push_back({.pool_ = pool.name_, .slots_ = slots});
      }
    }
    if (!what.holdings_.empty()) {
      auto made = pool_lease::lease::make(what);
      if (!made) {
        without(made.error());
        return out;
      }
      out.environment_.emplace_back(std::string{pool_lease::lease_variable}, made->path().string());
      out.lease_ = std::make_shared<pool_lease::lease>(std::move(*made));
    }
    return out;
  };
}

} // namespace

auto configured_pools() -> std::vector<engine::store::pool_definition> {
  return settings_or_standard().pools_;
}

auto global_defaults() -> process_defaults {
  auto const* named   = std::getenv(std::string{program_variable}.c_str());
  auto        command = std::string{named != nullptr && *named != '\0' ? std::string_view{named} : program};
  auto        chosen  = settings_or_standard();
  return process_defaults{.database_variable_ = "CENTURION_DATABASE",
                          .database_file_     = std::move(chosen.database_),
                          .daemon_command_    = {std::move(command)},
                          .daemon_idle_exit_  = chosen.idle_exit_,
                          .server_            = server_name()};
}

auto daemon_defaults() -> engine::commands::daemon_defaults {
  auto chosen = global_defaults();
  return engine::commands::daemon_defaults{.command_   = std::move(chosen.daemon_command_),
                                           .idle_exit_ = chosen.daemon_idle_exit_,
                                           .server_    = std::move(chosen.server_)};
}

environment::environment(std::span<char const* const> argv) : _database(resolve_database(argv)) {
}

auto environment::operator()(std::string_view name) const -> std::optional<std::string_view> {
  if (auto found = _process(name)) {
    return found;
  }
  if (name == "CENTURION_DATABASE") {
    return std::string_view{_database};
  }
  return std::nullopt;
}

auto choose_database(std::span<char const* const> argv) -> database_choice {
  constexpr auto flag   = std::string_view{"--database"};
  auto           chosen = std::optional<std::string>{};
  for (std::size_t index = 1; index < argv.size(); ++index) {
    auto const word = std::string_view{argv[index]};
    if (word == "--") {
      break;
    }
    if (word == flag && index + 1 < argv.size()) {
      chosen = std::string{argv[index + 1]};
      ++index;
    } else if (word.starts_with("--database=")) {
      chosen = std::string{word.substr(flag.size() + 1)};
    }
  }
  if (chosen) {
    return {std::move(*chosen), database_source::flag};
  }
  if (auto step = step_database(argv)) {
    return {std::move(*step), database_source::step};
  }
  auto        defaults    = global_defaults();
  auto const* environment = std::getenv(defaults.database_variable_.c_str());
  if (environment != nullptr && *environment != '\0') {
    return {std::string{environment}, database_source::environment};
  }
  auto const configured = settings_or_standard().configured_;
  return {std::move(defaults.database_file_), configured ? database_source::config : database_source::standard};
}

auto resolve_database(std::span<char const* const> argv) -> std::string {
  return choose_database(argv).path_;
}

auto select_database(std::span<char const* const> argv) -> std::expected<std::string, std::string> {
  auto choice = choose_database(argv);
  if (auto loaded = load_settings(); !loaded && choice.source_ != database_source::step) {
    // A sandbox around a step's command may not let it read the home, which it does not need.
    return std::unexpected(std::move(loaded.error()));
  }
  if (choice.source_ == database_source::config || choice.source_ == database_source::standard) {
    auto status = std::error_code{};
    std::filesystem::create_directories(std::filesystem::path{choice.path_}.parent_path(), status);
  }
  return std::move(choice.path_);
}

namespace {

// The `anthropic` vendor's settings: the key from the environment, read once here and never logged,
// and `[anthropic]` of `config.toml`, whose errors `select_database` has already reported.
auto anthropic_settings() -> capabilities::anthropic_turn::settings {
  auto out = capabilities::anthropic_turn::settings{};
  if (auto const* key = std::getenv("ANTHROPIC_API_KEY"); key != nullptr && *key != '\0') {
    out.api_key_ = std::string{key};
  }
  auto const loaded = settings_or_standard();
  if (loaded.anthropic_base_url_) {
    out.base_url_ = *loaded.anthropic_base_url_;
  }
  out.ca_bundle_ = loaded.anthropic_ca_bundle_;
  return out;
}

// Which attempt of its step an activity of @p database is running, or none when that cannot be read.
auto attempt_counter(std::filesystem::path const& database) -> std::function<std::optional<std::uint64_t>(std::string_view)> {
  if (database == ":memory:") {
    return {};
  }
  return [path = std::filesystem::absolute(database).lexically_normal()](
             std::string_view activity_id) -> std::optional<std::uint64_t> {
    auto opened = engine::store::database::open({.path_ = path, .create_ = false});
    if (!opened) {
      return std::nullopt;
    }
    auto const found = engine::store::activity_repository{*opened}.find(activity_id);
    if (!found || !*found) {
      return std::nullopt;
    }
    return (**found).attempt_count_;
  };
}

} // namespace

namespace {

// One composition for both: @p eval is empty for `centuriond`'s own.
auto compose_with(std::filesystem::path const& database, eval_runtime const* eval) -> std::expected<composition, std::string> {
  auto composed      = composition{};
  composed.executor_ = std::make_unique<engine::async::thread_executor>();
  auto extensions    = host::make_extensions(*composed.executor_);
  if (!extensions) {
    return std::unexpected(std::string{extensions.error().message()});
  }
  composed.extensions_ = std::move(*extensions);
  for (auto const add : {&host::add_agent_activity, &host::add_workspace_activity, &host::add_take_activity,
                         &host::add_store_activity, &host::add_store_read_activity, &host::add_store_document_activity,
                         &host::add_read_file_activity, &host::add_turn_activity, &host::add_publish_activity}) {
    if (auto added = add(*composed.extensions_); !added) {
      return std::unexpected(std::string{added.error().message()});
    }
  }
  // One set of agent settings serves `agent.run`, `workspace.changes` and the root-run worktree of `process.exec`, so the three
  // name one directory. The store's file is derived from @p database.
  auto agent        = capabilities::agent_run::options{};
  agent.codex_cost_ = settings_or_standard().codex_;
  auto const pools  = pool_provider(database);
  agent.pools_      = pools;
  if (eval == nullptr) {
    composed.options_ = host::runtime_options(database, composed.extensions_, agent, {}, anthropic_settings());
    // The models a start chose, and the run it resumes from, apply to every call of a run's tree.
    auto const where = store::environment_location(database);
    if (auto installed = host::resume::install(
            composed.options_,
            {.engine_database_ = database, .store_file_ = where, .identity_ = store::identity_of(database), .agent_ = agent});
        !installed) {
      return std::unexpected(std::move(installed.error()));
    }
  } else {
    // An eval's store is its own file, never the one `CENTURION_STORE` names.
    auto store      = capabilities::store_capability::options{};
    store.file_     = eval->store_file_;
    store.children_ = eval->children_;
    if (eval->replay_) {
      auto recordings = host::recording::file{};
      if (std::error_code missing; std::filesystem::exists(eval->recordings_, missing)) {
        auto loaded = host::recording::load(eval->recordings_);
        if (!loaded) {
          return std::unexpected(loaded.error());
        }
        recordings = std::move(*loaded);
      }
      composed.options_ = host::replay_runtime_options(
          database, composed.extensions_, std::make_shared<host::recording::file const>(std::move(recordings)), agent, store);
    } else {
      composed.options_ = host::runtime_options(database, composed.extensions_, agent, store, anthropic_settings());
      if (!eval->models_.empty()) {
        for (auto& each : composed.options_.capabilities_) {
          if (each->descriptor().name_ != "turn.call") {
            continue;
          }
          auto declared = capability::require_declared(each);
          if (!declared) {
            return std::unexpected(std::move(declared.error()));
          }
          each = host::model_override::wrap(std::move(*declared), eval->models_);
        }
      }
    }
  }
  // `process.exec`, `clock` and `centurion.check@1`, added to what the options hold.
  if (auto installed = process::install(
          *composed.extensions_, composed.options_,
          {.worktree_for_root_run_ = host::worktree_resolver(agent), .pools_ = pools, .attempt_of_ = attempt_counter(database)});
      !installed) {
    return std::unexpected(std::string{installed.error().message()});
  }
  // An eval's database is its own, so nothing else sets its pools. `centuriond`'s are set where its work is run.
  if (eval != nullptr) {
    composed.options_.pools_ = configured_pools();
  }
  // `centurion.review@1` over `spec.review`, which acts through the runtime `serve` binds.
  if (auto added = add_review(*composed.extensions_, composed.options_); !added) {
    return std::unexpected(std::move(added.error()));
  }
  // Every capability call gets its span, and the agent, session and snapshot calls their metrics and logs.
  if (auto observed = capabilities::telemetry::observe_all(composed.options_.capabilities_); !observed) {
    return std::unexpected(std::move(observed.error()));
  }
  return composed;
}

} // namespace

auto compose(std::filesystem::path const& database) -> std::expected<composition, std::string> {
  return compose_with(database, nullptr);
}

auto compose_eval(std::filesystem::path const& database, eval_runtime const& eval) -> std::expected<composition, std::string> {
  return compose_with(database, &eval);
}

auto serve_options(std::filesystem::path const& database) -> engine::transport::serve_options {
  auto options            = engine::transport::serve_options{};
  options.operations_     = operations(database);
  options.direct_actions_ = false;
  options.server_         = server_name();
  return options;
}

application::application(engine::runtime::runtime_options base) : _base(std::move(base)) {
}

auto application::run(std::span<char const* const> argv, std::ostream& out, std::ostream& err) const -> int {
  if (auto const refused = refused_beside_restore<command_tree>(argv)) {
    err << *refused << '\n';
    return 1;
  }
  auto       host      = engine::commands::session{_base, out, err, daemon_defaults()};
  auto const lookup    = environment{argv};
  auto       options   = host.run_options();
  options.environment_ = lookup;
  auto const table =
      engine::commands::handlers_of<command_tree>(etcli::on<"">(engine::commands::group(host)), serve_handlers(host));
  return etcli::run(command_tree, table, etcli::borrowed_arguments::from_process(static_cast<int>(argv.size()), argv.data()),
                    options);
}

auto make_application(engine::runtime::runtime_options const& base) -> std::expected<application, std::string> {
  return application{base};
}

auto serve_arguments(std::span<char const* const> argv) -> std::vector<std::string> {
  auto words = std::vector<std::string>(argv.begin(), argv.end());
  auto index = std::size_t{1};
  while (index < words.size()) {
    auto const valued = global_option(words[index]);
    if (!valued) {
      break;
    }
    index += *valued ? 2 : 1;
  }
  if (index < words.size() && words[index] == "serve") {
    return words;
  }
  words.insert(words.begin() + static_cast<std::ptrdiff_t>(std::min(index, words.size())), "serve");
  return words;
}

} // namespace centurion::daemon
