/// @file
/// @brief The `centurion` commands.
module centurion.cmd.centurion.application;

import std;
import centurion.engine.cli;
import centurion.engine.commands;
import centurion.engine.runtime;
import centurion.engine.version;

namespace centurion::cmd::centurion {

auto version() -> std::string_view {
  return CENTURION_VERSION;
}

auto make_application(engine::runtime::runtime_options const& base) -> std::expected<engine::cli::application, std::string> {
  auto application = engine::cli::application("centurion", "Agent loops as Lua workflows on centurion-engine");
  if (auto added = engine::commands::add_globals(application, defaults); !added) {
    return std::unexpected(std::move(added.error()));
  }
  if (auto added = engine::commands::add_commands(application, base); !added) {
    return std::unexpected(std::move(added.error()));
  }
  if (auto added = application.add(engine::cli::command{.path_        = {"run", "watch"},
                                                        .help_        = "watch a run on the local daemon",
                                                        .positionals_ = {{.name_ = "run", .help_ = "workflow run identifier"}},
                                                        .handler_     = engine::commands::bind(base, watch)});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
  auto added =
      application.add(engine::cli::command{.path_    = {"version"},
                                           .help_    = "print the versions this binary was built from",
                                           .handler_ = [](engine::cli::arguments const& /*args*/, engine::cli::streams& io) {
                                             io.out_ << std::format("centurion {}\n", version());
                                             io.out_ << std::format("centurion-engine {}\n",
                                                                    engine::version::to_string(engine::version::current));
                                             return 0;
                                           }});
  if (!added) {
    return std::unexpected(std::move(added.error()));
  }
  return application;
}

} // namespace centurion::cmd::centurion
