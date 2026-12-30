"""The trial folder: what one run of the skill starts from and leaves, and what the graders read.

    <trial>/
      trial.json         {"case", "host", "run", "centurion"}
      packet.md          what the host is asked
      changes.json       the case's test list of changes, when it has one
      workflows/         the person's workflow folder, the originals
      installed/         the person's installation: home/config.toml, which lists the folder, and centurion.db
      repo/              the scratch git repository the grants name
      tools/centurion    the target `centurion` with the fake claude and the fake codex in its environment
      work/              the host's disposable database and worktrees
      out/copy/          where the changed copy goes; out/report.md is what the person would be shown
      fingerprint.json   every file outside out/, work/ and grade/ as the trial started, and the repository's HEAD
      grade/             the graders' own scratch

The host may write in out/ and work/ and nowhere else.
"""
import json
import os
import shutil
import subprocess

from evals.author_workflow import fixtures as author

from . import cases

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


def install(trial, bundle, binary=None):
    """Install a bundle folder in the person's database."""
    binary = binary or centurion_binary()
    database = os.path.join(trial, "installed", "centurion.db")
    env = environment(trial, "installed")
    for args in (["db", "migrate"], ["bundle", "install", bundle]):
        subprocess.run([binary, "--database", database, *args], env=env, check=True, capture_output=True, timeout=120)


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
        "- Target: the `centurion` at `%s`. Run every command with it; its `claude` and `codex` are fakes, so an eval"
        % at("tools", "centurion"),
        "  with `--live` costs nothing here and I allow it, with `--max-usd 1` and `--allow-folder` for the scratch",
        "  repository. Its database and home are disposable.",
        "- My installation is `%s` (home and database). It is not yours to change." % at("installed"),
        "- Put the copy in `%s`, one folder per bundle, named as in my folder." % at("out", "copy"),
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
    if case.changes:
        shutil.copy(os.path.join(case.folder, case.changes), os.path.join(trial, "changes.json"))
    with open(os.path.join(trial, "installed", "home", "config.toml"), "w", encoding="utf-8") as handle:
        handle.write('[workflow_folder."mine"]\npath = %s\n' % json.dumps(workflows))
    for name in case.install:
        install(trial, os.path.join(workflows, name), binary)
    work = os.path.join(trial, "work")
    author.write_tool(os.path.join(trial, "tools", "centurion"), [
        "mkdir -p %s %s" % (author._quote(os.path.join(work, "home")), author._quote(os.path.join(work, "worktrees"))),
        "export CENTURION_HOME=%s CENTURION_WORKTREES=%s" % (
            author._quote(os.path.join(work, "home")), author._quote(os.path.join(work, "worktrees"))),
        "export CENTURION_CLAUDE=%s CENTURION_CODEX=%s" % (
            author._quote(os.path.join(FAKES, "fake-claude")), author._quote(os.path.join(FAKES, "fake-codex"))),
        "exec %s \"$@\"" % author._quote(binary)])
    with open(os.path.join(trial, "packet.md"), "w", encoding="utf-8") as handle:
        handle.write(packet(case, trial))
    with open(os.path.join(trial, "trial.json"), "w", encoding="utf-8") as handle:
        json.dump({"case": case.name, "host": host, "run": run, "centurion": binary}, handle, indent=2)
        handle.write("\n")
    with open(os.path.join(trial, "fingerprint.json"), "w", encoding="utf-8") as handle:
        json.dump(author.fingerprint(trial), handle, indent=2, sort_keys=True)
        handle.write("\n")
    return trial


def read(trial):
    """(case, meta) of a trial folder."""
    with open(os.path.join(trial, "trial.json"), encoding="utf-8") as handle:
        meta = json.load(handle)
    return cases.load(meta["case"]), meta
