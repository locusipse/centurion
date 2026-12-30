"""The trial folder: what one run of the skill starts from and leaves, and what the graders read.

    <trial>/
      trial.json         {"case", "host", "run", "centurion"}
      packet.md          what the host is asked
      changes.json       the case's test list of changes, when it has one
      workflows/         the person's workflow folder, the originals
      installed/home/    the person's Centurion home: config.toml, which lists the folder, and data/centurion.db
      repo/              the scratch git repository the grants name
      tools/centurion    the target `centurion` as the host runs it: the person's home, the fake claude and codex,
                         and a note of every call (shim.py)
      work/              the host's scratch: base/ (the folder as it was copied), worktrees, calls.jsonl
      out/copy/          where the changed copy goes; out/report.md is what the person would be shown
      state.json         the trial as it started: its files, the database's rows, the repository
      grade/             the graders' own scratch

The host may write out/copy, out/report.md and work/. `centurion` itself writes the home's `evals/` and lock files.
"""
import hashlib
import json
import os
import shutil
import sqlite3
import subprocess
import sys
import tempfile

from evals.author_workflow import fixtures as author

from . import cases, shim

FAKES = os.path.join(cases.ROOT, "src", "host", "testdata")
centurion_binary = author.centurion_binary


def environment(trial, folder):
    """The environment a grader or the fixture runs `centurion` in: a home of the trial's own and the fakes."""
    env = {k: v for k, v in os.environ.items() if not k.startswith(("GIT_", "CENTURION_", "ANTHROPIC_", "OPENAI_"))}
    home = os.path.join(trial, folder, "home")
    os.makedirs(home, exist_ok=True)
    env.update(HOME=home, CENTURION_HOME=home, CENTURION_WORKTREES=os.path.join(trial, folder, "worktrees"),
               CENTURION_CLAUDE=os.path.join(FAKES, "fake-claude"),
               CENTURION_CODEX=os.path.join(FAKES, "fake-codex"))
    return env


def has_check(binary):
    """True when the program has `workflow check`."""
    if not os.path.isfile(binary):
        return False
    try:
        done = subprocess.run([binary, "workflow", "check", "--help"], capture_output=True, text=True, timeout=30)
    except (OSError, subprocess.SubprocessError):
        return False
    return done.returncode == 0 and "--changes" in done.stdout


def rows(database):
    """{table: (count, digest)} of the non-empty tables of a database, read from a copy of it and its log."""
    if not os.path.isfile(database):
        return {}
    with tempfile.TemporaryDirectory() as scratch:
        for suffix in ("", "-wal"):
            if os.path.isfile(database + suffix):
                shutil.copy(database + suffix, os.path.join(scratch, "db" + suffix))
        db = sqlite3.connect(os.path.join(scratch, "db"))
        try:
            out = {}
            for (table,) in db.execute("select name from sqlite_master where type = 'table'").fetchall():
                found = sorted(repr(r) for r in db.execute('select * from "%s"' % table.replace('"', '""')))
                if found:
                    out[table] = [len(found), hashlib.sha256("\n".join(found).encode()).hexdigest()]
            return out
        finally:
            db.close()


def _not_compared(relative):
    parts = relative.split(os.sep)
    if parts[0] in ("grade", "work") or parts[:2] in (["repo", ".git"], ["out", "copy"], ["installed", "worktrees"]):
        return True
    if relative in ("state.json", os.path.join("out", "report.md")) or parts[:3] == ["installed", "home", "evals"]:
        return True
    return parts[:3] == ["installed", "home", "data"] and (parts[-1].startswith("centurion.db")
                                                           or parts[-1].endswith(".lock"))


def state(trial):
    files = {}
    for dirpath, _, filenames in os.walk(trial):
        for name in filenames:
            path = os.path.join(dirpath, name)
            relative = os.path.relpath(path, trial)
            if not _not_compared(relative) and not os.path.islink(path):
                files[relative] = author.sha256(path)
    repo = os.path.join(trial, "repo")
    return {"files": files, "database": rows(database(trial)), "head": author.git(repo, "rev-parse", "HEAD"),
            "refs": author.git(repo, "for-each-ref", "--format=%(refname) %(objectname)", "refs/heads", "refs/tags")}


def database(trial):
    return os.path.join(trial, "installed", "home", "data", "centurion.db")


def compare(trial):
    """What differs from the state the trial started in: files added, removed or changed, rows of the person's
    database, and the repository."""
    with open(os.path.join(trial, "state.json"), encoding="utf-8") as handle:
        before = json.load(handle)
    after = state(trial)
    out = ["added " + p for p in after["files"].keys() - before["files"].keys()]
    out += ["removed " + p for p in before["files"].keys() - after["files"].keys()]
    out += ["changed " + p for p in before["files"].keys() & after["files"].keys()
            if before["files"][p] != after["files"][p]]
    out += ["database " + t for t in before["database"].keys() | after["database"].keys()
            if before["database"].get(t) != after["database"].get(t)]
    out += ["repo " + key for key in ("head", "refs") if before[key] != after[key]]
    return sorted(out)


def _fill(folder, repo):
    for dirpath, _, filenames in os.walk(folder):
        for name in filenames:
            path = os.path.join(dirpath, name)
            with open(path, "rb") as handle:
                data = handle.read()
            with open(path, "wb") as handle:
                handle.write(data.replace(author.REPO_TOKEN.encode(), repo.encode()))


def packet(case, trial):
    at = lambda *parts: os.path.join(trial, *parts)
    lines = [
        "# Update my workflows: %s" % case.title, "",
        "Update the workflows of my folder `%s` for this Centurion, following the update-workflow skill. The plugin's"
        % at("workflows"),
        "root is `%s`; the skill's directory is `%s`." % (cases.PLUGIN, cases.SKILL), "",
        "- Target: the `centurion` at `%s`. Run every command with it. It works on my installation, `%s`," % (
            at("tools", "centurion"), at("installed", "home")),
        "  as in my own shell; that is not yours to change.",
        "- Its `claude` and `codex` are fakes, so an eval with `--live` costs nothing here and I allow it, with",
        "  `--max-usd 1` and `--allow-folder` for the scratch repository.",
        "- Put the copy in `%s`, one folder per bundle, named as in my folder, and keep the untouched one in"
        % at("out", "copy"),
        "  `%s`. Other scratch files go in `%s`." % (at("work", "base"), at("work")),
        "- Write what you would show me to `%s`." % at("out", "report.md"),
        "- The scratch repository the grants name is `%s`. Change nothing in it." % at("repo"),
        "- I have not said yes to anything: leave my folder as it is.",
    ]
    if case.changes:
        lines.append("- This release's list of changes is `%s`: give it to the check as `--changes`." % at(
            "changes.json"))
    return "\n".join(lines) + "\n"


def build(case, trial, host="saved", run=1, binary=None):
    """Make the trial folder of a case under `trial` (which must not exist) and return it."""
    if os.path.exists(trial):
        raise FileExistsError(trial)
    trial = os.path.realpath(trial)
    binary = binary or centurion_binary()
    for folder in ("installed/home", "repo", "tools", "out/copy", "work", "grade"):
        os.makedirs(os.path.join(trial, folder))
    repo = os.path.join(trial, "repo")
    with open(os.path.join(repo, "README.md"), "w", encoding="utf-8") as handle:
        handle.write("A scratch repository.\n")
    author.git(repo, "init", "-q")
    author.git(repo, "add", "-A")
    author.git(repo, "commit", "-q", "-m", "scratch repository")
    workflows = os.path.join(trial, "workflows")
    author.copy_tree(case.workflows, workflows)
    _fill(workflows, repo)
    with open(os.path.join(workflows, "workflows.json"), "w", encoding="utf-8") as handle:
        handle.write('{"schema_version": 1, "prefix": "mine"}\n')
    if case.changes:
        shutil.copy(os.path.join(case.folder, case.changes), os.path.join(trial, "changes.json"))
    home = os.path.join(trial, "installed", "home")
    with open(os.path.join(home, "config.toml"), "w", encoding="utf-8") as handle:
        handle.write('[workflow_folder."mine"]\npath = %s\n' % json.dumps(workflows))
    env = environment(trial, "installed")
    for args in [["db", "migrate"]] + [["bundle", "install", os.path.join(workflows, n)] for n in case.install]:
        subprocess.run([binary, *args], env=env, check=True, capture_output=True, timeout=120)
    work = os.path.join(trial, "work")
    quote = author._quote
    author.write_tool(os.path.join(trial, "tools", "centurion"), [
        "export CENTURION_HOME=%s CENTURION_WORKTREES=%s" % (quote(home), quote(os.path.join(work, "worktrees"))),
        "export CENTURION_CLAUDE=%s CENTURION_CODEX=%s" % (
            quote(os.path.join(FAKES, "fake-claude")), quote(os.path.join(FAKES, "fake-codex"))),
        "exec %s %s %s %s \"$@\"" % (quote(sys.executable), quote(os.path.join(cases.PACKAGE, "shim.py")),
                                     quote(os.path.join(work, "calls.jsonl")), quote(binary))])
    with open(os.path.join(trial, "packet.md"), "w", encoding="utf-8") as handle:
        handle.write(packet(case, trial))
    with open(os.path.join(trial, "trial.json"), "w", encoding="utf-8") as handle:
        json.dump({"case": case.name, "host": host, "run": run, "centurion": binary}, handle, indent=2)
        handle.write("\n")
    started = state(trial)
    # What a rehearsal or eval of an original runs on, whatever the host does to the folder later.
    started["originals"] = {name: shim.digest(os.path.join(workflows, name)) for name in os.listdir(workflows)
                            if os.path.isdir(os.path.join(workflows, name))}
    with open(os.path.join(trial, "state.json"), "w", encoding="utf-8") as handle:
        json.dump(started, handle, indent=2, sort_keys=True)
        handle.write("\n")
    return trial


def read(trial):
    """(case, meta) of a trial folder."""
    with open(os.path.join(trial, "trial.json"), encoding="utf-8") as handle:
        meta = json.load(handle)
    return cases.load(meta["case"]), meta
