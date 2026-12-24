/// @file
/// @brief `centurion workflow`, and the loading of a prefixed name before a start.
module centurion.cmd.centurion.application;

import std;
import centurion.engine.commands;
import centurion.engine.commands.handlers.shared;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.host.workflow_folders;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
namespace handlers = engine::commands::handlers;
namespace folders  = host::workflow_folders;

void strings(engine::json::writer& out, std::vector<std::string> const& values) {
  out.begin_array();
  for (auto const& value : values) {
    out.value(value);
  }
  out.end_array();
}

auto listing_json(folders::catalogue const& found) -> std::string {
  auto out = engine::json::writer{};
  out.begin_object().key("format").value("centurion.workflows.v1").key("folders").begin_array();
  for (auto const& folder : found.folders_) {
    out.begin_object().key("entry").value(folder.label_).key("path").value(folder.path_.string()).key("prefix");
    folder.prefix_.empty() ? out.null() : out.value(folder.prefix_);
    out.key("problems");
    strings(out, folder.problems_);
    out.end_object();
  }
  out.end_array().key("workflows").begin_array();
  for (auto const& workflow : found.workflows_) {
    out.begin_object().key("name");
    workflow.name_.empty() ? out.null() : out.value(workflow.name_);
    out.key("version");
    workflow.version_ == 0 ? out.null() : out.value(workflow.version_);
    out.key("path").value(workflow.directory_.string()).key("entry").value(workflow.label_).key("problems");
    strings(out, workflow.problems_);
    out.end_object();
  }
  out.end_array().end_object();
  return out.finish().value_or("{}");
}

} // namespace

auto workflow_list(engine::commands::context& invocation, workflow_list_arguments const&) -> engine::commands::exit_code {
  auto const found = folders::load_configured();
  if (!found) {
    return handlers::fail(invocation, found.error());
  }
  if (invocation.json_) {
    invocation.out_ << listing_json(*found) << '\n';
    return exit_code::ok;
  }
  // The names and problems hold text from files, so each is made safe for a terminal.
  for (auto const& workflow : found->workflows_) {
    if (!workflow.name_.empty()) {
      invocation.out_ << std::format("{}@{}  {}\n", workflow.name_, workflow.version_, display(workflow.directory_.string()));
    } else {
      invocation.out_ << std::format("(no name)  {}\n", display(workflow.directory_.string()));
    }
    for (auto const& problem : workflow.problems_) {
      invocation.out_ << std::format("  problem: {}\n", display(problem));
    }
  }
  for (auto const& folder : found->folders_) {
    for (auto const& problem : folder.problems_) {
      invocation.out_ << std::format("folder \"{}\": {}\n", display(folder.label_), display(problem));
    }
  }
  return exit_code::ok;
}

auto workflow_install(engine::commands::context& invocation, workflow_install_arguments const& args)
    -> engine::commands::exit_code {
  auto const found = folders::load_configured();
  if (!found) {
    return handlers::fail(invocation, found.error());
  }
  auto chosen  = std::vector<folders::workflow const*>{};
  auto refused = std::size_t{0};
  // A line for each: the command's own error is one message, which would keep only the last.
  auto refuse = [&](std::string_view why) {
    ++refused;
    invocation.err_ << "refused: " << display(why) << '\n';
  };
  auto const finish = [&] {
    return refused == 0 ? exit_code::ok : handlers::fail(invocation, std::format("workflows refused: {}", refused));
  };
  if (args.names_.empty()) {
    for (auto const& workflow : found->workflows_) {
      if (workflow.ready()) {
        chosen.push_back(&workflow);
      } else {
        refuse(std::format("{}: {}", workflow.name_.empty() ? workflow.directory_.string() : workflow.name_,
                           workflow.problems_.back()));
      }
    }
    for (auto const& folder : found->folders_) {
      for (auto const& problem : folder.problems_) {
        invocation.err_ << "warning: " << display(problem) << '\n';
      }
    }
  }
  for (auto const reference : args.names_) {
    auto const selector = handlers::parse_selector(reference);
    if (!selector) {
      refuse(selector.error());
      continue;
    }
    auto const at = folders::find(*found, selector->first);
    if (!at) {
      refuse(at.error());
    } else if (*at == nullptr || (selector->second && *selector->second != (*at)->version_)) {
      refuse(std::format("no listed folder holds {}; see centurion workflow list", reference));
    } else {
      chosen.push_back(*at);
    }
  }
  if (chosen.empty()) {
    return finish();
  }
  auto host = handlers::open_runtime(invocation);
  if (!host) {
    return handlers::fail(invocation, host.error());
  }
  auto out = engine::json::writer{};
  out.begin_array();
  for (auto const* workflow : chosen) {
    auto const report = folders::install(
        host->bundles(), *workflow, [&host] { return host->new_identifier(); }, engine::runtime::utc_now(), host->lua_modules());
    if (!report) {
      refuse(report.error());
    } else if (invocation.json_) {
      out.begin_object().key("bundle").value(report->qualified_name_).key("source_sha256").value(report->source_sha256_);
      out.key("reinstalled").value(report->reinstalled_).end_object();
    } else {
      invocation.out_ << std::format("{} {} ({})\n", report->reinstalled_ ? "unchanged" : "installed", report->qualified_name_,
                                     report->source_sha256_.substr(0, 12));
    }
  }
  out.end_array();
  if (invocation.json_) {
    invocation.out_ << out.finish().value_or("[]") << '\n';
  }
  return finish();
}

auto load_named_workflow(engine::commands::context& invocation, std::string_view reference)
    -> std::optional<engine::commands::exit_code> {
  auto const selector = handlers::parse_selector(reference);
  // Only a prefixed name is looked up; a bad reference is the start's own to report.
  if (!selector || !selector->first.contains('/')) {
    return std::nullopt;
  }
  auto const found = folders::load_configured();
  if (!found) {
    return handlers::fail(invocation, found.error());
  }
  auto const named = folders::find(*found, selector->first);
  if (!named) {
    return handlers::fail(invocation, display(named.error()));
  }
  auto const* target = *named;
  if (target == nullptr || (selector->second && *selector->second != target->version_)) {
    return std::nullopt;
  }
  auto host = handlers::open_runtime(invocation);
  if (!host) {
    return handlers::fail(invocation, host.error());
  }
  auto const install = [&](folders::workflow const& each) {
    return folders::install(
        host->bundles(), each, [&host] { return host->new_identifier(); }, engine::runtime::utc_now(), host->lua_modules());
  };
  if (auto const report = install(*target); !report) {
    return handlers::fail(invocation, display(report.error()));
  }
  for (auto const& sibling : found->workflows_) {
    if (&sibling == target || sibling.label_ != target->label_ || !sibling.ready()) {
      continue;
    }
    if (auto const report = install(sibling); !report) {
      invocation.err_ << "warning: not installed: " << display(report.error()) << '\n';
    }
  }
  return std::nullopt;
}

} // namespace centurion::cmd::centurion
