# Run the agent activity

`centurion.agent@1` runs one headless Claude Code call on a prompt, in a git
worktree of a repository you name, and returns a bounded result: the outcome,
the answer, the cost and a recording. Its contract, bounds and refusals are in
the [spec](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#the-agent-activity) and
[ADR-0085](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0085-the-agent-activity.md).
`centurion.agent@2`, beside it over the same `agent.run` capability, runs
Claude Code or Codex and may run commands under the grant
([ADR-0106](https://github.com/locusipse/products/blob/b6167a64f5e33f9143ae4bd5c3041bfdb013a027/centurion/adrs/0106-codex-as-an-agent-vendor.md);
see *Commands* and *Two vendors in one run* below). Everything below uses a
real Claude Code or Codex login and spends money or tokens, so run it on
purpose. The test suite never does: it runs a
fake `claude` (`src/host/testdata/fake-claude`) and a fake `codex`
(`src/host/testdata/fake-codex`).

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
with the common cache variables under it, removed when it ends. The sandbox
lets commands write there and in the worktree, and denies the directories
under Claude Code's temporary tree, `/tmp/claude-<uid>`, which hold other
Claude Code sessions' files
([ADR-0108](https://github.com/locusipse/products/blob/df88707d1f3d95e0624a764d24b5366403bd6320/centurion/adrs/0108-agent-call-isolation-after-the-live-check.md)
section 1). The result's
`commands` lists each Bash command Claude reported (at most 64) as `ran` with
its exit code, `denied` or `failed`; a denied command does not end the call.
The whole stream is kept at `evidence/<run id>/<activity id>.jsonl` (mode
0600), named by `stream` and `stream_sha256`. It holds every command's output
and every file the agent read, so treat it as you treat the worktree.

**Every version 2 Claude call keeps its stream** ([ADR-0120](https://github.com/locusipse/products/blob/a227e7dd299747b873449e2d4c887530864314b8/centurion/adrs/0120-an-agent-call-is-diagnosable-from-its-logs-and-trace.md)). A call
without commands also runs with `--output-format stream-json --verbose`, with
no Bash, no sandbox settings and no `TMPDIR` of its own, and its stream is kept
the same way. Its result's `tools` lists each tool use other than Bash (at most
128, then `tools_truncated`): the tool, its target (a file tool's path, or
`Grep`'s and `Glob`'s pattern and path, cut at 512 bytes) and `ran`, `failed`
or `denied`. Telemetry gets only tool names: an `agent tool denied` record for
each refusal, `tool_uses` and `tool_denials` on `agent run exited`, the counter
`centurion.agent.tool_denials`, and the call's `position` on its span.

**What else runs, and what the agent is told.** Besides the prefixes, Claude
Code runs its own read-only commands (`ls`, `cat`, `head`, `tail`, `grep`,
`find`, read-only `git` and the like) on files in the worktree, and writes by
redirection (`cat > file`) where the call's `Edit` rule allows. Neither reaches
further than the call's `Read` and `Edit` tools. The runner appends a fixed note
to the system prompt, after your `system` text: it names the prefixes and tells
Claude to run each command on its own, because a chained command is refused
whole when any part is refused. A Codex call in the read-only sandbox gets a
note too: a command that writes, such as a test run, fails there because of
the sandbox, not because of the code
([ADR-0109](https://github.com/locusipse/products/blob/debb911ee263dfd44e2648d28b83e60f366d2ef9/centurion/adrs/0109-what-an-agent-call-may-run.md)). Every
call's `--allowedTools` names only `Read(./**)` and `Edit(./**)`, the path rules
Claude Code matches; `Write` is covered by the `Edit` rule.

**Two vendors in one run.** `centurion.agent@2` runs a call on the vendor it
names, so one run can build with Claude Code and review with Codex in the
same worktree
([ADR-0106](https://github.com/locusipse/products/blob/b6167a64f5e33f9143ae4bd5c3041bfdb013a027/centurion/adrs/0106-codex-as-an-agent-vendor.md)). The workflow library
makes every call through it: `wf.agent(prompt, {vendor = "codex", model =
...})`, as the [Lua reference](../../plugins/centurion/skills/author-workflow/references/lua.md#version-2-claude-code-or-codex-and-commands)
says.

**Install Codex.** Codex CLI 0.175.0 or later, signed in for the same user,
on `PATH` as an absolute executable or named by `CENTURION_CODEX` (an
absolute path). Below that version a call is `launch_failure` with reason
`codex_version`; with no `codex`, `codex_not_found`. Each call runs
`codex exec --json` with your configuration ignored, the features ADR-0106
section 5 lists turned off by name, web search disabled, project instruction
files not loaded, the skill catalog off, and `--ephemeral`, in Codex's
`read-only` sandbox, or `workspace-write` for a call that may write or run
commands. Its `CODEX_HOME` is a private directory of the call that holds only
links to your `auth.json` and `auth.lock`, so your global `AGENTS.md`, skills,
configuration and hooks never reach it, and a login Codex refreshes during the
call is written to your own file
([ADR-0108](https://github.com/locusipse/products/blob/df88707d1f3d95e0624a764d24b5366403bd6320/centurion/adrs/0108-agent-call-isolation-after-the-live-check.md)
section 2).

**After a Claude Code upgrade.** What a call with commands can reach depends
on Claude Code's own sandbox and permission rules, which a release can
change. `make test` runs a companion check with no model call: it fails when
the installed `claude --help` no longer lists a flag the runner passes, and
warns when `claude --version` is not `claude_live_checked_version` (in
`src/host/agent_contract.cppm`), the version that last passed the live check.
On that warning, and only on the owner's go-ahead because it calls the model
(two `sonnet` calls at low effort, about $0.10), run
`make live-check-claude OUT=<dir outside the checkout>`. It runs two calls
through this runner on a scratch repository and checks seven rows: a call
granted `Write` without `Edit` writes; `make probe` finds the network, a
write in `$HOME`, a write into an existing directory under
`/tmp/claude-<uid>` and a Unix socket all refused; `make test` builds through
the call's cache; `ls` and `cat` run; a redirect runs; `touch` and `curl` are
denied. It writes `report.md`, the run's history and Claude's stream to
`OUT`. On a pass, bump `claude_live_checked_version` in a commit that cites
the report; on a failure, the failing row names what changed
([proposal 0020](https://github.com/locusipse/products/blob/561f1fd80451f948e634cd523a18addeab0eaa06/proposals/0020-claude-code-upgrade-live-check.md)).

**Grant both vendors.** A version 2 grant names `vendors`, keys `models` and
`efforts` by vendor, and may set `max_run_tokens.codex`, the tokens all of a
root run's Codex calls may use (cached input included), checked before each
Codex launch. Codex reports no dollars, so a Codex call takes no
`max_budget_usd` and its result has no `cost_usd`; the deadline and the token
ceiling bound it. The rules are in the
[validation reference](../../plugins/centurion/skills/author-workflow/references/validation.md#grant-two-vendors-and-commands).

**The example.** The
[build-then-review example](../../plugins/centurion/skills/author-workflow/examples/build-then-review/main.lua)
is proposal 0017's worked example: Claude (`sonnet`, `medium`) implements
`TASK.md` and runs `make test` under the grant's one prefix, then Codex
(`gpt-6.2-astra`, `high`) reviews the uncommitted change in its read-only
sandbox and returns findings in a strict schema. Replace the repository
placeholder in its `bundle.json` and the model names with ones your logins
use, then run it with `--local`:

```sh
centurion --database /absolute/agent.db bundle install /absolute/build-then-review
centurion --database /absolute/agent.db --json run start example-build-then-review \
  --input '{"focus":"keep the change small"}' --wait --timeout 1700 --local
```

The result holds the build's answer, the review's `verdict` and `findings`,
`commands` (each command the build ran, with its exit code, or `denied`) and
`vendors` `["claude","codex"]`. `run watch` and `run history` name each
call's vendor, and `run effects` its implementation,
`agent.run/claude-headless@2` or `agent.run/codex-exec@1`. The test suite
runs the example against both fakes
(`src/cmds/centurion/centurion.t.cpp`, tag `[example]`).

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

## Model calls and tools

`centurion.turn@1` is the other way to call a model ([ADR-0110](https://github.com/locusipse/products/blob/e32e172e30eab658bbb06f5a6b708dbdbceb5bf9/centurion/adrs/0110-the-model-call.md), [ADR-0112](https://github.com/locusipse/products/blob/e32e172e30eab658bbb06f5a6b708dbdbceb5bf9/centurion/adrs/0112-the-model-calls-registered-names.md)): one
turn with no tool of the vendor's own, in an empty private directory, over
the `turn.call` capability. Claude Code runs as `claude -p` with `--tools ""`
and a forced reply schema; Codex as `codex exec` in a read-only sandbox with a
private `CODEX_HOME`, and a turn in which Codex ran a command is
`vendor_action_used`. The conversation is rendered as one transcript and sent
on the CLI's stdin, so it never appears in the process list. The turn runs
under Centurion's supervisor, not in a terminal, and so has no cast. Centurion's tools, starting with
`centurion.read_file@1` over `workspace.read`, are activities the workflow
runs when the model asks ([ADR-0111](https://github.com/locusipse/products/blob/e32e172e30eab658bbb06f5a6b708dbdbceb5bf9/centurion/adrs/0111-centurions-tools-and-the-tool-loop.md)). Use the workflow library's `wf.model` and
`wf.tool_loop`, as the
[Lua reference](../../plugins/centurion/skills/author-workflow/references/lua.md#model-turns-and-tools)
says, and the
[read-and-answer example](../../plugins/centurion/skills/author-workflow/examples/read-and-answer/main.lua).
