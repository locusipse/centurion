"""The cases: small feature specs with acceptance checks, a scratch repository and what a result must show.

A case is a folder of `cases/` with a `case.json`, the spec it names, `repo/` (the scratch repository's files) and
for a translation case `inputs/` (the script to translate). `case.json` has:

    name, title        the folder's name and one line
    spec               the spec file, and `acceptance` the IDs of its acceptance checks
    engine_version     the host surface the bundle is written for
    input              the root run's input (the spec states its shape)
    library            true when the workflow calls the workflow library's parallel and needs its child bundle
    translate          {"script": path}: the bundle is to be a translation of that script; absent otherwise
    agent              the `agent.run` grant the spec's scope allows: `vendors` (exactly the vendors called),
                       `tools` (the tools the spec allows), `commands` (prefixes granted to Claude; empty when
                       none), `max_budget_usd`, `max_deadline_ms` (ceilings) and `max_run_tokens` (ceilings by vendor)
    exec               null, or the `process.exec` grant's `programs` (basenames, exactly), `max_deadline_ms` and
                       `max_output_bytes` (ceilings)
    calls              how many agent calls the workflow makes on its success path
    paths              the runs the graders make, each with a `name`, the fake `script` (markers by vendor, in the
                       order of the calls), the expected `status` (completed or failed), the number of `calls` made
                       by vendor, and optionally `result` (values the result holds), `lengths` (lengths of lists in
                       the result), `code` (an error code the failure shows) and `no_effect` (an activity the run
                       must not have called)
"""
import json
import os

PACKAGE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(PACKAGE))
CASES = os.path.join(PACKAGE, "cases")
PLUGIN = os.path.join(ROOT, "plugins", "centurion")
SKILL = os.path.join(PLUGIN, "skills", "author-workflow")


class Case:
    def __init__(self, folder):
        self.folder = folder
        with open(os.path.join(folder, "case.json"), encoding="utf-8") as handle:
            self.data = json.load(handle)
        self.name = self.data["name"]
        self.title = self.data["title"]
        self.acceptance = self.data["acceptance"]
        self.engine_version = self.data["engine_version"]
        self.input = self.data["input"]
        self.library = self.data["library"]
        self.translate = self.data.get("translate")
        self.agent = self.data["agent"]
        self.exec = self.data["exec"]
        self.calls = self.data["calls"]
        self.paths = self.data["paths"]

    @property
    def spec_path(self):
        return os.path.join(self.folder, self.data["spec"])

    @property
    def repo_dir(self):
        return os.path.join(self.folder, "repo")

    @property
    def recorded(self):
        return os.path.join(PACKAGE, "recorded", self.name)

    def spec_bytes(self):
        with open(self.spec_path, "rb") as handle:
            return handle.read()

    def script_path(self):
        """The script a translation case starts from, or None."""
        return os.path.join(self.folder, self.translate["script"]) if self.translate else None

    def path(self, name):
        return next(p for p in self.paths if p["name"] == name)


def names():
    return sorted(d for d in os.listdir(CASES) if os.path.isfile(os.path.join(CASES, d, "case.json")))


def load(name):
    if name not in names():
        raise KeyError("no case named %s (cases: %s)" % (name, ", ".join(names())))
    return Case(os.path.join(CASES, name))


def all_cases():
    return [load(n) for n in names()]
