/// @file
/// @brief `centurion workflow changes` and `centurion workflow check`. Neither runs a workflow's code. Only `check
/// --installed` looks at a database, through a private copy of it.
module;

module centurion.cmd.centurion.application;

import std;
import centurion.engine.commands;
import centurion.engine.commands.handlers.shared;
import centurion.engine.json;
import centurion.host.installed_bundles;
import centurion.host.tool_changes;
import centurion.host.workflow_folders;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
namespace handlers = engine::commands::handlers;
namespace changes  = host::tool_changes;
namespace folders  = host::workflow_folders;
namespace held     = host::installed_bundles;
namespace json     = engine::json;
namespace fs       = std::filesystem;

// Said with every check in JSON: a program that acts on a check reads the answers, not the exit code alone.
constexpr auto exit_note = std::string_view{
    "exit 0 means that nothing is known to stop now; it does not mean fine: read workflows[].verdict, unread and, with "
    "--installed, installed.state and installed.workflows[].verdict"};

// Said with a check of folders alone: `bundle install` leaves bundles in the database, which only --installed reads.
constexpr auto installed_note =
    std::string_view{"installed bundles were not read: a workflow installed from a folder that is not given here is not checked"};

struct checked {
  std::string                   name_;
  std::uint64_t                 version_{};
  std::string                   folder_;
  std::vector<changes::finding> findings_;
};

struct unread {
  std::string folder_;
  std::string why_;
};

// One installed bundle and what was found in it; `why_` says why it could not be read.
struct checked_installed {
  held::bundle                  bundle_;
  std::vector<std::string>      children_;
  std::vector<changes::finding> findings_;
  std::string                   why_;
};

struct installed_report {
  held::inventory                held_;
  std::vector<checked_installed> workflows_;
};

struct report {
  std::vector<checked>            workflows_;
  std::vector<unread>             unread_;
  std::optional<installed_report> installed_;
};

auto check_installed(held::inventory inventory, std::string_view library, changes::change_list const& list) -> installed_report {
  auto out = installed_report{.held_ = std::move(inventory), .workflows_ = {}};
  for (auto& bundle : out.held_.bundles_) {
    auto each = checked_installed{.bundle_ = std::move(bundle), .children_ = {}, .findings_ = {}, .why_ = {}};
    // The copy of the library it was installed with, under the name the reading knows it by.
    if (!each.bundle_.library_.empty()) {
      each.bundle_.files_.push_back({.path_ = "centurion/workflow.lua", .text_ = each.bundle_.library_});
    }
    if (auto read = changes::read_uses(each.bundle_.manifest_, each.bundle_.files_, list, library); !read) {
      each.why_ = read.error();
    } else {
      each.children_ = read->children_;
      each.findings_ = changes::judge(*read, list, CENTURION_VERSION);
    }
    out.workflows_.push_back(std::move(each));
  }
  return out;
}

void check_folder(fs::path const& directory, std::string_view name, changes::change_list const& list, std::string_view library,
                  report& into) {
  auto const bundle = changes::read_bundle(directory);
  if (!bundle) {
    into.unread_.push_back({.folder_ = directory.string(), .why_ = bundle.error()});
    return;
  }
  auto const read = changes::read_uses(bundle->manifest_, bundle->files_, list, library);
  if (!read) {
    into.unread_.push_back({.folder_ = directory.string(), .why_ = read.error()});
    return;
  }
  into.workflows_.push_back({.name_     = name.empty() ? bundle->name_ : std::string{name},
                             .version_  = bundle->version_,
                             .folder_   = directory.string(),
                             .findings_ = changes::judge(*read, list, CENTURION_VERSION)});
}

auto verdict(std::span<changes::finding const> findings) -> std::string_view {
  for (auto const* finding : {"must_change", "cannot_tell", "could_use"}) {
    if (std::ranges::contains(findings, std::string_view{finding}, &changes::finding::finding_)) {
      return finding;
    }
  }
  return "fine";
}

auto said(std::string_view word) -> std::string_view {
  return word == "cannot_be_read" ? "cannot be read"
         : word == "must_change"  ? "must change"
         : word == "cannot_tell"  ? "cannot tell"
         : word == "could_use"    ? "could use something new"
                                  : "fine";
}

auto listed(std::span<std::string const> names) -> std::string {
  auto out = std::string{};
  for (auto const& each : names) {
    out += std::format("{}{}", out.empty() ? "" : ", ", each);
  }
  return out;
}

void write_names(json::writer& out, std::string_view key, std::span<std::string const> names) {
  out.key(key).begin_array();
  for (auto const& each : names) {
    out.value(each);
  }
  out.end_array();
}

auto verdict(checked_installed const& each) -> std::string_view {
  return each.why_.empty() ? verdict(each.findings_) : std::string_view{"cannot_be_read"};
}

void write_findings(json::writer& out, std::span<changes::finding const> findings) {
  out.key("findings").begin_array();
  for (auto const& finding : findings) {
    out.begin_object().key("finding").value(finding.finding_).key("tool").value(finding.tool_);
    if (finding.finding_ == "must_change") {
      out.key("before").value(finding.before_).key("stops").value(finding.stops_);
    }
    out.key("what").value(finding.what_).key("where").value(finding.where_);
    write_names(out, finding.finding_ == "cannot_tell" ? "may_be" : "replaced_by", finding.replaced_by_);
    out.end_object();
  }
  out.end_array();
}

auto state_of(held::outcome outcome) -> std::string_view {
  switch (outcome) {
  case held::outcome::read:
    return "read";
  case held::outcome::no_database:
    return "no_database";
  case held::outcome::not_checked:
    break;
  }
  return "not_checked";
}

void write_installed(json::writer& out, installed_report const& found) {
  out.key("installed").begin_object().key("state").value(state_of(found.held_.outcome_));
  out.key("database").value(found.held_.database_);
  if (found.held_.outcome_ == held::outcome::read) {
    out.key("older").value(found.held_.older_);
  }
  if (found.held_.outcome_ == held::outcome::not_checked) {
    out.key("why").value(found.held_.why_);
  }
  out.key("workflows").begin_array();
  for (auto const& each : found.workflows_) {
    out.begin_object().key("name").value(each.bundle_.name_).key("version").value(each.bundle_.version_);
    out.key("admission").value(each.bundle_.state_).key("digest").value(each.bundle_.digest_);
    out.key("stored_manifest").value(each.bundle_.stored_manifest_);
    write_names(out, "children", each.children_);
    out.key("verdict").value(verdict(each));
    if (!each.why_.empty()) {
      out.key("why").value(each.why_);
    }
    write_findings(out, each.findings_);
    out.key("waiting_runs").begin_array();
    for (auto const& run : each.bundle_.waiting_) {
      out.begin_object().key("run").value(run.run_).key("status").value(run.status_).end_object();
    }
    out.end_array().end_object();
  }
  out.end_array().end_object();
}

void print_findings(std::ostream& text, std::span<changes::finding const> findings) {
  for (auto const& finding : findings) {
    if (finding.finding_ == "must_change") {
      text << std::format("  must change before {}{}: {} ({})\n", finding.before_, finding.stops_ ? ", no longer works" : "",
                          display(finding.tool_), display(finding.where_));
    } else if (finding.finding_ == "cannot_tell") {
      text << std::format("  cannot tell ({}){}\n", display(finding.where_),
                          finding.replaced_by_.empty() ? std::string{} : ": it may use " + display(listed(finding.replaced_by_)));
    } else {
      text << std::format("  could use: {} ({})\n", display(finding.tool_), display(finding.where_));
    }
    text << std::format("    {}\n", display(finding.what_));
    if (finding.finding_ == "must_change" && !finding.replaced_by_.empty()) {
      text << std::format("    in its place: {}\n", display(listed(finding.replaced_by_)));
    }
  }
}

void print_installed(engine::commands::context& invocation, installed_report const& found) {
  auto&      text     = invocation.out_;
  auto const database = display(found.held_.database_);
  if (found.held_.outcome_ == held::outcome::not_checked) {
    invocation.err_ << std::format("installed bundles could not be checked: {}: {}\n", database, display(found.held_.why_));
    return;
  }
  if (found.held_.outcome_ == held::outcome::no_database) {
    text << std::format("installed: none, there is no database at {}\n", database);
    return;
  }
  text << std::format("installed in {}{}: {} bundle{}\n", database,
                      found.held_.older_ ? ", a database of an earlier release, not migrated" : "", found.workflows_.size(),
                      found.workflows_.size() == 1 ? "" : "s");
  for (auto const& each : found.workflows_) {
    text << std::format("{}@{}: {}  {}\n", display(each.bundle_.name_), each.bundle_.version_, said(verdict(each)),
                        display(each.bundle_.state_));
    if (!each.why_.empty()) {
      text << std::format("    {}\n", display(each.why_));
    }
    if (!each.bundle_.stored_manifest_) {
      text << "  installed by a release that stored no manifest: the entry is called main.lua here, and no child is listed\n";
    }
    print_findings(text, each.findings_);
    if (auto const count = each.bundle_.waiting_.size(); count > 0) {
      text << std::format("  {} of it {} not ended:\n", count == 1 ? "1 run" : std::format("{} runs", count),
                          count == 1 ? "has" : "have");
      for (auto const& run : each.bundle_.waiting_) {
        text << std::format("    {} ({})\n", display(run.run_), run.status_);
      }
    }
  }
}

void print(engine::commands::context& invocation, report const& found) {
  if (invocation.json_) {
    auto out = json::writer{};
    out.begin_object().key("format").value("centurion.workflow-check.v1").key("centurion").value(CENTURION_VERSION);
    out.key("installed_read").value(found.installed_ && found.installed_->held_.outcome_ != held::outcome::not_checked);
    out.key("exit_status").value(exit_note).key("workflows").begin_array();
    for (auto const& each : found.workflows_) {
      out.begin_object().key("name").value(each.name_).key("version").value(each.version_);
      out.key("folder").value(each.folder_).key("verdict").value(verdict(each.findings_));
      write_findings(out, each.findings_);
      out.end_object();
    }
    out.end_array().key("unread").begin_array();
    for (auto const& each : found.unread_) {
      out.begin_object().key("folder").value(each.folder_).key("why").value(each.why_).end_object();
    }
    out.end_array();
    if (found.installed_) {
      write_installed(out, *found.installed_);
    }
    out.end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return;
  }
  auto& text = invocation.out_;
  for (auto const& each : found.workflows_) {
    text << std::format("{}@{}: {}  {}\n", display(each.name_), each.version_, said(verdict(each.findings_)),
                        display(each.folder_));
    print_findings(text, each.findings_);
  }
  for (auto const& each : found.unread_) {
    invocation.err_ << std::format("cannot be read: {}: {}\n", display(each.folder_), display(each.why_));
  }
  if (found.installed_) {
    print_installed(invocation, *found.installed_);
  }
  auto const untold =
      std::ranges::any_of(found.workflows_, [](checked const& each) { return verdict(each.findings_) == "cannot_tell"; }) ||
      (found.installed_ && std::ranges::any_of(found.installed_->workflows_,
                                               [](checked_installed const& each) { return verdict(each) == "cannot_tell"; }));
  if (untold) {
    text << "not every workflow could be read: exit status 0 does not mean that each is fine\n";
  }
  if (!found.installed_) {
    if (found.workflows_.empty() && found.unread_.empty()) {
      text << "no workflow was checked: config.toml lists no folder with one\n";
    }
    text << installed_note << '\n';
  }
}

} // namespace

auto workflow_changes(engine::commands::context& invocation, workflow_changes_arguments const& /*args*/)
    -> engine::commands::exit_code {
  auto const list = changes::built_in();
  if (!list) {
    return handlers::fail(invocation, list.error());
  }
  if (invocation.json_) {
    auto out = json::writer{};
    out.begin_object().key("format").value("centurion.workflow-changes.v1").key("centurion").value(CENTURION_VERSION);
    out.key("entries").begin_array();
    for (auto const& each : list->entries_) {
      out.begin_object().key("tool").value(each.tool_).key("kind").value(each.kind_).key("change").value(each.change_);
      out.key("in").value(each.in_);
      if (!each.announced_in_.empty()) {
        out.key("announced_in").value(each.announced_in_);
      }
      write_names(out, "replaced_by", each.replaced_by_);
      if (!each.instead_of_.empty()) {
        write_names(out, "instead_of", each.instead_of_);
      }
      out.key("must_change").value(each.must_change_).key("what").value(each.what_).end_object();
    }
    out.end_array().end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  for (auto const& each : list->entries_) {
    invocation.out_ << std::format("{}  {}  {}{}\n    {}\n", each.in_, each.change_, each.tool_,
                                   each.must_change_ ? "  (a workflow that uses it must change)" : "", each.what_);
  }
  return exit_code::ok;
}

auto workflow_check(engine::commands::context& invocation, workflow_check_arguments const& args) -> engine::commands::exit_code {
  if ((!args.folders_.empty() && args.configured_) || (args.folders_.empty() && !args.configured_ && !args.installed_)) {
    handlers::fail(invocation, "give the folders to check or --configured for those of config.toml, not both, or --installed");
    return exit_code::usage;
  }
  auto list = changes::built_in();
  if (!list) {
    return handlers::fail(invocation, list.error());
  }
  if (args.changes_) {
    auto const file = fs::path{*args.changes_};
    auto       in   = std::ifstream{file, std::ios::binary};
    if (!in) {
      return handlers::fail(invocation, std::format("{} cannot be read", display(file.string())));
    }
    auto const text  = std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    auto       other = changes::parse_list(text, &*list);
    if (!other) {
      return handlers::fail(invocation, std::format("{}: {}", display(file.string()), display(other.error())));
    }
    list = std::move(*other);
  }
  auto library = std::string_view{};
  for (auto const& module : invocation.options_.lua_modules_) {
    if (module.name_ == "centurion.workflow") {
      library = module.source_;
    }
  }
  auto found = report{};
  if (args.configured_) {
    auto const catalogue = folders::load_configured();
    if (!catalogue) {
      return handlers::fail(invocation, display(catalogue.error()));
    }
    for (auto const& folder : catalogue->folders_) {
      // A folder that gave no workflow at all was not read; a workflow's own problems are its entry's.
      auto const read = std::ranges::contains(catalogue->workflows_, folder.label_, &folders::workflow::label_);
      if (!read && !folder.problems_.empty()) {
        found.unread_.push_back({.folder_ = folder.path_.string(), .why_ = folder.problems_.front()});
      }
    }
    for (auto const& each : catalogue->workflows_) {
      check_folder(each.directory_, each.name_, *list, library, found);
    }
  } else {
    for (auto const folder : args.folders_) {
      auto const bundles = changes::bundle_folders(fs::path{folder});
      if (!bundles) {
        found.unread_.push_back({.folder_ = std::string{folder}, .why_ = bundles.error()});
        continue;
      }
      for (auto const& each : *bundles) {
        check_folder(each, {}, *list, library, found);
      }
    }
  }
  if (args.installed_) {
    found.installed_ = check_installed(held::read(invocation.options_.database_.path_), library, *list);
  }
  print(invocation, found);
  auto const stopping = [](auto const& each) { return std::ranges::any_of(each.findings_, &changes::finding::stops_); };
  auto const failed = std::ranges::any_of(found.workflows_, stopping) || !found.unread_.empty() ||
                      (found.installed_ && (found.installed_->held_.outcome_ == held::outcome::not_checked ||
                                            std::ranges::any_of(found.installed_->workflows_, [&](checked_installed const& each) {
                                              return !each.why_.empty() || stopping(each);
                                            })));
  return failed ? exit_code::failure : exit_code::ok;
}

} // namespace centurion::cmd::centurion
