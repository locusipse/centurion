/// @file
/// @brief `grant list` and `grant remove`: the folders and programs a run may be granted on this machine.
module centurion.cmd.centurion.application;

import std;
import centurion.config;
import centurion.engine.commands;
import centurion.engine.json;
import centurion.host.grant_list;
import centurion.host.workflow_folders;

namespace centurion::cmd::centurion {

namespace {

namespace grants = host::grant_list;
using engine::commands::exit_code;

auto state_name(grants::state is) -> std::string_view {
  switch (is) {
  case grants::state::holds:
    return "holds";
  case grants::state::other_form:
    return "other form";
  case grants::state::unlisted:
    return "not in a listed folder";
  case grants::state::unseen_child:
    return "child not in a listed folder";
  case grants::state::nothing:
    break;
  }
  return "holds for nothing";
}

auto refusal_name(grants::carry_refusal why) -> std::string_view {
  switch (why) {
  case grants::carry_refusal::no_target:
    return "no_target";
  case grants::carry_refusal::child_missing:
    return "child_missing";
  case grants::carry_refusal::no_digest:
    return "no_digest";
  case grants::carry_refusal::not_listed:
    break;
  }
  return "not_listed";
}

auto kind_name(grants::kind what) -> std::string_view {
  return what == grants::kind::folder ? "folder" : "program";
}

auto list_file() -> std::filesystem::path {
  return config::home() / config::file_name;
}

auto refused(engine::commands::context& invocation, std::string_view message) -> exit_code {
  invocation.err_ << "error: " << display(message) << '\n';
  return exit_code::failure;
}

} // namespace

/// @cond implementation
auto grant_list(engine::commands::context& invocation) -> exit_code {
  auto const file   = list_file();
  auto       listed = grants::load(file);
  if (!listed) {
    return refused(invocation, listed.error());
  }
  // By the workflow each holds for; those that hold for none come first, under no name.
  std::ranges::stable_sort(*listed, {},
                           [](grants::entry const& each) { return std::tie(each.workflow_, each.digest_, each.children_); });
  // What the listed folders hold, to say which entries are a workflow one of them has now.
  auto const folders = host::workflow_folders::load_configured();
  auto const present = folders ? grants::workflows_of(*folders) : grants::read_folders{};
  if (invocation.json_) {
    auto out = engine::json::writer{};
    out.begin_object().key("format").value("centurion.grants.v1").key("file").value(std::string_view{file.string()});
    out.key("grants").begin_array();
    for (auto const& each : *listed) {
      out.begin_object().key("label").value(std::string_view{each.label_}).key("kind").value(kind_name(each.kind_));
      out.key("path").value(std::string_view{each.path_});
      if (each.unusable_.empty()) {
        out.key("workflow").value(std::string_view{each.workflow_}).key("digest").value(std::string_view{each.digest_});
        if (!each.children_.empty()) {
          out.key("children").value(std::string_view{each.children_});
        }
      }
      out.key("state").value(state_name(grants::state_of(each, present.workflows_)));
      if (!each.unusable_.empty()) {
        out.key("why").value(std::string_view{each.unusable_});
      }
      out.end_object();
    }
    out.end_array().end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  auto last = std::optional<std::string>{};
  for (auto const& each : *listed) {
    auto const head = each.unusable_.empty() ? std::format("{}  {}  {}", display(each.workflow_),
                                                           display(std::string_view{each.digest_}.substr(0, 12)),
                                                           state_name(grants::state_of(each, present.workflows_)))
                                             : std::string{"holds for nothing"};
    // One workflow with other workflows under it is another form of it, and another group.
    auto const group = std::format("{}\n{}", head, each.children_);
    if (last != group) {
      invocation.out_ << head << '\n';
      last = group;
    }
    invocation.out_ << std::format("  {:<7}  {}  {}\n", kind_name(each.kind_), display(each.label_), display(each.path_));
    if (!each.unusable_.empty()) {
      invocation.out_ << std::format("           {}\n", display(each.unusable_));
    }
  }
  return exit_code::ok;
}

auto grant_remove(engine::commands::context& invocation, grant_remove_arguments const& args) -> exit_code {
  if (args.label_.has_value() == args.workflow_.has_value()) {
    invocation.err_ << "error: give a label, or --workflow with a workflow's name\n";
    return exit_code::usage;
  }
  auto const removed = args.label_ ? grants::remove(list_file(), *args.label_, grants::terminal_wait)
                                   : grants::remove_workflow(list_file(), *args.workflow_, grants::terminal_wait);
  if (!removed) {
    return refused(invocation, removed.error());
  }
  if (removed->empty()) {
    return refused(invocation, std::format("no approval is {} {}; see centurion grant list", args.label_ ? "named" : "for",
                                           args.label_ ? *args.label_ : *args.workflow_));
  }
  for (auto const& each : *removed) {
    invocation.out_ << std::format("removed {} {}: {}. Runs that are open keep what they were granted\n", kind_name(each.kind_),
                                   display(each.label_), display(each.path_));
  }
  return exit_code::ok;
}

auto grant_carry(engine::commands::context& invocation, grant_carry_arguments const& args) -> exit_code {
  if (args.from_.empty() || args.to_.empty()) {
    invocation.err_ << "error: give --from and --to, the folder of the workflows as they were and as they are to be\n";
    return exit_code::usage;
  }
  auto const from = grants::read_workflows(args.from_);
  if (!from) {
    return refused(invocation, from.error());
  }
  auto const to = grants::read_workflows(args.to_);
  if (!to) {
    return refused(invocation, to.error());
  }
  auto const folders = host::workflow_folders::load_configured();
  if (!folders) {
    return refused(invocation, folders.error());
  }
  auto const listed = grants::workflows_of(*folders);
  for (auto const* each : {&from->problems_, &to->problems_}) {
    for (auto const& problem : *each) {
      invocation.err_ << "warning: " << display(problem) << '\n';
    }
  }
  auto const done = grants::carry(list_file(), from->workflows_, to->workflows_, listed.workflows_, grants::terminal_wait);
  if (!done) {
    return refused(invocation, done.error());
  }
  if (invocation.json_) {
    auto out = engine::json::writer{};
    out.begin_object().key("format").value("centurion.grant-carry.v1").key("added").begin_array();
    for (auto const& each : done->added_) {
      out.begin_object().key("kind").value(kind_name(each.kind_)).key("label").value(each.label_);
      out.key("path").value(each.path_).key("workflow").value(each.workflow_).key("digest").value(each.digest_).end_object();
    }
    out.end_array().key("not_carried").begin_array();
    for (auto const& each : done->not_carried_) {
      out.begin_object().key("workflow").value(each.workflow_).key("to").value(each.to_);
      out.key("reason").value(refusal_name(each.reason_)).key("why").value(each.why_).key("missing").begin_array();
      for (auto const& name : each.missing_) {
        out.value(name);
      }
      out.end_array().end_object();
    }
    out.end_array().key("problems").begin_array();
    for (auto const* each : {&from->problems_, &to->problems_}) {
      for (auto const& problem : *each) {
        out.value(problem);
      }
    }
    out.end_array().end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  for (auto const& each : done->added_) {
    invocation.out_ << std::format("added {} {}: {} for {}\n", kind_name(each.kind_), display(each.label_), display(each.path_),
                                   display(each.workflow_));
  }
  for (auto const& each : done->not_carried_) {
    auto const names = each.to_.empty() ? each.workflow_ : std::format("{} -> {}", each.workflow_, each.to_);
    invocation.out_ << std::format("not carried: {}: {}\n", display(names), display(each.why_));
  }
  if (done->added_.empty() && done->not_carried_.empty()) {
    invocation.out_ << "nothing to carry\n";
  }
  return exit_code::ok;
}

/// @endcond

} // namespace centurion::cmd::centurion
