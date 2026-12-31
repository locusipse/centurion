/// @file
/// @brief The list of folders and programs, what a start's grants need from it, and the question a start is held with.
module;

#include <unistd.h>

module centurion.host.grant_list;

import centurion.config;
import centurion.script_entry;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.capabilities.agent_contract;
import centurion.capabilities.git_publish;
import centurion.capabilities.spec_annotations;
import centurion.capabilities.workspace_changes;
import centurion.capabilities.workspace_read;
import centurion.store;

namespace centurion::host::grant_list {

namespace {

namespace fs   = std::filesystem;
namespace json = engine::json;

constexpr auto             folder_table       = std::string_view{"grant_folder"};
constexpr auto             program_table      = std::string_view{"grant_program"};
constexpr auto             path_key           = std::string_view{"path"};
constexpr std::string_view workflow_key       = "workflow";
constexpr std::string_view digest_key         = "digest";
constexpr std::string_view children_key       = "children";
constexpr std::size_t      digest_chars       = 64;
constexpr std::size_t      short_digest_chars = 12;
constexpr std::size_t      max_named_children = 20;
constexpr auto             folder_line        = std::string_view{"  to work in the folder  "};
constexpr auto             program_line       = std::string_view{"  to run the program     "};

/// The code points that change how a line reads without being seen: controls, line and direction marks, zero widths.
auto unseen(std::uint32_t point) -> bool {
  return point < 0x20 || (point >= 0x7F && point <= 0x9F) || point == 0x061C || (point >= 0x200B && point <= 0x200F) ||
         (point >= 0x2028 && point <= 0x202E) || (point >= 0x2060 && point <= 0x2069) || point == 0xFEFF;
}

/// The next code point of @p text at @p at, which it advances; none when the bytes are not UTF-8.
auto decode(std::string_view text, std::size_t& at) -> std::optional<std::uint32_t> {
  auto const first = static_cast<unsigned char>(text[at]);
  auto const extra = first < 0x80 ? 0 : (first >> 5) == 0x6 ? 1 : (first >> 4) == 0xE ? 2 : (first >> 3) == 0x1E ? 3 : -1;
  if (extra < 0 || at + static_cast<std::size_t>(extra) >= text.size()) {
    return std::nullopt;
  }
  auto point = static_cast<std::uint32_t>(first) & (extra == 0 ? 0x7FU : 0x3FU >> extra);
  for (auto next = 1; next <= extra; ++next) {
    auto const byte = static_cast<unsigned char>(text[at + static_cast<std::size_t>(next)]);
    if ((byte & 0xC0U) != 0x80U) {
      return std::nullopt;
    }
    point = (point << 6U) | (byte & 0x3FU);
  }
  constexpr auto least = std::array<std::uint32_t, 4>{0, 0x80, 0x800, 0x10000};
  if (point < least[static_cast<std::size_t>(extra)] || point > 0x10FFFF || (point >= 0xD800 && point <= 0xDFFF)) {
    return std::nullopt;
  }
  at += static_cast<std::size_t>(extra) + 1;
  return point;
}

/// Whether a person reads @p path as it is.
auto readable(std::string_view path) -> bool {
  if (path.empty() || path.size() > max_path_bytes || path.ends_with(' ')) {
    return false;
  }
  for (auto at = std::size_t{0}; at < path.size();) {
    auto const point = decode(path, at);
    if (!point || unseen(*point)) {
      return false;
    }
  }
  return true;
}

/// @p text with every byte that is not printable ASCII written as `\xNN`, for a message about a path that is refused.
auto escaped(std::string_view text) -> std::string {
  auto out = std::string{};
  for (auto const byte : text.substr(0, 256)) {
    auto const value = static_cast<unsigned char>(byte);
    if (value >= 0x20 && value < 0x7F && byte != '\\') {
      out += byte;
    } else {
      out += std::format("\\x{:02x}", value);
    }
  }
  if (text.size() > 256) {
    out += "...";
  }
  return out;
}

/// The file a bare command word of an agent grant starts, on the `PATH` its commands have; empty when there is none.
auto on_command_path(std::string_view word) -> fs::path {
  for (auto const part : std::views::split(capabilities::agent_contract::command_path, ':')) {
    auto const candidate = fs::path{std::string_view{part}} / word;
    auto       error     = std::error_code{};
    if (fs::is_regular_file(candidate, error) && ::access(candidate.c_str(), X_OK) == 0) {
      return candidate;
    }
  }
  return {};
}

/// The item of a script's entry, which names no file yet: nothing is resolved, and the entry is what is approved.
auto script_item(std::string_view asked) -> std::optional<item> {
  if (!readable(asked) || !script_entry::read(asked)) {
    return std::nullopt;
  }
  return item{.kind_ = kind::program, .path_ = std::string{asked}, .asked_ = std::string{asked}};
}

/// Resolves @p asked and adds it to @p out.
auto need(std::vector<item>& out, kind what, std::string_view asked) -> std::expected<void, std::string> {
  auto const refused = [&](std::string_view why) -> std::expected<void, std::string> {
    return std::unexpected(std::format("grant list: {} {}; no start is granted it", escaped(asked), why));
  };
  if (!readable(asked)) {
    return refused("cannot be shown as it is");
  }
  auto given = fs::path{asked};
  // A bare command word of an agent grant: a program of a `process.exec` grant is absolute, its capability sees to it.
  if (what == kind::program && !asked.empty() && !asked.contains('/')) {
    given = on_command_path(asked);
    if (given.empty()) {
      return refused("is not on the path an agent's commands have");
    }
  }
  if (!given.is_absolute()) {
    return refused("is not an absolute path");
  }
  auto error = std::error_code{};
  auto real  = fs::canonical(given, error);
  if (!error && what == kind::folder && real == real.root_path()) {
    return refused("is the whole disk");
  }
  if (error) {
    return refused("is not there");
  }
  if (what == kind::folder ? !fs::is_directory(real, error)
                           : !fs::is_regular_file(real, error) || ::access(real.c_str(), X_OK) != 0) {
    return refused(what == kind::folder ? "is not a folder" : "is not an executable file");
  }
  if (!readable(real.native())) {
    return refused("leads to a path that cannot be shown as it is");
  }
  auto found = item{.kind_ = what, .path_ = real.native(), .asked_ = std::string{asked}};
  if (std::ranges::none_of(out, [&](item const& each) { return each.kind_ == found.kind_ && each.path_ == found.path_; })) {
    out.push_back(std::move(found));
  }
  return {};
}

/// The folder and programs of a `process.exec` grant. Its capability has checked the limits before a start is checked,
/// and is a module of the same layer as this one, so the two members are read here.
auto named_by_exec(std::string_view limits_json) -> std::expected<std::vector<std::pair<kind, std::string>>, std::string> {
  auto const bad = [] {
    return std::unexpected(std::string{"grant list: the grant of process.exec does not name its folder and programs"});
  };
  auto const document = json::document::parse(limits_json);
  if (!document) {
    return bad();
  }
  auto const root     = document->root();
  auto const worktree = root.at_key("worktree");
  auto const programs = root.at_key("programs").and_then([](json::value value) { return value.get_array(); });
  if (!worktree || !programs) {
    return bad();
  }
  auto const named  = worktree->type() == json::value_type::object ? worktree->at_key("repository") : worktree;
  auto const folder = named.and_then([](json::value value) { return value.get<std::string_view>(); });
  if (!folder) {
    return bad();
  }
  auto out = std::vector<std::pair<kind, std::string>>{{kind::folder, std::string{*folder}}};
  for (auto const each : *programs) {
    auto const program = each.get<std::string_view>();
    if (!program) {
      return bad();
    }
    out.emplace_back(kind::program, std::string{*program});
  }
  return out;
}

/// The paths the grant of @p capability names, before they are resolved.
auto named(std::string_view capability, std::string_view limits_json)
    -> std::expected<std::vector<std::pair<kind, std::string>>, std::string> {
  using named_paths = std::vector<std::pair<kind, std::string>>;
  auto const bad    = [&](std::string_view why) {
    return std::unexpected(std::format("grant list: the grant of {} is not valid: {}", capability, why));
  };
  if (capability == "turn.call" || capability == "store.put" || capability == "store.read" || capability == "spec.review" ||
      capability == "session.run" || capability == "clock") {
    return named_paths{};
  }
  if (capability == "agent.run") {
    auto const limits = capabilities::agent_contract::validate_limits(limits_json);
    if (!limits) {
      return bad(limits.error());
    }
    auto out = named_paths{{kind::folder, limits->repository_}};
    for (auto const& each : limits->read_dirs_) {
      out.emplace_back(kind::folder, each);
    }
    // What a command of the agent may begin with is a program the start runs.
    if (limits->claude_commands_) {
      for (auto const& prefix : limits->claude_commands_->prefixes_) {
        out.emplace_back(kind::program, prefix.front());
      }
    }
    return out;
  }
  if (capability == "workspace.read") {
    auto const limits = capabilities::workspace_read::validate_limits(limits_json);
    if (!limits) {
      return bad(limits.error());
    }
    return named_paths{{kind::folder, limits->repository_.native()}};
  }
  if (capability == "workspace.changes" || capability == "workspace.take") {
    auto const limits = capabilities::workspace_changes::validate_limits(limits_json);
    if (!limits) {
      return bad(limits.error());
    }
    return named_paths{{kind::folder, limits->repository_}};
  }
  if (capability == "store.document") {
    auto const limits = capabilities::spec_annotations::validate_limits(limits_json);
    if (!limits) {
      return bad(limits.error());
    }
    return named_paths{{kind::folder, limits->repository_}};
  }
  if (capability == "git.publish") {
    auto const limits = capabilities::git_publish::validate_limits(limits_json);
    if (!limits) {
      return bad(limits.error());
    }
    return named_paths{{kind::folder, limits->repository_}, {kind::program, limits->git_}, {kind::program, limits->gh_}};
  }
  if (capability == "process.exec") {
    return named_by_exec(limits_json);
  }
  return std::unexpected(std::format(
      "grant list: it is not known what the capability {} reaches on this machine, so no start is granted it", capability));
}

/// Whether @p path is @p folder or lies under it, part by part.
auto within(std::string_view path, std::string_view folder) -> bool {
  return path == folder || folder == "/" ||
         (path.size() > folder.size() && path.starts_with(folder) && path[folder.size()] == '/');
}

auto is_digest(std::string_view text) -> bool {
  return text.size() == digest_chars &&
         std::ranges::all_of(text, [](char byte) { return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f'); });
}

/// Whether an entry is this workflow's, in exactly this form. @p children is `children_digest` of its children.
auto for_workflow(entry const& each, workflow const& asking, std::string_view children) -> bool {
  return complete(asking).has_value() && each.unusable_.empty() && each.workflow_ == asking.qualified() &&
         each.digest_ == asking.digest_ && each.children_ == children;
}

auto covered(item const& needed, std::span<entry const> listed, workflow const& asking) -> bool {
  auto const children = children_digest(asking.children_);
  return std::ranges::any_of(listed, [&](entry const& each) {
    return for_workflow(each, asking, children) && each.kind_ == needed.kind_ &&
           (needed.kind_ == kind::folder ? within(needed.path_, each.path_) : needed.path_ == each.path_);
  });
}

/// The name of a workflow written as `name@version`, without the version; empty when it is not written so.
auto name_of(std::string_view qualified) -> std::string_view {
  auto const at      = qualified.rfind('@');
  auto const version = at == std::string_view::npos ? std::string_view{} : qualified.substr(at + 1);
  if (at == 0 || version.empty() || !std::ranges::all_of(version, [](char byte) { return byte >= '0' && byte <= '9'; })) {
    return {};
  }
  return qualified.substr(0, at);
}

/// Reads the keys of one table that say which workflow an entry holds for, and why it holds for none.
auto read_owner(config::document const& document, std::string_view table, std::string const& label, entry& out) -> void {
  for (auto const& key : document.keys(std::format("{}.{}", table, label))) {
    if (key != path_key && key != workflow_key && key != digest_key && key != children_key) {
      out.unusable_ = std::format("it has a key this version does not know: {}", escaped(key));
      return;
    }
  }
  auto const text = [&](std::string_view key) -> std::optional<std::string> {
    auto const* found = document.find_under(table, label, key);
    if (found == nullptr) {
      return std::nullopt;
    }
    return found->kind_ == config::value_kind::string ? found->string_ : std::string{};
  };
  auto const owner    = text(workflow_key);
  auto const digest   = text(digest_key);
  auto const children = text(children_key);
  if (!owner || name_of(*owner).empty()) {
    out.unusable_ = "it names no workflow as name@version";
  } else if (!digest || !is_digest(*digest)) {
    out.unusable_ = "it has no digest of 64 hexadecimal characters";
  } else if (children && !is_digest(*children)) {
    out.unusable_ = "its children is not a digest of 64 hexadecimal characters";
  } else {
    out.workflow_ = *owner;
    out.digest_   = *digest;
    out.children_ = children.value_or("");
  }
}

/// The entries a read `config.toml` holds.
auto entries_of(config::document const& document, fs::path const& file) -> std::expected<std::vector<entry>, std::string> {
  auto out = std::vector<entry>{};
  for (auto const& [table, what] : {std::pair{folder_table, kind::folder}, std::pair{program_table, kind::program}}) {
    for (auto const& label : document.names_under(table)) {
      auto const* found = document.find_under(table, label, path_key);
      if (found == nullptr || found->kind_ != config::value_kind::string) {
        return std::unexpected(std::format("{}: [{}.\"{}\"] needs path, a string", file.string(), table, escaped(label)));
      }
      // A script's entry is kept as it is written, label and all.
      auto const script = what == kind::program && script_entry::read(found->string_).has_value();
      auto       path   = script ? found->string_ : fs::path{found->string_}.lexically_normal().native();
      if (path.size() > 1 && path.ends_with('/')) {
        path.pop_back();
      }
      if (!script && !fs::path{path}.is_absolute()) {
        return std::unexpected(std::format("{}:{}: path is an absolute path", file.string(), found->line_));
      }
      auto read = entry{.label_ = label, .kind_ = what, .path_ = std::move(path), .line_ = found->line_};
      read_owner(document, table, label, read);
      out.push_back(std::move(read));
    }
  }
  return out;
}

/// @p text with what is not a letter, a digit or one of `._-` or @p also written as `-`.
auto plain(std::string_view text, char also = '-') -> std::string {
  auto out = std::string{};
  for (auto const byte : text) {
    auto const value = static_cast<unsigned char>(byte);
    out += (std::isalnum(value) != 0 && value < 0x80) || byte == '.' || byte == '_' || byte == '-' || byte == also ? byte : '-';
  }
  return out;
}

/// The label of an entry: the workflow's name and the last part of the path. It only names the entry.
auto label_for(workflow const& asking, item const& each, std::span<entry const> taken) -> std::string {
  auto last = plain(fs::path{each.path_}.filename().native());
  if (last.empty()) {
    last = each.kind_ == kind::folder ? "folder" : "program";
  }
  auto const base  = std::format("{} {}", plain(asking.name_, '/'), last);
  auto       label = base;
  for (auto number = 2; std::ranges::contains(taken, label, &entry::label_); ++number) {
    label = std::format("{}-{}", base, number);
  }
  return label;
}

auto say_waiting(std::string_view message) -> void {
  std::println(std::cerr, "centurion: {}", message);
}

/// Whether two paths lead to one folder, whatever they are written as: a volume can be reached by more than one path.
auto same_folder(fs::path const& left, fs::path const& right) -> bool {
  auto error = std::error_code{};
  return fs::equivalent(left, right, error) && !error;
}

/// The home folder, resolved, or empty when there is none.
auto home_folder() -> std::string {
  auto const* set = std::getenv("HOME");
  if (set == nullptr || *set == '\0') {
    return {};
  }
  auto error = std::error_code{};
  auto real  = fs::canonical(fs::path{set}, error);
  return error ? std::string{} : real.native();
}

/// What more than a folder of its own an approval of @p folder gives, in words; empty for any other folder.
auto reach_of(fs::path const& folder) -> std::string_view {
  if (same_folder(folder, "/") || same_folder(folder, "/System/Volumes/Data")) {
    return "This gives everything on the whole disk.";
  }
  auto const home = fs::path{home_folder()};
  if (home.empty()) {
    return {};
  }
  if (same_folder(folder, home)) {
    return "This gives everything in your home folder.";
  }
  for (auto above = home.parent_path(); above != home.root_path(); above = above.parent_path()) {
    if (same_folder(folder, above)) {
      return "This gives everything in your home folder, and more.";
    }
  }
  return same_folder(folder / home.relative_path(), home) ? "This gives everything in your home folder, and more."
                                                          : std::string_view{};
}

/// What the agent grants of a start allow that no line of a question names.
struct agents {
  std::vector<std::string>              vendors_;    ///< The vendors allowed, each once.
  std::vector<std::vector<std::string>> prefixes_;   ///< How the commands Claude may run begin, each once.
  bool                                  any_{false}; ///< Codex may run any command inside its sandbox.
};

auto agents_of(std::span<engine::store::capability_grant const> grants) -> agents {
  auto out = agents{};
  for (auto const& grant : grants) {
    if (grant.capability_ != "agent.run") {
      continue;
    }
    // `asks` has refused limits that are not valid.
    auto const limits = capabilities::agent_contract::validate_limits(grant.limits_json_);
    if (!limits) {
      continue;
    }
    for (auto const& vendor : limits->vendors_) {
      if (!std::ranges::contains(out.vendors_, vendor)) {
        out.vendors_.push_back(vendor);
      }
    }
    if (limits->claude_commands_) {
      for (auto const& prefix : limits->claude_commands_->prefixes_) {
        auto words = std::vector<std::string>{prefix.begin(), prefix.end()};
        if (!std::ranges::contains(out.prefixes_, words)) {
          out.prefixes_.push_back(std::move(words));
        }
      }
    }
    out.any_ = out.any_ || limits->codex_commands_;
  }
  std::ranges::sort(out.vendors_);
  return out;
}

/// The words of a command's beginning as one line. A grant's word holds no space, so no quoting is needed.
auto shown(std::span<std::string const> words) -> std::string {
  auto out = std::string{};
  for (auto const& word : words) {
    out += (out.empty() ? "" : " ") + escaped(word);
  }
  return out;
}

/// Whether @p word, a prefix's first, names the program at @p path.
auto names_program(std::string_view word, std::string_view path) -> bool {
  auto const given = word.contains('/') ? fs::path{word} : on_command_path(word);
  auto       error = std::error_code{};
  auto const real  = given.empty() ? fs::path{} : fs::canonical(given, error);
  return !error && real.native() == path;
}

} // namespace

auto asks(std::span<engine::store::capability_grant const> grants) -> std::expected<std::vector<item>, std::string> {
  auto out = std::vector<item>{};
  for (auto const& grant : grants) {
    auto const paths = named(grant.capability_, grant.limits_json_);
    if (!paths) {
      return std::unexpected(paths.error());
    }
    for (auto const& [what, path] : *paths) {
      // A script's entry is a program of a `process.exec` grant only; anywhere else it is a relative path.
      if (auto script = what == kind::program && grant.capability_ == "process.exec" ? script_item(path) : std::nullopt) {
        if (std::ranges::none_of(out,
                                 [&](item const& each) { return each.kind_ == script->kind_ && each.path_ == script->path_; })) {
          out.push_back(std::move(*script));
        }
        continue;
      }
      if (auto added = need(out, what, path); !added) {
        return std::unexpected(std::move(added.error()));
      }
    }
  }
  std::ranges::sort(out, {}, [](item const& each) { return std::pair{each.kind_, std::string_view{each.path_}}; });
  return out;
}

auto load(std::filesystem::path const& config) -> std::expected<std::vector<entry>, std::string> {
  auto const document = config::read(config);
  if (!document) {
    return std::unexpected(document.error());
  }
  return entries_of(*document, config);
}

auto workflow::qualified() const -> std::string {
  return std::format("{}@{}", name_, version_);
}

auto children_digest(std::span<child const> children) -> std::string {
  if (children.empty()) {
    return {};
  }
  auto lines = std::vector<std::string>{};
  for (auto const& each : children) {
    lines.push_back(std::format("{}@{} {}\n", each.name_, each.version_, each.digest_));
  }
  std::ranges::sort(lines);
  return engine::crypto::sha256_hex(lines | std::views::join | std::ranges::to<std::string>());
}

auto complete(workflow const& asking) -> std::expected<void, std::string> {
  auto const without = [&](std::string_view which) {
    return std::unexpected(std::format("grant list: {} has no content digest, so no approval holds for it: it was installed "
                                       "before digests were kept. Install it under a new version",
                                       which));
  };
  if (!is_digest(asking.digest_)) {
    return without(escaped(asking.qualified()));
  }
  for (auto const& each : asking.children_) {
    auto const which = std::format("{}@{}", escaped(each.name_), each.version_);
    if (!each.installed_) {
      return std::unexpected(std::format("grant list: {} starts {}, which is not installed, or is retired "
                                         "(a retired version cannot be installed again); no approval can hold without it",
                                         escaped(asking.qualified()), which));
    }
    if (!is_digest(each.digest_)) {
      return without(which);
    }
  }
  return {};
}

auto workflow_of(std::string_view name, std::uint64_t version, std::string_view digest,
                 std::span<engine::runtime::child_content const> children, bool kept_host_modules) -> workflow {
  auto out = workflow{.name_ = std::string{name}, .version_ = version, .digest_ = std::string{digest}, .children_ = {}};
  out.kept_host_modules_ = kept_host_modules;
  for (auto const& each : children) {
    out.children_.push_back(
        {.name_ = each.name_, .version_ = each.version_, .digest_ = each.content_sha256_, .installed_ = each.installed_});
    out.children_.back().kept_host_modules_ = each.kept_host_modules_;
  }
  return out;
}

auto missing(std::span<item const> needed, std::span<entry const> listed, workflow const& asking) -> std::vector<item> {
  auto out = std::vector<item>{};
  std::ranges::copy_if(needed, std::back_inserter(out), [&](item const& each) { return !covered(each, listed, asking); });
  return out;
}

namespace {

/// Which of the workflow and those it starts run with older host modules. For the reader only: it is not part of what
/// identifies the workflow, so an answer is not compared with it.
auto older_modules(workflow const& asking) -> std::string {
  auto out   = std::string{};
  auto older = std::vector<std::string>{};
  if (asking.kept_host_modules_) {
    older.push_back(escaped(asking.qualified()));
  }
  for (auto const& each : asking.children_) {
    if (each.kept_host_modules_) {
      older.push_back(std::format("{}@{}", escaped(each.name_), each.version_));
    }
  }
  for (std::size_t at = 0; at < std::min(older.size(), max_named_children); ++at) {
    out += std::format("{} runs with an older copy of Centurion's modules; a new version of it takes the current ones.\n",
                       older[at]);
  }
  return out;
}

/// How a question begins, and what an answer is compared with: the workflow, its short digest and what it starts.
auto heading(workflow const& asking) -> std::string {
  auto out = std::format("{} (digest {}) asks to be allowed, on this machine.\n", escaped(asking.qualified()),
                         asking.digest_.substr(0, short_digest_chars));
  if (!asking.children_.empty()) {
    auto names = std::vector<std::string>{};
    for (auto const& each : asking.children_) {
      names.push_back(std::format("{}@{}", escaped(each.name_), each.version_));
    }
    std::ranges::sort(names);
    out += std::format("With those it starts (digest {}): ", children_digest(asking.children_).substr(0, short_digest_chars));
    for (std::size_t at = 0; at < std::min(names.size(), max_named_children); ++at) {
      out += (at == 0 ? "" : ", ") + names[at];
    }
    if (names.size() > max_named_children) {
      out += std::format(", and {} more", names.size() - max_named_children);
    }
    out += ".\n";
  }
  return out;
}

/// What the question says when the list has one of @p items for this workflow's name in another form; empty when it has
/// none. The workflows it starts are named as the difference only when nothing else differs.
auto changed_note(workflow const& asking, std::span<item const> items, std::span<entry const> listed) -> std::string {
  auto const children = children_digest(asking.children_);
  auto       other    = false;
  auto       below    = false;
  for (auto const& each : listed) {
    if (!each.unusable_.empty() || name_of(each.workflow_) != asking.name_ || for_workflow(each, asking, children) ||
        std::ranges::none_of(items, [&](item const& one) { return one.kind_ == each.kind_ && one.path_ == each.path_; })) {
      continue;
    }
    if (each.workflow_ == asking.qualified() && each.digest_ == asking.digest_) {
      below = true;
    } else {
      other = true;
    }
  }
  if (other) {
    return std::format("{} was approved in another form.\n", escaped(asking.name_));
  }
  return below ? std::format("{} was approved, but a workflow it starts is another one.\n", escaped(asking.name_))
               : std::string{};
}

} // namespace

namespace {

/// The lines of a question that say what is asked for, and what the agent grants allow that no line names.
auto described(std::span<item const> items, std::span<engine::store::capability_grant const> grants,
               std::span<std::string const> needed_by) -> std::string {
  auto       out   = std::string{};
  auto const agent = agents_of(grants);
  for (std::size_t at = 0; at < items.size(); ++at) {
    auto const& each = items[at];
    out += std::format("{}{}\n", each.kind_ == kind::folder ? folder_line : program_line, each.path_);
    if (each.asked_ != each.path_) {
      out += std::format("      (the grant names it {})\n", each.asked_);
    }
    if (auto const script = each.kind_ == kind::program ? script_entry::read(each.path_) : std::nullopt) {
      out += std::format("      (a script: its path and the label {} are approved, not a file. It is looked up at each\n"
                         "      call in the folder the command runs in, and its content can change with each run.)\n",
                         script->label_);
    }
    if (auto const reach = each.kind_ == kind::folder ? reach_of(each.path_) : std::string_view{}; !reach.empty()) {
      out += std::format("      {}\n", reach);
    }
    for (auto const& prefix : agent.prefixes_) {
      if (each.kind_ == kind::program && !prefix.empty() && names_program(prefix.front(), each.path_)) {
        out += std::format("      for commands that begin: {}\n", shown(prefix));
      }
    }
    if (at < needed_by.size() && !needed_by[at].empty()) {
      out += std::format("      needed by {}\n", needed_by[at]);
    }
  }
  if (!agent.vendors_.empty()) {
    auto names = std::string{};
    for (auto const& vendor : agent.vendors_) {
      names += (names.empty() ? "" : ", ") + vendor;
    }
    out += std::format("The grant lets an agent work here: {}. The vendor's own program is this machine's and is not listed.\n",
                       names);
  }
  if (!agent.prefixes_.empty()) {
    out += "The claude agent may run the commands the grant allows, which begin as the grant says.\n";
  }
  if (agent.any_) {
    out += "The codex agent may run any command inside its sandbox, whatever is listed.\n";
  } else if (std::ranges::contains(agent.vendors_, "codex")) {
    out += "The codex agent can run commands in a read-only sandbox with no network.\n";
  }
  return out;
}

/// What an approval does not do, in words.
auto limits_of(agents const& agent, std::span<item const> items) -> std::string {
  auto const scripts = std::ranges::any_of(
      items, [](item const& each) { return each.kind_ == kind::program && script_entry::read(each.path_).has_value(); });
  // A script is not a file the approval can pin.
  auto const checked = scripts ? std::string{"Paths are checked when a run starts, a script's at each call. "
                                             "A script is fixed by its path and label, not by what it holds."}
                               : std::string{"Paths are checked when a run starts."};
  if (agent.any_) {
    return "This fixes where the work starts, not which programs run. It does not stop a program from reading or changing "
           "files elsewhere. " +
           checked + "\n";
  }
  if (!agent.vendors_.empty()) {
    return std::string{scripts ? "This fixes which file each program named here is, but for a script, and where the work starts. "
                               : "This fixes which file each program named here is, and where the work starts. "} +
           "It does not stop a program or an agent from reading or changing files elsewhere, or a program from starting "
           "others. " +
           checked + "\n";
  }
  return std::string{scripts ? "This fixes where the work starts. " : "This fixes which program runs and where it starts. "} +
         "It does not stop a program from reading or changing files elsewhere. " + checked + "\n";
}

// Why the installed bundle @p name at @p version may not be started for a blank of its grants, or nothing.
auto stored_blank(fs::path const& engine_database, std::string_view name, std::uint64_t version) -> std::optional<std::string> {
  // A database that is not there, or is in memory, holds no bundle from an earlier build.
  auto missing = std::error_code{};
  if (!fs::exists(engine_database, missing) && !missing) {
    return std::nullopt;
  }
  auto const unread = [&](std::string_view why) {
    return std::format("grant list: the installed bundle {}@{} cannot be read: {}", name, version, why);
  };
  auto database = engine::store::database::open(engine::store::options{.path_ = engine_database, .create_ = false});
  if (!database) {
    return unread(database.error().message());
  }
  auto const bundle = engine::store::bundle_repository{*database}.find(name, version);
  if (!bundle) {
    return unread(bundle.error().message());
  }
  if (!*bundle) {
    return std::nullopt;
  }
  auto const refusal = [&](std::string_view why) {
    return std::format("grant list: {}@{} is not started: {}. Install a version without it", name, version, why);
  };
  auto grants = std::vector<std::pair<std::string_view, std::string_view>>{};
  for (auto const& grant : (**bundle).identity_.grants_) {
    if (auto const refused =
            workflow_folders::unshown_blank(grant.capability_, grant.limits_json_, (**bundle).identity_.input_contract_json_)) {
      return refusal(std::format("{} {}", grant.capability_, *refused));
    }
    grants.emplace_back(grant.capability_, grant.limits_json_);
  }
  if (auto const refused = workflow_folders::swapped_blank(grants)) {
    return refusal(*refused);
  }
  return std::nullopt;
}

} // namespace

auto question(workflow const& asking, std::span<item const> items, std::span<engine::store::capability_grant const> grants,
              std::filesystem::path const& config, std::span<entry const> listed, std::span<std::string const> needed_by)
    -> std::string {
  auto out = heading(asking) + older_modules(asking) + changed_note(asking, items, listed);
  out += described(items, grants, needed_by);
  auto const agent = agents_of(grants);
  out += std::format("Approved, what is named here is added to {}. A folder, with all below it, and a program then hold "
                     "for this workflow exactly as it is now, with those it starts. Changed, it asks again.\n",
                     config.string());
  out += limits_of(agent, items);
  out += "To take one back: centurion grant list, then centurion grant remove <label>";
  return out;
}

auto allowed_item(kind what, std::string_view path) -> std::expected<item, std::string> {
  if (auto script = what == kind::program ? script_item(path) : std::nullopt) {
    return std::move(*script);
  }
  auto       out   = std::vector<item>{};
  auto const given = fs::path{path};
  auto       error = std::error_code{};
  auto const whole = path.empty() || given.is_absolute() ? given.native() : (fs::current_path(error) / given).native();
  if (auto added = need(out, what, whole); !added) {
    return std::unexpected(std::move(added.error()));
  }
  return out.front();
}

auto not_allowed(std::span<item const> needed, std::span<item const> allowed) -> std::vector<item> {
  auto out = std::vector<item>{};
  std::ranges::copy_if(needed, std::back_inserter(out), [&](item const& each) {
    return std::ranges::none_of(allowed, [&](item const& one) {
      return one.kind_ == each.kind_ && (each.kind_ == kind::folder ? within(each.path_, one.path_) : each.path_ == one.path_);
    });
  });
  return out;
}

auto eval_question(std::span<item const> items, std::span<engine::store::capability_grant const> grants,
                   std::span<std::string const> needed_by) -> std::string {
  auto out = std::string{"centurion eval asks to be allowed, on this machine, for this command only:\n"};
  out += described(items, grants, needed_by);
  out += "Approved, it holds for this command and is stored nowhere. A folder includes all below it.\n";
  auto limits = limits_of(agents_of(grants), items);
  if (limits.ends_with('\n')) {
    limits.pop_back();
  }
  return out + limits;
}

auto allowance_check(std::vector<item> allowed) -> engine::runtime::start_check {
  return [allowed = std::move(allowed)](engine::runtime::start_subject const& subject)
             -> std::expected<std::optional<engine::runtime::start_question>, std::string> {
    auto const needed = asks(subject.grants_);
    if (!needed) {
      return std::unexpected(needed.error());
    }
    if (auto const rest = not_allowed(*needed, allowed); !rest.empty()) {
      return std::unexpected(std::format("grant list: {} was not allowed for this command", escaped(rest.front().path_)));
    }
    return std::nullopt;
  };
}

auto table_lines(workflow const& asking, std::span<item const> items, std::span<entry const> listed) -> std::string {
  auto       taken    = std::vector<entry>{listed.begin(), listed.end()};
  auto const children = children_digest(asking.children_);
  auto       out      = std::string{};
  for (auto const& each : items) {
    auto label = label_for(asking, each, taken);
    out +=
        std::format("[{}.\"{}\"]\n{} = {:?}\n{} = {:?}\n{} = {:?}\n", each.kind_ == kind::folder ? folder_table : program_table,
                    label, path_key, each.path_, workflow_key, asking.qualified(), digest_key, asking.digest_);
    if (!children.empty()) {
      out += std::format("{} = {:?}\n", children_key, children);
    }
    taken.push_back({.label_ = std::move(label), .kind_ = each.kind_, .path_ = each.path_});
  }
  return out;
}

auto approvable(std::string_view shown, std::span<engine::store::capability_grant const> grants,
                std::filesystem::path const& config, workflow const& asking) -> std::expected<std::vector<item>, std::string> {
  if (auto whole = complete(asking); !whole) {
    return std::unexpected(std::move(whole.error()));
  }
  auto const needed = asks(grants);
  if (!needed) {
    return std::unexpected(needed.error());
  }
  auto const listed = load(config);
  if (!listed) {
    return std::unexpected(std::format("grant list: {}", listed.error()));
  }
  auto add = missing(*needed, *listed, asking);
  // The person saw one form of the workflow; an approval of it is for that form only.
  if (!add.empty() && !shown.starts_with(heading(asking))) {
    return std::unexpected(std::string{"grant list: the question no longer matches the workflow of the run, or one that it "
                                       "starts. Reject it and start the run again"});
  }
  for (auto const& each : add) {
    if (!shown.contains(std::format("\n{}{}\n", each.kind_ == kind::folder ? folder_line : program_line, each.path_))) {
      return std::unexpected(std::format(
          "grant list: the question no longer matches what the run would be granted: {} was not named in it. Reject it and "
          "start the run again",
          each.path_));
    }
  }
  return add;
}

namespace {

/// What one workflow is to be given.
struct addition {
  workflow          who_;   ///< The workflow.
  std::vector<item> items_; ///< What it is given.
};

/// Adds, in one edit, the entries that @p plan asks for and the list does not have yet; returns those added. @p plan is
/// asked under the file's lock, with what the file holds then.
auto add_all(fs::path const& config, std::function<std::vector<addition>(std::span<entry const>)> const& plan,
             std::chrono::milliseconds limit) -> std::expected<std::vector<entry>, std::string> {
  auto       added  = std::vector<entry>{};
  auto const decide = [&](config::document const& document) -> std::expected<std::vector<config::change>, std::string> {
    auto listed = entries_of(document, config);
    if (!listed) {
      return std::unexpected(listed.error());
    }
    added.clear();
    auto changes = std::vector<config::change>{};
    for (auto const& [who, items] : plan(*listed)) {
      auto const children = children_digest(who.children_);
      for (auto const& each : items) {
        if (covered(each, *listed, who)) {
          continue;
        }
        auto       label = label_for(who, each, *listed);
        auto const table =
            config::table_name{.bare_ = std::string{each.kind_ == kind::folder ? folder_table : program_table}, .quoted_ = label};
        auto const set = [&](std::string_view key, std::string const& value) {
          changes.push_back({.kind_ = config::change_kind::set, .table_ = table, .key_ = std::string{key}, .value_ = value});
        };
        set(path_key, each.path_);
        set(workflow_key, who.qualified());
        set(digest_key, who.digest_);
        if (!children.empty()) {
          set(children_key, children);
        }
        auto const made = entry{.label_    = std::move(label),
                                .kind_     = each.kind_,
                                .path_     = each.path_,
                                .workflow_ = who.qualified(),
                                .digest_   = who.digest_,
                                .children_ = children};
        listed->push_back(made);
        added.push_back(made);
      }
    }
    return changes;
  };
  if (auto edited = config::edit(config, decide, say_waiting, limit); !edited) {
    return std::unexpected(edited.error());
  }
  return added;
}

/// Whether two are one workflow in one form.
auto same_form(workflow const& left, workflow const& right) -> bool {
  return left.name_ == right.name_ && left.version_ == right.version_ && left.digest_ == right.digest_ &&
         children_digest(left.children_) == children_digest(right.children_);
}

} // namespace

auto add(std::filesystem::path const& config, workflow const& asking, std::span<item const> items,
         std::chrono::milliseconds limit) -> std::expected<void, std::string> {
  if (items.empty()) {
    return {};
  }
  if (auto whole = complete(asking); !whole) {
    return whole;
  }
  auto const wanted = [&](std::span<entry const>) {
    return std::vector{addition{.who_ = asking, .items_ = {items.begin(), items.end()}}};
  };
  if (auto added = add_all(config, wanted, limit); !added) {
    return std::unexpected(added.error());
  }
  return {};
}

auto workflows_of(workflow_folders::catalogue const& found) -> read_folders {
  struct form {
    workflow                                           who_;
    std::vector<std::pair<std::string, std::uint64_t>> lists_;
  };
  auto out   = read_folders{};
  auto forms = std::vector<form>{};
  for (auto const& each : found.folders_) {
    out.problems_.append_range(each.problems_);
  }
  for (auto const& each : found.workflows_) {
    auto const named = each.name_.empty() ? each.directory_.string() : each.name_;
    if (!each.ready()) {
      out.problems_.push_back(std::format("{}: {}", named, each.problems_.back()));
      continue;
    }
    auto const manifest = engine::runtime::read_bundle(each.directory_, workflow_folders::convert_command);
    if (!manifest) {
      out.problems_.push_back(std::format("{}: {}", named, manifest.error().message()));
      continue;
    }
    forms.push_back(
        {.who_   = {.name_ = each.name_, .version_ = each.version_, .digest_ = manifest->content_sha256_, .children_ = {}},
         .lists_ = engine::runtime::listed_children(manifest->manifest_json_)});
  }
  for (auto const& root : forms) {
    auto who  = root.who_;
    auto seen = std::set<std::pair<std::string, std::uint64_t>>{{who.name_, who.version_}};
    auto next = std::vector<std::pair<std::string, std::uint64_t>>{root.lists_};
    while (!next.empty()) {
      auto const wanted = std::move(next.back());
      next.pop_back();
      if (!seen.insert(wanted).second) {
        continue;
      }
      auto const at = std::ranges::find_if(
          forms, [&](form const& each) { return each.who_.name_ == wanted.first && each.who_.version_ == wanted.second; });
      if (at == forms.end()) {
        who.children_.push_back({.name_ = wanted.first, .version_ = wanted.second, .digest_ = {}, .installed_ = false});
        continue;
      }
      who.children_.push_back({.name_ = wanted.first, .version_ = wanted.second, .digest_ = at->who_.digest_});
      next.append_range(at->lists_);
    }
    std::ranges::sort(who.children_, {}, [](child const& each) { return std::pair{each.name_, each.version_}; });
    out.workflows_.push_back(std::move(who));
  }
  return out;
}

auto read_workflows(std::filesystem::path const& folder) -> std::expected<read_folders, std::string> {
  auto       failure = std::error_code{};
  auto const at      = fs::canonical(folder, failure);
  if (failure || !fs::is_directory(at, failure)) {
    return std::unexpected(std::format("{} is not a folder that can be read", folder.string()));
  }
  auto const one    = fs::exists(at / "bundle.json", failure);
  auto const listed = std::array{workflow_folders::entry{.label_ = "", .path_ = one ? at.parent_path() : at}};
  auto       found  = workflow_folders::load(listed);
  if (one && found.folders_.front().prefix_.empty()) {
    // A bundle's directory outside a folder of workflows: its name is its manifest's.
    auto const manifest = engine::runtime::read_bundle(at, workflow_folders::convert_command);
    if (!manifest) {
      return std::unexpected(std::string{manifest.error().message()});
    }
    found = {};
    found.workflows_.push_back(
        {.name_ = manifest->name_, .version_ = manifest->version_, .directory_ = at, .label_ = "", .problems_ = {}});
  }
  auto out = workflows_of(found);
  if (one) {
    std::erase_if(out.workflows_, [&](workflow const& each) {
      return std::ranges::none_of(found.workflows_, [&](workflow_folders::workflow const& in) {
        return in.directory_.filename() == at.filename() && in.name_ == each.name_;
      });
    });
  }
  if (out.workflows_.empty()) {
    return std::unexpected(out.problems_.empty() ? std::format("{} holds no workflow", folder.string()) : out.problems_.front());
  }
  return out;
}

namespace {

/// The workflows @p asking starts that its folder does not hold.
auto unseen(workflow const& asking) -> std::vector<std::string> {
  auto out = std::vector<std::string>{};
  for (auto const& each : asking.children_) {
    if (!each.installed_) {
      out.push_back(std::format("{}@{}", each.name_, each.version_));
    }
  }
  return out;
}

/// Why @p asking, a workflow of the folder given as @p option, cannot be compared or given an approval.
auto incomplete(workflow const& asking, std::string_view option, std::string const& why) -> not_carried {
  auto out     = not_carried{.why_ = why, .reason_ = carry_refusal::no_digest};
  out.missing_ = unseen(asking);
  if (!out.missing_.empty()) {
    out.reason_ = carry_refusal::child_missing;
    out.why_    = std::format("it starts {}, which {} not in the {} folder",
                              out.missing_ | std::views::join_with(std::string_view{", "}) | std::ranges::to<std::string>(),
                              out.missing_.size() == 1 ? "is" : "are", option);
  }
  return out;
}

/// The paths the list holds for @p old. One that starts a workflow its folder does not hold has no digest over its
/// children to compare, so its entries are those of its own content.
auto approved_paths(workflow const& old, std::span<entry const> approved) -> std::vector<item> {
  auto const whole = complete(old).has_value();
  auto       out   = std::vector<item>{};
  for (auto const& each : approved) {
    auto const was = item{.kind_ = each.kind_, .path_ = each.path_, .asked_ = each.path_};
    if (each.unusable_.empty() && each.workflow_ == old.qualified() && each.digest_ == old.digest_ &&
        (!whole || covered(was, std::span{&each, 1}, old))) {
      out.push_back(was);
    }
  }
  return out;
}

} // namespace

auto carry(std::filesystem::path const& config, std::span<workflow const> from, std::span<workflow const> to,
           std::span<workflow const> listed, std::chrono::milliseconds limit) -> std::expected<carried, std::string> {
  auto       out  = carried{};
  auto const plan = [&](std::span<entry const> approved) {
    out.not_carried_.clear();
    auto wanted = std::vector<addition>{};
    for (auto const& old : from) {
      auto const items = approved_paths(old, approved);
      if (items.empty()) {
        continue;
      }
      auto const skip = [&](not_carried why, std::string target) {
        why.workflow_ = old.qualified();
        why.to_       = std::move(target);
        out.not_carried_.push_back(std::move(why));
      };
      auto const target = std::ranges::find(to, old.name_, &workflow::name_);
      if (target == to.end()) {
        skip({.why_ = "the --to folder has no workflow of this name", .reason_ = carry_refusal::no_target}, {});
        continue;
      }
      auto const whole = complete(*target);
      auto       add   = missing(items, approved, *target);
      if (whole && add.empty()) {
        continue;
      }
      if (auto const read = complete(old); !read) {
        skip(incomplete(old, "--from", read.error()), target->qualified());
      } else if (!whole) {
        skip(incomplete(*target, "--to", whole.error()), target->qualified());
      } else if (std::ranges::none_of(listed, [&](workflow const& each) { return same_form(each, *target); })) {
        skip({.why_ = std::format("it is not, by its digests, what a folder listed in {} holds under that name", config.string()),
              .reason_ = carry_refusal::not_listed},
             target->qualified());
      } else {
        wanted.push_back({.who_ = *target, .items_ = std::move(add)});
      }
    }
    return wanted;
  };
  auto added = add_all(config, plan, limit);
  if (!added) {
    return std::unexpected(added.error());
  }
  out.added_ = std::move(*added);
  return out;
}

namespace {

/// Takes out, in one edit, the entries @p wanted picks.
auto remove_where(fs::path const& config, std::function<bool(entry const&)> const& wanted, std::chrono::milliseconds limit)
    -> std::expected<std::vector<entry>, std::string> {
  auto       removed = std::vector<entry>{};
  auto const decide  = [&](config::document const& document) -> std::expected<std::vector<config::change>, std::string> {
    auto const listed = entries_of(document, config);
    if (!listed) {
      return std::unexpected(listed.error());
    }
    auto changes = std::vector<config::change>{};
    removed.clear();
    for (auto const& each : *listed) {
      if (wanted(each)) {
        removed.push_back(each);
        changes.push_back({.kind_  = config::change_kind::remove_table,
                           .table_ = {.bare_   = std::string{each.kind_ == kind::folder ? folder_table : program_table},
                                      .quoted_ = each.label_}});
      }
    }
    return changes;
  };
  if (auto edited = config::edit(config, decide, say_waiting, limit); !edited) {
    return std::unexpected(edited.error());
  }
  return removed;
}

} // namespace

auto remove(std::filesystem::path const& config, std::string_view label, std::chrono::milliseconds limit)
    -> std::expected<std::vector<entry>, std::string> {
  // A person may have written one label in both tables: both go, since the label names both.
  return remove_where(config, [&](entry const& each) { return each.label_ == label; }, limit);
}

auto remove_workflow(std::filesystem::path const& config, std::string_view name, std::chrono::milliseconds limit)
    -> std::expected<std::vector<entry>, std::string> {
  return remove_where(
      config,
      [&](entry const& each) { return each.unusable_.empty() && (each.workflow_ == name || name_of(each.workflow_) == name); },
      limit);
}

auto state_of(entry const& listed, std::span<workflow const> folders) -> state {
  if (!listed.unusable_.empty()) {
    return state::nothing;
  }
  auto found  = state::unlisted;
  auto unsure = false;
  for (auto const& each : folders) {
    if (for_workflow(listed, each, children_digest(each.children_))) {
      return state::holds;
    }
    if (each.name_ == name_of(listed.workflow_)) {
      found = state::other_form;
      // The workflow itself is the one approved; what it starts cannot all be seen here.
      unsure = unsure || (listed.workflow_ == each.qualified() && listed.digest_ == each.digest_ &&
                          std::ranges::any_of(each.children_, [](child const& one) { return !one.installed_; }));
    }
  }
  return unsure ? state::unseen_child : found;
}

auto start_check(std::filesystem::path config, std::filesystem::path store_file, std::string identity,
                 std::filesystem::path engine_database) -> engine::runtime::start_check {
  return [config = std::move(config), store_file = std::move(store_file), identity = std::move(identity),
          engine_database = std::move(engine_database)](engine::runtime::start_subject const& subject)
             -> std::expected<std::optional<engine::runtime::start_question>, std::string> {
    // Asked first: a bundle installed by a build that judged no blank is held to the same rule as an install.
    if (auto const refused = stored_blank(engine_database, subject.bundle_name_, subject.bundle_version_)) {
      return std::unexpected(*refused);
    }
    auto const needed = asks(subject.grants_);
    if (!needed) {
      return std::unexpected(needed.error());
    }
    if (needed->empty()) {
      return std::nullopt;
    }
    auto const listed = load(config);
    if (!listed) {
      return std::unexpected(
          std::format("grant list: {}; no run that needs a folder or program starts until it is corrected", listed.error()));
    }
    auto const asking = workflow_of(subject.bundle_name_, subject.bundle_version_, subject.content_sha256_, subject.children_,
                                    subject.kept_host_modules_);
    if (auto whole = complete(asking); !whole) {
      return std::unexpected(std::move(whole.error()));
    }
    auto const wanted = missing(*needed, *listed, asking);
    if (wanted.empty()) {
      return std::nullopt;
    }
    auto text = question(asking, wanted, subject.grants_, config, *listed);
    if (wanted.size() > max_items || text.size() > store::max_gate_summary_bytes) {
      return std::unexpected(std::format("grant list: {} needs more folders and programs than one question can name ({}); "
                                         "add them to {} by hand",
                                         subject.bundle_name_, wanted.size(), config.string()));
    }
    auto const unrecorded = [](std::string_view why) {
      return std::unexpected(std::format("grant list: the question could not be recorded: {}", why));
    };
    if (store_file.empty()) {
      return unrecorded("there is no store: the database is in memory");
    }
    if (identity.empty()) {
      return unrecorded("the host names no engine database for the store");
    }
    auto database = store::open_writer(store_file, identity);
    if (!database) {
      return unrecorded(database.error().message());
    }
    // The check is asked again when the question is approved; the text a person saw stays.
    auto const earlier = store::get_gate(*database, subject.run_id_, subject.run_id_, gate_key);
    if (!earlier) {
      return unrecorded(earlier.error().message());
    }
    if (!*earlier) {
      auto const written = store::put_gate(
          *database, subject.run_id_, subject.run_id_, gate_key,
          store::gate{.name_ = std::string{gate_name}, .summary_ = std::move(text), .answers_ = {"approve", "reject"}});
      if (!written) {
        return unrecorded(written.error().message());
      }
    }
    return engine::runtime::start_question{.prompt_ = std::string{gate_prompt}};
  };
}

} // namespace centurion::host::grant_list
