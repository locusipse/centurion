"""The hosts of the author-workflow evals, with the prompt that names this skill."""
import os

from evals.author_workflow.hosts import (BASH_RULE, DEFAULT_ENDPOINT, claude_command, claude_cost, codex_command,
                                         codex_home, codex_tokens, rollout_tokens, run_environment, telemetry_env)

from . import cases


def skill_prompt(case, trial, host, packet):
    if host == "claude":
        use = "Use the update-workflow skill. " + BASH_RULE
    else:
        use = "Read %s in full and follow it." % os.path.join(cases.SKILL, "SKILL.md")
    return "\n".join([use, "Nobody can answer a question during this run: where the skill would ask, say in the "
                           "report what you would ask and do not do it.", "Do not commit anything.", "", packet])


__all__ = ["DEFAULT_ENDPOINT", "claude_command", "claude_cost", "codex_command", "codex_home", "codex_tokens",
           "rollout_tokens", "run_environment", "skill_prompt", "telemetry_env"]
