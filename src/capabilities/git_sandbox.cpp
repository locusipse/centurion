/// @file
/// @brief Runs the host's git under a macOS Seatbelt profile that names what it may read and write.
module;

#include <stdio.h>
#include <unistd.h>

module centurion.capabilities.git_sandbox;

import std;
import centurion.engine.telemetry;

namespace centurion::capabilities::git_sandbox {
namespace {

constexpr auto sandbox_exec = std::string_view{"/usr/bin/sandbox-exec"};

/// The system's own trees a git needs: its libraries, the developer tools Apple's `git` finds its real program through,
/// and Homebrew's and `/usr/local`'s program and library directories. Nothing of a user's.
constexpr auto system_trees = std::to_array<std::string_view>({"/bin",
                                                               "/usr/bin",
                                                               "/usr/sbin",
                                                               "/usr/lib",
                                                               "/usr/libexec",
                                                               "/usr/share",
                                                               "/System",
                                                               "/Library/Developer",
                                                               "/Applications/Xcode.app",
                                                               "/private/var/select",
                                                               "/opt/homebrew/bin",
                                                               "/opt/homebrew/Cellar",
                                                               "/opt/homebrew/opt",
                                                               "/opt/homebrew/lib",
                                                               "/opt/homebrew/share",
                                                               "/usr/local/bin",
                                                               "/usr/local/Cellar",
                                                               "/usr/local/opt",
                                                               "/usr/local/lib",
                                                               "/usr/local/share"});

/// The one preference file Apple's `git` reads, to see that the Xcode license was accepted.
constexpr auto system_files = std::to_array<std::string_view>({"/Library/Preferences/com.apple.dt.Xcode.plist"});

/// A profile string literal for @p text, or nothing when it holds a character that cannot be quoted in one.
auto quote(std::string_view text) -> std::optional<std::string> {
  auto out = std::string{"\""};
  for (auto const ch : text) {
    if (static_cast<unsigned char>(ch) < 0x20 || ch == 0x7f) {
      return std::nullopt;
    }
    if (ch == '"' || ch == '\\') {
      out += '\\';
    }
    out += ch;
  }
  return out + "\"";
}

/// @p path by its real path when it exists, else its parent's real path and its own name: a path that is not there yet
/// (the index file, a store about to be made) is still named by where it will be.
auto resolved(std::filesystem::path const& path) -> std::filesystem::path {
  auto error = std::error_code{};
  if (auto const real = std::filesystem::canonical(path, error); !error) {
    return real;
  }
  auto const parent = std::filesystem::canonical(path.parent_path(), error);
  return error ? path.lexically_normal() : parent / path.filename();
}

#if defined(__APPLE__)
/// The program Apple's `/usr/bin/git` shim stands for, by its real path, or nothing when it cannot be found. The shim
/// asks the developer-tools services where the program is, and a profile that denies them makes it wait seconds on each
/// call; the program itself needs none of them. It is looked up once, outside any profile.
auto developer_git() -> std::optional<std::filesystem::path> {
  static auto const found = [] -> std::optional<std::filesystem::path> {
    auto candidates = std::vector<std::filesystem::path>{};
    if (auto* const pipe = ::popen("/usr/bin/xcode-select -p 2>/dev/null", "r")) {
      auto line   = std::string{};
      auto buffer = std::array<char, 512>{};
      while (std::fgets(buffer.data(), static_cast<int>(buffer.size()), pipe) != nullptr) {
        line += buffer.data();
      }
      ::pclose(pipe);
      while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
        line.pop_back();
      }
      if (!line.empty()) {
        candidates.emplace_back(std::filesystem::path{line} / "usr/bin/git");
      }
    }
    candidates.emplace_back("/Applications/Xcode.app/Contents/Developer/usr/bin/git");
    candidates.emplace_back("/Library/Developer/CommandLineTools/usr/bin/git");
    for (auto const& candidate : candidates) {
      auto error = std::error_code{};
      if (auto const real = std::filesystem::canonical(candidate, error); !error && ::access(real.c_str(), X_OK) == 0) {
        return real;
      }
    }
    return std::nullopt;
  }();
  return found;
}
#endif

} // namespace

auto profile(confinement const& allowed, std::filesystem::path const& program) -> std::optional<std::string> {
  auto const entry = [](std::string_view kind, std::filesystem::path const& path) -> std::optional<std::string> {
    if (!path.is_absolute()) {
      return std::nullopt;
    }
    auto const text = quote(resolved(path).string());
    return text ? std::optional{"(" + std::string{kind} + " " + *text + ")"} : std::nullopt;
  };
  auto       rules = std::string{};
  auto const add   = [&](std::string_view operation, std::string_view kind, std::vector<std::filesystem::path> const& paths) {
    if (paths.empty()) {
      return true;
    }
    rules += "(allow " + std::string{operation};
    for (auto const& path : paths) {
      auto const rule = entry(kind, path);
      if (!rule) {
        return false;
      }
      rules += " " + *rule;
    }
    rules += ")\n";
    return true;
  };
  auto const trees = [] {
    auto out = std::vector<std::filesystem::path>{};
    for (auto const tree : system_trees) {
      out.emplace_back(tree);
    }
    return out;
  }();
  auto files = std::vector<std::filesystem::path>{};
  for (auto const file : system_files) {
    files.emplace_back(file);
  }
  // A file also gets the lock file git writes beside it and renames over it.
  auto locked = std::vector<std::filesystem::path>{};
  for (auto const& file : allowed.files_) {
    locked.push_back(file);
    locked.emplace_back(file.string() + ".lock");
  }
  auto readable = allowed.read_;
  readable.insert(readable.end(), allowed.write_.begin(), allowed.write_.end());
  auto const own = std::vector<std::filesystem::path>{resolved(program)};
  if (!add("process-exec", "subpath", trees) || !add("process-exec", "literal", own) || !add("file-read*", "subpath", trees) ||
      !add("file-read*", "literal", files) || !add("file-read*", "subpath", readable) || !add("file-read*", "literal", locked) ||
      !add("file-read*", "literal", own) || !add("file-write*", "subpath", allowed.write_) ||
      !add("file-write*", "literal", locked)) {
    return std::nullopt;
  }
  // Everything not allowed is denied, the network and other processes' signals included. `file-read-metadata` lets git
  // look at any path (Apple's `git` resolves its real program through the developer directory), never open one.
  return "(version 1)\n(deny default)\n(import \"system.sb\")\n(allow process-fork)\n(allow file-read-metadata)\n" + rules;
}

auto command(std::vector<std::string> argv, confinement const& allowed) -> std::optional<std::vector<std::string>> {
#if defined(__APPLE__)
  if (argv.empty() || !std::filesystem::path{argv.front()}.is_absolute() || ::access(sandbox_exec.data(), X_OK) != 0) {
    return std::nullopt;
  }
  if (argv.front() == "/usr/bin/git") {
    if (auto const real = developer_git()) {
      argv.front() = real->string();
    }
  }
  auto const text = profile(allowed, argv.front());
  if (!text) {
    return std::nullopt;
  }
  auto out = std::vector<std::string>{std::string{sandbox_exec}, "-p", *text};
  out.insert(out.end(), std::make_move_iterator(argv.begin()), std::make_move_iterator(argv.end()));
  // The host's own git, not a vendor's call: counted with the sandboxes of calls, under the vendor `host`.
  if (engine::telemetry::installed()) {
    engine::telemetry::emit(
        engine::telemetry::metric_point{.name_       = "centurion.sandbox.calls",
                                        .unit_       = "{call}",
                                        .instrument_ = engine::telemetry::instrument::counter,
                                        .value_      = 1,
                                        .attributes_ = {{.key_ = "vendor", .value_ = std::string{"host"}},
                                                        {.key_ = "sandbox", .value_ = std::string{"seatbelt_git"}}},
                                        .time_       = std::chrono::system_clock::now()});
  }
  return out;
#else
  static_cast<void>(allowed);
  return argv;
#endif
}

} // namespace centurion::capabilities::git_sandbox
