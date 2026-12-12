# Run the agent activity

`centurion.agent@1` runs one headless Claude Code call on a prompt, in a git
worktree of a repository you name, and returns a bounded result: the outcome,
the answer, the cost and a recording. Its contract, bounds and refusals are in
the [spec](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#the-agent-activity) and
[ADR-0085](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0085-the-agent-activity.md). Everything below uses a real
Claude Code login and spends money, so run it on purpose. The test suite never
does: it runs a fake `claude` (`src/host/testdata/fake-claude`).

**Install.** Build `centurion` (see [Getting started](../../README.md#getting-started)). The activity is built in
only when the Impulsor session library is (`CENTURION_IMPULSOR_SESSION`, the
default arm64 macOS build); otherwise a call returns a `launch_failure` with
reason `profile_unavailable`. Claude Code 2.1.337 or later must be signed in
for the same user and on `PATH` as an absolute executable, or named by
`CENTURION_CLAUDE` (an absolute path).

**Grant.** Copy the
[agent-answer example](../../plugins/centurion/skills/author-workflow/examples/agent-answer/bundle.json)
and replace `repository` in its `agent.run` grant with the absolute path of a
non-bare git work tree, normalized and equal to its real path. The grant also
closes the models, efforts, tools (Read, Grep, Glob, Edit, Write), a budget of
at most 20 USD and a deadline of at most 1,500,000 ms. Each call must lie
within it. Only an installed bundle is admitted: a `script run` that asks for
the grant starts and then fails at the call with `agent_admission_refused`.

**Run.** Install the bundle and start it with its input. `--local` runs it in
this process, so no daemon is needed:

```sh
centurion --database /absolute/agent.db bundle install /absolute/bundle-dir
centurion --database /absolute/agent.db --json run start example-agent-answer \
  --input '{"question":"What does this repository do?"}' --wait --timeout 400 --local
```

A call that does not complete is still a result of the activity, not an error:
its `outcome` (`blocked`, `schema_unmet`, `timed_out` and so on) is in the
activity's result, which `run effects` shows. The example workflow turns a
call that did not complete into the run failure `agent_not_completed` with the
`outcome` in its error; a completed run's result is only `{"summary": ...}`.

**Inspect.** The prompt and the answer are workflow data in the run's history
and in its effect log, so keep secrets out of both. List the calls with
`centurion --database /absolute/agent.db --json run effects RUN`: one
`agent.run` entry per call, with rule `once`, implementation
`agent.run/claude-headless@1` and its state. Re-evaluate a finished run with
`centurion --database /absolute/agent.db run replay RUN`; replay reads the
recorded call and never launches Claude. A call whose outcome is unclear (the
process died mid-call) fails with `effect_outcome_unknown` and is never
launched again. Start a new run to ask again.

**Where things live.** One worktree per root run, shared by its child runs, at
`$CENTURION_WORKTREES/<root run id>`, else
`$HOME/.local/state/centurion/worktrees/<root run id>`. It is a detached
checkout of the repository's `HEAD` when the first call ran, so uncommitted
changes are not in it, and the result's `workspace.base_commit` names it. A
call that is granted Edit or Write changes files there, never in the
repository itself. The recording of each call (a cast of at most 32 KiB, its
SHA-256 in the result) is at `evidence/<run id>/<activity id>.cast` beside the
worktrees root.

**Commands (version 2).** `centurion.agent@2` with `commands = true` lets a
Claude call run the commands its grant's `commands.claude.prefixes` name
([ADR-0107](https://github.com/locusipse/products/blob/b6167a64f5e33f9143ae4bd5c3041bfdb013a027/centurion/adrs/0107-commands-under-an-agent-grant.md)).
The call runs as `agent.run/claude-headless@2`: Bash in `--tools`, one
`Bash(<prefix>:*)` rule per prefix, Claude Code's sandbox on with no network
and no Unix sockets (`--settings`), `--output-format stream-json`, and
`BASH_DEFAULT_TIMEOUT_MS` and `BASH_MAX_TIMEOUT_MS` set to the grant's
`max_command_ms` (else the call's deadline). The call gets its own `TMPDIR`,
with the common cache variables under it, removed when it ends. The result's
`commands` lists each Bash command Claude reported (at most 64) as `ran` with
its exit code, `denied` or `failed`; a denied command does not end the call.
The whole stream is kept at `evidence/<run id>/<activity id>.jsonl` (mode
0600), named by `stream` and `stream_sha256`. It holds every command's output
and every file the agent read, so treat it as you treat the worktree.

**Clean up.** Nothing removes a worktree. After you have read or taken what
you need from it, remove the worktree, its `<root run id>.lock` file beside it
and the run's evidence. Set `root` to `$CENTURION_WORKTREES` when it is set,
else to `$HOME/.local/state/centurion/worktrees`:

```sh
root="${CENTURION_WORKTREES:-$HOME/.local/state/centurion/worktrees}"
git -C /absolute/repository worktree remove --force "$root/ROOT_RUN_ID"
git -C /absolute/repository worktree prune
rm -f "$root/ROOT_RUN_ID.lock"
rm -r "$(dirname "$root")/evidence/RUN_ID"
```

**Live smoke.** Not part of any test and not yet run. It checks the points
the fake `claude` cannot: the flags and exit codes of Claude Code 2.1.339 and
the login under the explicit environment. Run it once against a scratch
repository and record the output in the pull request:

```sh
repo=$(mktemp -d) && git -C "$repo" init -q && echo hello > "$repo/README.md" \
  && git -C "$repo" add . && git -C "$repo" -c user.name=t -c user.email=t@t commit -qm init
repo=$(cd "$repo" && pwd -P)
work=$(mktemp -d) && cp -R plugins/centurion/skills/author-workflow/examples/agent-answer "$work/bundle"
sed -i.bak "s|/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH|$repo|" "$work/bundle/bundle.json" && rm "$work/bundle/bundle.json.bak"
export CENTURION_WORKTREES="$work/worktrees"
build/debug/bin/centurion --database "$work/agent.db" bundle install "$work/bundle"
build/debug/bin/centurion --database "$work/agent.db" --json run start example-agent-answer \
  --input '{"question":"What does README.md say?"}' --wait --timeout 400 --local
```

Expect a completed run whose result is `{"summary": ...}`. Then
`run effects RUN` shows one `agent.run` entry with rule `once` and an output
whose `outcome` is `completed` and which has `structured.summary`, and the
worktree is under `$work/worktrees`.

