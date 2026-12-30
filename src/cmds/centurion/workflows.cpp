/// @file
/// @brief `centurion workflow`, and the loading of a prefixed name before a start.
module centurion.cmd.centurion.application;

import std;
import centurion.engine.commands;
import centurion.engine.commands.handlers.shared;
import centurion.engine.json;
import centurion.engine.lua;
import centurion.engine.runtime;
import centurion.host.grant_list;
import centurion.host.rehearsal;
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
      out.key("reinstalled").value(report->reinstalled_).key("kept_host_modules").value(report->kept_host_modules_).end_object();
    } else {
      invocation.out_ << std::format("{} {} ({})\n", report->reinstalled_ ? "unchanged" : "installed", report->qualified_name_,
                                     report->source_sha256_.substr(0, 12));
      if (report->kept_host_modules_) {
        if (auto const note = folders::kept_modules_note(*host, report->qualified_name_); !note.empty()) {
          invocation.out_ << display(note) << '\n';
        }
      }
    }
  }
  out.end_array();
  if (invocation.json_) {
    invocation.out_ << out.finish().value_or("[]") << '\n';
  }
  return finish();
}

namespace {

// The children a workflow's manifest lists, as written.
auto listed_children(std::filesystem::path const& directory) -> std::vector<std::string> {
  auto       out  = std::vector<std::string>{};
  auto       in   = std::ifstream{directory / "bundle.json", std::ios::binary};
  auto const text = std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
  if (auto const document = engine::json::document::parse(text)) {
    if (auto const list = document->root().at_key("children").and_then([](engine::json::value v) { return v.get_array(); })) {
      for (auto const each : *list) {
        out.emplace_back(each.get<std::string_view>().value_or(""));
      }
    }
  }
  return out;
}

// Whether a child reference, `name` or `name@version`, with the folder's prefix or without it, names @p sibling.
auto is_named(std::string_view reference, folders::workflow const& sibling) -> bool {
  auto const at      = reference.rfind('@');
  auto const name    = reference.substr(0, at);
  auto const bare    = std::string_view{sibling.name_}.substr(sibling.name_.find('/') + 1);
  auto const version = at == std::string_view::npos ? std::string_view{} : reference.substr(at + 1);
  return (name == sibling.name_ || name == bare) && (version.empty() || version == std::to_string(sibling.version_));
}

} // namespace

auto check_step_file(engine::commands::context& invocation, std::string_view file) -> std::optional<engine::commands::exit_code> {
  auto       failure = std::error_code{};
  auto const at      = std::filesystem::canonical(file, failure);
  if (failure) {
    return std::nullopt;
  }
  for (auto folder = at.parent_path(); folder != folder.root_path(); folder = folder.parent_path()) {
    auto in = std::ifstream{folder / "bundle.json", std::ios::binary};
    if (!in) {
      continue;
    }
    auto const text   = std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    auto       module = at.lexically_relative(folder).replace_extension().generic_string();
    std::ranges::replace(module, '/', '.');
    for (auto const& step : host::rehearsal::own_steps(folder, text)) {
      if (step.module_ != module) {
        continue;
      }
      auto       source_in = std::ifstream{at, std::ios::binary};
      auto const source    = std::string{std::istreambuf_iterator<char>{source_in}, std::istreambuf_iterator<char>{}};
      if (auto const broken = engine::lua::check_activity_source(source, module)) {
        return handlers::fail(invocation, display(*broken));
      }
      auto bundle = std::string{};
      if (auto const document = engine::json::document::parse(text)) {
        if (auto const given = document->root().at_key("name")) {
          bundle = given->get<std::string_view>().value_or("");
        }
      }
      auto const warning = step.refused_.empty() ? std::string{}
                                                 : std::format("it names {}: {} (not_in_bundle_step)", step.refused_,
                                                               host::rehearsal::refused_to_steps(step.refused_));
      if (!warning.empty()) {
        invocation.err_ << std::format("warning: {}\n", display(warning));
      }
      if (invocation.json_) {
        auto out = engine::json::writer{};
        out.begin_object().key("status").value("parses").key("step").value(step.name_).key("bundle").value(bundle);
        if (!warning.empty()) {
          out.key("warning").value(warning);
        }
        out.end_object();
        invocation.out_ << out.finish().value_or("{}") << '\n';
      } else {
        invocation.out_ << std::format("step {} of {}: parses; a step is run by the workflow that calls it\n",
                                       display(step.name_), display(bundle));
      }
      return engine::commands::exit_code::ok;
    }
    break;
  }
  return std::nullopt;
}

auto workflow_digest(engine::commands::context& invocation, workflow_digest_arguments const& args)
    -> engine::commands::exit_code {
  auto const read = host::grant_list::read_workflows(args.folder_);
  if (!read) {
    return handlers::fail(invocation, display(read.error()));
  }
  for (auto const& problem : read->problems_) {
    invocation.err_ << "warning: " << display(problem) << '\n';
  }
  auto out = engine::json::writer{};
  if (invocation.json_) {
    out.begin_object().key("format").value("centurion.workflow-digests.v1").key("workflows").begin_array();
  }
  for (auto const& each : read->workflows_) {
    auto missing = std::vector<std::string>{};
    for (auto const& child : each.children_) {
      if (!child.installed_) {
        missing.push_back(std::format("{}@{}", child.name_, child.version_));
      }
    }
    // The digest over the children is one only when all of them were read.
    auto const below = missing.empty() ? host::grant_list::children_digest(each.children_) : std::string{};
    if (invocation.json_) {
      out.begin_object().key("name").value(each.name_).key("version").value(each.version_);
      out.key("content_sha256").value(each.digest_).key("children_sha256").value(below);
      out.key("missing").begin_array();
      for (auto const& child : missing) {
        out.value(child);
      }
      out.end_array().end_object();
    } else {
      invocation.out_ << std::format("{}  {}  {}", display(each.qualified()), each.digest_, below.empty() ? "-" : below);
      for (std::size_t at = 0; at < missing.size(); ++at) {
        invocation.out_ << (at == 0 ? "  missing: " : ", ") << display(missing[at]);
      }
      invocation.out_ << '\n';
    }
  }
  if (invocation.json_) {
    out.end_array().end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
  }
  return engine::commands::exit_code::ok;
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
  // A child the workflow lists is refused now, not when the run reaches it, after the steps before it.
  auto const listed = listed_children(target->directory_);
  auto const needed = [&](folders::workflow const& sibling) {
    return std::ranges::any_of(listed, [&](std::string_view reference) { return is_named(reference, sibling); });
  };
  for (auto const& child : listed) {
    folders::workflow const* broken = nullptr;
    auto                     ready  = false;
    for (auto const& sibling : found->workflows_) {
      if (sibling.label_ == target->label_ && is_named(child, sibling)) {
        ready  = ready || sibling.ready();
        broken = sibling.ready() ? broken : &sibling;
      }
    }
    if (broken != nullptr && !ready) {
      return handlers::fail(invocation, std::format("{} lists the child {}, which cannot be installed: {}",
                                                    display(target->name_), display(child), display(broken->problems_.back())));
    }
  }
  auto host = handlers::open_runtime(invocation);
  if (!host) {
    return handlers::fail(invocation, host.error());
  }
  auto const install = [&](folders::workflow const& each) {
    auto report = folders::install(
        host->bundles(), each, [&host] { return host->new_identifier(); }, engine::runtime::utc_now(), host->lua_modules());
    if (report && report->kept_host_modules_) {
      if (auto const note = folders::kept_modules_note(*host, report->qualified_name_); !note.empty()) {
        invocation.err_ << display(note) << '\n';
      }
    }
    return report;
  };
  if (auto const report = install(*target); !report) {
    return handlers::fail(invocation, display(report.error()));
  }
  for (auto const& sibling : found->workflows_) {
    if (&sibling == target || sibling.label_ != target->label_) {
      continue;
    }
    if (!sibling.ready()) {
      invocation.err_ << std::format("warning: not installed: {}: {}\n",
                                     display(sibling.name_.empty() ? sibling.directory_.string() : sibling.name_),
                                     display(sibling.problems_.back()));
    } else if (auto const report = install(sibling); !report) {
      if (needed(sibling)) {
        return handlers::fail(invocation, display(report.error()));
      }
      invocation.err_ << "warning: not installed: " << display(report.error()) << '\n';
    }
  }
  return std::nullopt;
}

} // namespace centurion::cmd::centurion
