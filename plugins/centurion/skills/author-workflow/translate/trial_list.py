"""The list of folders and programs for a trial in a home of its own, where no person is there to type yes.

A list entry holds for one workflow, by its digest and the digest over every workflow it starts, so it can be written
only once the bundles are installed. This is for tests and evals: a person's own list is theirs to approve.
"""

import contextlib
import hashlib
import json
import os
import sqlite3
import subprocess

def waits(done):
    """Whether a finished command says that its start waits for an approval."""
    said = done.stdout + done.stderr
    return "waits for your approval before its first step" in said or "approval needed: " in said


def write(binary, database, env, folders, programs):
    """Writes `config.toml` in env's CENTURION_HOME: each of the folders and programs for every installed workflow."""
    listed = subprocess.run([str(binary), "--database", database, "--json", "bundle", "list"], capture_output=True,
                            text=True, env=env, check=True)
    digests = {b["bundle"]: b.get("content_sha256") for b in json.loads(listed.stdout)}
    with contextlib.closing(sqlite3.connect(database)) as engine:
        manifests = [json.loads(row[0]) for row in engine.execute("SELECT manifest_json FROM workflow_bundle_manifests")]
    children = {"%s@%s" % (m["name"], m["version"]): m.get("children") or [] for m in manifests}

    lines = []
    for name, digest in sorted(digests.items()):
        below, unseen = set(), list(children.get(name, []))
        while unseen:
            child = unseen.pop()
            if child != name and child not in below:
                below.add(child)
                unseen += children.get(child, [])
        # A workflow with a child that is missing, or one without a digest, can be given no entry.
        if not digest or any(not digests.get(child) for child in below):
            continue
        text = "".join(sorted("%s %s\n" % (child, digests[child]) for child in below))
        for table, paths in (("grant_folder", folders), ("grant_program", programs)):
            for path in sorted({os.path.realpath(p) for p in paths}):
                lines.append('[%s."trial-%d"]\npath = %s\nworkflow = %s\ndigest = "%s"\n'
                             % (table, len(lines), json.dumps(path), json.dumps(name), digest))
                if below:
                    lines[-1] += 'children = "%s"\n' % hashlib.sha256(text.encode()).hexdigest()
    with open(os.path.join(env["CENTURION_HOME"], "config.toml"), "w") as out:
        out.write("".join(lines))
