/// @file
/// @brief Grant limit parsing for `process.exec` and `clock`.
module;

#include <unistd.h>

module centurion.process.grants;

import std;
import centurion.pool_lease;
import centurion.script_entry;
import centurion.engine.json;
import centurion.engine.store;

namespace centurion::process::grants {
namespace {

namespace json = engine::json;
namespace fs   = std::filesystem;

using refusal = std::unexpected<std::string>;

auto lower(std::string_view text) -> std::string {
  auto result = std::string{text};
  std::ranges::transform(result, result.begin(),
                         [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
  return result;
}

auto read_names(json::value value, std::string_view what) -> std::expected<std::vector<std::string>, std::string> {
  auto const array = value.get_array();
  if (!array) {
    return refusal{std::format("env.{} must be an array of names", what)};
  }
  auto names = std::vector<std::string>{};
  for (auto const item : *array) {
    auto const name = item.get<std::string_view>();
    if (!name || !valid_env_name(*name)) {
      return refusal{std::format("env.{} holds a name that is not an environment variable name", what)};
    }
    if (is_run_owned_name(*name)) {
      return refusal{std::format("{} is the run's own; remove it from env.{}", *name, what)};
    }
    if (is_credential_name(*name)) {
      return refusal{std::format(
          "env.{} names {}, a vendor credential: ANTHROPIC_*, CLAUDE_*, OPENAI_* and CODEX_* are never granted", what, *name)};
    }
    if (std::ranges::find(names, *name) != names.end()) {
      return refusal{std::format("env.{} lists {} twice", what, *name)};
    }
    names.emplace_back(*name);
  }
  return names;
}

auto read_env(json::value value) -> std::expected<env_limits, std::string> {
  auto const object = value.get_object();
  if (!object) {
    return refusal{"env must be an object"};
  }
  auto result = env_limits{};
  for (auto const member : *object) {
    auto* target = member.key_ == "allow"    ? &result.allow_
                   : member.key_ == "pass"   ? &result.pass_
                   : member.key_ == "secret" ? &result.secret_
                                             : nullptr;
    if (target == nullptr) {
      return refusal{std::format("env has the unknown key '{}'", member.key_)};
    }
    auto names = read_names(member.value_, member.key_);
    if (!names) {
      return refusal{std::move(names.error())};
    }
    *target = std::move(*names);
  }
  for (auto const& name : result.allow_) {
    if (std::ranges::find(result.pass_, name) != result.pass_.end()) {
      return refusal{
          std::format("{} is in both env.allow and env.pass: a name is copied from the host or set by the input", name)};
    }
  }
  for (auto const& name : result.secret_) {
    if (std::ranges::find(result.pass_, name) == result.pass_.end()) {
      return refusal{std::format("{} is in env.secret but not in env.pass: a secret is copied from the host", name)};
    }
  }
  return result;
}

/// The object form of `worktree`: exactly `{"root_run": true, "repository": "/abs/repo"}`. The
/// repository is checked like `agent.run`'s: an absolute, normalized, real path of a work tree.
auto read_root_run_worktree(json::value value) -> std::expected<fs::path, std::string> {
  auto const object = value.get_object();
  if (!object) {
    return refusal{"worktree as an object must be {\"root_run\": true, \"repository\": \"/abs/repo\"}"};
  }
  auto root_run   = false;
  auto repository = std::optional<std::string>{};
  for (auto const member : *object) {
    if (member.key_ == "root_run") {
      auto const flag = member.value_.get<bool>();
      if (!flag || !*flag) {
        return refusal{"worktree {\"root_run\": ...} must be true"};
      }
      root_run = true;
    } else if (member.key_ == "repository") {
      auto const text = member.value_.get<std::string_view>();
      if (!text) {
        return refusal{"worktree.repository must be an absolute path"};
      }
      repository = std::string{*text};
    } else {
      return refusal{std::format("worktree has the unknown key '{}'", member.key_)};
    }
  }
  if (!root_run) {
    return refusal{"worktree {\"root_run\": true, ...} must name root_run"};
  }
  if (!repository) {
    return refusal{"worktree {\"root_run\": true} must also name a repository"};
  }
  auto const given = fs::path{*repository};
  if (repository->empty() || repository->contains('\0') || !given.is_absolute() || !given.has_filename() ||
      given.lexically_normal().native() != given.native() ||
      std::ranges::any_of(given, [](fs::path const& part) { return part == ".." || part == "."; })) {
    return refusal{"worktree.repository must be an absolute, normalized path"};
  }
  auto error = std::error_code{};
  auto real  = fs::canonical(given, error);
  if (error || real.native() != given.native() || !fs::is_directory(real, error) || error || !fs::exists(real / ".git", error) ||
      error) {
    return refusal{"worktree.repository does not exist, is not its own real path or is not a non-bare git work tree"};
  }
  return real;
}

auto read_worktree(json::value value) -> std::expected<fs::path, std::string> {
  auto const text = value.get<std::string_view>();
  if (!text || text->empty() || text->contains('\0')) {
    return refusal{"worktree must be an absolute path"};
  }
  auto const given = fs::path{*text};
  if (!given.is_absolute()) {
    return refusal{"worktree must be an absolute path"};
  }
  auto error = std::error_code{};
  auto real  = fs::canonical(given, error);
  if (error || !fs::is_directory(real, error)) {
    return refusal{std::format("worktree {} is not an existing directory", *text)};
  }
  if (real == real.root_path()) {
    return refusal{"worktree resolves to a filesystem root"};
  }
  return real;
}

auto read_program(json::value value) -> std::expected<program, std::string> {
  auto const text = value.get<std::string_view>();
  if (!text || text->empty() || text->contains('\0')) {
    return refusal{"programs must be a list of absolute paths"};
  }
  if (script_entry::written_as_script(*text)) {
    // A script of the folder a command runs in: it need not be there yet, and is looked up at every call.
    auto const parts = script_entry::read(*text);
    if (!parts) {
      return refusal{std::format("program {} is not a script entry: <label>:./<path>, the label of letters, digits and ._/-, "
                                 "the path without . and .. parts",
                                 *text)};
    }
    auto path = fs::path{parts->path_};
    if (is_vendor_agent_path(path)) {
      return refusal{std::format("program {} is a vendor agent: claude and codex run through session.run only", *text)};
    }
    return program{.entry_ = std::string{*text}, .real_ = std::move(path)};
  }
  auto const entry = fs::path{*text};
  if (!entry.is_absolute()) {
    return refusal{std::format("program {} is not an absolute path", *text)};
  }
  if (is_vendor_agent_path(entry)) {
    return refusal{std::format("program {} is a vendor agent: claude and codex run through session.run only", *text)};
  }
  auto error = std::error_code{};
  auto real  = fs::canonical(entry, error);
  if (error) {
    return refusal{std::format("program {} does not exist", *text)};
  }
  if (is_vendor_agent_path(real)) {
    return refusal{std::format("program {} resolves to {}, a vendor agent: claude and codex run through session.run only", *text,
                               real.string())};
  }
  if (!fs::is_regular_file(real, error) || ::access(real.c_str(), X_OK) != 0) {
    return refusal{std::format("program {} is not an executable file", *text)};
  }
  return program{.entry_ = std::string{*text}, .real_ = std::move(real)};
}

auto read_programs(json::value value) -> std::expected<std::vector<program>, std::string> {
  auto const array = value.get_array();
  if (!array) {
    return refusal{"programs must be a list of absolute paths"};
  }
  if (array->size() == 0 || array->size() > max_programs) {
    return refusal{std::format("programs must list 1 to {} entries", max_programs)};
  }
  auto programs = std::vector<program>{};
  for (auto const item : *array) {
    auto entry = read_program(item);
    if (!entry) {
      return refusal{std::move(entry.error())};
    }
    if (std::ranges::any_of(programs, [&](program const& other) { return other.entry_ == entry->entry_; })) {
      return refusal{std::format("program {} is listed twice", entry->entry_)};
    }
    programs.push_back(std::move(*entry));
  }
  return programs;
}

auto read_bounded(json::value value, std::string_view key, std::uint64_t ceiling) -> std::expected<std::uint64_t, std::string> {
  auto const number = value.get<std::uint64_t>();
  if (!number || *number < 1 || *number > ceiling) {
    return refusal{std::format("{} must be an integer from 1 to {}", key, ceiling)};
  }
  return *number;
}

} // namespace

auto valid_env_name(std::string_view name) -> bool {
  if (name.empty() || name.size() > 256) {
    return false;
  }
  auto const head = [](char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_'; };
  auto const tail = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; };
  return head(name.front()) && std::ranges::all_of(name.substr(1), tail);
}

auto is_run_owned_name(std::string_view name) -> bool {
  return name == "HOME" || name == "GIT_CONFIG_NOSYSTEM" || name == pool_lease::lease_variable ||
         name == pool_lease::database_variable;
}

auto is_credential_name(std::string_view name) -> bool {
  auto const folded = lower(name);
  return std::ranges::any_of(std::array<std::string_view, 4>{"anthropic_", "claude_", "openai_", "codex_"},
                             [&](std::string_view prefix) { return folded.starts_with(prefix); });
}

auto is_vendor_agent_path(std::filesystem::path const& path) -> bool {
  constexpr auto names = std::array<std::string_view, 5>{"claude", "codex", "claude-code", "@anthropic-ai", "@openai"};
  for (auto const& part : path) {
    auto const text = lower(part.string());
    if (std::ranges::find(names, text) != names.end()) {
      return true;
    }
  }
  auto const base = lower(path.filename().string());
  return base.starts_with("claude-") || base.starts_with("codex-");
}

auto parse_exec_limits(engine::json::value limits) -> std::expected<exec_limits, std::string> {
  auto const object = limits.get_object();
  if (!object) {
    return refusal{"the limits of process.exec must be an object"};
  }
  auto worktree   = std::optional<fs::path>{};
  auto repository = std::optional<fs::path>{};
  auto programs   = std::optional<std::vector<program>>{};
  auto env        = env_limits{};
  auto deadline   = std::optional<std::uint64_t>{};
  auto output     = std::optional<std::uint64_t>{};
  for (auto const member : *object) {
    if (member.key_ == "worktree" && member.value_.type() == json::value_type::object) {
      auto found = read_root_run_worktree(member.value_);
      if (!found) {
        return refusal{std::move(found.error())};
      }
      repository = std::move(*found);
    } else if (member.key_ == "worktree") {
      auto value = read_worktree(member.value_);
      if (!value) {
        return refusal{std::move(value.error())};
      }
      worktree = std::move(*value);
    } else if (member.key_ == "programs") {
      auto value = read_programs(member.value_);
      if (!value) {
        return refusal{std::move(value.error())};
      }
      programs = std::move(*value);
    } else if (member.key_ == "env") {
      auto value = read_env(member.value_);
      if (!value) {
        return refusal{std::move(value.error())};
      }
      env = std::move(*value);
    } else if (member.key_ == "max_deadline_ms") {
      auto value = read_bounded(member.value_, member.key_, max_deadline_ms);
      if (!value) {
        return refusal{std::move(value.error())};
      }
      deadline = *value;
    } else if (member.key_ == "max_output_bytes") {
      auto value = read_bounded(member.value_, member.key_, max_output_ceiling);
      if (!value) {
        return refusal{std::move(value.error())};
      }
      output = *value;
    } else {
      return refusal{std::format("the limits have the unknown key '{}'", member.key_)};
    }
  }
  if ((!worktree && !repository) || !programs || !deadline || !output) {
    return refusal{"the limits must give worktree, programs, max_deadline_ms and max_output_bytes"};
  }
  return exec_limits{.worktree_              = worktree ? std::move(*worktree) : fs::path{},
                     .worktree_per_root_run_ = repository.has_value(),
                     .repository_            = repository ? std::move(*repository) : fs::path{},
                     .programs_              = std::move(*programs),
                     .env_                   = std::move(env),
                     .max_deadline_          = std::chrono::milliseconds{static_cast<std::int64_t>(*deadline)},
                     .max_output_bytes_      = static_cast<std::size_t>(*output)};
}

namespace {

constexpr auto max_git_file_bytes = std::uintmax_t{4096};

/// The text of a small regular file, without a trailing newline, or nothing.
auto read_small_file(fs::path const& path) -> std::optional<std::string> {
  auto error  = std::error_code{};
  auto status = fs::symlink_status(path, error);
  if (error || !fs::is_regular_file(status) || fs::file_size(path, error) > max_git_file_bytes || error) {
    return std::nullopt;
  }
  auto file = std::ifstream{path, std::ios::binary};
  auto text = std::string{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
    text.pop_back();
  }
  if (text.contains('\0')) {
    return std::nullopt;
  }
  return text;
}

auto resolve_against(fs::path const& base, std::string_view text) -> std::optional<fs::path> {
  if (text.empty()) {
    return std::nullopt;
  }
  auto const given = fs::path{text};
  auto       error = std::error_code{};
  auto       real  = fs::canonical(given.is_absolute() ? given : base / given, error);
  if (error) {
    return std::nullopt;
  }
  return real;
}

/// What a linked work tree's `.git` file leads to.
struct linked {
  fs::path admin_;  ///< The admin directory, `<common>/worktrees/<name>`.
  fs::path common_; ///< The common git directory.
};

/// Reads `<top>/.git` as a linked work tree's pointer file and checks the admin directory's back pointer.
auto read_linked(fs::path const& top) -> std::optional<linked> {
  constexpr auto prefix = std::string_view{"gitdir: "};
  auto const     dotgit = top / ".git";
  auto const     text   = read_small_file(dotgit);
  if (!text || !text->starts_with(prefix)) {
    return std::nullopt;
  }
  auto const admin = resolve_against(top, std::string_view{*text}.substr(prefix.size()));
  auto       error = std::error_code{};
  if (!admin || !fs::is_directory(*admin, error) || error) {
    return std::nullopt;
  }
  auto const common_text = read_small_file(*admin / "commondir");
  auto const back_text   = read_small_file(*admin / "gitdir");
  if (!common_text || !back_text) {
    return std::nullopt;
  }
  auto const common = resolve_against(*admin, *common_text);
  auto const back   = resolve_against(*admin, *back_text);
  if (!common || !back || *back != fs::canonical(dotgit, error) || error) {
    return std::nullopt;
  }
  return linked{.admin_ = *admin, .common_ = *common};
}

/// The common git directory of a work tree's top: its own `.git` directory, or the one a linked work tree leads to.
auto common_dir_of(fs::path const& top) -> std::optional<fs::path> {
  auto       error  = std::error_code{};
  auto const status = fs::symlink_status(top / ".git", error);
  if (error) {
    return std::nullopt;
  }
  if (fs::is_directory(status)) {
    return fs::canonical(top / ".git", error);
  }
  auto const found = read_linked(top);
  return found ? std::optional{found->common_} : std::nullopt;
}

} // namespace

auto verify_root_run_worktree(exec_limits const& limits, std::filesystem::path const& candidate)
    -> std::expected<std::filesystem::path, worktree_refusal> {
  auto const missing = [](std::string message) {
    return std::unexpected(worktree_refusal{"worktree_missing", std::move(message)});
  };
  auto const mismatch = [](std::string message) {
    return std::unexpected(worktree_refusal{"worktree_mismatch", std::move(message)});
  };
  auto       error  = std::error_code{};
  auto const status = fs::symlink_status(candidate, error);
  if (error || !fs::exists(status)) {
    return missing("the root run has no worktree yet");
  }
  if (fs::is_symlink(status) || !fs::is_directory(status)) {
    return mismatch("the root run's worktree is not a real directory");
  }
  auto const real = fs::canonical(candidate, error);
  if (error || real == real.root_path()) {
    return mismatch("the root run's worktree is not a usable directory");
  }
  auto const linked_tree = read_linked(real);
  auto const wanted      = common_dir_of(limits.repository_);
  if (!linked_tree || !wanted || linked_tree->common_ != *wanted) {
    return mismatch("the root run's worktree is not a work tree of the granted repository");
  }
  return real;
}

auto resolve_program(exec_limits const& limits, std::string_view argv0) -> std::expected<std::filesystem::path, std::string> {
  if (argv0.empty()) {
    return refusal{"argv[0] is empty"};
  }
  if (auto const exact = std::ranges::find(limits.programs_, argv0, &program::entry_); exact != limits.programs_.end()) {
    return exact->real_;
  }
  if (argv0.contains('/')) {
    return refusal{std::format("{} is not a granted program", argv0)};
  }
  auto       matches = limits.programs_ | std::views::filter([&](program const& entry) {
                   // A script is named by its whole entry only.
                   return entry.real_.is_absolute() && fs::path{entry.entry_}.filename() == argv0;
                       });
  auto const count   = std::ranges::distance(matches);
  if (count == 0) {
    return refusal{std::format("{} is not a granted program", argv0)};
  }
  if (count > 1) {
    return refusal{std::format("{} names {} granted programs: use the full path", argv0, count)};
  }
  return matches.front().real_;
}

auto validate_clock_limits(engine::json::value limits) -> std::expected<void, std::string> {
  auto const object = limits.get_object();
  if (!object || object->size() != 0) {
    return refusal{"the limits of clock must be {}"};
  }
  return {};
}

auto check_grants(std::span<const engine::store::capability_grant> grants) -> std::expected<void, std::string> {
  for (auto const& grant : grants) {
    if (grant.capability_ != exec_name && grant.capability_ != clock_name) {
      continue;
    }
    auto const document = json::document::parse(grant.limits_json_);
    if (!document) {
      return refusal{std::format("{}: the limits are not JSON", grant.capability_)};
    }
    auto const checked = grant.capability_ == exec_name ? parse_exec_limits(document->root()).transform([](exec_limits&&) {})
                                                        : validate_clock_limits(document->root());
    if (!checked) {
      return refusal{std::format("{}: {}", grant.capability_, checked.error())};
    }
  }
  return {};
}

} // namespace centurion::process::grants
