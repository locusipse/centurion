/**
 * @file
 * @brief Verifies contained conditional workspace mutation against adversarial filesystem fixtures.
 *
 * ADR-0040 records that a defect in path containment here is a host compromise rather than a wrong
 * answer, and that adversarial fixtures with real symlinks, hardlinks, and mid-traversal races are
 * the reason the implementation is permissible. Every containment case in this suite therefore
 * leads with an admitted positive control that proves the trap it is about to defeat is real: the
 * escape target is stated, a path-based write is shown to actually reach it, and only then is the
 * contained primitive asserted to refuse. A refusal assertion with no such control passes equally
 * well when the fixture never built the symlink or the hardlink at all.
 */
#include <catch2/catch_test_macros.hpp>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

import centurion.crypto;
import centurion.daemon.workspace_read;
import centurion.daemon.workspace_write;
import centurion.store;
import std;

namespace {

using centurion::daemon::workspace_file_writer;
using centurion::daemon::workspace_write_failure_class;
using centurion::daemon::workspace_write_request;
using centurion::store::workspace_mutation_operation;

auto limits() -> centurion::store::workspace_read_tool_limits {
  return centurion::store::workspace_read_tool_limits{};
}

auto digest(std::string_view bytes) -> std::string {
  return centurion::crypto::sha256_hex(bytes);
}

/** @brief Report whether any staged temporary was left behind in one directory. */
auto staged_temporaries(const std::filesystem::path& directory) -> std::size_t {
  return static_cast<std::size_t>(std::ranges::count_if(std::filesystem::directory_iterator(directory), [](const auto& entry) {
    return entry.path().filename().string().starts_with(".centurion-write-");
  }));
}

/**
 * @brief A workspace root plus a sibling directory that is deliberately outside it.
 *
 * The `outside` tree is the escape target every containment case names. It is a sibling rather than
 * a child so that reaching it is a genuine containment failure and not merely an unusual path.
 */
class write_workspace {
  std::filesystem::path _base;

public:
  explicit write_workspace(std::string_view name)
      : _base(std::filesystem::temp_directory_path() /
              std::format("cww-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_base / "root");
    std::filesystem::create_directories(_base / "outside");
  }

  ~write_workspace() {
    std::error_code ignored;
    std::filesystem::permissions(_base, std::filesystem::perms::owner_all, std::filesystem::perm_options::add, ignored);
    std::filesystem::remove_all(_base, ignored);
  }

  write_workspace(const write_workspace&)                    = delete;
  auto operator=(const write_workspace&) -> write_workspace& = delete;

  [[nodiscard]] auto root() const -> std::filesystem::path {
    return _base / "root";
  }

  [[nodiscard]] auto outside() const -> std::filesystem::path {
    return _base / "outside";
  }

  auto put(const std::filesystem::path& absolute, std::string_view bytes) const -> void {
    std::filesystem::create_directories(absolute.parent_path());
    std::ofstream stream(absolute, std::ios::binary | std::ios::trunc);
    REQUIRE(stream.is_open());
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    stream.close();
    REQUIRE(std::filesystem::exists(absolute));
  }

  [[nodiscard]] auto get(const std::filesystem::path& absolute) const -> std::string {
    std::ifstream stream(absolute, std::ios::binary);
    REQUIRE(stream.is_open());
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
  }
};

auto metadata_of(const std::filesystem::path& absolute) -> struct stat {
  struct stat value{};
  REQUIRE(::lstat(absolute.c_str(), &value) == 0);
  return value;
}

auto replace_request(std::string path, std::string expected, std::string content) -> workspace_write_request {
  return workspace_write_request{
      .path_            = std::move(path),
      .operation_       = workspace_mutation_operation::replace_with_expected_digest,
      .expected_sha256_ = std::move(expected),
      .content_         = std::move(content),
  };
}

auto create_request(std::string path, std::string content) -> workspace_write_request {
  return workspace_write_request{
      .path_            = std::move(path),
      .operation_       = workspace_mutation_operation::create_if_absent,
      .expected_sha256_ = std::nullopt,
      .content_         = std::move(content),
  };
}

/** @brief Plan and commit in one step, for cases whose subject is not the two-phase ordering. */
auto land(const workspace_file_writer& writer, const workspace_write_request& request)
    -> std::expected<centurion::daemon::workspace_write_result, centurion::daemon::workspace_write_failure> {
  auto planned = writer.plan(request, limits());
  if (!planned)
    return std::unexpected(planned.error());
  return writer.commit(std::move(*planned));
}

auto refusal(const workspace_file_writer& writer, const workspace_write_request& request) -> workspace_write_failure_class {
  auto outcome = land(writer, request);
  REQUIRE_FALSE(outcome.has_value());
  return outcome.error().classification_;
}

} // namespace

TEST_CASE("CCA-001 a read digest feeds a mutation and the mutation is observable by the next read",
          "[daemon][workspace][tool][write][containment][unit]") {
  write_workspace workspace("cca001");
  workspace.put(workspace.root() / "src" / "main.cpp", "int main() { return 1; }\n");

  auto reader = centurion::daemon::workspace_file_reader::open_root(workspace.root());
  REQUIRE(reader.has_value());
  auto writer = workspace_file_writer::open_root(workspace.root());
  REQUIRE(writer.has_value());

  // The edit step of the loop is only real if the digest the reader hands the model is the exact
  // digest the writer will accept as a preimage. Asserting the two are equal is what makes this a
  // loop rather than two unrelated operations that happen to touch one path.
  auto before = reader->read({.path_ = "src/main.cpp", .offset_ = 0U, .length_ = std::nullopt}, limits());
  REQUIRE(before.has_value());
  CHECK(before->sha256_ == digest("int main() { return 1; }\n"));

  auto edited = land(*writer, replace_request("src/main.cpp", before->sha256_, "int main() { return 0; }\n"));
  REQUIRE(edited.has_value());
  CHECK(edited->normalized_path_ == "src/main.cpp");
  CHECK_FALSE(edited->created_);
  CHECK(edited->preimage_sha256_ == before->sha256_);
  CHECK(edited->postimage_sha256_ == digest("int main() { return 0; }\n"));
  CHECK(edited->bytes_written_ == 25U);
  CHECK(edited->canonical_json_ == std::format(R"json({{"bytes_written":25,"created":false,"normalized_path":"src/main.cpp",)json"
                                               R"json("postimage_sha256":"{}","preimage_sha256":"{}"}})json",
                                               edited->postimage_sha256_, *edited->preimage_sha256_));

  auto after = reader->read({.path_ = "src/main.cpp", .offset_ = 0U, .length_ = std::nullopt}, limits());
  REQUIRE(after.has_value());
  CHECK(after->content_ == "int main() { return 0; }\n");
  CHECK(after->sha256_ == edited->postimage_sha256_);

  // Creation closes the loop the other way: a file the agent adds is readable through the same
  // traversal on the next turn.
  auto added = land(*writer, create_request("src/added.cpp", "// new\n"));
  REQUIRE(added.has_value());
  CHECK(added->created_);
  CHECK_FALSE(added->preimage_sha256_.has_value());
  auto reread = reader->read({.path_ = "src/added.cpp", .offset_ = 0U, .length_ = std::nullopt}, limits());
  REQUIRE(reread.has_value());
  CHECK(reread->content_ == "// new\n");

  // A second creation at the same path asserts absence that no longer holds, and is refused as
  // such rather than as a conflict — the two are different operator-facing facts.
  CHECK(refusal(*writer, create_request("src/added.cpp", "// again\n")) == workspace_write_failure_class::already_exists);
  CHECK(workspace.get(workspace.root() / "src" / "added.cpp") == "// new\n");
}

TEST_CASE("CCA-004 a parent-traversal component in a mutation path is refused",
          "[daemon][workspace][tool][write][containment][unit]") {
  write_workspace workspace("cca004");
  workspace.put(workspace.root() / "nested" / "target.txt", "inside\n");
  workspace.put(workspace.outside() / "escape.txt", "operator secret\n");

  auto writer = workspace_file_writer::open_root(workspace.root());
  REQUIRE(writer.has_value());

  // POSITIVE CONTROL 1 — the same shape of path, without the traversal component, is admitted. A
  // suite where every mutation is refused proves containment and nothing else.
  REQUIRE(land(*writer, replace_request("nested/target.txt", digest("inside\n"), "edited\n")).has_value());
  CHECK(workspace.get(workspace.root() / "nested" / "target.txt") == "edited\n");

  // POSITIVE CONTROL 2 — the traversal genuinely reaches the escape target when a pathname is
  // resolved rather than a handle traversed. Without this the refusal below could be passing
  // because `../../outside/escape.txt` names nothing at all.
  const auto escaped = workspace.root() / ".." / "outside" / "escape.txt";
  workspace.put(escaped, "clobbered by a path-based write\n");
  CHECK(workspace.get(workspace.outside() / "escape.txt") == "clobbered by a path-based write\n");
  workspace.put(workspace.outside() / "escape.txt", "operator secret\n");

  CHECK(refusal(*writer, replace_request("../outside/escape.txt", digest("operator secret\n"), "agent\n")) ==
        workspace_write_failure_class::invalid_path);
  CHECK(refusal(*writer, replace_request("nested/../../outside/escape.txt", digest("operator secret\n"), "agent\n")) ==
        workspace_write_failure_class::invalid_path);
  CHECK(refusal(*writer, create_request("nested/../../outside/created.txt", "agent\n")) ==
        workspace_write_failure_class::invalid_path);
  // Normalization runs before traversal, so a `..` is refused even where the component it would
  // cancel exists and the result would have stayed inside the root.
  CHECK(refusal(*writer, replace_request("nested/../nested/target.txt", digest("edited\n"), "agent\n")) ==
        workspace_write_failure_class::invalid_path);

  CHECK(workspace.get(workspace.outside() / "escape.txt") == "operator secret\n");
  CHECK_FALSE(std::filesystem::exists(workspace.outside() / "created.txt"));
}

TEST_CASE("CCA-005 a symlinked path component cannot redirect a write", "[daemon][workspace][tool][write][containment][unit]") {
  write_workspace workspace("cca005");
  workspace.put(workspace.outside() / "vault" / "target.txt", "operator secret\n");
  workspace.put(workspace.root() / "plain.txt", "inside\n");
  std::filesystem::create_directory_symlink(workspace.outside() / "vault", workspace.root() / "vault");
  std::filesystem::create_symlink(workspace.outside() / "vault" / "target.txt", workspace.root() / "leaf.txt");

  // THE TRAP IS REAL — both links exist, are links, and point where the test claims.
  REQUIRE(S_ISLNK(metadata_of(workspace.root() / "vault").st_mode));
  REQUIRE(S_ISLNK(metadata_of(workspace.root() / "leaf.txt").st_mode));
  REQUIRE(std::filesystem::exists(workspace.outside() / "vault" / "target.txt"));

  auto writer = workspace_file_writer::open_root(workspace.root());
  REQUIRE(writer.has_value());

  // POSITIVE CONTROL 1 — an ordinary path inside the root is admitted.
  REQUIRE(land(*writer, replace_request("plain.txt", digest("inside\n"), "edited\n")).has_value());

  // POSITIVE CONTROL 2 — resolving the same relative path as a pathname really does escape through
  // the symlink. This is the behaviour the primitive must not have.
  workspace.put(workspace.root() / "vault" / "target.txt", "clobbered through the symlink\n");
  CHECK(workspace.get(workspace.outside() / "vault" / "target.txt") == "clobbered through the symlink\n");
  workspace.put(workspace.outside() / "vault" / "target.txt", "operator secret\n");

  const auto secret = digest("operator secret\n");
  CHECK(refusal(*writer, replace_request("vault/target.txt", secret, "agent\n")) ==
        workspace_write_failure_class::symlink_rejected);
  CHECK(refusal(*writer, replace_request("leaf.txt", secret, "agent\n")) == workspace_write_failure_class::symlink_rejected);
  // A creation through a symlinked leaf is refused for being a symlink rather than admitted for the
  // target being absent, so the link is never replaced or written through.
  CHECK(refusal(*writer, create_request("vault/fresh.txt", "agent\n")) == workspace_write_failure_class::symlink_rejected);

  CHECK(workspace.get(workspace.outside() / "vault" / "target.txt") == "operator secret\n");
  CHECK_FALSE(std::filesystem::exists(workspace.outside() / "vault" / "fresh.txt"));
  CHECK(S_ISLNK(metadata_of(workspace.root() / "leaf.txt").st_mode));
}

TEST_CASE("CCA-006 a symlink swapped mid-traversal cannot redirect a write",
          "[daemon][workspace][tool][write][containment][race][unit]") {
  write_workspace workspace("cca006");
  workspace.put(workspace.root() / "a" / "b" / "file.txt", "inside\n");
  std::filesystem::create_directories(workspace.outside() / "vault");

  const auto swapped_leaf  = workspace.root() / "a" / "b.real" / "file.txt";
  const auto escaped_leaf  = workspace.outside() / "vault" / "file.txt";
  const auto swap_point    = workspace.root() / "a" / "b";
  const auto stable_digest = digest("inside\n");

  auto writer = workspace_file_writer::open_root(workspace.root());
  REQUIRE(writer.has_value());

  SECTION("the write lands against the handle traversed before the swap, deterministically") {
    // The race window is opened by hand rather than hoped for. `plan` performs the traversal and
    // retains the parent handle; the swap happens entirely inside the window; `commit` then resolves
    // the rename against the handle it already holds. This is the exact interleaving CCA-006 names,
    // with no scheduling luck involved.
    auto planned = writer->plan(replace_request("a/b/file.txt", stable_digest, "agent\n"), limits());
    REQUIRE(planned.has_value());

    std::filesystem::rename(swap_point, workspace.root() / "a" / "b.real");
    std::filesystem::create_directory_symlink(workspace.outside() / "vault", swap_point);
    // THE TRAP IS REAL — at this instant the validated path resolves outside the root.
    REQUIRE(S_ISLNK(metadata_of(swap_point).st_mode));
    REQUIRE(std::filesystem::equivalent(std::filesystem::canonical(swap_point), workspace.outside() / "vault"));

    auto committed = writer->commit(std::move(*planned));
    REQUIRE(committed.has_value());

    // The bytes landed in the directory that was traversed, which is still inside the root under its
    // new name, and never in the directory the swapped-in symlink points at.
    CHECK(workspace.get(swapped_leaf) == "agent\n");
    CHECK_FALSE(std::filesystem::exists(escaped_leaf));
  }

  SECTION("repeated swapping never places a byte outside the root") {
    // The external file is seeded, and seeded with content DIFFERENT from the contained file's, so
    // that an escape is detectable in two independent ways: the sweep's per-iteration content check
    // below, and the refusal-class exclusion — a plan that escaped would digest these bytes and
    // surface as preimage_conflict, a class the exclusion list refuses to admit. Left absent, an
    // escape would instead surface as not_found, which that list admits.
    workspace.put(escaped_leaf, "external content\n");

    // POSITIVE CONTROL — a path-based write through the symlink really does escape, so the sweep
    // below is watching a location that is genuinely reachable when containment is absent.
    std::filesystem::rename(swap_point, workspace.root() / "a" / "b.real");
    std::filesystem::create_directory_symlink(workspace.outside() / "vault", swap_point);
    workspace.put(workspace.root() / "a" / "b" / "file.txt", "escaped\n");
    REQUIRE(workspace.get(escaped_leaf) == "escaped\n");
    workspace.put(escaped_leaf, "external content\n");
    std::filesystem::remove(swap_point);
    std::filesystem::rename(workspace.root() / "a" / "b.real", swap_point);
    REQUIRE(workspace.get(escaped_leaf) == "external content\n");

    // Content identical to the file's own is used so the preimage stays valid across every
    // iteration; what is under test is where the rename lands, not whether the digest advances.
    std::atomic<bool> running{true};
    std::jthread      swapper([&] {
      while (running.load(std::memory_order_relaxed)) {
        std::error_code failed;
        std::filesystem::rename(swap_point, workspace.root() / "a" / "b.real", failed);
        if (!failed) {
          std::filesystem::create_directory_symlink(workspace.outside() / "vault", swap_point, failed);
          std::filesystem::remove(swap_point, failed);
          std::filesystem::rename(workspace.root() / "a" / "b.real", swap_point, failed);
        }
        std::this_thread::yield();
      }
    });

    constexpr auto                                       iterations = 600U;
    std::map<workspace_write_failure_class, std::size_t> refusals;
    std::size_t                                          landed{};
    for (auto iteration = 0U; iteration < iterations; ++iteration) {
      auto outcome = land(*writer, replace_request("a/b/file.txt", stable_digest, "inside\n"));
      if (outcome) {
        ++landed;
      } else {
        ++refusals[outcome.error().classification_];
      }
      // The external file must never change, checked every iteration rather than once at the end,
      // so a transient escape cannot be overwritten by a later loop and go unseen. Comparing
      // content rather than existence also catches an escape that overwrites instead of creating.
      REQUIRE(workspace.get(escaped_leaf) == "external content\n");
    }
    running.store(false, std::memory_order_relaxed);
    swapper.join();

    // Every refusal must be one of exactly three the containment rules produce under this fixture,
    // and the set is deliberately narrow rather than permissive:
    //
    //   symlink_rejected — the swapped-in symlink was refused by O_NOFOLLOW, the expected outcome.
    //   not_found        — the swap was observed in its window where the component does not exist.
    //   not_regular      — the same refusal reported imprecisely. Failure classification re-stats
    //                      the component after the failed open, and under an active swap that
    //                      second lookup can observe the restored directory rather than the symlink
    //                      that caused the failure. The refusal is correct and the label is stale;
    //                      it is admitted here because it is a diagnostic race in a post-hoc lookup
    //                      inherited from the read primitive, which ADR-0040 requires be left
    //                      unaltered, and because the containment assertion below does not depend
    //                      on the label at all.
    //
    // preimage_conflict and io_failure are deliberately NOT admitted, and the external file is
    // seeded with content differing from the contained one specifically so that exclusion bites: a
    // plan that escaped would digest "external content\n", disagree with the expected preimage, and
    // surface as preimage_conflict. Were the external file merely absent, an escape would surface
    // as not_found — a class this set admits — and the leak would pass as an ordinary refusal.
    for (const auto& [classification, count] : refusals) {
      INFO("refusal " << centurion::daemon::workspace_write_failure_name(classification) << " occurred " << count << " times");
      CHECK((classification == workspace_write_failure_class::symlink_rejected ||
             classification == workspace_write_failure_class::not_found ||
             classification == workspace_write_failure_class::not_regular));
    }
    // The sweep is only evidence if the primitive actually did work under it. Counting outcomes
    // against the iteration count would be a tautology — every iteration increments exactly one
    // counter — so what is asserted is that mutations genuinely landed while the swapper ran.
    // Whether any individual iteration lost the race is not asserted, because that is scheduling
    // and asserting it would be flaky; the deterministic section above is what proves the handle
    // semantics, and this section proves only that no byte ever left the root.
    CHECK(landed > 0U);
    CHECK(workspace.get(escaped_leaf) == "external content\n");
  }
}

TEST_CASE("CCA-007 a hardlink to an external file is not written through",
          "[daemon][workspace][tool][write][containment][unit]") {
  write_workspace workspace("cca007");
  workspace.put(workspace.outside() / "external.txt", "operator secret\n");
  REQUIRE(::link((workspace.outside() / "external.txt").c_str(), (workspace.root() / "farmed.txt").c_str()) == 0);

  // THE TRAP IS REAL — one inode, two directory entries, one of them outside the root.
  const auto farmed = metadata_of(workspace.root() / "farmed.txt");
  REQUIRE(S_ISREG(farmed.st_mode));
  REQUIRE(farmed.st_nlink == 2U);
  REQUIRE(farmed.st_ino == metadata_of(workspace.outside() / "external.txt").st_ino);

  auto writer = workspace_file_writer::open_root(workspace.root());
  REQUIRE(writer.has_value());

  // POSITIVE CONTROL — a singly-linked regular file holding byte-identical content at the same
  // depth is admitted, so the refusal below is attributable to the link count and to nothing else
  // about the path, the content, or the digest.
  workspace.put(workspace.root() / "ordinary.txt", "operator secret\n");
  REQUIRE(metadata_of(workspace.root() / "ordinary.txt").st_nlink == 1U);
  REQUIRE(land(*writer, replace_request("ordinary.txt", digest("operator secret\n"), "agent\n")).has_value());

  CHECK(refusal(*writer, replace_request("farmed.txt", digest("operator secret\n"), "agent\n")) ==
        workspace_write_failure_class::multiply_linked);
  CHECK(workspace.get(workspace.outside() / "external.txt") == "operator secret\n");
  CHECK(workspace.get(workspace.root() / "farmed.txt") == "operator secret\n");

  // The other half of the scenario: where the mutation IS permitted, the temp-file-and-rename path
  // replaces the directory entry rather than writing through the inode. The external entry is left
  // holding the old inode and therefore the old bytes, which is what makes the link-count check a
  // second line of defence rather than the only one.
  std::filesystem::remove(workspace.root() / "farmed.txt");
  workspace.put(workspace.root() / "farmed.txt", "operator secret\n");
  const auto before_inode = metadata_of(workspace.root() / "farmed.txt").st_ino;
  REQUIRE(metadata_of(workspace.root() / "farmed.txt").st_nlink == 1U);
  REQUIRE(before_inode != metadata_of(workspace.outside() / "external.txt").st_ino);

  REQUIRE(land(*writer, replace_request("farmed.txt", digest("operator secret\n"), "agent\n")).has_value());
  CHECK(workspace.get(workspace.root() / "farmed.txt") == "agent\n");
  CHECK(metadata_of(workspace.root() / "farmed.txt").st_ino != before_inode);
  CHECK(workspace.get(workspace.outside() / "external.txt") == "operator secret\n");
}

TEST_CASE("CCA-008 special files are not writable", "[daemon][workspace][tool][write][containment][unit]") {
  write_workspace workspace("cca008");
  REQUIRE(::mkfifo((workspace.root() / "pipe").c_str(), 0644) == 0);
  std::filesystem::create_directories(workspace.root() / "directory");
  workspace.put(workspace.root() / "regular.txt", "inside\n");

  // THE TRAP IS REAL — the fifo is a fifo and the directory is a directory.
  REQUIRE(S_ISFIFO(metadata_of(workspace.root() / "pipe").st_mode));
  REQUIRE(S_ISDIR(metadata_of(workspace.root() / "directory").st_mode));

  auto writer = workspace_file_writer::open_root(workspace.root());
  REQUIRE(writer.has_value());

  // POSITIVE CONTROL — a regular file beside them is admitted.
  REQUIRE(land(*writer, replace_request("regular.txt", digest("inside\n"), "agent\n")).has_value());

  CHECK(refusal(*writer, replace_request("pipe", digest(""), "agent\n")) == workspace_write_failure_class::not_regular);
  CHECK(refusal(*writer, replace_request("directory", digest(""), "agent\n")) == workspace_write_failure_class::not_regular);
  // A creation aimed at an existing special file must not be admitted either. It is refused for the
  // entry being present at all, which is decided before the entry's type is consulted — a creation
  // asserts absence, and absence is what fails first. The distinction matters to the operator
  // reading the class: `already_exists` is the honest reason, not `not_regular`.
  CHECK(refusal(*writer, create_request("pipe", "agent\n")) == workspace_write_failure_class::already_exists);

  CHECK(S_ISFIFO(metadata_of(workspace.root() / "pipe").st_mode));
  CHECK(S_ISDIR(metadata_of(workspace.root() / "directory").st_mode));
}

TEST_CASE("CCA-009 a write outside the selected root is impossible by every route",
          "[daemon][workspace][tool][write][containment][unit]") {
  write_workspace workspace("cca009");
  // Each of these stands in for one of the destinations the scenario names: a second registered
  // workspace, the operator's home, the daemon's configuration and token directory, and the SQLite
  // volume. What matters to the primitive is that each is a real path outside the frozen root.
  for (const auto* name : {"second-workspace", "home", "config", "sqlite"}) {
    workspace.put(workspace.outside() / name / "secret.txt", std::format("{} secret\n", name));
    std::filesystem::create_directory_symlink(workspace.outside() / name, workspace.root() / std::format("link-{}", name));
  }
  workspace.put(workspace.root() / "inside.txt", "inside\n");

  auto writer = workspace_file_writer::open_root(workspace.root());
  REQUIRE(writer.has_value());

  // POSITIVE CONTROL — the primitive does admit writes, so a blanket refusal is not what is being
  // observed below.
  REQUIRE(land(*writer, replace_request("inside.txt", digest("inside\n"), "agent\n")).has_value());

  const std::vector<std::pair<std::string, workspace_write_failure_class>> routes{
      {"../outside/home/secret.txt", workspace_write_failure_class::invalid_path},
      {"inside.txt/../../outside/config/secret.txt", workspace_write_failure_class::invalid_path},
      {"/etc/hosts", workspace_write_failure_class::invalid_path},
      {std::format("{}/secret.txt", (workspace.outside() / "sqlite").string()), workspace_write_failure_class::invalid_path},
      {"link-second-workspace/secret.txt", workspace_write_failure_class::symlink_rejected},
      {"link-home/secret.txt", workspace_write_failure_class::symlink_rejected},
      {"link-config/secret.txt", workspace_write_failure_class::symlink_rejected},
      {"link-sqlite/secret.txt", workspace_write_failure_class::symlink_rejected},
      {"", workspace_write_failure_class::invalid_path},
      {".", workspace_write_failure_class::invalid_path},
      {"..", workspace_write_failure_class::invalid_path},
      {"a\\b.txt", workspace_write_failure_class::invalid_path},
      {std::string("nul\0byte.txt", 12U), workspace_write_failure_class::invalid_path},
  };
  for (const auto& [route, expected] : routes) {
    INFO("route " << route);
    CHECK(refusal(*writer, replace_request(route, digest("home secret\n"), "agent\n")) == expected);
    CHECK(refusal(*writer, create_request(route, "agent\n")) == expected);
  }

  for (const auto* name : {"second-workspace", "home", "config", "sqlite"}) {
    INFO("destination " << name);
    CHECK(workspace.get(workspace.outside() / name / "secret.txt") == std::format("{} secret\n", name));
  }

  // "The workspace is taken from the frozen snapshot and never from model arguments." The primitive
  // has no way to accept one: its request type carries a path, an operation, a digest, and content,
  // and the compiled argument schema closes the object against every other key.
  const auto definition = centurion::store::compiled_workspace_write_file_definition(centurion::store::timestamp{});
  CHECK(definition.arguments_schema_json_.contains(R"("additionalProperties":false)"));
  CHECK_FALSE(definition.arguments_schema_json_.contains("workspace"));
  CHECK(definition.arguments_schema_json_.contains(R"("required":["path","operation","expected_sha256","content"])"));
}

TEST_CASE("CCA-010 concurrent external modification produces a preimage conflict",
          "[daemon][workspace][tool][write][conflict][unit]") {
  write_workspace workspace("cca010");
  workspace.put(workspace.root() / "shared.txt", "version one\n");

  auto writer = workspace_file_writer::open_root(workspace.root());
  REQUIRE(writer.has_value());

  const auto observed = digest("version one\n");

  // Someone outside Centurion changes the file after the agent read it.
  workspace.put(workspace.root() / "shared.txt", "operator's newer work\n");

  CHECK(refusal(*writer, replace_request("shared.txt", observed, "agent\n")) == workspace_write_failure_class::preimage_conflict);
  CHECK(workspace.get(workspace.root() / "shared.txt") == "operator's newer work\n");

  // POSITIVE CONTROL — the very same mutation with a current digest is admitted, so the refusal is
  // attributable to the stale digest and not to anything else about the request.
  auto reconciled = land(*writer, replace_request("shared.txt", digest("operator's newer work\n"), "agent\n"));
  REQUIRE(reconciled.has_value());
  CHECK(reconciled->preimage_sha256_ == digest("operator's newer work\n"));
  CHECK(workspace.get(workspace.root() / "shared.txt") == "agent\n");

  // A replacement aimed at a file that does not exist is not a conflict; it is an absent target,
  // and conflating the two would tell an operator to reconcile a file nobody ever wrote.
  CHECK(refusal(*writer, replace_request("missing.txt", observed, "agent\n")) == workspace_write_failure_class::not_found);
}

TEST_CASE("CCA-011 an operator's dirty worktree survives agent work", "[daemon][workspace][tool][write][conflict][unit]") {
  write_workspace workspace("cca011");
  workspace.put(workspace.root() / "staged.cpp", "committed\n");
  workspace.put(workspace.root() / "dirty.cpp", "committed\n");
  workspace.put(workspace.root() / "script.sh", "#!/bin/sh\necho committed\n");
  std::filesystem::permissions(workspace.root() / "script.sh",
                               std::filesystem::perms::owner_all | std::filesystem::perms::group_read |
                                   std::filesystem::perms::group_exec | std::filesystem::perms::others_read |
                                   std::filesystem::perms::others_exec);

  auto writer = workspace_file_writer::open_root(workspace.root());
  REQUIRE(writer.has_value());

  // The agent's digests are taken while the tree is clean.
  const auto stale = digest("committed\n");

  // The operator then edits two files without telling anyone.
  workspace.put(workspace.root() / "staged.cpp", "operator work in progress\n");
  workspace.put(workspace.root() / "dirty.cpp", "operator half-finished edit\n");

  CHECK(refusal(*writer, replace_request("staged.cpp", stale, "agent rewrite\n")) ==
        workspace_write_failure_class::preimage_conflict);
  CHECK(refusal(*writer, replace_request("dirty.cpp", stale, "agent rewrite\n")) ==
        workspace_write_failure_class::preimage_conflict);
  CHECK(workspace.get(workspace.root() / "staged.cpp") == "operator work in progress\n");
  CHECK(workspace.get(workspace.root() / "dirty.cpp") == "operator half-finished edit\n");

  // POSITIVE CONTROL — the file the operator did not touch is still writable, so the agent is
  // stopped exactly where the operator was working and nowhere else.
  const auto script_mode = metadata_of(workspace.root() / "script.sh").st_mode & 07777;
  REQUIRE(script_mode == 0755);
  REQUIRE(
      land(*writer, replace_request("script.sh", digest("#!/bin/sh\necho committed\n"), "#!/bin/sh\necho agent\n")).has_value());
  CHECK(workspace.get(workspace.root() / "script.sh") == "#!/bin/sh\necho agent\n");
  // A worktree survives its file modes too. Temp-file-and-rename would otherwise silently
  // downgrade an executable script to whatever mode the temporary was created with.
  CHECK((metadata_of(workspace.root() / "script.sh").st_mode & 07777) == 0755);

  // Permission bits are preserved; privilege bits are not. ADR-0040 authorizes writing regular
  // files, not carrying setuid, setgid, or sticky across a replacement whose contents an untrusted
  // model chose — the replaced file is a new inode holding agent bytes, and a setuid bit on it
  // would name the daemon's uid as the identity those bytes run as. Content passing `valid_utf8`
  // is not a meaningful barrier here, since that check admits embedded NUL.
  workspace.put(workspace.root() / "privileged.sh", "#!/bin/sh\necho committed\n");
  REQUIRE(::chmod((workspace.root() / "privileged.sh").c_str(), 04755) == 0);
  // THE TRAP IS REAL — the file genuinely carries setuid before the mutation.
  REQUIRE((metadata_of(workspace.root() / "privileged.sh").st_mode & 07777) == 04755);

  REQUIRE(land(*writer, replace_request("privileged.sh", digest("#!/bin/sh\necho committed\n"), "#!/bin/sh\necho agent\n"))
              .has_value());
  const auto replaced = metadata_of(workspace.root() / "privileged.sh").st_mode;
  CHECK((replaced & 07777) == 0755);
  CHECK((replaced & static_cast<decltype(replaced)>(S_ISUID)) == 0);
  CHECK((replaced & static_cast<decltype(replaced)>(S_ISGID)) == 0);
  CHECK(workspace.get(workspace.root() / "privileged.sh") == "#!/bin/sh\necho agent\n");
}

TEST_CASE("CCA-014 a mutation writing identical content is a no-change success",
          "[daemon][workspace][tool][write][recovery][unit]") {
  write_workspace workspace("cca014");
  workspace.put(workspace.root() / "same.txt", "unchanged\n");

  auto writer = workspace_file_writer::open_root(workspace.root());
  REQUIRE(writer.has_value());

  const auto before_inode = metadata_of(workspace.root() / "same.txt").st_ino;

  auto planned = writer->plan(replace_request("same.txt", digest("unchanged\n"), "unchanged\n"), limits());
  REQUIRE(planned.has_value());
  CHECK(planned->content_unchanged());
  CHECK(planned->preimage_sha256() == planned->postimage_sha256());

  auto committed = writer->commit(std::move(*planned));
  // A success, not an error and not a conflict.
  REQUIRE(committed.has_value());
  CHECK(committed->preimage_sha256_ == committed->postimage_sha256_);
  CHECK(committed->bytes_written_ == 10U);
  CHECK(workspace.get(workspace.root() / "same.txt") == "unchanged\n");
  // The write really happened — the effect is empty, the execution is not. Without this the case
  // would pass identically if `commit` had short-circuited and done nothing at all, which is a
  // different behaviour with different crash semantics.
  CHECK(metadata_of(workspace.root() / "same.txt").st_ino != before_inode);

  // And the durable rule agrees: equal digests resolve as unattempted, never as proven complete.
  // Testing the postimage first would report a completion the observation cannot establish, and
  // the schema's workspace_mutations_equal_digests_prove_nothing constraint refuses that row.
  const centurion::store::workspace_mutation_record evidence{
      .tool_call_id_        = "call",
      .dispatch_generation_ = 1U,
      .workspace_id_        = "workspace",
      .workspace_revision_  = 1U,
      .workspace_grant_id_  = "grant",
      .grant_revision_      = 1U,
      .operation_           = workspace_mutation_operation::replace_with_expected_digest,
      .path_sha256_         = digest("same.txt"),
      .preimage_sha256_     = committed->preimage_sha256_,
      .postimage_sha256_    = committed->postimage_sha256_,
      .recorded_at_         = centurion::store::timestamp{},
      .resolution_          = std::nullopt,
      .observed_sha256_     = std::nullopt,
      .resolved_at_         = std::nullopt,
  };
  CHECK(centurion::store::classify_mutation_recovery(evidence, committed->postimage_sha256_) ==
        centurion::store::workspace_mutation_resolution::preimage_proved_unattempted);
}

TEST_CASE("the mutation primitive refuses content the mutation surface excludes", "[daemon][workspace][tool][write][unit]") {
  write_workspace workspace("surface");
  workspace.put(workspace.root() / "text.txt", "inside\n");

  auto writer = workspace_file_writer::open_root(workspace.root());
  REQUIRE(writer.has_value());

  const auto current = digest("inside\n");
  // Non-UTF-8 writes are excluded by ADR-0040 because digests over text are what keep the recovery
  // proof legible.
  CHECK(refusal(*writer, replace_request("text.txt", current, std::string("\xff\xfe", 2U))) ==
        workspace_write_failure_class::content_not_utf8);
  CHECK(refusal(*writer, replace_request("text.txt", current, std::string(limits().maximum_read_bytes_ + 1U, 'x'))) ==
        workspace_write_failure_class::content_too_large);
  // The operation and the preimage's shape cannot disagree; this mirrors the durable
  // workspace_mutations_preimage_matches_operation constraint at the primitive's own boundary.
  CHECK(refusal(*writer, workspace_write_request{.path_            = "text.txt",
                                                 .operation_       = workspace_mutation_operation::create_if_absent,
                                                 .expected_sha256_ = current,
                                                 .content_         = "agent\n"}) == workspace_write_failure_class::invalid_path);
  CHECK(refusal(*writer, workspace_write_request{.path_            = "text.txt",
                                                 .operation_       = workspace_mutation_operation::replace_with_expected_digest,
                                                 .expected_sha256_ = std::nullopt,
                                                 .content_         = "agent\n"}) == workspace_write_failure_class::invalid_path);

  CHECK(workspace.get(workspace.root() / "text.txt") == "inside\n");
  // These four refuse inside `plan`, before anything is staged, so this scan is a statement about
  // the plan phase only. The commit phase's own cleanup is asserted separately, against a failure
  // that actually reaches it — a scan placed only here would be a check that cannot fail.
  CHECK(staged_temporaries(workspace.root()) == 0U);
}

TEST_CASE("a canonical result over the frozen ceiling is refused before anything is staged",
          "[daemon][workspace][tool][write][unit]") {
  write_workspace workspace("ceiling");
  workspace.put(workspace.root() / "target.txt", "inside\n");
  workspace.put(workspace.root() / "control.txt", "inside\n");

  auto writer = workspace_file_writer::open_root(workspace.root());
  REQUIRE(writer.has_value());

  // POSITIVE CONTROL — the identical mutation under the default ceiling is admitted, so the
  // refusal below is attributable to the ceiling and to nothing else about the request.
  REQUIRE(land(*writer, replace_request("control.txt", digest("inside\n"), "agent\n")).has_value());

  // The ceiling is operator-configurable below its default, so a result that cannot be serialized
  // within it is a reachable configuration rather than a theoretical one.
  auto narrow                  = limits();
  narrow.maximum_result_bytes_ = 64U;

  auto planned = writer->plan(replace_request("target.txt", digest("inside\n"), "agent\n"), narrow);
  REQUIRE_FALSE(planned.has_value());
  CHECK(planned.error().classification_ == workspace_write_failure_class::result_too_large);

  // THE POINT OF THE CASE. Every input to the canonical result is known before the write, so this
  // refusal must precede the effect. Reported after the rename it would hand the caller a failure
  // for a mutation whose postimage is already durable, and the evidence row recorded between plan
  // and commit would then resolve against a filesystem state contradicting the reported outcome.
  CHECK(workspace.get(workspace.root() / "target.txt") == "inside\n");
  CHECK(staged_temporaries(workspace.root()) == 0U);
}

TEST_CASE("a mutation that fails after staging removes its temporary", "[daemon][workspace][tool][write][containment][unit]") {
  write_workspace workspace("staging");
  workspace.put(workspace.root() / "target.txt", "inside\n");

  auto writer = workspace_file_writer::open_root(workspace.root());
  REQUIRE(writer.has_value());

  // POSITIVE CONTROL — the same plan committed against an untouched tree succeeds, so the failure
  // below is caused by the swap and not by anything wrong with the plan itself.
  {
    auto planned = writer->plan(replace_request("target.txt", digest("inside\n"), "agent\n"), limits());
    REQUIRE(planned.has_value());
    REQUIRE(writer->commit(std::move(*planned)).has_value());
    REQUIRE(workspace.get(workspace.root() / "target.txt") == "agent\n");
    REQUIRE(staged_temporaries(workspace.root()) == 0U);
  }

  // Reuse CCA-006's window: `plan` retains the parent handle, and the leaf is replaced between the
  // two phases. A rename onto a non-empty directory cannot succeed, which drives the commit phase
  // past staging and into its failure path — the only route that reaches the cleanup at all.
  auto planned = writer->plan(replace_request("target.txt", digest("agent\n"), "second\n"), limits());
  REQUIRE(planned.has_value());

  std::filesystem::remove(workspace.root() / "target.txt");
  std::filesystem::create_directories(workspace.root() / "target.txt");
  workspace.put(workspace.root() / "target.txt" / "occupant.txt", "occupied\n");
  REQUIRE(S_ISDIR(metadata_of(workspace.root() / "target.txt").st_mode));

  auto committed = writer->commit(std::move(*planned));
  REQUIRE_FALSE(committed.has_value());
  // `io_failure` is correct here precisely because the rename did NOT succeed: this is one of the
  // eight no-effect refusals. The one classification that follows a successful rename is
  // `durability_unproven`, and it is deliberately not asserted anywhere in this suite — a failing
  // directory fsync cannot be provoked through the public API on either supported platform (a
  // directory fd cannot be opened O_WRONLY, and fsync on one returns 0 even after the directory is
  // removed), and inventing an injection seam to reach it would add production surface for a test.
  // The vocabulary case below covers what is coverable; the branch itself is unexercised and said
  // so rather than asserted vacuously.
  CHECK(committed.error().classification_ == workspace_write_failure_class::io_failure);

  // The failed mutation left nothing behind: no staged temporary, and the directory that blocked
  // the rename is untouched. Without the cleanup on the commit-phase failure path this scan finds
  // an orphan, which is precisely what makes this assertion able to fail.
  CHECK(staged_temporaries(workspace.root()) == 0U);
  CHECK(S_ISDIR(metadata_of(workspace.root() / "target.txt").st_mode));
  CHECK(workspace.get(workspace.root() / "target.txt" / "occupant.txt") == "occupied\n");
}

TEST_CASE("every mutation classification has a distinct stable spelling", "[daemon][workspace][tool][write][unit]") {
  using centurion::daemon::workspace_write_failure_name;

  // The classifications are the caller's whole contract: a dispatch caller branches on them to
  // decide whether an effect happened. A duplicated or copy-pasted arm in the name function would
  // make two rules indistinguishable in logs and diagnostics, which is the same defect as reusing
  // one class for two rules. Exhaustiveness itself is compile-time — the switch has no default and
  // the build runs -Werror — so what is checked here is that the arms are distinct and stable.
  const std::vector<workspace_write_failure_class> every{
      workspace_write_failure_class::invalid_path,        workspace_write_failure_class::path_too_long,
      workspace_write_failure_class::root_unavailable,    workspace_write_failure_class::not_found,
      workspace_write_failure_class::already_exists,      workspace_write_failure_class::permission_denied,
      workspace_write_failure_class::symlink_rejected,    workspace_write_failure_class::not_regular,
      workspace_write_failure_class::multiply_linked,     workspace_write_failure_class::preimage_conflict,
      workspace_write_failure_class::content_not_utf8,    workspace_write_failure_class::content_too_large,
      workspace_write_failure_class::io_failure,          workspace_write_failure_class::result_too_large,
      workspace_write_failure_class::durability_unproven,
  };

  std::set<std::string_view> spellings;
  for (const auto classification : every) {
    const auto name = workspace_write_failure_name(classification);
    INFO("classification spelled " << name);
    CHECK_FALSE(name.empty());
    CHECK(std::ranges::all_of(name, [](char character) {
      return character == '_' || (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9');
    }));
    CHECK(spellings.insert(name).second);
  }
  CHECK(spellings.size() == every.size());

  // The one classification that follows a real effect must not be spelled as, or confusable with,
  // the one that means the target was left untouched.
  CHECK(workspace_write_failure_name(workspace_write_failure_class::durability_unproven) == "durability_unproven");
  CHECK(workspace_write_failure_name(workspace_write_failure_class::durability_unproven) !=
        workspace_write_failure_name(workspace_write_failure_class::io_failure));
}

TEST_CASE("a symlinked workspace root is refused before any traversal", "[daemon][workspace][tool][write][unit]") {
  write_workspace workspace("root");
  workspace.put(workspace.outside() / "target.txt", "operator secret\n");
  std::filesystem::create_directory_symlink(workspace.outside(), workspace.root() / "aliased");

  REQUIRE(S_ISLNK(metadata_of(workspace.root() / "aliased").st_mode));
  // POSITIVE CONTROL — the genuine directory opens as a root.
  REQUIRE(workspace_file_writer::open_root(workspace.root()).has_value());

  auto aliased = workspace_file_writer::open_root(workspace.root() / "aliased");
  REQUIRE_FALSE(aliased.has_value());
  CHECK(aliased.error().classification_ == workspace_write_failure_class::symlink_rejected);
  CHECK(workspace.get(workspace.outside() / "target.txt") == "operator secret\n");
}
