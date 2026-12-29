/// @file
/// @brief The list of folders and programs, what a start's grants need from it, and the question a start is held with.
module;

#include <unistd.h>

module centurion.host.grant_list;

import centurion.config;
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

constexpr auto folder_table  = std::string_view{"grant_folder"};
constexpr auto program_table = std::string_view{"grant_program"};
constexpr auto path_key      = std::string_view{"path"};
constexpr auto folder_line   = std::string_view{"  to work in the folder  "};
constexpr auto program_line  = std::string_view{"  to run the program     "};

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

auto covered(item const& needed, std::span<entry const> listed) -> bool {
  return std::ranges::any_of(listed, [&](entry const& each) {
    return each.kind_ == needed.kind_ &&
           (needed.kind_ == kind::folder ? within(needed.path_, each.path_) : needed.path_ == each.path_);
  });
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
      auto path = fs::path{found->string_}.lexically_normal().native();
      if (path.size() > 1 && path.ends_with('/')) {
        path.pop_back();
      }
      if (!fs::path{path}.is_absolute()) {
        return std::unexpected(std::format("{}:{}: path is an absolute path", file.string(), found->line_));
      }
      out.push_back({.label_ = label, .kind_ = what, .path_ = std::move(path), .line_ = found->line_});
    }
  }
  return out;
}

auto label_for(item const& each, std::span<entry const> taken) -> std::string {
  auto base = std::string{};
  for (auto const byte : fs::path{each.path_}.filename().native()) {
    auto const value = static_cast<unsigned char>(byte);
    base += (std::isalnum(value) != 0 && value < 0x80) || byte == '.' || byte == '_' || byte == '-' ? byte : '-';
  }
  if (base.empty()) {
    base = each.kind_ == kind::folder ? "folder" : "program";
  }
  auto label = base;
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

auto missing(std::span<item const> needed, std::span<entry const> listed) -> std::vector<item> {
  auto out = std::vector<item>{};
  std::ranges::copy_if(needed, std::back_inserter(out), [&](item const& each) { return !covered(each, listed); });
  return out;
}

auto question(std::string_view bundle, std::span<item const> items, std::span<engine::store::capability_grant const> grants,
              std::filesystem::path const& config, std::span<std::string const> needed_by) -> std::string {
  auto       out   = std::format("{} asks to be allowed, on this machine:\n", bundle);
  auto const agent = agents_of(grants);
  for (std::size_t at = 0; at < items.size(); ++at) {
    auto const& each = items[at];
    out += std::format("{}{}\n", each.kind_ == kind::folder ? folder_line : program_line, each.path_);
    if (each.asked_ != each.path_) {
      out += std::format("      (the grant names it {})\n", each.asked_);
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
  out += std::format("Approved, what is named here is added to {}. A folder, with all below it, and a program then hold "
                     "for every workflow whose manifest needs them, and are not asked for again.\n",
                     config.string());
  if (agent.any_) {
    out += "This fixes where the work starts, not which programs run. It does not stop a program from reading or changing "
           "files elsewhere. Paths are checked when a run starts.\n";
  } else if (!agent.vendors_.empty()) {
    out += "This fixes which file each program named here is, and where the work starts. It does not stop a program or an "
           "agent from reading or changing files elsewhere, or a program from starting others. Paths are checked when a run "
           "starts.\n";
  } else {
    out += "This fixes which program runs and where it starts. It does not stop a program from reading or changing files "
           "elsewhere. Paths are checked when a run starts.\n";
  }
  out += "To take one back: centurion grant list, then centurion grant remove <label>";
  return out;
}

auto table_lines(std::span<item const> items, std::span<entry const> listed) -> std::string {
  auto taken = std::vector<entry>{listed.begin(), listed.end()};
  auto out   = std::string{};
  for (auto const& each : items) {
    auto label = label_for(each, taken);
    out +=
        std::format("[{}.\"{}\"]\npath = {:?}\n", each.kind_ == kind::folder ? folder_table : program_table, label, each.path_);
    taken.push_back({.label_ = std::move(label), .kind_ = each.kind_, .path_ = each.path_});
  }
  return out;
}

auto approvable(std::string_view shown, std::span<engine::store::capability_grant const> grants,
                std::filesystem::path const& config) -> std::expected<std::vector<item>, std::string> {
  auto const needed = asks(grants);
  if (!needed) {
    return std::unexpected(needed.error());
  }
  auto const listed = load(config);
  if (!listed) {
    return std::unexpected(std::format("grant list: {}", listed.error()));
  }
  auto add = missing(*needed, *listed);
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

auto add(std::filesystem::path const& config, std::span<item const> items, std::chrono::milliseconds limit)
    -> std::expected<void, std::string> {
  if (items.empty()) {
    return {};
  }
  auto const decide = [&](config::document const& document) -> std::expected<std::vector<config::change>, std::string> {
    auto listed = entries_of(document, config);
    if (!listed) {
      return std::unexpected(listed.error());
    }
    auto changes = std::vector<config::change>{};
    for (auto const& each : items) {
      if (covered(each, *listed)) {
        continue;
      }
      auto label = label_for(each, *listed);
      changes.push_back(
          {.kind_  = config::change_kind::set,
           .table_ = {.bare_ = std::string{each.kind_ == kind::folder ? folder_table : program_table}, .quoted_ = label},
           .key_   = std::string{path_key},
           .value_ = each.path_});
      listed->push_back({.label_ = std::move(label), .kind_ = each.kind_, .path_ = each.path_});
    }
    return changes;
  };
  if (auto edited = config::edit(config, decide, say_waiting, limit); !edited) {
    return std::unexpected(edited.error());
  }
  return {};
}

auto remove(std::filesystem::path const& config, std::string_view label, std::chrono::milliseconds limit)
    -> std::expected<std::vector<entry>, std::string> {
  auto       removed = std::vector<entry>{};
  auto const decide  = [&](config::document const& document) -> std::expected<std::vector<config::change>, std::string> {
    auto const listed = entries_of(document, config);
    if (!listed) {
      return std::unexpected(listed.error());
    }
    auto changes = std::vector<config::change>{};
    removed.clear();
    // A person may have written one label in both tables: both go, since the label names both.
    for (auto const& each : *listed) {
      if (each.label_ == label) {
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

auto start_check(std::filesystem::path config, std::filesystem::path store_file, std::string identity)
    -> engine::runtime::start_check {
  return [config = std::move(config), store_file = std::move(store_file),
          identity = std::move(identity)](engine::runtime::start_subject const& subject)
             -> std::expected<std::optional<engine::runtime::start_question>, std::string> {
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
    auto const wanted = missing(*needed, *listed);
    if (wanted.empty()) {
      return std::nullopt;
    }
    auto text = question(std::format("{}@{}", subject.bundle_name_, subject.bundle_version_), wanted, subject.grants_, config);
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
