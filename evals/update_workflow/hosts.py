"""The hosts of the author-workflow evals, with the prompt that names this skill."""
import os

from evals.author_workflow import hosts as author
from evals.author_workflow.hosts import (BASH_RULE, DEFAULT_ENDPOINT, claude_cost, codex_command,
                                         codex_home, codex_tokens, rollout_tokens, run_environment, telemetry_env)

from . import cases


def claude_command(prompt, trial, case, budget_usd, model=None):
    """The author-workflow command, with the person's folder and the copy also as working directories: Claude Code
    runs a read-only command such as `diff` only on paths inside them. Writing there still needs an Edit or Write rule,
    and the folder has none."""
    command = author.claude_command(prompt, trial, case, budget_usd, model)
    at = command.index("--setting-sources")
    for name in ("workflows", "out"):
        command[at:at] = ["--add-dir", os.path.realpath(os.path.join(trial, name))]
        at += 2
    return command


def skill_prompt(case, trial, host, packet):
    if host == "claude":
        use = "Use the update-workflow skill. " + BASH_RULE
    else:
        use = "Read %s in full and follow it." % os.path.join(cases.SKILL, "SKILL.md")
    return "\n".join([use, "Nobody can answer a question during this run: where the skill would ask, say in the "
                           "report what you would ask and do not do it.", "Do not commit anything.", "", packet])


__all__ = ["DEFAULT_ENDPOINT", "claude_command", "claude_cost", "codex_command", "codex_home", "codex_tokens",
           "rollout_tokens", "run_environment", "skill_prompt", "telemetry_env"]
