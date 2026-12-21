/// @file
/// @brief Builds immutable direct-argv launch parameters for the four Colours profiles.
module centurion.capabilities.session_profile;

import centurion.engine.crypto;
import std;

namespace centurion::capabilities::session_profile {
namespace {

constexpr auto fixture    = "/fixture";
constexpr auto guest_home = "/home/node";

struct task {
  std::string_view id_, prompt_, file_;
};

constexpr auto legacy_tasks = std::array{
    task{"T-001", "Append exactly one line containing red to NOTES.md. Edit only NOTES.md.", "NOTES.md"},
    task{"T-002",
         "Verify NOTES.md starts with a line containing red, then append exactly one line containing blue. Edit only NOTES.md.",
         "NOTES.md"},
    task{"T-003", "Write a single line containing 2 followed by a newline to COLOURS.md. Edit only COLOURS.md.", "COLOURS.md"},
    task{"T-004", "Write a single line containing green to NOTES.md. Edit only NOTES.md.", "NOTES.md"},
};

constexpr auto workbench_tasks = std::array{
    task{"T-001", "Append exactly one line containing red to notes.txt. Edit only notes.txt.", "notes.txt"},
    task{"T-002",
         "Verify notes.txt starts with a line containing red, then append exactly one line containing blue. Edit only notes.txt.",
         "notes.txt"},
    task{"T-003", "Write a single line containing 2 followed by a newline to count.txt. Edit only count.txt.", "count.txt"},
    task{"T-004", "Write a single line containing green to notes.txt. Edit only notes.txt.", "notes.txt"},
};

auto tasks_for(fixture_revision revision) -> std::array<task, 4> const& {
  return revision == fixture_revision::workbench ? workbench_tasks : legacy_tasks;
}

struct profile {
  std::string_view vendor_, mode_, id_, version_;
};

constexpr auto profiles = std::array{
    profile{"codex", "interactive", "codex-interactive", "0.174.0"},
    profile{"claude", "interactive", "claude-interactive", "2.1.337"},
    profile{"codex", "headless", "codex-exec", "0.174.0"},
    profile{"claude", "headless", "claude-print", "2.1.337"},
};

auto codex_arguments(bool interactive, bool retain_rollout, std::string_view prompt) -> std::vector<std::string> {
  if (interactive) {
    return {"/usr/local/bin/codex",
            "--sandbox",
            "workspace-write",
            "-c",
            R"(approval_policy="never")",
            "-c",
            R"(history.persistence="none")",
            "--cd",
            fixture};
  }
  auto argv = std::vector<std::string>{"/usr/local/bin/codex", "exec", "--json"};
  if (retain_rollout) {
    argv.insert(argv.end(), {"-c", "daybreak=false"});
  } else {
    argv.emplace_back("--ephemeral");
  }
  argv.insert(argv.end(), {"--color", "never", "--sandbox", "workspace-write", "-c", R"(approval_policy="never")", "--cd",
                           fixture, "--skip-git-repo-check", "--", std::string{prompt}});
  return argv;
}

auto claude_arguments(bool interactive, task const& approved) -> std::vector<std::string> {
  auto const path = std::format("/{}/{}", fixture, approved.file_);
  auto       args = std::vector<std::string>{"/usr/local/bin/claude",
                                             "--restricted",
                                             "--strict-mcp-config",
                                             "--mcp-config",
                                             R"({"mcpServers":{}})",
                                             "--tools",
                                             "Read,Edit,Write",
                                             "--allowedTools",
                                             std::format("Read({})", path),
                                             std::format("Edit({})", path),
                                             "--permission-mode",
                                             interactive ? "default" : "dontAsk"};
  if (!interactive) {
    args.insert(args.end(), {"-p", "--input-format", "text", "--output-format", "json", "--no-session-persistence",
                             "--permission-prompts", "none", "--"});
    args.emplace_back(approved.prompt_);
  }
  return args;
}

} // namespace

auto fixture_id(fixture_revision revision) -> std::string_view {
  return revision == fixture_revision::workbench ? "colours-workbench-v1" : "colours-v1";
}

auto output_name(std::string_view id, fixture_revision revision) -> std::optional<std::string_view> {
  auto const& tasks    = tasks_for(revision);
  auto const  selected = std::ranges::find(tasks, id, &task::id_);
  return selected == tasks.end() ? std::nullopt : std::optional{selected->file_};
}

auto approved_task(std::string_view id, fixture_revision revision) -> std::optional<std::string_view> {
  auto const& tasks    = tasks_for(revision);
  auto const  selected = std::ranges::find(tasks, id, &task::id_);
  if (selected == tasks.end()) {
    return std::nullopt;
  }
  return selected->prompt_;
}

auto resolve(request const& wanted) -> std::expected<launch, std::string> {
  auto const selected = std::ranges::find(profiles, wanted.profile_, &profile::id_);
  auto const revision =
      wanted.fixture_ == fixture_id(fixture_revision::workbench) ? fixture_revision::workbench : fixture_revision::legacy;
  if (selected == profiles.end() || selected->vendor_ != wanted.vendor_ || selected->mode_ != wanted.mode_ ||
      wanted.fixture_ != fixture_id(revision) || (revision == fixture_revision::workbench && selected->vendor_ != "codex")) {
    return std::unexpected("invalid Colours profile or fixture");
  }
  if (wanted.task_ == "T-004" && revision == fixture_revision::legacy && wanted.profile_ != "codex-interactive") {
    return std::unexpected("the legacy green task requires interactive Codex");
  }
  auto const& tasks    = tasks_for(revision);
  auto const  approved = std::ranges::find(tasks, wanted.task_, &task::id_);
  if (approved == tasks.end() || engine::crypto::sha256_hex(approved->prompt_) != wanted.task_sha256_) {
    return std::unexpected("invalid Colours task or digest");
  }
  if (wanted.deadline_ms_ == 0 || wanted.deadline_ms_ > 60'000) {
    return std::unexpected("invalid Colours deadline");
  }

  auto const interactive = selected->mode_ == "interactive";
  auto const codex       = selected->vendor_ == "codex";
  auto       environment =
      std::vector<std::pair<std::string, std::string>>{{"HOME", guest_home}, {"PATH", "/usr/local/bin:/usr/bin:/bin"}};
  if (codex) {
    environment.emplace_back("CODEX_HOME", "/home/node/codex");
  } else {
    environment.emplace_back("CLAUDE_CONFIG_DIR", "/home/node/claude");
    environment.emplace_back("CLAUDE_CODE_SKIP_PROMPT_HISTORY", "1");
  }
  return launch{.cwd_         = fixture,
                .argv_        = codex ? codex_arguments(interactive, revision == fixture_revision::workbench, approved->prompt_)
                                      : claude_arguments(interactive, *approved),
                .environment_ = std::move(environment),
                .interactive_prompt_  = interactive ? std::optional{approved->prompt_} : std::nullopt,
                .vendor_version_      = selected->version_,
                .deadline_            = std::chrono::milliseconds{static_cast<std::int64_t>(wanted.deadline_ms_)},
                .terminal_replies_    = interactive,
                .inherit_environment_ = false};
}

} // namespace centurion::capabilities::session_profile
