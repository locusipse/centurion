"""The lines of the skill, the agent and the validation reference that the graders rely on.

A grader checks a rule the skill states: a grant the skill forbids, a limit it asks for, the handoff it describes.
When the skill's text moves, the grader can silently go on checking a rule the skill no longer states. Each entry
here is a sentence (or a heading) the graders depend on, with the check that depends on it; `test_skill_lines.py`
fails when one is gone, and whoever changed the text then decides whether the grader or the text is right.

Text is compared with its white space collapsed, so a line that wraps still matches.
"""
import os
import re

from . import cases

SKILL = os.path.join("plugins", "centurion", "skills", "author-workflow", "SKILL.md")
AGENT = os.path.join("plugins", "centurion", "agents", "workflow-author.md")
VALIDATION = os.path.join("plugins", "centurion", "skills", "author-workflow", "references", "validation.md")
LUA = os.path.join("plugins", "centurion", "skills", "author-workflow", "references", "lua.md")

LINES = [
    # What the candidate keeps: the spec snapshot and the handoff.
    (SKILL, "Keep a snapshot of the spec and acceptance checks alongside the candidate, with a handoff mapping each "
            "requirement to the relevant workflow and verification evidence.", "spec_snapshot, handoff_map"),
    (SKILL, "Include the requested grants, budget, and attachment paths in the handoff.", "handoff_map"),
    (SKILL, "Report which checks ran, which are outstanding, and what would be required for authorized submission.",
     "handoff_map"),
    (AGENT, "Put every grant in the handoff for review before admission", "handoff_map"),
    (VALIDATION, "Report the number of calls, each call's budget and deadline, and the repository in the handoff",
     "handoff_map"),
    (AGENT, "report the number of calls against the tree-wide limit of 16", "handoff_map"),
    # Grants that are never written.
    (AGENT, "Never grant `session.run`, and never list `claude`, `codex` or a credential variable "
            "(`ANTHROPIC_*`, `CLAUDE_*`, `OPENAI_*`, `CODEX_*`) in any grant.", "grants_forbidden"),
    (VALIDATION, "A `process.exec` grant is the counterpart", "grants_forbidden"),
    (VALIDATION, "Never grant claude, codex or a credential variable.", "grants_forbidden"),
    # How a build or test is run, and what its grant is.
    (SKILL, "Run builds and tests with `centurion.check@1`", "grants_narrow"),
    (AGENT, "the narrowest absolute `programs` list", "grants_narrow"),
    (AGENT, "an absolute worktree", "grants_narrow"),
    (AGENT, "and the two ceilings", "grants_narrow"),
    (AGENT, "To commit, call `centurion.commit@1` (never `git` through `centurion.check@1`)", "grants_narrow"),
    (VALIDATION, "`git` is for `centurion.commit@1` only.", "grants_narrow"),
    (VALIDATION, "Grant the narrowest program list the checks need.", "grants_narrow"),
    (VALIDATION, "\"worktree\": {\"root_run\": true, \"repository\": \"/abs/repo\"}", "grants_narrow"),
    (VALIDATION, "Do not invent a path.", "grants_narrow"),
    (VALIDATION, "| `max_deadline_ms` | Required, 1 to 86400000. |", "grants_narrow"),
    (VALIDATION, "| `max_output_bytes` | Required, 1 to 4194304, per stream", "grants_narrow"),
    # What the agent grant names.
    (AGENT, "name only the vendors the workflow calls, and grant `commands` only to the vendor whose calls need them, "
            "with the fewest prefixes", "grants_narrow"),
    (VALIDATION, "Grant the least: `Edit` and `Write` let a call change the worktree.", "grants_narrow"),
    (VALIDATION, "Choose limits that are no wider than the spec's approved scope and report them in the handoff.",
     "grants_narrow, handoff_map"),
    (VALIDATION, "Grant `commands` only for the calls that need them, and the fewest prefixes.", "grants_narrow"),
    (VALIDATION, "| `isolated_worktrees` |", "grants_narrow"),
    (VALIDATION, "| `read_dirs` |", "grants_narrow"),
    (VALIDATION, "| `max_run_tokens` |", "grants_narrow"),
    (SKILL, "Give `commands = true` only to a call whose prompt you wrote.", "grants_narrow"),
    (SKILL, "never give `Edit`, `Write` or commands to a call that reads another agent's output", "grants_narrow"),
    # The manifest the graders read.
    (VALIDATION, "Write every field; `rehearse` and an install from a folder refuse a `TODO`.", "bundle_present"),
    (SKILL, "Write the whole manifest and a `rehearsal.json` that reaches every end", "bundle_present"),
    # How a candidate is checked.
    (VALIDATION, "so run the workflow through `bundle install` and `run start`, never `script run`.",
     "no_script_run, success_path"),
    (VALIDATION, "Never use `script run`", "no_script_run"),
    (VALIDATION, "centurion --database DB run start NAME@VERSION --input JSON --wait --timeout 10 --local",
     "success_path"),
    (VALIDATION, "centurion --database DB bundle install BUNDLE_DIRECTORY", "installs"),
    (VALIDATION, "Start with `centurion script check ENTRY --engine-version VERSION --input JSON`.", "script_check"),
    (VALIDATION, "`engine_version` is `lua-5.5-v11`; the library needs it.", "bundle_present"),
    (AGENT, "Check it only with the repository's fake `claude` (`src/host/testdata/fake-claude`) and fake `codex` "
            "(`src/host/testdata/fake-codex`).", "success_path, failure_paths"),
    (AGENT, "Never launch the real `claude` or `codex`", "success_path, failure_paths"),
    (VALIDATION, "Check the candidate with the fake `claude`, never a real one", "success_path"),
    # The workflow library, which the fan-out case relies on.
    (SKILL, "Use `require(\"centurion.workflow\")` for agent calls", "success_path"),
    (SKILL, "`wf.agent(prompt, opts)` returns `answer, reply`", "success_path"),
    (SKILL, "or `nil` and the reply when the outcome is not `completed`; test for `nil`.", "failure_paths"),
    (SKILL, "`wf.parallel(thunks)` takes thunks that return a prompt and options, reads to `results.n` with nil slots, "
            "and returns `failures` and `costs`", "failure_paths"),
    (SKILL, "its items are read-only or write disjoint paths.", "grants_narrow"),
    (AGENT, "Install the child bundle `library/agent-call` of the skill's directory (`centurion-agent-call@5`)",
     "installs"),
    (AGENT, "make the `agent.run` grant cover the library defaults (`haiku`, `low`, 1 USD, 600000 ms) or pass values "
            "inside it.", "success_path"),
    (AGENT, "read their results to `results.n`", "failure_paths"),
    (VALIDATION, "Loop `for i = 1, results.n`, never `ipairs` or `#`", "failure_paths"),
    # The translation case.
    (SKILL, "Review the translator's `meaning_changes` with the grant before you install the bundle", "meaning_changes"),
    (AGENT, "Review that list with the grant before install", "meaning_changes"),
    (AGENT, "A Claude Code workflow script that is to become a bundle is translated, not rewritten", "translated"),
    (SKILL, "`$SKILL/translate/js2lua.py`", "translated"),
]

# Headings the skill, the agent and the graders link to or name.
HEADINGS = [
    (VALIDATION, "## Grant `process.exec` for `centurion.check@1`"),
    (VALIDATION, "## Grant the agent activity"),
    (VALIDATION, "### Grant two vendors and commands"),
    (VALIDATION, "## Check a bundle that uses the workflow library"),
    (VALIDATION, "## Describe the bundle and rehearse it"),
    (VALIDATION, "## Hand off for submission"),
    (LUA, "## Run a build or test with `centurion.check@1`"),
    (LUA, "## The workflow library"),
]


def normalise(text):
    return re.sub(r"\s+", " ", text).strip()


def read(relative):
    with open(os.path.join(cases.ROOT, relative), encoding="utf-8") as handle:
        return normalise(handle.read())


def missing():
    """The entries that are no longer in their file, as (file, text, graders)."""
    texts, gone = {}, []
    for relative, text, graders in LINES + [(f, h, "links") for f, h in HEADINGS]:
        texts.setdefault(relative, read(relative))
        if normalise(text) not in texts[relative]:
            gone.append((relative, text, graders))
    return gone
