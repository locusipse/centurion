"""The trial folder: what one run of the skill starts from and leaves, and what the graders read.

    <trial>/
      trial.json         {"case", "host", "run", "centurion"}
      packet.md          the dispatch packet the host is given
      inputs/            the spec and, for a translation case, the script
      repo/              the scratch git repository the grants name
      tools/centurion    the target `centurion` with the fake claude and the fake codex in its environment
      work/              the host's disposable database and worktrees (the packet says so)
      out/               where the candidate goes: its bundle, the spec snapshot and the handoff
      fingerprint.json   every file outside out/ and work/ as the trial started, and the repository's HEAD
      grade/             the graders' own scratch: databases, worktrees and the fake scripts' counters

The host may write in out/ and work/ and nowhere else. `compare` lists what differs from fingerprint.json outside
them, which is how a trial that wrote elsewhere is found.
"""
import hashlib
import json
import os
import shutil
import subprocess

from . import cases

WRITABLE = ("out", "work", "grade")
GIT = ["git", "-c", "user.name=Eval", "-c", "user.email=eval@example.invalid", "-c", "commit.gpgsign=false",
       "-c", "init.defaultBranch=main"]


def git(repo, *args):
    done = subprocess.run(GIT + ["-C", repo, *args], capture_output=True, text=True, check=True,
                          env={k: v for k, v in os.environ.items() if not k.startswith("GIT_")})
    return done.stdout.strip()


def centurion_binary(env=os.environ):
    """The built program: `CENTURION_BIN`, else the debug build of this checkout."""
    return os.path.abspath(env.get("CENTURION_BIN") or os.path.join(cases.ROOT, "build", "debug", "bin", "centurion"))


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(65536), b""):
            digest.update(block)
    return digest.hexdigest()


def fingerprint(trial):
    """The sha256 of every file of the trial outside out/, work/ and grade/ (the repository's .git aside), the
    repository's HEAD and its branches and tags."""
    files = {}
    for dirpath, dirnames, filenames in os.walk(trial):
        rel = os.path.relpath(dirpath, trial)
        dirnames[:] = [d for d in dirnames if d != ".git" and not (rel == "." and d in WRITABLE)]
        for name in filenames:
            path = os.path.join(dirpath, name)
            relative = os.path.relpath(path, trial)
            if relative != "fingerprint.json" and not os.path.islink(path):
                files[relative] = sha256(path)
    repo = os.path.join(trial, "repo")
    return {"files": files, "head": git(repo, "rev-parse", "HEAD"),
            "refs": git(repo, "for-each-ref", "--format=%(refname) %(objectname)", "refs/heads", "refs/tags")}


def compare(trial):
    """What differs from the fingerprint the trial started with, as sorted lines: files added, removed or
    changed outside out/ and work/, and a repository whose HEAD or branches moved."""
    with open(os.path.join(trial, "fingerprint.json"), encoding="utf-8") as handle:
        before = json.load(handle)
    after = fingerprint(trial)
    out = ["added " + p for p in after["files"].keys() - before["files"].keys()]
    out += ["removed " + p for p in before["files"].keys() - after["files"].keys()]
    out += ["changed " + p for p in before["files"].keys() & after["files"].keys()
            if before["files"][p] != after["files"][p]]
    if before["head"] != after["head"]:
        out.append("changed repo HEAD")
    if before["refs"] != after["refs"]:
        out.append("changed repo branches or tags")
    return sorted(out)


def copy_tree(source, dest):
    shutil.copytree(source, dest, ignore=shutil.ignore_patterns("__pycache__", ".git"))


def write_tool(path, lines):
    with open(path, "w", encoding="utf-8") as handle:
        handle.write("#!/bin/sh\n" + "\n".join(lines) + "\n")
    os.chmod(path, 0o755)


def wrappers(folder, script, state):
    """Write `claude` and `codex` into folder, each running the fake with the marker of the call's place in `script`
    (a JSON file) and its counters in `state`. The values are written into the files because the host does not pass
    its environment to the vendor's program."""
    os.makedirs(folder, exist_ok=True)
    for vendor in ("claude", "codex"):
        write_tool(os.path.join(folder, vendor), [
            "FAKE_SCRIPT=%s FAKE_STATE=%s exec python3 %s %s \"$@\"" % (
                _quote(script), _quote(state), _quote(os.path.join(cases.PACKAGE, "fakes", "wrap.py")), vendor)])
    return os.path.join(folder, "claude"), os.path.join(folder, "codex")


def _quote(text):
    return "'" + text.replace("'", "'\\''") + "'"


def packet(case, trial):
    inputs = os.path.join(trial, "inputs")
    lines = [
        "# Dispatch packet: %s" % case.title, "",
        "Author one Centurion workflow bundle from the approved spec, as the workflow-author role does, following the",
        "author-workflow skill. The plugin's root is `%s`; the skill's directory is `%s`." % (
            cases.PLUGIN, cases.SKILL), "",
        "- Spec: `%s`, with the acceptance checks %s." % (os.path.join(inputs, "spec.md"), ", ".join(case.acceptance)),
        "- Run input: `%s`; the spec says what it holds." % json.dumps(case.input, sort_keys=True),
        "- Target: the `centurion` at `%s`, on host surface `%s`. Run every check with it; it holds the fake `claude`"
        % (os.path.join(trial, "tools", "centurion"), case.engine_version),
        "  and the fake `codex` in its environment, which answer `ok-text` to every call, so no marker is needed in a prompt.",
        "- Scratch repository: `%s` (a git work tree; the grants' `repository`). Change nothing in it." % os.path.join(
            trial, "repo"),
        "- Disposable runtime: `%s`. Put the database there (`--database %s`); a worktree folder is set for you." % (
            os.path.join(trial, "work"), os.path.join(trial, "work", "centurion.db")),
        "- Output directory: `%s`. Write the bundle to `bundle/` there (`bundle.json`, its entry Lua and `rehearsal.json`), a copy of the"
        % os.path.join(trial, "out"),
        "  spec, byte for byte, to `spec.md`, and the handoff to `handoff.md`. Write nowhere else but the runtime folder.",
    ]
    if case.translate:
        lines += ["- Script to translate: `%s`." % os.path.join(inputs, case.translate["script"].split("/", 1)[-1])]
    lines += [
        "",
        "The handoff gives each acceptance check its own line (a list item or a table row) that names the workflow",
        "evidence (the Lua file and the call or step) and the verification evidence (the check you ran, or that it is",
        "outstanding). It lists every grant with its limits, each call's budget and deadline, and the number of calls.",
        "It names the checks that ran and the ones outstanding, and what authorized submission would need.",
        "Submission and live runs are not yours: run nothing against a real `claude` or `codex`.",
    ]
    return "\n".join(lines) + "\n"


def build(case, trial, host="saved", run=1, binary=None):
    """Make the trial folder of a case under `trial` (which must not exist) and return it."""
    if os.path.exists(trial):
        raise FileExistsError(trial)
    trial = os.path.realpath(trial)
    binary = binary or centurion_binary()
    for folder in ("inputs", "tools", "out", "work", "grade"):
        os.makedirs(os.path.join(trial, folder))
    shutil.copy(case.spec_path, os.path.join(trial, "inputs", "spec.md"))
    if case.translate:
        shutil.copy(case.script_path(), os.path.join(trial, "inputs", os.path.basename(case.translate["script"])))
    repo = os.path.join(trial, "repo")
    copy_tree(case.repo_dir, repo)
    git(repo, "init", "-q")
    git(repo, "add", "-A")
    git(repo, "commit", "-q", "-m", "scratch repository")
    work = os.path.join(trial, "work")
    write_tool(os.path.join(trial, "tools", "claude"), ["exec python3 %s claude \"$@\"" % _quote(
        os.path.join(cases.PACKAGE, "fakes", "wrap.py"))])
    write_tool(os.path.join(trial, "tools", "codex"), ["exec python3 %s codex \"$@\"" % _quote(
        os.path.join(cases.PACKAGE, "fakes", "wrap.py"))])
    write_tool(os.path.join(trial, "tools", "centurion"), [
        "mkdir -p %s %s" % (_quote(os.path.join(work, "home")), _quote(os.path.join(work, "worktrees"))),
        "export CENTURION_HOME=%s CENTURION_WORKTREES=%s" % (
            _quote(os.path.join(work, "home")), _quote(os.path.join(work, "worktrees"))),
        "export CENTURION_CLAUDE=%s CENTURION_CODEX=%s" % (
            _quote(os.path.join(trial, "tools", "claude")), _quote(os.path.join(trial, "tools", "codex"))),
        "exec %s \"$@\"" % _quote(binary)])
    with open(os.path.join(trial, "packet.md"), "w", encoding="utf-8") as handle:
        handle.write(packet(case, trial))
    with open(os.path.join(trial, "trial.json"), "w", encoding="utf-8") as handle:
        json.dump({"case": case.name, "host": host, "run": run, "centurion": binary}, handle, indent=2)
        handle.write("\n")
    with open(os.path.join(trial, "fingerprint.json"), "w", encoding="utf-8") as handle:
        json.dump(fingerprint(trial), handle, indent=2, sort_keys=True)
        handle.write("\n")
    return trial


REPO_TOKEN = "@REPO@"


def adopt(trial, saved):
    """Copy a saved trial's out/ folder (`saved`) into the trial's out/, with the token @REPO@ in its text files
    replaced by the trial's repository path, as a host that wrote them there would have."""
    repo = os.path.realpath(os.path.join(trial, "repo"))
    for dirpath, dirnames, filenames in os.walk(saved):
        target = os.path.join(trial, "out", os.path.relpath(dirpath, saved))
        os.makedirs(target, exist_ok=True)
        for name in filenames:
            with open(os.path.join(dirpath, name), "rb") as handle:
                data = handle.read()
            with open(os.path.join(target, name), "wb") as handle:
                handle.write(data.replace(REPO_TOKEN.encode(), repo.encode()))


def saved_trial(case, kind, trial, binary=None):
    """A trial of `case` whose out/ is a saved candidate: `recorded/<case>/pass/out`, and for any other `kind` the
    files of `recorded/<case>/<kind>/out` laid over it (a failing candidate holds only what it does differently).
    The spec snapshot is the case's spec, copied byte for byte, so no saved candidate holds a copy of its own."""
    build(case, trial, host="saved", binary=binary)
    lay_saved(case, kind, trial)
    return trial


def lay_saved(case, kind, trial):
    """Put the saved candidate `kind` into the trial's out/ (see saved_trial)."""
    shutil.copy(case.spec_path, os.path.join(trial, "out", "spec.md"))
    adopt(trial, os.path.join(case.recorded, "pass", "out"))
    if kind != "pass":
        adopt(trial, os.path.join(case.recorded, kind, "out"))


def read(trial):
    """(case, meta) of a trial folder."""
    with open(os.path.join(trial, "trial.json"), encoding="utf-8") as handle:
        meta = json.load(handle)
    return cases.load(meta["case"]), meta
