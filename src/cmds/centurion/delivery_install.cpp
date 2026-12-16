/// @file
/// @brief `centurion delivery install`: the delivery chain's seven stage bundles and `centurion-agent-call@2`, with their
/// placeholders filled in, installed into the database (ADR-0115 section 3).
///
/// The command fills a copy of the plugin's bundles, in a scratch directory, and installs that copy through the engine's
/// `install_bundles`, the call `bundle install` makes, so an install that conflicts with an installed bundle fails as it does
/// there, naming the bundle. The plugin is read from `--from`, or from `../share/centurion/plugins/centurion` of the real path
/// of this executable.
module;

#include <stdlib.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

module centurion.cmd.centurion.application;

import std;
import centurion.engine.commands;
import centurion.engine.commands.handlers.shared;
import centurion.engine.json;
import centurion.engine.runtime;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
namespace handlers = engine::commands::handlers;
namespace fs       = std::filesystem;

constexpr auto repository_placeholder = std::string_view{"/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH"};
constexpr auto git_placeholder        = std::string_view{"/REPLACE/WITH/ABSOLUTE/PATH/TO/git"};
constexpr auto check_placeholder      = std::string_view{R"("/REPLACE/WITH/ABSOLUTE/PATH/TO/CHECK_PROGRAM")"};
constexpr auto placeholder_prefix     = std::string_view{"/REPLACE/WITH/"};

constexpr auto stages = std::array<std::string_view, 7>{"conductor", "spec", "plan", "build", "review", "decide", "revise"};

// Where the plugin's agent-call bundle is, inside the plugin.
constexpr auto agent_call = std::string_view{"skills/author-workflow/library/agent-call"};

auto replace_all(std::string text, std::string_view from, std::string_view to) -> std::string {
  for (auto at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
    text.replace(at, from.size(), to);
  }
  return text;
}

// @p text as the inside of a JSON string.
auto json_escape(std::string_view text) -> std::string {
  auto out = std::string{};
  for (auto const c : text) {
    switch (c) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (static_cast<unsigned char>(c) < 0x20U) {
        out += std::format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(c)));
      } else {
        out.push_back(c);
      }
    }
  }
  return out;
}

auto executable(fs::path const& path) -> bool {
  auto ignored = std::error_code{};
  return fs::is_regular_file(path, ignored) && ::access(path.c_str(), X_OK) == 0;
}

// A program as the grants need it: a path made absolute, or a bare name found on PATH.
auto resolve_program(std::string_view name) -> std::expected<fs::path, std::string> {
  if (name.empty()) {
    return std::unexpected("a program is empty");
  }
  if (name.contains('/')) {
    return fs::absolute(fs::path{name}).lexically_normal();
  }
  auto const* path = std::getenv("PATH");
  auto        rest = std::string_view{path != nullptr ? path : ""};
  while (!rest.empty()) {
    auto const colon = rest.find(':');
    auto const entry = rest.substr(0, colon);
    rest             = colon == std::string_view::npos ? std::string_view{} : rest.substr(colon + 1);
    if (!entry.empty() && executable(fs::path{entry} / name)) {
      return fs::absolute(fs::path{entry} / name).lexically_normal();
    }
  }
  return std::unexpected(std::format("{} is not on PATH", name));
}

// The real path of the running executable.
auto own_executable() -> std::optional<fs::path> {
#if defined(__APPLE__)
  auto size = std::uint32_t{0};
  static_cast<void>(::_NSGetExecutablePath(nullptr, &size));
  auto buffer = std::string(size, '\0');
  if (::_NSGetExecutablePath(buffer.data(), &size) != 0) {
    return std::nullopt;
  }
  buffer.resize(std::strlen(buffer.c_str()));
  auto ignored  = std::error_code{};
  auto resolved = fs::canonical(buffer, ignored);
  return ignored ? std::nullopt : std::optional{resolved};
#else
  auto ignored  = std::error_code{};
  auto resolved = fs::read_symlink("/proc/self/exe", ignored);
  return ignored ? std::nullopt : std::optional{resolved};
#endif
}

// A scratch directory removed when it goes out of scope.
class scratch_directory {
  fs::path _path;

public:
  scratch_directory() {
    auto pattern = (fs::temp_directory_path() / "centurion-delivery-XXXXXX").string();
    if (::mkdtemp(pattern.data()) != nullptr) {
      _path = pattern;
    }
  }
  scratch_directory(scratch_directory const&)                    = delete;
  auto operator=(scratch_directory const&) -> scratch_directory& = delete;
  ~scratch_directory() {
    if (!_path.empty()) {
      auto ignored = std::error_code{};
      fs::remove_all(_path, ignored);
    }
  }
  [[nodiscard]] auto path() const -> fs::path const& {
    return _path;
  }
};

// Splits a comma-separated list: each `--check` may still name several programs, as it did when the command line joined the
// repeated option with commas.
auto split_programs(std::string_view list, std::vector<std::string> out = {}) -> std::vector<std::string> {
  while (!list.empty()) {
    auto const comma = list.find(',');
    auto const item  = list.substr(0, comma);
    list             = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
    if (!item.empty()) {
      out.emplace_back(item);
    }
  }
  return out;
}

// Copies the files of @p from into @p to, filling `bundle.json`. Fails naming a file that still holds a placeholder.
auto copy_bundle(fs::path const& from, fs::path const& to, delivery_placeholders const& fill)
    -> std::expected<void, std::string> {
  auto error = std::error_code{};
  fs::create_directories(to, error);
  if (error) {
    return std::unexpected(std::format("{}: {}", to.string(), error.message()));
  }
  for (auto const& entry : fs::recursive_directory_iterator(from, error)) {
    if (!entry.is_regular_file()) {
      continue;
    }
    auto const relative = fs::relative(entry.path(), from);
    auto const target   = to / relative;
    fs::create_directories(target.parent_path(), error);
    if (relative == "bundle.json") {
      auto in = std::ifstream{entry.path(), std::ios::binary};
      if (!in) {
        return std::unexpected(std::format("{}: cannot be read", entry.path().string()));
      }
      auto const text   = std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
      auto const filled = fill_delivery_placeholders(text, fill);
      if (filled.contains(placeholder_prefix)) {
        return std::unexpected(std::format("{} holds a placeholder this command does not fill in", entry.path().string()));
      }
      auto out = std::ofstream{target, std::ios::binary};
      out << filled;
      if (!out) {
        return std::unexpected(std::format("{}: cannot be written", target.string()));
      }
    } else {
      fs::copy_file(entry.path(), target, fs::copy_options::overwrite_existing, error);
    }
    if (error) {
      return std::unexpected(std::format("{}: {}", entry.path().string(), error.message()));
    }
  }
  if (error) {
    return std::unexpected(std::format("{}: {}", from.string(), error.message()));
  }
  return {};
}

} // namespace

auto fill_delivery_placeholders(std::string_view text, delivery_placeholders const& fill) -> std::string {
  auto programs = std::string{};
  for (auto const& program : fill.check_programs_) {
    programs += std::format("{}\"{}\"", programs.empty() ? "" : ", ", json_escape(program));
  }
  auto filled = replace_all(std::string{text}, check_placeholder, programs);
  filled      = replace_all(std::move(filled), repository_placeholder, json_escape(fill.repository_));
  return replace_all(std::move(filled), git_placeholder, json_escape(fill.git_));
}

auto plugin_beside_executable() -> std::optional<std::filesystem::path> {
  auto const own = own_executable();
  if (!own) {
    return std::nullopt;
  }
  return (own->parent_path() / ".." / "share" / "centurion" / "plugins" / "centurion").lexically_normal();
}

auto delivery_install(engine::commands::context& invocation, delivery_install_arguments const& args)
    -> engine::commands::exit_code {
  auto const usage = [&invocation](std::string_view message) {
    invocation.err_ << "error: " << message << '\n';
    return exit_code::usage;
  };
  auto const named = args.repository_;
  if (!named || named->empty()) {
    return usage("--repository is required: the repository the delivery chain works in");
  }
  auto ignored    = std::error_code{};
  auto repository = fs::canonical(fs::path{*named}, ignored);
  if (ignored || !fs::is_directory(repository, ignored)) {
    return usage(std::format("--repository {} is not a directory", *named));
  }
  if (!fs::exists(repository / ".git", ignored)) {
    return usage(std::format("--repository {} has no .git: it is not the top of a git repository", repository.string()));
  }
  auto git = resolve_program(std::string{args.git_.value_or("git")});
  if (!git) {
    return usage(std::format("--git: {}; pass --git PATH", git.error()));
  }
  auto fill  = delivery_placeholders{.repository_ = repository.string(), .git_ = git->string(), .check_programs_ = {}};
  auto given = std::vector<std::string>{};
  for (auto const check : args.checks_) {
    given = split_programs(check, std::move(given));
  }
  for (auto const& program : !given.empty() ? given : std::vector<std::string>{"/bin/sh", "/usr/bin/make"}) {
    auto resolved = resolve_program(program);
    if (!resolved) {
      return usage(std::format("--check: {}", resolved.error()));
    }
    if (!std::ranges::contains(fill.check_programs_, resolved->string())) {
      fill.check_programs_.push_back(resolved->string());
    }
  }

  auto plugin = fs::path{};
  if (auto const from = args.from_) {
    plugin = fs::absolute(fs::path{*from}).lexically_normal();
  } else if (auto const beside = plugin_beside_executable()) {
    plugin = *beside;
  } else {
    return usage("cannot find this program's own path; pass --from DIR, a plugin directory such as plugins/centurion");
  }
  if (!fs::is_directory(plugin / "delivery", ignored) || !fs::is_directory(plugin / agent_call, ignored)) {
    return usage(std::format("{} holds no delivery bundles ({} and {} are expected){}", plugin.string(), "delivery/", agent_call,
                             args.from_ ? "" : "; pass --from DIR for a plugin elsewhere"));
  }

  auto const staging = scratch_directory{};
  if (staging.path().empty()) {
    return handlers::fail(invocation, "cannot make a scratch directory");
  }
  for (auto const stage : stages) {
    auto copied = copy_bundle(plugin / "delivery" / stage, staging.path() / std::format("centurion-delivery-{}", stage), fill);
    if (!copied) {
      return handlers::fail(invocation, copied.error());
    }
  }
  if (auto copied = copy_bundle(plugin / agent_call, staging.path() / "centurion-agent-call", fill); !copied) {
    return handlers::fail(invocation, copied.error());
  }

  auto host = handlers::open_runtime(invocation);
  if (!host) {
    return handlers::fail(invocation, host.error());
  }
  auto installed = engine::runtime::install_bundles(
      host->bundles(), staging.path(), [&host] { return host->new_identifier(); }, engine::runtime::utc_now(),
      host->lua_modules());
  if (!installed) {
    auto const code = handlers::fail(invocation, installed.error());
    if (installed.error().code() == engine::runtime::error_code::conflict) {
      // The manifests of the chain name one repository, and a bundle's name and version name one manifest.
      auto names = std::string{"centurion-agent-call@2"};
      for (auto const stage : stages) {
        names += std::format(", centurion-delivery-{}@1", stage);
      }
      invocation.err_ << "error: a database holds one repository's delivery chain, and these bundles are installed with another "
                         "manifest: "
                      << names << "; install for this repository into another database\n";
    }
    return code;
  }
  auto out = engine::json::writer{};
  out.begin_array();
  for (auto const& report : *installed) {
    if (invocation.json_) {
      out.begin_object()
          .key("bundle")
          .value(report.qualified_name_)
          .key("source_sha256")
          .value(report.source_sha256_)
          .key("reinstalled")
          .value(report.reinstalled_)
          .end_object();
    } else {
      invocation.out_ << std::format("{} {} ({})\n", report.reinstalled_ ? "unchanged" : "installed", report.qualified_name_,
                                     report.source_sha256_.substr(0, 12));
    }
  }
  out.end_array();
  if (invocation.json_) {
    invocation.out_ << out.finish().value_or("[]") << '\n';
  }
  return exit_code::ok;
}

} // namespace centurion::cmd::centurion
