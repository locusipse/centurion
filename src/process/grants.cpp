/// @file
/// @brief Grant limit parsing for `process.exec` and `clock`.
module;

#include <unistd.h>

module centurion.process.grants;

import std;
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

auto read_worktree(json::value value) -> std::expected<fs::path, std::string> {
  if (value.type() == json::value_type::object) {
    return refusal{"worktree as an object is reserved for a worktree created per root run and is refused in version 1"};
  }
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
  auto worktree = std::optional<fs::path>{};
  auto programs = std::optional<std::vector<program>>{};
  auto env      = env_limits{};
  auto deadline = std::optional<std::uint64_t>{};
  auto output   = std::optional<std::uint64_t>{};
  for (auto const member : *object) {
    if (member.key_ == "worktree") {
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
  if (!worktree || !programs || !deadline || !output) {
    return refusal{"the limits must give worktree, programs, max_deadline_ms and max_output_bytes"};
  }
  return exec_limits{.worktree_         = std::move(*worktree),
                     .programs_         = std::move(*programs),
                     .env_              = std::move(env),
                     .max_deadline_     = std::chrono::milliseconds{static_cast<std::int64_t>(*deadline)},
                     .max_output_bytes_ = static_cast<std::size_t>(*output)};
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
  auto matches =
      limits.programs_ | std::views::filter([&](program const& entry) { return fs::path{entry.entry_}.filename() == argv0; });
  auto const count = std::ranges::distance(matches);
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
