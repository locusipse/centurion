/**
 * @file
 * @brief Test-only module that derives migration counts instead of hardcoding them.
 *
 * Every new migration used to cost a sweep of the suite: absolute counts such
 * as `run(db) == 31U`, reapply counts such as `reapplied == 17U`, and revert
 * ladders that step down to the migration under test one hand-written rung at
 * a time. A ladder left one rung short still passed, while testing a different
 * migration than the one it named (task 6928).
 *
 * Here those numbers come from the loaded migration set, and a ladder is a
 * target version rather than a count of steps. A test that means "the
 * migration this case exercises" names its version once; everything above it
 * is derived, so adding a migration changes nothing in the test.
 *
 * @note `revert_to` reports through Catch2 `REQUIRE`, like
 * `centurion.test.process_warmup`, so call it only from inside a test case.
 */
module;

#include <catch2/catch_test_macros.hpp>

export module centurion.test.migration_ladder;

import centurion.store;
import std;

export namespace centurion::test {

/**
 * @brief Every migration version a migrator loaded, ascending.
 * @param migrations A loaded migrator; `load` has already validated the pairs.
 * @return The versions its `NNNN_name.up.sql` files declare.
 */
[[nodiscard]] auto migration_versions(const store::migrator& migrations) -> std::vector<std::int64_t>;

/** @brief How many migrations the migrator loaded — what `run` applies to an empty database. */
[[nodiscard]] auto migration_count(const store::migrator& migrations) -> std::size_t;

/** @brief The newest loaded version — what the first `revert` of a current database reverts. */
[[nodiscard]] auto latest_migration(const store::migrator& migrations) -> std::int64_t;

/**
 * @brief How many loaded migrations have a version at or above `version`.
 * @return What `run` reapplies after the database was reverted to just below `version`.
 */
[[nodiscard]] auto migrations_from(const store::migrator& migrations, std::int64_t version) -> std::size_t;

/**
 * @brief Revert, one migration at a time, until `target` is the newest applied.
 * @param migrations Migrator to revert with.
 * @param database Database to revert.
 * @param target Version that must be left on top.
 * @return How many migrations were reverted.
 *
 * Each step must succeed and must revert exactly the version expected, and
 * `target` must be applied when the walk ends; any other state fails the case
 * where it happened. A ladder can therefore neither stop short nor overshoot,
 * however many migrations are added above `target` later.
 */
auto revert_to(const store::migrator& migrations, store::database& database, std::int64_t target) -> std::size_t;

} // namespace centurion::test

namespace centurion::test {

auto migration_versions(const store::migrator& migrations) -> std::vector<std::int64_t> {
  constexpr std::string_view up_suffix = ".up.sql";
  std::vector<std::int64_t>  versions;
  for (const auto& entry : std::filesystem::directory_iterator(migrations.source())) {
    const auto name = entry.path().filename().string();
    if (!name.ends_with(up_suffix)) {
      continue;
    }
    const auto   separator = name.find('_');
    std::int64_t version{};
    const auto   parsed = std::from_chars(name.data(), name.data() + separator, version);
    INFO(name);
    REQUIRE(separator != std::string::npos);
    REQUIRE(parsed.ec == std::errc{});
    versions.push_back(version);
  }
  std::ranges::sort(versions);
  REQUIRE_FALSE(versions.empty());
  return versions;
}

auto migration_count(const store::migrator& migrations) -> std::size_t {
  return migration_versions(migrations).size();
}

auto latest_migration(const store::migrator& migrations) -> std::int64_t {
  return migration_versions(migrations).back();
}

auto migrations_from(const store::migrator& migrations, std::int64_t version) -> std::size_t {
  return static_cast<std::size_t>(
      std::ranges::count_if(migration_versions(migrations), [version](std::int64_t each) { return each >= version; }));
}

auto revert_to(const store::migrator& migrations, store::database& database, std::int64_t target) -> std::size_t {
  const auto status = migrations.status(database);
  INFO((status.has_value() ? std::string_view{} : status.error().message()));
  REQUIRE(status.has_value());

  std::vector<std::int64_t> above;
  bool                      target_applied = false;
  for (const auto& each : *status) {
    if (each.applied_ && each.version_ > target) {
      above.push_back(each.version_);
    }
    target_applied = target_applied || (each.applied_ && each.version_ == target);
  }
  INFO("revert target " << target);
  REQUIRE(target_applied);

  std::ranges::sort(above, std::ranges::greater{});
  for (const auto expected : above) {
    const auto reverted = migrations.revert(database);
    INFO("reverting " << expected << ": " << (reverted.has_value() ? std::string_view{} : reverted.error().message()));
    REQUIRE(reverted.has_value());
    REQUIRE(reverted->has_value());
    REQUIRE(**reverted == expected);
  }

  // Read the result back rather than trusting the walk: whatever `status`
  // now reports as newest is what the caller's next revert will act on.
  const auto after = migrations.status(database);
  INFO((after.has_value() ? std::string_view{} : after.error().message()));
  REQUIRE(after.has_value());
  std::int64_t newest{};
  for (const auto& each : *after) {
    if (each.applied_) {
      newest = std::max(newest, each.version_);
    }
  }
  REQUIRE(newest == target);
  return above.size();
}

} // namespace centurion::test
