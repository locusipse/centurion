/// @file
/// @brief The `centurion` commands.
module centurion.cmd.centurion.application;

import std;
import centurion.engine.cli;
import centurion.engine.version;

namespace centurion::cmd::centurion {

auto version() -> std::string_view {
  return CENTURION_VERSION;
}

auto make_application() -> std::expected<engine::cli::application, std::string> {
  auto application = engine::cli::application("centurion", "Agent loops as Lua workflows on centurion-engine");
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
