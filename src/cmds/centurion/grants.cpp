/// @file
/// @brief `grant list` and `grant remove`: the folders and programs a run may be granted on this machine.
module centurion.cmd.centurion.application;

import std;
import centurion.config;
import centurion.engine.commands;
import centurion.engine.json;
import centurion.host.grant_list;

namespace centurion::cmd::centurion {

namespace {

namespace grants = host::grant_list;
using engine::commands::exit_code;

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
  auto const listed = grants::load(file);
  if (!listed) {
    return refused(invocation, listed.error());
  }
  if (invocation.json_) {
    auto out = engine::json::writer{};
    out.begin_object().key("format").value("centurion.grants.v1").key("file").value(std::string_view{file.string()});
    out.key("grants").begin_array();
    for (auto const& each : *listed) {
      out.begin_object().key("label").value(std::string_view{each.label_}).key("kind").value(kind_name(each.kind_));
      out.key("path").value(std::string_view{each.path_}).end_object();
    }
    out.end_array().end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  for (auto const& each : *listed) {
    invocation.out_ << std::format("{:<7}  {}  {}\n", kind_name(each.kind_), display(each.label_), display(each.path_));
  }
  return exit_code::ok;
}

auto grant_remove(engine::commands::context& invocation, grant_remove_arguments const& args) -> exit_code {
  auto const removed = grants::remove(list_file(), args.label_, grants::terminal_wait);
  if (!removed) {
    return refused(invocation, removed.error());
  }
  if (removed->empty()) {
    return refused(invocation, std::format("no approval is named {}; see centurion grant list", args.label_));
  }
  for (auto const& each : *removed) {
    invocation.out_ << std::format("removed {} {}: {}. Runs that are open keep what they were granted\n", kind_name(each.kind_),
                                   display(each.label_), display(each.path_));
  }
  return exit_code::ok;
}
/// @endcond

} // namespace centurion::cmd::centurion
