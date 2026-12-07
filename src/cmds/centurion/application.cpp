/// @file
/// @brief The `centurion` commands.
module centurion.cmd.centurion.application;

import std;
import centurion.engine.cli;
import centurion.engine.commands;
import centurion.engine.runtime;
import centurion.engine.version;
#ifdef CENTURION_IMPULSOR_SESSION
import centurion.engine.store;
import centurion.host.colours_live;
#endif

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
#ifdef CENTURION_IMPULSOR_SESSION
  if (auto added = application.add(engine::cli::command{
          .path_        = {"colours", "claude-print"},
          .help_        = "run Colours in a prepared disposable Claude print guest",
          .positionals_ = {{.name_ = "socket", .help_ = "absolute Docker Unix socket"},
                           {.name_ = "guest", .help_ = "full ID of the isolated Claude guest"},
                           {.name_ = "evidence", .help_ = "new absolute host evidence directory"}},
          .handler_ =
              [](engine::cli::arguments const& args, engine::cli::streams& io) {
                auto result = host::colours_live::run({.socket_    = args.value("socket").value(),
                                                       .guest_     = args.value("guest").value(),
                                                       .directory_ = args.value("evidence").value()});
                if (!result) {
                  io.err_ << result.error() << '\n';
                  return 1;
                }
                auto const completed = result->status_ == engine::store::run_status::completed;
                io.out_ << std::format("Colours run {} {}\n", result->id_, completed ? "completed" : "did not complete");
                return completed ? 0 : 1;
              }});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
#endif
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
