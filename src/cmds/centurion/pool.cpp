/// @file
/// @brief `centurion pool run`: runs a command line outside any run with slots of a pool.
///
/// The command asks the daemon for the slots and never opens the database, so the pools have one owner. It starts a
/// daemon when none serves, and runs nothing without its slots. While the command line runs it keeps the connection,
/// which is what holds the slots, and a lease that a `pool run` inside it reads. Nothing is written to stdout here: it
/// is the command line's.
module;
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

/// The process environment, which the command line gets as it is.
extern char** environ;

module centurion.cmd.centurion.application;

import std;
import centurion.daemon;
import centurion.engine.client;
import centurion.engine.commands;
import centurion.engine.commands.handlers.shared;
import centurion.engine.json;
import centurion.engine.store;
import centurion.engine.wire;
import centurion.pool_lease;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
namespace client = engine::client;
namespace json   = engine::json;
namespace fs     = std::filesystem;
using namespace std::chrono_literals;

// The statuses of a command line that was not run, apart from any the command line itself would usually give, as
// `env` and `timeout` use them.
constexpr auto status_no_slot      = 125;
constexpr auto status_not_runnable = 126;
constexpr auto status_not_found    = 127;

// How often a waiting command asks for its turn, a running one whether it still holds its slots, and either whether its
// child ended.
constexpr auto wait_poll  = 200ms;
constexpr auto held_poll  = 500ms;
constexpr auto child_poll = 20ms;
// How often the daemon may be lost while waiting, one after the other, before the command gives up.
constexpr auto max_reconnects = 3;

// The signals passed on to the command line.
constexpr auto passed_signals = std::array<int, 6>{SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGUSR1, SIGUSR2};

std::atomic<pid_t> child_process{0};
std::atomic<int>   held_back{0};

// A terminal sends its interrupt, quit and hang-up to the whole foreground group, which the command line is in: passing
// them on as well would deliver them twice, and a second interrupt means "force" to many programs.
auto from_the_terminal(int signal) -> bool {
  if (signal != SIGINT && signal != SIGQUIT && signal != SIGHUP) {
    return false;
  }
  auto const terminal = ::open("/dev/tty", O_RDONLY | O_NOCTTY | O_CLOEXEC);
  if (terminal < 0) {
    return false;
  }
  auto const foreground = ::tcgetpgrp(terminal) == ::getpgrp();
  ::close(terminal);
  return foreground;
}

extern "C" auto centurion_pool_pass_on(int signal) -> void {
  auto const saved = errno;
  auto const child = child_process.load();
  if (child == 0) {
    held_back.store(signal);
  } else if (!from_the_terminal(signal)) {
    static_cast<void>(::kill(child, signal));
  }
  errno = saved;
}

auto say(engine::commands::context& invocation, std::string_view line) -> void {
  invocation.err_ << "centurion: " << line << '\n';
  invocation.err_.flush();
}

auto same_database(fs::path const& left, fs::path const& right) -> bool {
  auto       error = std::error_code{};
  auto const one   = fs::weakly_canonical(left, error);
  auto const two   = error ? fs::path{} : fs::weakly_canonical(right, error);
  return !error && one == two;
}

// The lease this process's starter names, if any.
auto named_lease() -> std::string {
  auto const* named = std::getenv(std::string{pool_lease::lease_variable}.c_str());
  return named == nullptr ? std::string{} : std::string{named};
}

// What the holders above this process hold of @p database's pools, by the leases that are still kept.
auto inherited(fs::path const& database) -> std::vector<pool_lease::holding> {
  auto const named = named_lease();
  if (named.empty()) {
    return {};
  }
  return pool_lease::holdings(named, [&](std::string_view of) { return same_database(of, database); });
}

// Runs the command line with this process's environment, @p lease named in it, and waits for it, calling @p between now
// and then. Returns its status: 128 and the signal's number when a signal ended it.
auto run_command(engine::commands::context& invocation, std::vector<std::string> words, std::optional<fs::path> const& lease,
                 std::function<void()> const& between) -> int {
  auto       variables = std::vector<std::string>{};
  auto const prefix    = std::string{pool_lease::lease_variable} + "=";
  for (auto** each = environ; *each != nullptr; ++each) {
    if (!lease || !std::string_view{*each}.starts_with(prefix)) {
      variables.emplace_back(*each);
    }
  }
  if (lease) {
    variables.push_back(prefix + lease->string());
  }
  auto argv = std::vector<char*>{};
  auto envp = std::vector<char*>{};
  for (auto& word : words) {
    argv.push_back(word.data());
  }
  for (auto& variable : variables) {
    envp.push_back(variable.data());
  }
  argv.push_back(nullptr);
  envp.push_back(nullptr);

  // Blocked until the child's id is known, so that none is lost; the child gets the mask this process had. A signal this
  // process was started with ignored stays ignored, in both.
  auto block  = ::sigset_t{};
  auto before = ::sigset_t{};
  sigemptyset(&block);
  for (auto const signal : passed_signals) {
    sigaddset(&block, signal);
  }
  ::pthread_sigmask(SIG_BLOCK, &block, &before);
  child_process.store(0);
  held_back.store(0);
  auto defaults = ::sigset_t{};
  sigemptyset(&defaults);
  for (auto const signal : passed_signals) {
    struct sigaction current{};
    if (::sigaction(signal, nullptr, &current) == 0 && current.sa_handler != SIG_IGN) {
      struct sigaction action{};
      action.sa_handler = &centurion_pool_pass_on;
      action.sa_flags   = SA_RESTART;
      sigemptyset(&action.sa_mask);
      ::sigaction(signal, &action, nullptr);
      sigaddset(&defaults, signal);
    }
  }
  auto attributes = ::posix_spawnattr_t{};
  ::posix_spawnattr_init(&attributes);
  ::posix_spawnattr_setsigmask(&attributes, &before);
  ::posix_spawnattr_setsigdefault(&attributes, &defaults);
  ::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
  auto       child  = ::pid_t{};
  auto const failed = ::posix_spawnp(&child, argv.front(), nullptr, &attributes, argv.data(), envp.data());
  ::posix_spawnattr_destroy(&attributes);
  if (failed == 0) {
    child_process.store(child);
    if (auto const early = held_back.exchange(0); early != 0) {
      static_cast<void>(::kill(child, early));
    }
  }
  ::pthread_sigmask(SIG_SETMASK, &before, nullptr);
  if (failed != 0) {
    say(invocation, std::format("cannot run {}: {}", words.front(), std::strerror(failed)));
    return failed == ENOENT ? status_not_found : status_not_runnable;
  }
  auto status = 0;
  while (true) {
    auto const ended = ::waitpid(child, &status, WNOHANG);
    if (ended == child) {
      break;
    }
    if (ended < 0 && errno != EINTR) {
      say(invocation, std::format("cannot wait for {}: {}", words.front(), std::strerror(errno)));
      return status_not_runnable;
    }
    between();
    std::this_thread::sleep_for(child_poll);
  }
  child_process.store(0);
  return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
}

// The daemon that serves the database, started when none does. A step of a run never starts one: its closed environment
// is not one a daemon could run other work in.
auto reach_daemon(engine::commands::context& invocation, bool in_step) -> std::expected<client::connection, std::string> {
  auto const database = invocation.options_.database_.path_;
  auto const connect =
      client::connect_options{.scope_   = engine::wire::valid_scope(invocation.principal_) ? invocation.principal_ : "default",
                              .client_  = "centurion-pool",
                              .timeout_ = 5s};
  auto const join  = in_step || invocation.daemon_.mode_ != engine::commands::daemon_mode::automatic;
  auto       found = join ? client::connection::open(client::daemon_socket(database), connect)
                          : client::start_or_join({.database_  = database,
                                                   .command_   = engine::commands::handlers::daemon_command(invocation),
                                                   .idle_exit_ = invocation.daemon_.idle_exit_,
                                                   .wait_      = invocation.daemon_.wait_,
                                                   .schema_    = engine::store::schema_version(),
                                                   .connect_   = connect});
  if (!found) {
    return std::unexpected(std::format("no daemon serves {}{}: {}", database.string(),
                                       join ? ", and this command starts none" : "", found.error().message()));
  }
  // A daemon of another schema is told apart before it is asked for a slot: the command could not read what follows.
  if (join) {
    auto const compatible = client::check_compatible(
        *found, client::start_options{.database_ = database, .command_ = {}, .schema_ = engine::store::schema_version()});
    if (!compatible) {
      return std::unexpected(std::string{compatible.error().message()});
    }
  }
  if (!std::ranges::contains(found->welcome().ops_, std::string{"pool.acquire"})) {
    return std::unexpected(std::format("the daemon that serves {} is older than this command and has no pools: stop it with "
                                       "`centurion serve stop`",
                                       database.string()));
  }
  return std::move(*found);
}

auto text_of(json::value object, std::string_view key) -> std::string {
  return object.at_key(key).and_then([](json::value item) { return item.get<std::string>(); }).value_or("");
}

auto request_args(std::string_view id) -> std::string {
  return json::writer{}.begin_object().key("request_id").value(id).end_object().finish().value_or("{}");
}

// Who holds the slots of @p pool and how many wait for them, in one line; empty when the daemon doesn't say.
auto behind(client::connection& daemon, std::string_view pool) -> std::string {
  auto reply    = daemon.call("pool.list", "{}", 5s);
  auto document = reply ? json::document::parse(*reply) : json::document::parse("{}");
  if (!document) {
    return {};
  }
  auto pools = document->at_key("pools").and_then([](json::value found) { return found.get_array(); });
  if (!pools) {
    return {};
  }
  for (auto const each : *pools) {
    if (text_of(each, "name") != pool) {
      continue;
    }
    auto holders = std::string{};
    if (auto listed = each.at_key("holders").and_then([](json::value found) { return found.get_array(); })) {
      for (auto const holder : *listed) {
        auto const run = text_of(holder, "run_id");
        holders +=
            std::format("{}{} since {}", holders.empty() ? "" : ", ",
                        run.empty() ? std::format("\"{}\"", text_of(holder, "label")) : std::format("a step of run {}", run),
                        text_of(holder, "since"));
      }
    }
    auto waiting = std::size_t{0};
    if (auto listed = each.at_key("waiters").and_then([](json::value found) { return found.get_array(); })) {
      for (auto const waiter : *listed) {
        static_cast<void>(waiter);
        ++waiting;
      }
    }
    return std::format("held by {}{}", holders.empty() ? std::string{"nothing"} : holders,
                       waiting > 1 ? std::format("; {} others in line", waiting - 1) : std::string{});
  }
  return {};
}

// Slots held through the daemon: the connection that keeps them, and the request's id.
struct slots {
  client::connection daemon_;
  std::string        id_;
};

// Waits in line for the slots, saying behind whom. A daemon that goes away while the command waits is replaced by the
// next, and the command joins its line.
auto take(engine::commands::context& invocation, bool in_step, std::string_view pool, std::uint32_t count,
          std::string const& label) -> std::expected<slots, std::string> {
  auto args = json::writer{};
  args.begin_object().key("label").value(label).key("uses").begin_object().key(pool).value(std::uint64_t{count});
  args.end_object().end_object();
  auto const request = args.finish();
  if (!request) {
    return std::unexpected(std::string{request.error().message()});
  }
  auto said = std::string{};
  auto lost = 0;
  while (true) {
    auto daemon = reach_daemon(invocation, in_step);
    if (!daemon) {
      return std::unexpected(daemon.error());
    }
    auto answer = daemon->call("pool.acquire", *request);
    while (answer) {
      auto document = json::document::parse(*answer);
      if (!document) {
        return std::unexpected("the daemon's answer is not JSON");
      }
      auto id = text_of(document->root(), "request_id");
      if (text_of(document->root(), "state") == "held") {
        return slots{.daemon_ = std::move(*daemon), .id_ = std::move(id)};
      }
      lost = 0;
      if (auto now = behind(*daemon, pool); !now.empty() && now != said) {
        say(invocation, std::format("waiting for a slot of pool {}, {}", pool, now));
        said = std::move(now);
      }
      std::this_thread::sleep_for(wait_poll);
      answer = daemon->call("pool.status", request_args(id));
    }
    auto const& error = answer.error();
    auto const  gone  = error.code() == client::error_code::closed || error.code() == client::error_code::connect ||
                        error.code() == client::error_code::unavailable || error.code() == client::error_code::timeout;
    if (!gone || ++lost > max_reconnects) {
      return std::unexpected(std::format("pool {}: {}", pool, error.message()));
    }
    say(invocation, "lost the daemon while waiting; asking again");
    std::this_thread::sleep_for(wait_poll);
  }
}

} // namespace

/// Warns that a command that waits for a run holds slots of pools.
/// @param invocation The context.
auto warn_waiting_in_holder(engine::commands::context& invocation) -> void {
  auto       error    = std::error_code{};
  auto const database = fs::absolute(invocation.options_.database_.path_, error).lexically_normal();
  auto       held     = std::map<std::string, std::uint64_t>{};
  for (auto const& each : inherited(database)) {
    held[each.pool_] += each.slots_;
  }
  if (held.empty()) {
    return;
  }
  // The capacities the database has now; a pool it cannot tell of may have slots left.
  auto sizes = std::map<std::string, std::uint64_t>{};
  if (auto opened = engine::store::database::open({.path_ = database, .create_ = false})) {
    auto const now = std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
    if (auto pools = engine::store::pool_repository{*opened}.list(now)) {
      for (auto const& pool : *pools) {
        sizes[pool.name_] = pool.capacity_;
      }
    }
  }
  for (auto const& [pool, slots] : held) {
    auto const capacity = sizes.find(pool);
    say(invocation,
        capacity != sizes.end() && slots >= capacity->second
            ? std::format("warning: this waits for a run while holding pool {}, all of it; a step of the run that uses the pool "
                          "waits for this command's slot, and then neither ends",
                          pool)
            : std::format("warning: this waits for a run while holding pool {}; a step of the run that uses the pool may wait "
                          "for a slot of it",
                          pool));
  }
}

/// Runs `pool run`. The status the process ends with is left in `args.status_`.
/// @param invocation The context.
/// @param args The command's values.
/// @return `usage` for a wrong command line, else `ok`.
auto pool_run(engine::commands::context& invocation, pool_run_arguments const& args) -> engine::commands::exit_code {
  auto const pool = args.pool_.value_or("heavy");
  if (args.command_->empty()) {
    invocation.failure_ = "error: give the command line after --, as in: centurion pool run -- make test";
    return exit_code::usage;
  }
  if (!engine::store::valid_pool_name(pool)) {
    invocation.failure_ = "error: --pool is 1 to 64 characters of a-z, 0-9, '_', '.' and '-'";
    return exit_code::usage;
  }
  if (args.slots_ < 1 || args.slots_ > engine::store::max_pool_slots) {
    invocation.failure_ = std::format("error: --slots is from 1 to {}", engine::store::max_pool_slots);
    return exit_code::usage;
  }
  auto const  count    = static_cast<std::uint32_t>(args.slots_);
  auto        error    = std::error_code{};
  auto const  database = fs::absolute(invocation.options_.database_.path_, error).lexically_normal();
  auto const* step     = std::getenv(std::string{pool_lease::database_variable}.c_str());
  auto const  in_step  = step != nullptr && same_database(step, database);

  // Inside a holder of the pool's slots, asking again would wait for them for ever.
  auto const above = inherited(database);
  if (auto const held = std::ranges::find(above, pool, &pool_lease::holding::pool_); held != above.end()) {
    if (held->slots_ < count) {
      say(invocation, std::format("this runs with the {} of pool {} that its starter holds, not the {} asked for", held->slots_,
                                  pool, count));
    }
    *args.status_ = run_command(invocation, *args.command_, std::nullopt, [] {});
    return exit_code::ok;
  }

  auto taken = take(invocation, in_step, pool, count, pool_lease::label_of(*args.command_));
  if (!taken) {
    say(invocation, std::format("{}; the command was not run", taken.error()));
    *args.status_ = status_no_slot;
    return exit_code::ok;
  }
  auto const parent  = named_lease();
  auto       lease   = pool_lease::lease::make({.database_ = database.string(),
                                                .holdings_ = {{.pool_ = std::string{pool}, .slots_ = count}},
                                                .parent_   = pool_lease::read(parent) ? parent : std::string{}});
  auto       written = std::optional<fs::path>{};
  if (lease) {
    written = lease->path();
  } else {
    // The lease only spares a `pool run` inside the command from waiting for these slots: the command runs without it.
    say(invocation,
        std::format("warning: {}; a pool run of pool {} inside this command would wait for ever", lease.error(), pool));
  }
  auto held     = true;
  auto asked    = std::chrono::steady_clock::now();
  *args.status_ = run_command(invocation, *args.command_, written, [&] {
    if (!held || std::chrono::steady_clock::now() - asked < held_poll) {
      return;
    }
    asked       = std::chrono::steady_clock::now();
    auto answer = taken->daemon_.call("pool.status", request_args(taken->id_), 5s);
    // A daemon that is slow to answer still holds the request.
    if ((!answer && answer.error().code() != client::error_code::timeout) || (answer && !answer->contains("\"held\""))) {
      held = false;
      if (lease) {
        // Kept, without its slots: a `pool run` further in finds the holders above this one through it.
        lease->drop_slots();
      }
      say(invocation,
          std::format("warning: the slot of pool {} is lost ({}); the command goes on, and other work of the pool "
                      "may run beside it",
                      pool, answer ? std::string{"the daemon no longer has it"} : std::string{answer.error().message()}));
    }
  });
  if (held) {
    static_cast<void>(taken->daemon_.call("pool.release", request_args(taken->id_), 5s));
  }
  return exit_code::ok;
}

} // namespace centurion::cmd::centurion
