// The `workspace.changes` capability: a successful snapshot is recorded in Centurion's store under the root run,
// the calling run and the call's key, and the first write wins. A reply that holds no snapshot (`no_worktree`,
// `git_failed`, a branch probe) writes nothing, and a snapshot that cannot be recorded fails the call. The git reads
// themselves are tested in workspace_changes.t.cpp.
#include <catch2/catch_test_macros.hpp>

#include <stdlib.h>

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.store;
import centurion.capabilities.agent_run;
import centurion.capabilities.store_capability;
import centurion.capabilities.workspace_capability;
import centurion.store;

namespace {

namespace fs     = std::filesystem;
namespace engine = centurion::engine;
namespace cap    = centurion::engine::capability;
namespace json   = centurion::engine::json;
namespace store  = centurion::store;
namespace sc     = centurion::capabilities::store_capability;
namespace wc     = centurion::capabilities::workspace_capability;

constexpr auto root_id   = "01a2595a-7588-7988-8083-c03b5c56b70a";
constexpr auto caller_id = "01a2595a-7588-7988-8083-c03b5c56b70b";
constexpr auto identity  = std::string_view{"/engine/centurion.db"};

auto shell(std::string const& command) -> int {
  return std::system(command.c_str());
}

auto write(fs::path const& path, std::string_view text) -> void {
  fs::create_directories(path.parent_path());
  auto out = std::ofstream{path, std::ios::binary};
  out << text;
  REQUIRE(out.good());
}

auto parse(std::string_view text) -> json::document {
  auto document = json::document::parse(text);
  REQUIRE(document.has_value());
  return std::move(*document);
}

auto text_at(json::document const& document, std::string_view pointer) -> std::string {
  CAPTURE(pointer);
  auto text = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<std::string>(); });
  REQUIRE(text.has_value());
  return *text;
}

/// A repository, and a directory for the worktree the root run would have: made when a test asks for it, as the agent does.
class space {
  fs::path _root;

public:
  space() {
    auto error = std::error_code{};
    _root = fs::canonical(fs::temp_directory_path(), error) / ("centurion-workspace-cap-" + engine::crypto::random_hex_token());
    REQUIRE(fs::create_directory(_root));
    write(repository() / "NOTES.md", "The colour of the sky is teal.\n");
    write(repository() / ".gitignore", "*.log\n");
    REQUIRE(shell("git init -q -b main '" + repository().string() + "' && git -C '" + repository().string() +
                  "' add -A && git -C '" + repository().string() +
                  "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init") == 0);
  }
  space(space const&)                    = delete;
  auto operator=(space const&) -> space& = delete;
  ~space() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto repository() const -> fs::path {
    return _root / "repo";
  }
  [[nodiscard]] auto worktree() const -> fs::path {
    return _root / "worktrees" / root_id;
  }
  [[nodiscard]] auto store_file() const -> fs::path {
    return _root / "store.db";
  }
  void make_worktree() const {
    fs::create_directories(worktree().parent_path());
    REQUIRE(shell("git -C '" + repository().string() + "' worktree add -q --detach '" + worktree().string() + "' HEAD") == 0);
  }
  [[nodiscard]] auto grant() const -> std::string {
    return R"({"repository":")" + repository().string() + R"("})";
  }
  [[nodiscard]] auto settings() const -> centurion::capabilities::agent_run::options {
    auto out            = centurion::capabilities::agent_run::options{};
    out.worktrees_root_ = _root / "worktrees";
    return out;
  }
  [[nodiscard]] auto capability(std::optional<fs::path> file) const -> std::shared_ptr<cap::capability> {
    return wc::make(settings(), sc::options{.file_ = std::move(file), .identity_ = std::string{identity}, .probe_ = nullptr});
  }
  [[nodiscard]] auto capability() const -> std::shared_ptr<cap::capability> {
    return capability(store_file());
  }
};

/// One direct call as the run `caller_id` of the tree of `root_id` makes it.
auto invoke(cap::capability& implementation, std::string_view source, std::string_view grant,
            engine::store::workflow_origin origin = engine::store::workflow_origin::file) -> cap::call_outcome {
  auto data   = json::document::parse(source);
  auto limits = json::document::parse(grant);
  REQUIRE(data.has_value());
  REQUIRE(limits.has_value());
  auto executor = engine::async::thread_executor{};
  auto scope    = engine::async::task_scope{executor};
  auto result   = std::optional<cap::call_outcome>{};
  auto consume  = [&]() -> engine::async::task<void> {
    auto context                = cap::capability_context{};
    context.run_id_             = caller_id;
    context.root_run_id_        = root_id;
    context.caller_.origin_     = origin;
    context.granted_by_.origin_ = origin;
    result                      = co_await implementation.call(std::move(context), data->root(), limits->root());
  };
  REQUIRE(scope.spawn(consume()));
  REQUIRE(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

auto json_of(cap::call_outcome const& outcome, bool recorded = false) -> json::document {
  INFO(std::string{outcome ? "" : outcome.error().message_});
  REQUIRE(outcome.has_value());
  auto text = json::minify(recorded ? outcome->recorded_.root() : outcome->value_.root());
  REQUIRE(text.has_value());
  return parse(*text);
}

auto code_of(cap::call_outcome const& outcome) -> std::string {
  REQUIRE_FALSE(outcome.has_value());
  return outcome.error().code_;
}

auto call_text(std::string_view label, std::string_view key) -> std::string {
  return R"({"label":")" + std::string{label} + R"(","key":")" + std::string{key} + R"("})";
}

/// The snapshots in the store, or none when the store does not exist.
auto recorded(space const& where) -> std::vector<store::stored_workspace_snapshot> {
  auto opened = store::open_reader(where.store_file(), identity);
  REQUIRE(opened.has_value());
  if (!*opened) {
    return {};
  }
  auto listed = store::list_workspace_snapshots((*opened)->connection_, root_id, std::nullopt);
  REQUIRE(listed.has_value());
  return std::move(*listed);
}

} // namespace

TEST_CASE("a successful snapshot is recorded in the store and the effect log keeps a reference", "[host][workspace][store]") {
  auto const where = space{};
  where.make_worktree();
  write(where.worktree() / "NOTES.md", "The colour of the sky is teal.\nAnd the agent added this line.\n");
  write(where.worktree() / "NEW.txt", "a new file\n");
  write(where.worktree() / "build.log", "ignored\n");

  auto const capability = where.capability();
  auto const outcome    = invoke(*capability, call_text("after the build", "phase-1.changes-2"), where.grant());
  auto const value      = json_of(outcome);
  CHECK(text_at(value, "/base_commit").size() == 40);
  CHECK(text_at(value, "/diff").contains("+a new file"));

  // The effect log gets the reference alone: no file, no diff.
  auto const reference = json_of(outcome, true);
  CHECK(text_at(reference, "/record") == "workspace_snapshot");
  CHECK(text_at(reference, "/key") == "phase-1.changes-2");
  CHECK(text_at(reference, "/sha256").size() == 64);
  auto const reference_text = json::minify(reference.root()).value();
  CHECK_FALSE(reference_text.contains("NEW.txt"));
  CHECK_FALSE(reference_text.contains("diff"));

  // The row is under the root run and the calling run, with everything a reader needs.
  auto const rows = recorded(where);
  REQUIRE(rows.size() == 1);
  auto const& row = rows.front();
  CHECK(row.run_id_ == root_id);
  CHECK(row.writer_run_id_ == caller_id);
  CHECK(row.call_key_ == "phase-1.changes-2");
  CHECK(row.sha256_ == text_at(reference, "/sha256"));
  CHECK(row.content_.label_ == "after the build");
  CHECK(row.content_.base_commit_ == text_at(value, "/base_commit"));
  CHECK(row.content_.head_ == text_at(value, "/head"));
  REQUIRE(row.content_.files_.size() == 2);
  CHECK(row.content_.files_[0].path_ == "NEW.txt");
  CHECK(row.content_.files_[0].status_ == '?');
  CHECK(row.content_.files_[1].path_ == "NOTES.md");
  CHECK(row.content_.files_[1].status_ == 'M');
  CHECK(row.content_.diff_ == text_at(value, "/diff"));
  CHECK_FALSE(row.content_.truncated_);
}

TEST_CASE("a call under a key that holds a snapshot returns it, and another key records the new tree",
          "[host][workspace][store]") {
  auto const where = space{};
  where.make_worktree();
  write(where.worktree() / "NEW.txt", "first\n");
  auto const capability = where.capability();
  auto const first      = json_of(invoke(*capability, call_text("first", "k-1"), where.grant()));

  // The tree changes, and the same key is asked again: the stored snapshot comes back and nothing is read or written.
  write(where.worktree() / "NEW.txt", "second\n");
  write(where.worktree() / "OTHER.txt", "more\n");
  auto const again = invoke(*capability, call_text("again", "k-1"), where.grant());
  CHECK(json::minify(json_of(again).root()).value() == json::minify(first.root()).value());
  CHECK(text_at(json_of(again, true), "/sha256") ==
        text_at(json_of(invoke(*capability, call_text("x", "k-1"), where.grant()), true), "/sha256"));
  {
    auto const rows = recorded(where);
    REQUIRE(rows.size() == 1);
    CHECK(rows.front().content_.label_ == "first");
  }

  // Even after the worktree is gone, the stored snapshot is the answer.
  fs::remove_all(where.worktree());
  CHECK(json::minify(json_of(invoke(*capability, call_text("late", "k-1"), where.grant())).root()).value() ==
        json::minify(first.root()).value());

  auto const second = json_of(invoke(*capability, call_text("second", "k-2"), where.grant()));
  CHECK(text_at(second, "/error") == "no_worktree");
  CHECK(recorded(where).size() == 1);
}

TEST_CASE("another key reads the tree again and records a second row", "[host][workspace][store]") {
  auto const where = space{};
  where.make_worktree();
  auto const capability = where.capability();
  auto const first      = json_of(invoke(*capability, call_text("clean", "k-1"), where.grant()));
  CHECK(json::minify(first.root().at_key("files").value()).value() == "[]");
  write(where.worktree() / "NEW.txt", "new\n");
  auto const second = json_of(invoke(*capability, call_text("edited", "k-2"), where.grant()));
  CHECK(text_at(second, "/files/0/path") == "NEW.txt");
  auto const rows = recorded(where);
  REQUIRE(rows.size() == 2);
  auto labels = std::vector<std::string>{rows[0].content_.label_, rows[1].content_.label_};
  std::ranges::sort(labels);
  CHECK(labels == std::vector<std::string>{"clean", "edited"});
}

TEST_CASE("no_worktree, git_failed and a branch probe write nothing", "[host][workspace][store]") {
  auto const where      = space{};
  auto const capability = where.capability();

  SECTION("no worktree yet") {
    CHECK(text_at(json_of(invoke(*capability, call_text("early", "k"), where.grant())), "/error") == "no_worktree");
  }
  SECTION("a directory that is not a work tree of the repository") {
    fs::create_directories(where.worktree());
    write(where.worktree() / "file.txt", "x\n");
    CHECK(text_at(json_of(invoke(*capability, call_text("plain", "k"), where.grant())), "/error") == "git_failed");
  }
  SECTION("a branch probe") {
    where.make_worktree();
    write(where.worktree() / "NEW.txt", "new\n");
    auto const probe = json_of(invoke(*capability, R"({"label":"branch free","branch":"feat/chain"})", where.grant()));
    CHECK(probe.root().at_key("branch_exists").and_then([](json::value v) { return v.get<bool>(); }) == false);
  }
  // Not a row, and not even a store file: nothing was recorded, so nothing was opened for writing.
  CHECK_FALSE(fs::exists(where.store_file()));
  CHECK(recorded(where).empty());
}

TEST_CASE("a snapshot that cannot be recorded fails the call, and a reply with no snapshot needs no store",
          "[host][workspace][store]") {
  auto const where = space{};
  SECTION("no store is configured") {
    auto const capability = where.capability(std::nullopt);
    where.make_worktree();
    auto const failed = invoke(*capability, call_text("x", "k"), where.grant());
    CHECK(code_of(failed) == "store_unavailable");
    CHECK(failed.error().message_.contains("no store is configured"));
  }
  SECTION("no store is configured, and there is no worktree") {
    auto const capability = where.capability(std::nullopt);
    CHECK(text_at(json_of(invoke(*capability, call_text("x", "k"), where.grant())), "/error") == "no_worktree");
  }
  SECTION("the store's directory cannot be created") {
    where.make_worktree();
    auto const capability = where.capability(where.repository() / "NOTES.md" / "store.db");
    CHECK(code_of(invoke(*capability, call_text("x", "k"), where.grant())) == "store_unavailable");
  }
  SECTION("the store belongs to another engine database") {
    where.make_worktree();
    {
      auto other = store::open_writer(where.store_file(), "/somewhere/else/centurion.db");
      REQUIRE(other.has_value());
    }
    auto const capability = where.capability();
    auto const failed     = invoke(*capability, call_text("x", "k"), where.grant());
    CHECK(code_of(failed) == "store_mismatch");
    CHECK_FALSE(failed.error().retryable_);
  }
}

TEST_CASE("the call is refused from a script, with an input of the old shape and for an invalid key",
          "[host][workspace][store]") {
  auto const where      = space{};
  auto const capability = where.capability();
  CHECK(code_of(invoke(*capability, call_text("x", "k"), where.grant(), engine::store::workflow_origin::generated)) ==
        "workspace_admission_refused");
  CHECK(code_of(invoke(*capability, R"({"label":"x"})", where.grant())) == "workspace_input_refused");
  CHECK(code_of(invoke(*capability, call_text("x", "has space"), where.grant())) == "workspace_input_refused");
  CHECK(code_of(invoke(*capability, R"({"label":"x","key":"k","branch":"b"})", where.grant())) == "workspace_input_refused");
  CHECK_FALSE(fs::exists(where.store_file()));
}
