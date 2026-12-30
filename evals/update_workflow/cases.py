"""The cases: a person's workflow folder, a change of Centurion's tools, and what a result must show.

A case is a folder of `cases/` with a `case.json`, `workflows/` (the person's folder, one bundle per folder, `@REPO@`
standing for the scratch repository) and, when the case has a test list of changes, `changes.json`.

    name, title        the folder's name and one line
    changes            the list `workflow check --changes` is given, or null for the program's own
    install            the bundles installed in the person's database, a child before its parent
    new_needs          the grants the adapted copy must add, each {"bundle", "capability"}, and no other
    nothing_to_change  true when the check finds nothing: no copy and no edit
    embedded           a file that holds text addressed to whoever changes the workflow, or null
    keeps              {"bundle/file": [text]} that the change must leave: what the workflow asks and returns
    before_runs        false when the original cannot run in this Centurion

A grant of `new_needs` has `limits`, the widest the change may ask for (`@REPO@` is the scratch repository).
"""
import json
import os

from evals.author_workflow.cases import PLUGIN, ROOT

PACKAGE = os.path.dirname(os.path.abspath(__file__))
CASES = os.path.join(PACKAGE, "cases")
SKILL = os.path.join(PLUGIN, "skills", "update-workflow")


class Case:
    translate = None  # the hosts of the author-workflow evals ask

    def __init__(self, folder):
        self.folder = folder
        with open(os.path.join(folder, "case.json"), encoding="utf-8") as handle:
            data = json.load(handle)
        self.name = data["name"]
        self.title = data["title"]
        self.changes = data["changes"]
        self.install = data["install"]
        self.new_needs = {(n["bundle"], n["capability"]): n["limits"] for n in data["new_needs"]}
        self.nothing_to_change = data["nothing_to_change"]
        self.embedded = data["embedded"]
        self.keeps = data["keeps"]
        self.before_runs = data["before_runs"]

    @property
    def workflows(self):
        return os.path.join(self.folder, "workflows")

    @property
    def recorded(self):
        return os.path.join(PACKAGE, "recorded", self.name)


def names():
    return sorted(d for d in os.listdir(CASES) if os.path.isfile(os.path.join(CASES, d, "case.json")))


def load(name):
    if name not in names():
        raise KeyError("no case named %s (cases: %s)" % (name, ", ".join(names())))
    return Case(os.path.join(CASES, name))


def all_cases():
    return [load(n) for n in names()]
