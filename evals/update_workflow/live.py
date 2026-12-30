"""Live runs of these cases: the runner of the author-workflow evals, with this suite's cases, trials, prompt and
graders. THIS CALLS MODELS AND COSTS MONEY, under the same ceilings and refusals (see ../author_workflow/live.py)."""
from evals.author_workflow import live as runner_module

from . import cases, fixtures, grade, hosts

SUITE = runner_module.Suite(name="update-workflow", model_variable="UPDATE_WORKFLOW_EVALS", cases=cases,
                            fixtures=fixtures, grade=grade, hosts=hosts, preflight=lambda binary: None if
                            fixtures.has_check(binary) else "%s has no `workflow check`, which every case starts "
                            "with: build one that has it" % binary)

add_arguments = runner_module.add_arguments


def main(args, env=None, runner=None):
    return runner_module.main(args, **({} if env is None else {"env": env}), runner=runner, suite=SUITE)
