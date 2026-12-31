/// @file
/// @brief The `process.exec` capability.
module;

#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

module centurion.process.exec;

import std;
import centurion.capability;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.store;
import centurion.pool_lease;
import centurion.process.grants;
import centurion.supervisor;

namespace centurion::process::exec {
namespace {

namespace async = engine::async;
namespace cap   = engine::capability;
namespace json  = engine::json;
namespace fs    = std::filesystem;
namespace sup   = centurion::supervisor;
using namespace std::chrono_literals;

constexpr auto max_stdin_bytes = std::size_t{1U << 20U};
constexpr auto max_argv_count  = std::size_t{256};
constexpr auto max_argv_bytes  = std::size_t{256U << 10U};
constexpr auto max_env_bytes   = std::size_t{64U << 10U};
/// The least number the working directory's descriptor takes where the process may have that many. A command keeps it,
/// and a shell's own redirections take the low ones.
constexpr auto kept_descriptor = 100;
/// How long a first attempt waits for a folder somebody holds alone, as one does who only asks whether it is free.
constexpr auto asking_wait = 2s;
/// How often a held call looks again.
constexpr auto lock_poll = 20ms;

/// One open directory, closed when it goes.
class directory {
  int _fd{-1};

public:
  directory() = default;
  explicit directory(int fd) : _fd(fd) {
  }
  directory(directory const&)                    = delete;
  auto operator=(directory const&) -> directory& = delete;
  directory(directory&& other) noexcept : _fd(std::exchange(other._fd, -1)) {
  }
  auto operator=(directory&& other) noexcept -> directory& {
    if (this != &other) {
      if (_fd >= 0) {
        ::close(_fd);
      }
      _fd = std::exchange(other._fd, -1);
    }
    return *this;
  }
  ~directory() {
    if (_fd >= 0) {
      ::close(_fd);
    }
  }
  [[nodiscard]] auto get() const noexcept -> int {
    return _fd;
  }
};

/// What the input asked for, copied out of the input's document.
struct call_input {
  std::vector<std::string>                         argv_;
  std::string                                      cwd_{"."};
  std::vector<std::pair<std::string, std::string>> env_;
  std::optional<std::string>                       stdin_;
  std::optional<std::uint64_t>                     deadline_ms_;
  std::optional<std::uint64_t>                     output_bytes_;
  bool                                             keep_end_{false};
  bool                                             hold_folder_{false};
};

auto read_input(json::value input) -> std::expected<call_input, cap::capability_failure> {
  auto const bad = [](std::string message) {
    return std::unexpected(centurion::capability::failure("invalid_input", std::move(message)));
  };
  auto const object = input.get_object();
  if (!object) {
    return bad("the input of process.exec must be an object");
  }
  auto result   = call_input{};
  auto has_argv = false;
  for (auto const member : *object) {
    if (member.key_ == "argv") {
      auto const array = member.value_.get_array();
      if (!array || array->size() < 1 || array->size() > max_argv_count) {
        return bad(std::format("argv must hold 1 to {} strings", max_argv_count));
      }
      auto total = std::size_t{};
      for (auto const item : *array) {
        auto const text = item.get<std::string_view>();
        if (!text || text->contains('\0')) {
          return bad("argv holds a value that is not a string without NUL");
        }
        total += text->size();
        result.argv_.emplace_back(*text);
      }
      if (total > max_argv_bytes) {
        return bad(std::format("argv is longer than {} bytes", max_argv_bytes));
      }
      has_argv = true;
    } else if (member.key_ == "cwd") {
      auto const text = member.value_.get<std::string_view>();
      if (!text || text->empty() || text->contains('\0')) {
        return bad("cwd must be a non-empty relative path");
      }
      result.cwd_ = std::string{*text};
    } else if (member.key_ == "env") {
      auto const names = member.value_.get_object();
      if (!names) {
        return bad("env must be an object of strings");
      }
      auto total = std::size_t{};
      for (auto const entry : *names) {
        auto const value = entry.value_.get<std::string_view>();
        if (!value || value->contains('\0') || !grants::valid_env_name(entry.key_)) {
          return bad("env must map variable names to strings without NUL");
        }
        total += entry.key_.size() + value->size();
        result.env_.emplace_back(std::string{entry.key_}, std::string{*value});
      }
      if (total > max_env_bytes) {
        return bad(std::format("env is longer than {} bytes", max_env_bytes));
      }
    } else if (member.key_ == "stdin") {
      auto const text = member.value_.get<std::string_view>();
      if (!text || text->size() > max_stdin_bytes) {
        return bad(std::format("stdin must be a string of at most {} bytes", max_stdin_bytes));
      }
      result.stdin_ = std::string{*text};
    } else if (member.key_ == "deadline_ms") {
      auto const number = member.value_.get<std::uint64_t>();
      if (!number || *number < 1) {
        return bad("deadline_ms must be a positive integer");
      }
      result.deadline_ms_ = *number;
    } else if (member.key_ == "output_bytes") {
      auto const number = member.value_.get<std::uint64_t>();
      if (!number || *number < 1) {
        return bad("output_bytes must be a positive integer");
      }
      result.output_bytes_ = *number;
    } else if (member.key_ == "output_keep") {
      auto const text = member.value_.get<std::string_view>();
      if (!text || (*text != "start" && *text != "end")) {
        return bad("output_keep must be \"start\" or \"end\"");
      }
      result.keep_end_ = *text == "end";
    } else if (member.key_ == "hold_folder") {
      auto const flag = member.value_.get<bool>();
      if (!flag) {
        return bad("hold_folder must be true or false");
      }
      result.hold_folder_ = *flag;
    } else {
      return bad(std::format("the input has the unknown key '{}'", member.key_));
    }
  }
  if (!has_argv) {
    return bad("the input must give argv");
  }
  return result;
}

/// Whether @p path lies inside @p root, compared component by component, so `/wt2` is not inside `/wt`.
auto inside(fs::path const& root, fs::path const& path) -> bool {
  auto const [root_end, path_end] = std::ranges::mismatch(root, path);
  static_cast<void>(path_end);
  return root_end == root.end();
}

/// The call's working directory: open, and where it is.
struct working_directory {
  directory open_;
  fs::path  path_;
};

/// Opens the call's working directory for the child to `fchdir` on, after checking it lies inside the worktree.
auto open_cwd(fs::path const& worktree, std::string_view cwd) -> std::expected<working_directory, cap::capability_failure> {
  auto const outside = [&] {
    return std::unexpected(
        centurion::capability::failure("cwd_outside_worktree", std::format("cwd {} is not inside the worktree", cwd)));
  };
  auto const relative = fs::path{cwd};
  if (relative.is_absolute() || relative.has_root_name() || relative.has_root_directory()) {
    return outside();
  }
  if (*relative.lexically_normal().begin() == "..") {
    return outside();
  }
  auto error    = std::error_code{};
  auto resolved = fs::canonical(worktree / relative, error);
  if (error) {
    return std::unexpected(centurion::capability::failure("invalid_input", std::format("cwd {} does not exist", cwd)));
  }
  if (!inside(worktree, resolved)) {
    return outside();
  }
  auto const opened = ::open(resolved.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (opened < 0) {
    return std::unexpected(
        centurion::capability::failure("invalid_input", std::format("cwd {} is not a directory that can be opened", cwd)));
  }
  // The child's descriptors 0 to 2 are the pipes: keep this one clear of them.
  auto moved = ::fcntl(opened, F_DUPFD_CLOEXEC, kept_descriptor);
  if (moved < 0) {
    moved = ::fcntl(opened, F_DUPFD_CLOEXEC, 3);
  }
  ::close(opened);
  if (moved < 0) {
    return std::unexpected(centurion::capability::failure("supervisor_error", "cannot keep the working directory open"));
  }
  return working_directory{.open_ = directory{moved}, .path_ = std::move(resolved)};
}

/// How one call holds its folder.
struct hold {
  std::function<int(int, int)> const& lock_; // `flock`, when empty
  int                                 descriptor_;
  /// Whether an earlier attempt of the step may have left a command at work: then nobody else may hold the folder.
  bool                                  alone_;
  std::chrono::steady_clock::time_point until_;
  std::stop_token                       stop_;

  /// Whether the lock was had: `false` when somebody else holds the folder.
  [[nodiscard]] auto take(int operation) const -> std::expected<bool, cap::capability_failure> {
    while (true) {
      auto const done = lock_ ? lock_(descriptor_, operation | LOCK_NB) : ::flock(descriptor_, operation | LOCK_NB);
      if (done == 0) {
        return true;
      }
      auto const error = errno;
      if (error == EWOULDBLOCK) {
        return false;
      }
      if (error != EINTR) {
        return std::unexpected(centurion::capability::failure(
            "folder_lock_failed",
            std::format("the folder cannot be held, so the command does not run: {}", std::strerror(error))));
      }
    }
  }
};

/// Takes the shared lock that says a command works in this folder, waiting for it until `hold::until_`. The command
/// inherits the descriptor, so the lock lasts until the last process that kept it ends, also after Centurion was killed.
/// Whoever wants the folder alone takes the exclusive lock. A later attempt takes that one first, so it never starts
/// beside a command of an earlier one.
auto hold_folder(hold const& asked) -> std::expected<void, cap::capability_failure> {
  while (true) {
    if (asked.alone_) {
      auto const free = asked.take(LOCK_EX);
      if (!free) {
        return std::unexpected(free.error());
      }
      if (!*free) {
        if (std::chrono::steady_clock::now() >= asked.until_) {
          return std::unexpected(centurion::capability::failure(
              "folder_in_use", "another program still holds the folder: the command of an earlier attempt of this step may "
                               "still run, and a later attempt never starts beside it"));
        }
        if (asked.stop_.stop_requested()) {
          return std::unexpected(centurion::capability::failure("cancelled", "the call was cancelled while it waited"));
        }
        std::this_thread::sleep_for(lock_poll);
        continue;
      }
    }
    // Changing a lock is not one step, so this may find the folder taken again.
    auto const shared = asked.take(LOCK_SH);
    if (!shared) {
      return std::unexpected(shared.error());
    }
    if (*shared) {
      return {};
    }
    if (std::chrono::steady_clock::now() >= asked.until_) {
      return std::unexpected(centurion::capability::failure(
          "folder_in_use", "another program holds the folder the command would run in for itself"));
    }
    if (asked.stop_.stop_requested()) {
      return std::unexpected(centurion::capability::failure("cancelled", "the call was cancelled while it waited"));
    }
    std::this_thread::sleep_for(lock_poll);
  }
}

/// Whether the folder held by @p descriptor is still the one at @p path: it may have been removed or replaced while the
/// call waited for it.
auto same_folder(int descriptor, fs::path const& path) -> std::expected<void, cap::capability_failure> {
  struct stat held{};
  struct stat there{};
  if (::fstat(descriptor, &held) != 0 || ::stat(path.c_str(), &there) != 0 || held.st_dev != there.st_dev ||
      held.st_ino != there.st_ino) {
    return std::unexpected(centurion::capability::failure(
        "folder_replaced", "the folder was removed or replaced while the call waited for it, so the command does not run"));
  }
  return {};
}

/// The file a script's entry names in the folder a command runs in, as the folder is at this call.
auto find_script(fs::path const& folder, fs::path const& script) -> std::expected<fs::path, cap::capability_failure> {
  auto const refused = [&](std::string_view code, std::string_view why) {
    return std::unexpected(centurion::capability::failure(std::string{code}, std::format("{} {}", script.string(), why)));
  };
  auto error = std::error_code{};
  auto real  = fs::canonical(folder / script, error);
  if (error) {
    return refused("script_missing", "is not in the folder the command runs in");
  }
  if (!inside(folder, real)) {
    return refused("script_outside_folder", "leads out of the folder the command runs in");
  }
  if (!fs::is_regular_file(real, error) || ::access(real.c_str(), X_OK) != 0) {
    return refused("script_not_executable", "is not an executable file");
  }
  // The whole path, as for a program the grant names by its own: a folder inside a vendor's package is the vendor's too.
  if (grants::is_vendor_agent_path(real)) {
    return refused("program_not_granted", "leads to a vendor agent: claude and codex run through session.run only");
  }
  return real;
}

/// The directory that is the root run's `HOME`: beside the run's worktree, named after the root run, made empty and private on
/// the run's first call and kept for its later ones. It is never the daemon's own `HOME`.
auto run_home(fs::path const& worktree) -> std::expected<fs::path, cap::capability_failure> {
  auto const failed = [](std::string message) {
    return std::unexpected(centurion::capability::failure("home_unavailable", std::move(message)));
  };
  auto const home  = worktree.parent_path() / (worktree.filename().string() + ".home");
  auto       error = std::error_code{};
  if (!fs::exists(home.parent_path(), error)) {
    if (fs::create_directories(home.parent_path(), error); error) {
      return failed(std::format("cannot make {}: {}", home.parent_path().string(), error.message()));
    }
    if (::chmod(home.parent_path().c_str(), 0700) != 0) {
      return failed(std::format("cannot make {} private: {}", home.parent_path().string(), std::strerror(errno)));
    }
  }
  if (::mkdir(home.c_str(), 0700) != 0 && errno != EEXIST) {
    return failed(std::format("cannot make the run's home {}: {}", home.string(), std::strerror(errno)));
  }
  // A home that was there is checked: a directory of this user's own, not a link, and private.
  struct stat info{};
  if (::lstat(home.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != ::geteuid()) {
    return failed(std::format("{} is not a directory of this user's own", home.string()));
  }
  if ((info.st_mode & 07777) != 0700 && ::chmod(home.c_str(), 0700) != 0) {
    return failed(std::format("cannot make {} private: {}", home.string(), std::strerror(errno)));
  }
  return home;
}

auto write_stream(json::writer& writer, std::string_view key, sup::stream_text const& stream) -> void {
  writer.key(key)
      .begin_object()
      .key("text")
      .value(stream.text_)
      .key("truncated")
      .value(stream.truncated_)
      .key("lossy")
      .value(stream.lossy_)
      .key("bytes")
      .value(stream.bytes_)
      .end_object();
}

auto make_result(sup::outcome const& outcome) -> cap::call_outcome {
  auto writer = json::writer{};
  writer.begin_object().key("exit_status");
  if (outcome.exit_status_) {
    writer.value(static_cast<std::int64_t>(*outcome.exit_status_));
  } else {
    writer.null();
  }
  writer.key("signal");
  if (outcome.signal_) {
    writer.value(static_cast<std::int64_t>(*outcome.signal_));
  } else {
    writer.null();
  }
  writer.key("timed_out").value(outcome.timed_out_);
  write_stream(writer, "stdout", outcome.stdout_);
  write_stream(writer, "stderr", outcome.stderr_);
  writer.end_object();
  auto text = writer.finish();
  if (!text) {
    return std::unexpected(centurion::capability::failure("supervisor_error", "could not write the result"));
  }
  // The value and the record are the same text: the supervisor scrubbed secrets before anything was encoded.
  auto value    = json::document::parse(*text);
  auto recorded = json::document::parse(*text);
  if (!value || !recorded) {
    return std::unexpected(centurion::capability::failure("supervisor_error", "could not write the result"));
  }
  return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
}

class exec_runner {
  options                    _settings;
  cap::capability_descriptor _descriptor{
      .name_    = std::string{grants::exec_name},
      .version_ = 1,
      // The texts are the version's identity and not a list of the fields: a field a call may leave out is added without
      // changing them, so that what was recorded and what waits stays of this version.
      .input_schema_digest_  = engine::crypto::sha256_hex("process.exec:v1:input argv,cwd,env,stdin,deadline_ms"),
      .output_schema_digest_ = engine::crypto::sha256_hex("process.exec:v1:output exit_status,signal,timed_out,stdout,stderr"),
      .limits_schema_digest_ = engine::crypto::sha256_hex(
          "process.exec:v1:limits worktree,programs,env{allow,pass,secret},max_deadline_ms,max_output_bytes"),
      .default_        = cap::call_default::once,
      .implementation_ = "real"};

  /// Everything the call needs before it leaves the home thread.
  struct prepared {
    sup::request request_;
    directory    cwd_;    // `request_.cwd_` borrows it, and it is the lock on the folder
    fs::path     folder_; // where `cwd_` is
    /// A script's path in the folder, when the program is one.
    std::optional<fs::path> script_;
    /// Set when the call holds the folder, to whether an earlier attempt may still work there.
    std::optional<bool> alone_;
    /// Kept until the command ended: the slots it names are the step's only that long.
    std::shared_ptr<pool_lease::lease> lease_;
  };

  [[nodiscard]] auto prepare(cap::capability_context const& context, json::value input, grants::exec_limits const& grant) const
      -> std::expected<prepared, cap::capability_failure> {
    auto call = read_input(input);
    if (!call) {
      return std::unexpected(std::move(call.error()));
    }
    auto executable = grants::resolve_program(grant, call->argv_.front());
    if (!executable) {
      return std::unexpected(centurion::capability::failure("program_not_granted", std::move(executable.error())));
    }
    auto environment = std::vector<sup::environment_entry>{};
    auto secrets     = std::vector<sup::secret>{};
    for (auto const& name : grant.env_.pass_) {
      auto const* value = std::getenv(name.c_str());
      if (value == nullptr) {
        continue;
      }
      environment.push_back({.name_ = name, .value_ = value});
      if (std::ranges::find(grant.env_.secret_, name) != grant.env_.secret_.end()) {
        if (std::string_view{value}.size() < grants::min_secret_bytes) {
          return std::unexpected(centurion::capability::failure(
              "invalid_grant", std::format("the value of the secret {} is shorter than {} bytes and "
                                           "cannot be scrubbed from the output",
                                           name, grants::min_secret_bytes)));
        }
        secrets.push_back({.name_ = name, .value_ = value});
      }
    }
    for (auto& [name, value] : call->env_) {
      if (std::ranges::find(grant.env_.allow_, name) == grant.env_.allow_.end()) {
        return std::unexpected(
            centurion::capability::failure("env_not_granted", std::format("the grant does not allow the input to set {}", name)));
      }
      environment.push_back({.name_ = std::move(name), .value_ = std::move(value)});
    }

    // The deadline in force is the shortest of the input's, the grant's ceiling and the time left in the attempt.
    auto const ceiling = grant.max_deadline_;
    auto       wanted  = ceiling;
    if (call->deadline_ms_) {
      if (*call->deadline_ms_ > static_cast<std::uint64_t>(ceiling.count())) {
        return std::unexpected(centurion::capability::failure(
            "deadline_over_ceiling",
            std::format("deadline_ms {} is over the grant's max_deadline_ms {}", *call->deadline_ms_, ceiling.count())));
      }
      wanted = std::chrono::milliseconds{static_cast<std::int64_t>(*call->deadline_ms_)};
    }
    if (context.deadline_) {
      auto const left = std::chrono::ceil<std::chrono::milliseconds>(*context.deadline_ - std::chrono::steady_clock::now());
      if (left <= 0ms) {
        return std::unexpected(centurion::capability::failure("deadline_over_ceiling", "the attempt's own deadline has passed"));
      }
      wanted = std::min(wanted, left);
    }

    // Where the root run's worktree is or would be; its `HOME` is beside it, whichever form the grant's worktree takes.
    auto const found = _settings.worktree_for_root_run_ ? _settings.worktree_for_root_run_(context.root_run_id_) : std::nullopt;
    auto       worktree = grant.worktree_;
    if (grant.worktree_per_root_run_) {
      // The root run's worktree is made by its first agent call, so it is resolved and checked on every call:
      // it must be a work tree of the granted repository.
      if (!found) {
        return std::unexpected(centurion::capability::failure("worktree_missing", "the root run has no worktree yet"));
      }
      auto verified = grants::verify_root_run_worktree(grant, *found);
      if (!verified) {
        return std::unexpected(
            centurion::capability::failure(std::move(verified.error().code_), std::move(verified.error().message_)));
      }
      worktree = std::move(*verified);
    }
    auto cwd = open_cwd(worktree, call->cwd_);
    if (!cwd) {
      return std::unexpected(std::move(cwd.error()));
    }
    auto script = std::optional<fs::path>{};
    if (executable->is_relative()) {
      script = *executable;
    }
    auto alone = std::optional<bool>{};
    if (call->hold_folder_) {
      // Only an activity's call has attempts.
      auto attempt = std::optional<std::uint64_t>{1};
      if (_settings.attempt_of_ && !context.activity_id_.empty()) {
        attempt = _settings.attempt_of_(context.activity_id_);
      }
      if (!attempt) {
        return std::unexpected(centurion::capability::failure(
            "folder_lock_failed", "which attempt of the step this is cannot be read, so the command does not run"));
      }
      alone = *attempt > 1;
    }
    auto output_limit = grant.max_output_bytes_;
    if (call->output_bytes_) {
      if (*call->output_bytes_ > grant.max_output_bytes_) {
        return std::unexpected(centurion::capability::failure(
            "output_over_ceiling", std::format("output_bytes {} is over the grant's max_output_bytes {}", *call->output_bytes_,
                                               grant.max_output_bytes_)));
      }
      output_limit = static_cast<std::size_t>(*call->output_bytes_);
    }
    // The run's own home and git's ignoring of the host's configuration: no grant sets either, so a command never reaches the
    // operator's keys, git configuration, credential helpers or logins. The home is named after the root run in the place its
    // worktree is, so a run whose worktree cannot be named has none and does not run.
    if (!found) {
      return std::unexpected(centurion::capability::failure("home_unavailable", "the root run has no directory for its home"));
    }
    auto home = run_home(*found);
    if (!home) {
      return std::unexpected(std::move(home.error()));
    }
    environment.push_back({.name_ = "HOME", .value_ = home->string()});
    environment.push_back({.name_ = "GIT_CONFIG_NOSYSTEM", .value_ = "1"});
    auto lease = std::shared_ptr<pool_lease::lease>{};
    if (_settings.pools_) {
      auto step = _settings.pools_(context.activity_id_);
      for (auto& [name, value] : step.environment_) {
        environment.push_back({.name_ = std::move(name), .value_ = std::move(value)});
      }
      lease = std::move(step.lease_);
    }
    auto const descriptor = cwd->open_.get();
    auto const held       = alone.has_value();
    return prepared{.request_ = sup::request{.executable_   = std::move(*executable),
                                             .argv_         = std::move(call->argv_),
                                             .cwd_          = descriptor,
                                             .environment_  = std::move(environment),
                                             .stdin_        = std::move(call->stdin_),
                                             .deadline_     = wanted,
                                             .grace_        = _settings.grace_,
                                             .output_limit_ = output_limit,
                                             .stop_         = context.cancellation_,
                                             .secrets_      = std::move(secrets),
                                             .keep_end_     = call->keep_end_,
                                             .keep_cwd_     = held},
                    .cwd_     = std::move(cwd->open_),
                    .folder_  = std::move(cwd->path_),
                    .script_  = std::move(script),
                    .alone_   = alone,
                    .lease_   = std::move(lease)};
  }

public:
  static constexpr auto admission_policy = capability::admission::installed_bundles_only(
      "exec_admission_refused", "only an installed bundle may run granted commands");
  /// A grant the capability cannot read keeps the code the contract gave it, and the parser's text.
  static constexpr auto bad_grant_code = std::string_view{"invalid_grant"};
  using limits                         = grants::exec_limits;

  static auto parse_limits(json::value granted) -> std::expected<limits, std::string> {
    return grants::parse_exec_limits(granted);
  }

  /// A grant is also checked as the runtime's start asks for it, naming the capability.
  static auto check_grant(std::string_view limits_json) -> std::expected<void, std::string> {
    return grants::check_grants(std::array{engine::store::capability_grant{.capability_  = std::string{grants::exec_name},
                                                                           .limits_json_ = std::string{limits_json}}});
  }

  /// What may wait, off the home thread: the lock on the folder, then the script, looked up in the folder as it is once
  /// it is held. The time waited is the call's own.
  [[nodiscard]] auto enter(prepared& ready) const -> std::expected<void, cap::capability_failure> {
    auto& request = ready.request_;
    if (ready.alone_) {
      auto const began = std::chrono::steady_clock::now();
      auto const limit = *ready.alone_ ? request.deadline_ : std::min(request.deadline_, std::chrono::milliseconds{asking_wait});
      if (auto held = hold_folder({.lock_       = _settings.lock_,
                                   .descriptor_ = ready.cwd_.get(),
                                   .alone_      = *ready.alone_,
                                   .until_      = began + limit,
                                   .stop_       = request.stop_});
          !held) {
        return held;
      }
      if (auto same = same_folder(ready.cwd_.get(), ready.folder_); !same) {
        return same;
      }
      auto const waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began);
      request.deadline_ = std::max(request.deadline_ - waited, std::chrono::milliseconds{1});
    }
    if (ready.script_) {
      auto file = find_script(ready.folder_, *ready.script_);
      if (!file) {
        return std::unexpected(std::move(file.error()));
      }
      // The argv of the record keeps the entry. A script reads its path from the kernel; a binary gets `./<path>`.
      request.argv_.front() = ready.script_->string();
      request.executable_   = std::move(*file);
    }
    return {};
  }

  explicit exec_runner(options settings) : _settings(settings) {
  }

  auto descriptor() const -> cap::capability_descriptor const& {
    return _descriptor;
  }

  auto run(cap::capability_context context, json::value input, limits const& granted) -> async::task<cap::call_outcome> {
    auto ready = prepare(context, input, granted);
    if (!ready) {
      co_return std::unexpected(std::move(ready.error()));
    }
    if (context.cancellation_.stop_requested()) {
      co_return std::unexpected(centurion::capability::failure("cancelled", "the call was cancelled before it started"));
    }
    // The supervisor blocks. It runs on a thread of this call's own, so the Lua home thread is never held, and the call
    // returns to its caller's executor before it finishes.
    auto executor = async::thread_executor{};
    co_await async::resume_on(executor);
    auto const entered = enter(*ready);
    auto       result  = std::optional<std::expected<sup::outcome, sup::error>>{};
    if (entered) {
      result = sup::run(ready->request_);
    }
    co_await async::reschedule();
    if (!entered) {
      co_return std::unexpected(entered.error());
    }

    if (!*result) {
      auto const code = result->error().code_ == sup::error_code::spawn_failed ? "spawn_failed" : "supervisor_error";
      co_return std::unexpected(centurion::capability::failure(code, std::move(result->error().message_)));
    }
    if ((*result)->group_ == sup::confirmation::unconfirmed) {
      co_return std::unexpected(centurion::capability::failure("termination_unconfirmed",
                                                               "a process of the command's group was still alive after SIGKILL"));
    }
    if ((*result)->stopped_) {
      // A once call that was cancelled may have run: never retryable, so it is never repeated by itself.
      co_return std::unexpected(centurion::capability::failure("cancelled", "the call was cancelled while the command ran"));
    }
    co_return make_result(**result);
  }
};

} // namespace

auto make_capability(options settings) -> std::shared_ptr<capability::declared_capability> {
  return capability::make<exec_runner>(settings);
}

} // namespace centurion::process::exec
