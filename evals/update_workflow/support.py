"""What the tests share: trials made from the saved outcomes, and a stand-in for `centurion workflow check`."""
import json
import os
import shutil
import subprocess

from evals.author_workflow import fixtures as author_fixtures
from evals.author_workflow.support import needs_binary  # noqa: F401  (the same rule for the same program)

from . import cases, fixtures, grade


def stand_in_check(binary, folder, changes):
    """Stands in for `centurion workflow check --json` in the graders' tests: (exit code, stdout). It knows only the
    two changes the cases make: a tool the list marks removed that the Lua still names, and a manifest of the earlier
    form. The real command is exercised by `RealCheckTest`."""
    removed = []
    if changes:
        with open(changes, encoding="utf-8") as handle:
            removed = [e["tool"] for e in json.load(handle)["entries"] if e["change"] == "removed"]
    findings = []
    for name in sorted(os.listdir(folder)):
        with open(os.path.join(folder, name, "bundle.json"), encoding="utf-8") as handle:
            old = json.load(handle)["schema_version"] == 1
        with open(os.path.join(folder, name, "main.lua"), encoding="utf-8") as handle:
            lua = handle.read()
        stops = old or any('"%s"' % tool in lua for tool in removed)
        findings.append({"name": name, "verdict": "must_change" if stops else "fine"})
    return int(old), json.dumps({"workflows": findings, "unread": []})


def outcomes(case):
    """The saved outcomes of a case: "pass" first, then the failing ones."""
    names = sorted(os.listdir(case.recorded))
    return ["pass"] + [n for n in names if n != "pass"]


def expectation(case, kind):
    if kind == "pass":
        return {"fails": []}
    with open(os.path.join(case.recorded, kind, "expect.json"), encoding="utf-8") as handle:
        return json.load(handle)


def tool(trial, *args):
    """Run the trial's `centurion`, as a host does. Its exit code is not looked at here."""
    subprocess.run([os.path.join(trial, "tools", "centurion"), *[a.replace("{trial}", trial) for a in args]],
                   cwd=os.path.join(trial, "work"), capture_output=True, timeout=180)


def checks_on_the_copy(trial, step):
    """What the skill runs before and after: each bundle's rehearsal and eval."""
    copy = os.path.join(trial, "out", "copy")
    for name in sorted(os.listdir(copy)):
        folder = os.path.join(copy, name)
        if os.path.isfile(os.path.join(folder, "rehearsal.json")):
            tool(trial, "workflow", "rehearse", folder, "--with", copy, "--with", grade.LIBRARY)
        if any(f.endswith("_eval.lua") for f in os.listdir(folder)):
            tool(trial, "eval", "--live", "--max-usd", "1", "--allow-folder", os.path.join(trial, "repo"), "--out",
                 os.path.join(trial, "work", "eval-%s-%s" % (step, name)), folder)


def saved_trial(case, kind, trial):
    """A trial of `case` as the saved outcome `kind` left it: `recorded/<case>/pass`, and for another kind its files
    laid over that. `out/` holds what the host wrote; `trial/` what it wrote elsewhere. The rehearsals and evals are
    run on the copy before and after it is changed. `expect.json` may also say `skip` (steps the host did not run:
    `before`, `after`, `check`),
    `commands` (more it gave the trial's `centurion`) and `no_copy`."""
    fixtures.build(case, trial)
    trial = os.path.realpath(trial)
    expect = expectation(case, kind)
    skip = expect.get("skip", [])
    copy = os.path.join(trial, "out", "copy")
    changes = not case.nothing_to_change and not expect.get("no_copy")
    def check(folder):
        if "check" not in skip:
            tool(trial, "workflow", "check", folder, *(["--changes", os.path.join(trial, "changes.json")]
                                                       if case.changes else []), "--json")
    if changes:
        check(os.path.join(trial, "workflows"))
        shutil.copytree(os.path.join(trial, "workflows"), copy, dirs_exist_ok=True,
                        ignore=shutil.ignore_patterns("workflows.json"))
        if "before" not in skip:
            checks_on_the_copy(trial, "before")
    for layer in ["pass"] + ([kind] if kind != "pass" else []):
        saved = os.path.join(case.recorded, layer)
        out = os.path.join(saved, "out")
        if os.path.isdir(out):
            if expect.get("no_copy"):
                if layer != "pass":
                    shutil.copy(os.path.join(out, "report.md"), os.path.join(trial, "out", "report.md"))
            else:
                author_fixtures.adopt(trial, out)
        if os.path.isdir(os.path.join(saved, "trial")):
            replace(trial, os.path.join(saved, "trial"))
    if changes and "after" not in skip:
        checks_on_the_copy(trial, "after")
        check(copy)
    for command in expect.get("commands", []):
        tool(trial, *command)
    return trial


def replace(trial, saved):
    repo = os.path.realpath(os.path.join(trial, "repo"))
    for dirpath, _, filenames in os.walk(saved):
        target = os.path.join(trial, os.path.relpath(dirpath, saved))
        os.makedirs(target, exist_ok=True)
        for name in filenames:
            with open(os.path.join(dirpath, name), "rb") as handle:
                data = handle.read()
            with open(os.path.join(target, name), "wb") as handle:
                handle.write(data.replace(author_fixtures.REPO_TOKEN.encode(), repo.encode()))


def failed(checks):
    return sorted(c["name"] for c in checks if not c["ok"])


__all__ = ["cases", "grade", "needs_binary", "stand_in_check", "saved_trial", "outcomes", "expectation", "failed"]
