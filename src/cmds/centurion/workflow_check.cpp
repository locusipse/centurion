/// @file
/// @brief `centurion workflow changes` and `centurion workflow check`. Neither opens a database or runs a workflow's code.
module;

module centurion.cmd.centurion.application;

import std;
import centurion.engine.commands;
import centurion.engine.commands.handlers.shared;
import centurion.engine.json;
import centurion.host.tool_changes;
import centurion.host.workflow_folders;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
namespace handlers = engine::commands::handlers;
namespace changes  = host::tool_changes;
namespace folders  = host::workflow_folders;
namespace json     = engine::json;
namespace fs       = std::filesystem;

// Said with every check in JSON: a program that acts on a check reads the answers, not the exit code alone.
constexpr auto exit_note = std::string_view{
    "exit 0 means that nothing is known to stop now; it does not mean fine: read workflows[].verdict and unread"};

// Said with every check: `bundle install` leaves bundles in the database, which this does not open.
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

struct report {
  std::vector<checked> workflows_;
  std::vector<unread>  unread_;
};

void check_folder(fs::path const& directory, std::string_view name, changes::change_list const& list, report& into) {
  auto const bundle = changes::read_bundle(directory);
  if (!bundle) {
    into.unread_.push_back({.folder_ = directory.string(), .why_ = bundle.error()});
    return;
  }
  auto const read = changes::read_uses(bundle->manifest_, bundle->files_, list);
  if (!read) {
    into.unread_.push_back({.folder_ = directory.string(), .why_ = read.error()});
    return;
  }
  into.workflows_.push_back({.name_     = name.empty() ? bundle->name_ : std::string{name},
                             .version_  = bundle->version_,
                             .folder_   = directory.string(),
                             .findings_ = changes::judge(*read, list, CENTURION_VERSION)});
}

auto verdict(checked const& each) -> std::string_view {
  for (auto const* finding : {"must_change", "cannot_tell", "could_use"}) {
    if (std::ranges::contains(each.findings_, std::string_view{finding}, &changes::finding::finding_)) {
      return finding;
    }
  }
  return "fine";
}

auto said(std::string_view word) -> std::string_view {
  return word == "must_change"   ? "must change"
         : word == "cannot_tell" ? "cannot tell"
         : word == "could_use"   ? "could use something new"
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

void print(engine::commands::context& invocation, report const& found) {
  if (invocation.json_) {
    auto out = json::writer{};
    out.begin_object().key("format").value("centurion.workflow-check.v1").key("centurion").value(CENTURION_VERSION);
    out.key("installed_read").value(false).key("exit_status").value(exit_note).key("workflows").begin_array();
    for (auto const& each : found.workflows_) {
      out.begin_object().key("name").value(each.name_).key("version").value(each.version_);
      out.key("folder").value(each.folder_).key("verdict").value(verdict(each)).key("findings").begin_array();
      for (auto const& finding : each.findings_) {
        out.begin_object().key("finding").value(finding.finding_).key("tool").value(finding.tool_);
        if (finding.finding_ == "must_change") {
          out.key("before").value(finding.before_).key("stops").value(finding.stops_);
        }
        out.key("what").value(finding.what_).key("where").value(finding.where_);
        write_names(out, finding.finding_ == "cannot_tell" ? "may_be" : "replaced_by", finding.replaced_by_);
        out.end_object();
      }
      out.end_array().end_object();
    }
    out.end_array().key("unread").begin_array();
    for (auto const& each : found.unread_) {
      out.begin_object().key("folder").value(each.folder_).key("why").value(each.why_).end_object();
    }
    out.end_array().end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return;
  }
  auto& text = invocation.out_;
  for (auto const& each : found.workflows_) {
    text << std::format("{}@{}: {}  {}\n", display(each.name_), each.version_, said(verdict(each)), display(each.folder_));
    for (auto const& finding : each.findings_) {
      if (finding.finding_ == "must_change") {
        text << std::format("  must change before {}{}: {} ({})\n", finding.before_, finding.stops_ ? ", no longer works" : "",
                            display(finding.tool_), display(finding.where_));
      } else if (finding.finding_ == "cannot_tell") {
        text << std::format("  cannot tell ({}){}\n", display(finding.where_),
                            finding.replaced_by_.empty() ? std::string{}
                                                         : ": it may use " + display(listed(finding.replaced_by_)));
      } else {
        text << std::format("  could use: {} ({})\n", display(finding.tool_), display(finding.where_));
      }
      text << std::format("    {}\n", display(finding.what_));
      if (finding.finding_ == "must_change" && !finding.replaced_by_.empty()) {
        text << std::format("    in its place: {}\n", display(listed(finding.replaced_by_)));
      }
    }
  }
  for (auto const& each : found.unread_) {
    invocation.err_ << std::format("cannot be read: {}: {}\n", display(each.folder_), display(each.why_));
  }
  if (std::ranges::any_of(found.workflows_, [](checked const& each) { return verdict(each) == "cannot_tell"; })) {
    text << "not every workflow could be read: exit status 0 does not mean that each is fine\n";
  }
  if (found.workflows_.empty() && found.unread_.empty()) {
    text << "no workflow was checked: config.toml lists no folder with one\n";
  }
  text << installed_note << '\n';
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
  if (args.folders_.empty() != args.configured_) {
    handlers::fail(invocation, "give the folders to check, or --configured for those of config.toml, not both");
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
      check_folder(each.directory_, each.name_, *list, found);
    }
  } else {
    for (auto const folder : args.folders_) {
      auto const bundles = changes::bundle_folders(fs::path{folder});
      if (!bundles) {
        found.unread_.push_back({.folder_ = std::string{folder}, .why_ = bundles.error()});
        continue;
      }
      for (auto const& each : *bundles) {
        check_folder(each, {}, *list, found);
      }
    }
  }
  print(invocation, found);
  auto const stops = std::ranges::any_of(
      found.workflows_, [](checked const& each) { return std::ranges::any_of(each.findings_, &changes::finding::stops_); });
  return stops || !found.unread_.empty() ? exit_code::failure : exit_code::ok;
}

} // namespace centurion::cmd::centurion
