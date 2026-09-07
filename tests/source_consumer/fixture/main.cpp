import centurion.daemon;
import std;

auto main(int argc, char** argv) -> int {
  if (argc != 3) {
    return 64;
  }

  const std::filesystem::path migrations_path{argv[1]};
  const std::filesystem::path database_path{argv[2]};
  const auto                  missing_path = migrations_path / "missing";

  centurion::daemon::runtime missing_resources(
      {.database_path_ = database_path, .migrations_path_ = missing_path, .mode_ = centurion::daemon::run_mode::continuous});
  if (missing_resources.initialize() || missing_resources.running() || !missing_resources.shutdown()) {
    return 65;
  }

  centurion::daemon::runtime runtime(
      {.database_path_ = database_path, .migrations_path_ = migrations_path, .mode_ = centurion::daemon::run_mode::continuous});
  if (auto initialized = runtime.initialize(); !initialized) {
    return 66;
  }
  if (!runtime.running()) {
    return 67;
  }
  if (auto stopped = runtime.shutdown(); !stopped) {
    return 68;
  }
  return runtime.running() ? 69 : 0;
}
