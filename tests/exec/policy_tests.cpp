// @file policy_tests.cpp
// @brief The command policy format and its validation (task 6929).
//
// This is the allowlist for the largest grant the daemon makes, so most of
// these cases are refusals. The ones that matter are where a permissive
// reading would let a policy mean something its author did not write: a
// misspelled key silently dropping the verb path, a relative binary resolving
// against a working directory, two entries sharing a name.

#include <catch2/catch_test_macros.hpp>

import centurion.crypto;
import centurion.exec;
import std;

namespace {

using centurion::exec::command_policy;
using centurion::exec::find_entry;
using centurion::exec::parse_command_policy;
using centurion::exec::policy_effect;
using centurion::exec::resolve_binary;

constexpr std::string_view one_entry = R"json({
  "entries": [
    {"name": "planar.cli.read", "binary": "/usr/bin/planar", "verb": ["task", "show"],
     "effect": "idempotent", "workspace_cwd": true}
  ]
})json";

auto parsed(std::string_view document) -> command_policy {
  auto policy = parse_command_policy(document);
  INFO((policy.has_value() ? std::string{} : policy.error().message_));
  REQUIRE(policy.has_value());
  return std::move(*policy);
}

auto refusal(std::string_view document) -> centurion::exec::policy_error {
  auto policy = parse_command_policy(document);
  REQUIRE_FALSE(policy.has_value());
  return policy.error();
}

class scratch_directory {
  std::filesystem::path _root;

public:
  explicit scratch_directory()
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-policy-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_root);
  }
  ~scratch_directory() {
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }
  scratch_directory(const scratch_directory&)                    = delete;
  auto operator=(const scratch_directory&) -> scratch_directory& = delete;

  [[nodiscard]] auto path() const -> const std::filesystem::path& {
    return _root;
  }
};

} // namespace

TEST_CASE("a well-formed entry is read exactly as written", "[exec][policy][6929]") {
  const auto policy = parsed(one_entry);
  REQUIRE(policy.entries_.size() == 1U);
  const auto& entry = policy.entries_.front();

  CHECK(entry.name_ == "planar.cli.read");
  CHECK(entry.binary_ == "/usr/bin/planar");
  CHECK(entry.verb_ == std::vector<std::string>{"task", "show"});
  CHECK(entry.effect_ == policy_effect::idempotent);
  CHECK(entry.workspace_cwd_);

  SECTION("and is findable by name") {
    CHECK(find_entry(policy, "planar.cli.read") != nullptr);
    CHECK(find_entry(policy, "planar.cli.write") == nullptr);
  }
}

TEST_CASE("an unknown key is refused rather than ignored", "[exec][policy][6929]") {
  // The case this rule exists for: `arguments` is a plausible misspelling of
  // `verb`, and ignoring it would run the command with NO fixed verb path —
  // an entry for `task show` would accept whatever a caller passed.
  const auto misspelled = refusal(R"json({
    "entries": [
      {"name": "planar.cli", "binary": "/usr/bin/planar", "arguments": ["task", "show"],
       "verb": [], "effect": "idempotent", "workspace_cwd": true}
    ]
  })json");
  CHECK(misspelled.message_.contains("unknown key"));
  CHECK(misspelled.message_.contains("arguments"));

  SECTION("at the document level too") {
    const auto stray = refusal(R"json({"entrys": []})json");
    CHECK(stray.message_.contains("unknown key"));
  }

  SECTION("and a duplicate key is refused") {
    const auto twice = refusal(R"json({
      "entries": [
        {"name": "a", "name": "b", "binary": "/bin/echo", "verb": [], "effect": "pure", "workspace_cwd": false}
      ]
    })json");
    CHECK(twice.message_.contains("duplicate key"));
  }
}

TEST_CASE("a binary that would resolve against a working directory is refused", "[exec][policy][6929]") {
  // PATH is never consulted (ADR-0058), and a relative path would resolve
  // against wherever the daemon happened to be started. Neither is a stable
  // answer to "what runs".
  for (const auto* relative : {"../tool", "bin/tool", "./tool"}) {
    INFO(relative);
    const auto refused = refusal(std::format(R"json({{
      "entries": [
        {{"name": "e", "binary": "{}", "verb": [], "effect": "pure", "workspace_cwd": false}}
      ]
    }})json",
                                             relative));
    CHECK(refused.entry_name_ == "e");
    CHECK(refused.message_.contains("absolute"));
  }

  SECTION("but a bare name is allowed, to be resolved beside centuriond") {
    // It lets a consumer name a sibling tool without hard-coding an install
    // prefix, and still cannot depend on the environment.
    const auto policy = parsed(R"json({
      "entries": [
        {"name": "sibling", "binary": "planar", "verb": [], "effect": "pure", "workspace_cwd": false}
      ]
    })json");
    CHECK(policy.entries_.front().binary_ == "planar");
  }
}

TEST_CASE("an effect outside the real enum is refused", "[exec][policy][6929]") {
  // A policy author cannot invent a safety class the runtime does not
  // implement, and the message names the alternatives because the failure
  // surfaces at host start.
  const auto refused = refusal(R"json({
    "entries": [
      {"name": "e", "binary": "/bin/echo", "verb": [], "effect": "mostly_safe", "workspace_cwd": false}
    ]
  })json");
  CHECK(refused.entry_name_ == "e");
  CHECK(refused.message_.contains("mostly_safe"));
  CHECK(refused.message_.contains("reconcilable"));
}

TEST_CASE("two entries cannot share a name", "[exec][policy][6929]") {
  // An execution records its entry name as policy lineage. Two entries under
  // one name make that lineage ambiguous, and the ambiguity would only surface
  // in an audit, long after it mattered.
  const auto refused = refusal(R"json({
    "entries": [
      {"name": "same", "binary": "/bin/echo", "verb": [], "effect": "pure", "workspace_cwd": false},
      {"name": "same", "binary": "/bin/cat", "verb": [], "effect": "unsafe", "workspace_cwd": true}
    ]
  })json");
  CHECK(refused.entry_name_ == "same");
  CHECK(refused.message_.contains("duplicate"));
}

TEST_CASE("every required field must be present and typed", "[exec][policy][6929]") {
  const auto missing = [](std::string_view body, std::string_view because) {
    INFO(because);
    const auto refused = parse_command_policy(std::format(R"json({{"entries": [{}]}})json", body));
    REQUIRE_FALSE(refused.has_value());
  };

  missing(R"json({"binary": "/bin/echo", "verb": [], "effect": "pure", "workspace_cwd": false})json", "no name");
  missing(R"json({"name": "e", "verb": [], "effect": "pure", "workspace_cwd": false})json", "no binary");
  missing(R"json({"name": "e", "binary": "/bin/echo", "effect": "pure", "workspace_cwd": false})json", "no verb");
  missing(R"json({"name": "e", "binary": "/bin/echo", "verb": [], "workspace_cwd": false})json", "no effect");
  missing(R"json({"name": "e", "binary": "/bin/echo", "verb": [], "effect": "pure"})json", "no workspace_cwd");
  missing(R"json({"name": "e", "binary": "/bin/echo", "verb": "task show", "effect": "pure", "workspace_cwd": false})json",
          "a verb that is not an array");
  missing(R"json({"name": "e", "binary": "/bin/echo", "verb": [1], "effect": "pure", "workspace_cwd": false})json",
          "a verb token that is not a string");
  missing(R"json({"name": "e", "binary": "/bin/echo", "verb": [], "effect": "pure", "workspace_cwd": "yes"})json",
          "workspace_cwd as a string");
  missing(R"json({"name": "", "binary": "/bin/echo", "verb": [], "effect": "pure", "workspace_cwd": false})json",
          "an empty name");
}

TEST_CASE("an empty verb path is allowed", "[exec][policy][6929]") {
  // An entry that grants a whole binary with no fixed verb is a legitimate
  // thing to write; it is simply a broader grant, and refusing it would push
  // authors toward a placeholder verb that means less.
  const auto policy = parsed(R"json({
    "entries": [
      {"name": "whole", "binary": "/bin/echo", "verb": [], "effect": "pure", "workspace_cwd": false}
    ]
  })json");
  CHECK(policy.entries_.front().verb_.empty());
}

TEST_CASE("a policy with no entries grants nothing and is valid", "[exec][policy][6929]") {
  // Distinct from a malformed policy: a consumer that grants no commands is
  // making a coherent statement, and failing startup for it would be wrong.
  const auto policy = parsed(R"json({"entries": []})json");
  CHECK(policy.entries_.empty());
  CHECK(policy.digest_.size() == 64U);
}

TEST_CASE("the digest counts changes, not reformatting", "[exec][policy][6929]") {
  // The digest becomes a `command_policies` revision, and a revision number
  // must count what an author CHANGED. Whitespace, key order and entry order
  // are all spellings of the same policy.
  const auto spelled_one = parsed(R"json({
    "entries": [
      {"name": "b", "binary": "/bin/cat", "verb": ["x"], "effect": "pure", "workspace_cwd": false},
      {"name": "a", "binary": "/bin/echo", "verb": [], "effect": "unsafe", "workspace_cwd": true}
    ]
  })json");
  const auto spelled_another =
      parsed(R"json({"entries":[{"workspace_cwd":true,"effect":"unsafe","verb":[],"binary":"/bin/echo","name":"a"},)json"
             R"json({"verb":["x"],"name":"b","workspace_cwd":false,"binary":"/bin/cat","effect":"pure"}]})json");

  CHECK(spelled_one.canonical_json_ == spelled_another.canonical_json_);
  CHECK(spelled_one.digest_ == spelled_another.digest_);
  CHECK(spelled_one.digest_ == centurion::crypto::sha256_hex(spelled_one.canonical_json_));

  SECTION("but a real change moves it") {
    const auto changed = parsed(R"json({
      "entries": [
        {"name": "b", "binary": "/bin/cat", "verb": ["x"], "effect": "pure", "workspace_cwd": false},
        {"name": "a", "binary": "/bin/echo", "verb": [], "effect": "unsafe", "workspace_cwd": false}
      ]
    })json");
    CHECK(changed.digest_ != spelled_one.digest_);
  }

  SECTION("including a change to the verb path alone") {
    const auto narrowed = parsed(R"json({
      "entries": [
        {"name": "b", "binary": "/bin/cat", "verb": ["x", "y"], "effect": "pure", "workspace_cwd": false},
        {"name": "a", "binary": "/bin/echo", "verb": [], "effect": "unsafe", "workspace_cwd": true}
      ]
    })json");
    CHECK(narrowed.digest_ != spelled_one.digest_);
  }
}

TEST_CASE("a binary is resolved, and a missing one is refused at host start", "[exec][policy][6929]") {
  // Refused when the policy is loaded rather than when a caller invokes it:
  // an entry naming a binary that is not there grants nothing, and finding
  // that out hours later looks like a permission puzzle.
  const scratch_directory scratch;
  const auto              beside = scratch.path() / "sibling-tool";
  std::ofstream(beside) << "#!/bin/sh\n";

  const auto policy = parsed(R"json({
    "entries": [
      {"name": "bare", "binary": "sibling-tool", "verb": [], "effect": "pure", "workspace_cwd": false},
      {"name": "absolute", "binary": "/bin/echo", "verb": [], "effect": "pure", "workspace_cwd": false},
      {"name": "absent", "binary": "/definitely/not/here", "verb": [], "effect": "pure", "workspace_cwd": false}
    ]
  })json");

  auto bare = resolve_binary(*find_entry(policy, "bare"), scratch.path());
  REQUIRE(bare.has_value());
  CHECK(*bare == beside);

  auto absolute = resolve_binary(*find_entry(policy, "absolute"), scratch.path());
  REQUIRE(absolute.has_value());
  CHECK(*absolute == std::filesystem::path("/bin/echo"));

  auto absent = resolve_binary(*find_entry(policy, "absent"), scratch.path());
  REQUIRE_FALSE(absent.has_value());
  CHECK(absent.error().entry_name_ == "absent");
  CHECK(absent.error().message_.contains("does not exist"));

  SECTION("a directory is not a binary") {
    const auto policy_with_directory = parsed(R"json({
      "entries": [
        {"name": "dir", "binary": "/tmp", "verb": [], "effect": "pure", "workspace_cwd": false}
      ]
    })json");
    auto       refused               = resolve_binary(*find_entry(policy_with_directory, "dir"), scratch.path());
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message_.contains("regular file"));
  }
}

TEST_CASE("a document that is not an object is refused", "[exec][policy][6929]") {
  CHECK_FALSE(parse_command_policy("[]").has_value());
  CHECK_FALSE(parse_command_policy("null").has_value());
  CHECK_FALSE(parse_command_policy("not json at all").has_value());
  CHECK_FALSE(parse_command_policy("").has_value());
  CHECK_FALSE(parse_command_policy(R"json({"entries": {"name": "e"}})json").has_value());
  CHECK_FALSE(parse_command_policy(R"json({"entries": ["a string"]})json").has_value());
}
