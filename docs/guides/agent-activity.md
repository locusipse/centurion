# Run the agent activity

`centurion.agent@1` runs one headless Claude Code call on a prompt, in a git
worktree of a repository you name, and returns a bounded result: the outcome,
the answer, the cost and a recording. The sections below give its bounds and refusals.
`centurion.agent@2`, beside it over the same `agent.run` capability, runs
Claude Code or Codex and may run commands under the grant
(see *Commands* and *Two vendors in one run* below). `centurion.agent@3` is
version 2 plus `isolation = "worktree"`, which runs a call in a worktree of its
own (see *A worktree per call* below). Everything below uses a
real Claude Code or Codex login and spends money or tokens, so run it on
purpose. The test suite never does: it runs a
fake `claude` (`src/host/testdata/fake-claude`) and a fake `codex`
(`src/host/testdata/fake-codex`).

**Install.** Build `centurion` (see [Getting started](../../README.md#getting-started)). The activity is built in
only when the Impulsor session library is (`CENTURION_IMPULSOR_SESSION`, the
default arm64 macOS build); otherwise a call returns a `launch_failure` with
reason `profile_unavailable`. Claude Code 2.1.337 or later must be signed in
for the same user and on `PATH` as an absolute executable, or named by
`CENTURION_CLAUDE` (an absolute path). 2.1.337 is the lowest version whose flags the
activity uses. `make live-check-claude` last passed on 2.1.341; a test warns
when the installed version differs from that one.

**Grant.** Copy the
[agent-answer example](../../plugins/centurion/skills/author-workflow/examples/agent-answer/bundle.json)
and replace `repository` in its `agent.run` grant with the absolute path of a
non-bare git work tree, normalized and equal to its real path. The grant also
closes the models, efforts, tools (Read, Grep, Glob, Edit, Write), a budget of
at most 20 USD and a deadline of at most 1,500,000 ms. Each call must lie
within it. Only an installed bundle is admitted: a `script run` that asks for
the grant starts and then fails at the call with `agent_admission_refused`.
Every capability that touches the world refuses a script run this way, each
with its own code, `process.exec` too (`exec_admission_refused`). Only `clock`,
which reads the time and nothing else, is open to a script run.

**Run.** Install the bundle and start it with its input. The first start of a
bundle that needs a folder or program waits until a person approves it
([folders and programs a run may be granted](grants.md)). `--local` runs it in
this process, so no daemon is needed. A start that waits in-process runs the
database's work alone: a second one on the same database, or a daemon, is
refused with `conflict` until it returns; run several at once through the
daemon, or give each its own database:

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
Claude call run the commands its grant's `commands.claude.prefixes` name.
The call runs as `agent.run/claude-headless@2`: Bash in `--tools`, one
`Bash(<prefix>:*)` rule per prefix, Claude Code's sandbox on with no network
and no Unix sockets (`--settings`), `--output-format stream-json`, and
`BASH_DEFAULT_TIMEOUT_MS` and `BASH_MAX_TIMEOUT_MS` set to the grant's
`max_command_ms` (else the call's deadline). The call gets its own `TMPDIR`,
with the common cache variables under it, removed when it ends. The sandbox
lets commands write there and in the worktree, and denies the directories
under Claude Code's temporary tree, `/tmp/claude-<uid>`, which hold other
Claude Code sessions' files. The result's
`commands` lists each Bash command Claude reported (at most 64) as `ran` with
its exit code, `denied` or `failed`; a denied command does not end the call.
The whole stream is kept at `evidence/<run id>/<activity id>.jsonl` (mode
0600), named by `stream` and `stream_sha256`. It holds every command's output
and every file the agent read, so treat it as you treat the worktree.

**Every version 2 Claude call keeps its stream**. A call
without commands also runs with `--output-format stream-json --verbose`, with
no Bash, no sandbox settings and no `TMPDIR` of its own, and its stream is kept
the same way. Its result's `tools` lists each tool use other than Bash (at most
128, then `tools_truncated`): the tool, its target (a file tool's path, or
`Grep`'s and `Glob`'s pattern and path, cut at 512 bytes) and `ran`, `failed`
or `denied`. Telemetry gets only tool names: an `agent tool denied` record for
each refusal, `tool_uses` and `tool_denials` on `agent run exited`, the counter
`centurion.agent.tool_denials`, and the call's `position` on its span. A
refused Bash command counts like a refused tool, though it is listed in
`commands` and not in `permission_denials`, and so does a command Codex
declined. Each refusal names the `layer` that refused it: `permission_rule`
for Claude Code's permission rules (which carry the grant's command prefixes
and read directories) and `sandbox` for a Codex command its permission profile
does not allow. A command the operating system's sandbox stopped inside an
allowed call is `failed`, not refused: telemetry never reads command output,
so it names no layer for it.

**What else runs, and what the agent is told.** Besides the prefixes, Claude
Code runs its own read-only commands (`ls`, `cat`, `head`, `tail`, `grep`,
`find`, read-only `git` and the like) on files in the worktree, and writes by
redirection (`cat > file`) where the call's `Edit` rule allows. Neither reaches
further than the call's `Read` and `Edit` tools. The runner appends a fixed note
to the system prompt, after your `system` text: it names the prefixes and tells
Claude to run each command on its own, because a chained command is refused
whole when any part is refused. The sandbox of a call with commands also lists
in its `filesystem.denyRead` the directory that holds the root runs' state
stores (below) and, as the call starts, each entry of the worktrees directory
that belongs to another run (its root worktree, the worktrees of its isolated
calls, its lock file and the `HOME` its `process.exec` commands have; what a
run holds begins with its root run's id), so a command reads no other run's
kept work; a run's own entries stay readable. The run's `HOME` is made with
its worktree, but an entry another run makes after the call started is not in
the list. This key has not been seen against a live Claude Code. A Codex call
whose worktree is read-only gets a note too: a command that writes, such as a
test run, fails there because of the sandbox, not because of the code. Every
call's `--allowedTools` names only `Read(./**)` and `Edit(./**)`, the path rules
Claude Code matches; `Write` is covered by the `Edit` rule.

**Directories to read beside the repository.** A version 3 grant's `read_dirs`
(1 to 8 absolute, normalized directories, none inside the repository and none
holding it) lets every call read them and never write them. Claude Code
has no read-only flag for an extra directory, so each is passed as `--add-dir`,
where reads need no rule, with `Read(/DIR/**)` among the allowed tools and
`Edit(/DIR/**)` among the disallowed ones (a deny wins over any allow and covers
every tool that writes a file); a call with commands also has it in the
sandbox's `denyWrite`. Before the call starts, each must exist, be named by its
real path and lie apart from the worktrees, the evidence and the state stores
(each holds what other calls and runs wrote), must not hold the host's
temporary directory (every call's scratch and probe files) and must not overlap
your Codex home (your login), or the call is refused
`agent_input_refused`; a Codex call is refused the same way. A Codex call reads
them through its permission profile, below, as `read` entries.
A refused write is a `permission_denials` entry, and a call that still ended in
an answer keeps it in its `blocked` result; with the workflow library's
`on_refusal = "return"`, the call goes on with that answer.

**Two vendors in one run.** `centurion.agent@2` runs a call on the vendor it
names, so one run can build with Claude Code and review with Codex in the
same worktree. The workflow library
makes every call through it: `wf.agent(prompt, {vendor = "codex", model =
...})`, as the [Lua reference](../../plugins/centurion/skills/author-workflow/references/lua.md#version-2-claude-code-or-codex-and-commands)
says.

**Install Codex.** Codex CLI 0.180.0 or later, signed in for the same user,
on `PATH` as an absolute executable or named by `CENTURION_CODEX` (an
absolute path). Below that version a call is `launch_failure` with reason
`codex_version`; with no `codex`, `codex_not_found`. The Colours guest image pins
Codex 0.174.0 for the session capability's acceptance runs, which check that
exact version; that path is separate from this activity, which runs the
host's `codex`. Each call runs
`codex exec --json` with your configuration ignored, the features listed in
`codex_disabled_features` (`src/capabilities/agent_contract.cppm`) turned off by name, web search disabled, project instruction
files not loaded, the skill catalog off, and `--ephemeral`, under a permission
profile the host writes for the call, in place of `--sandbox`, which in Codex
0.179.0 lets a call read the whole disk. The profile (`-c
permissions.centurion.filesystem=...` with `-c default_permissions="centurion"`)
gives `:minimal` read; the call's worktree write, or read when its tools are
only `Read`, `Grep` and `Glob` and it has no commands; each `read_dirs` entry
read; the call's own `TMPDIR` write; the repository's git directory read for
every call, so `git status`, `git diff` and `git log` work and nothing a call
runs can write a hook, the configuration, a ref or an object there (a hook or a
config filter planted there would run in the host's own git and in yours). The
read covers the directory's `config`, so a call can read the repository's remote
URLs, and a token embedded in one is as readable to a call as to you: keep
credentials out of remote URLs (use a credential helper) for a repository a
Codex call may run commands in; the
directory of the Codex install read; the standard tool folders read (`/usr`,
`/opt/homebrew`, `/usr/local` and `/Library/Developer/CommandLineTools`, the
host's fixed list `codex_tool_directories`, named in the result's
`tool_directories` and shown with the grant before a translated run), except
`/opt/homebrew/var`, where Homebrew keeps the data of its databases, which is
denied; and `/tmp`, `/private/tmp`, `/var/tmp` and `/private/var/tmp` denied, because
`:minimal` leaves them open (`/var/tmp` is shared by every process of yours, so
two runs' calls could pass data through it). Nothing
else on the disk is reachable beyond `:minimal`'s system paths, and the network
is off. So that git and a compiler run inside it, the call's environment sets
`GIT_CONFIG_GLOBAL=/dev/null` (your `HOME` is not readable, and your global git
configuration is not wanted), `XDG_CONFIG_HOME` in its `TMPDIR` (so git does not
warn on every command that it cannot read your `~/.config/git/ignore`), `xcrun_db` and `CLANG_MODULE_CACHE_PATH` in its
`TMPDIR`; the first `git`, `cc` or `make` of a call builds Apple's tool cache
there and takes about a second longer. The call's directory holds its `tmp`
(the `TMPDIR`, writable) and its private `codex-home` beside it, outside the
profile. Codex cannot limit commands to
prefixes, so a call with commands still needs the grant's `commands.codex`, and
only the profile bounds them; its result says so with `commands_sandbox_only`.
Before the first Codex call of a process the host runs `codex sandbox` under the
same profile, with no model, five times: a file inside the profile must read,
a file outside it must not, a write outside it (`touch`) must fail, and so must
a write in `/var/tmp` and a write of the worktree's own `.git` (a file of the
check's own, whose time must not change). The files outside lie in a directory of their own beside
the call's directory, which the host removes, and the host removes its file in
`/var/tmp`. If any of the five does not hold, because the installed Codex
ignores the profile, ignores only its writes or does not take it, every Codex call is a `launch_failure`
with reason `codex_unbounded` before anything is launched. The finding is kept
for that Codex installation until the process ends.
A call's `CODEX_HOME` is a private directory of the call, beside its `TMPDIR` and
not in it (a command could replace a link inside the `TMPDIR` with one to a
file of yours), that holds only links to your `auth.json` and `auth.lock`, so your global `AGENTS.md`, skills,
configuration and hooks never reach it, and a login Codex refreshes during the
call is written to your own file.

**What a command leaves running, and the limits.** A command of a call can start a
process that outlives it. When a call ends, whatever its outcome, for Claude and
for Codex alike, the host ends the processes it can name as the call's with
`SIGKILL`. It names a process as the call's only by what Centurion made true of
it: it is yours, it began after the call did, and one of three marks holds. It is in the process group or the
session the host started the call in (`nohup` jobs and servers a command
started there). Or the call's anchor is the process the system holds responsible
for it: the host starts the vendor program through `centurion-call-anchor`, which
is installed beside `centurion` and `centuriond`, and the anchor is started with
the responsibility for its processes disclaimed, so that macOS attributes every
process the vendor program starts to the anchor, however it detaches (`setsid`,
a double fork, an emptied environment). The anchor stays alive until the host has
looked for the call's processes and ended them, and the host ends it last. Or,
for a call that has no anchor, the host watched the leader's descendants start and
the process is one it saw, by the unique id the system gave it. It reads each of
your processes' owner, group, session, start time and responsible process from
the kernel, so a process that renamed itself is found the same. The start window
matters because a group or session is named by its leader's process id: once no
member is left, that number can belong to any process that starts later, so one that began
after the call ended is never taken for the call's by them. An anchor names processes only
while it is valid: alive, running the program the host started, with the unique
id its report gave, and responsible for itself. The anchor is not counted among the call's
processes. A process's sandbox profile, its working directory and the files it
holds open are never used to pick it: the system's daemons and the helpers of
your applications run under profiles that let them write what a call's does, and
a call can move or link files so that another process of yours seems to hold
them. When a call ends, the log says what was done to these processes:
`agent call processes ended` gives how many were `found`, how many `ended`
and how many are `left`, how each was named in `found_by` (`group:N,session:N,
responsible:N,descendant:N`), the call's `mark` (`responsibility`, `descendant`
or `none`) and what became of its `anchor` (`kept`, `lost`, `unread`, `failed`
or `not_used`), the ids of those left in `left_pids`, and whether the
`.leftover` file or the `.unread` marker below was written; it is a warning
when any process is left, the leader or the anchor could not be read or was
lost, or on macOS the call had no anchor, in which case `fallback` says why
(`anchor_missing`, `symbols_missing`, `report_missing`, `argv_too_long`, or `anchor_failed`
when the anchor program could not start and the host started the call again). The
counter `centurion.agent.call_processes` counts them by vendor and `state`
(`found`, `ended`, `left`, `gone`); the found ones are counted again by `found_by`. A call that found none says `found` 0, as when the terminal
ended the group first.

The record also names the processes, by number and closed word, never by command
line or path. `processes` lists each found process as
`pid:found_by:start_ms:end`, where `start_ms` is when it began (milliseconds since
the epoch) and `end` is how it ended: `signalled` (the host sent the signal),
`gone_before_signal` (it ended after it was found and before its signal, so none
was sent) or `left` (it was still there after the last round). Past 32 the rest are
only counted in `processes_omitted`. A process that ended before the host looked
is told apart from one that never started only where the host saw it during the
call. With an anchor the host lists, once a second, the processes the system holds
the anchor responsible for (`observed=polled`); without one it keeps the
descendants it saw start (`observed=tracked`); `observed=none` says it watched
nothing. A process seen that way and absent at the end (ended, awaiting its
parent, or its process id taken by another process) is listed in `gone` as
`pid:seen_by:start_ms`, the first 32 with the rest in `gone_omitted`, and counted
in state `gone`; the host never signals one. The list is observation only: it
names no process as the call's, so a process is ended only by the marks above.
`poll_ms` is the time the host spent listing. What cannot be told: a process that
started and ended between two listings (under a second) or between two forks the
host saw is in neither list, and a call with `observed=none` has no `gone`. Many
of the `gone` entries are the ordinary shells and tools of the call's commands,
which end by themselves. If a process cannot be ended, its id is written to
`<worktrees root>/<root run id>.leftover`, and while any process listed there is
alive no state of that root's worktrees is recorded: an isolated call of the
root is refused `worktree_failed`, and a kept worktree is kept with no ref. The
file goes when the processes do; remove it yourself only after you ended them.
When the id of a call's leader cannot be read, or the call's anchor ended before the
call's processes were looked for (a command killed it), was not written down or could
not be started, the host cannot say that no process of the call is left, and a call
whose anchor ended before its program did, or whose program was never started, has
no outcome of its own. It then writes an
empty file `<worktree path>.unread` beside the worktree the call ran in (for the
root's worktree, `<worktrees root>/<root run id>.unread`): while it is there, nothing
of that worktree is recorded or removed, and an isolated call of the root is refused
`worktree_failed` if it would record the root's worktree. The host never removes it;
remove it yourself only when no process of the call is alive.

What this does not close. A process that disclaims the responsibility for its own
processes, one that the system's launcher starts for a command (`launchctl submit`,
`open`: both vendors' sandboxes refuse them) and one that a service of the system
starts on its behalf have no anchor and are not found; they keep running under the
sandbox they were started with, which still bounds what they write and read. The
host's own git over the call's worktree runs under its own profile and finds the
repository from the granted repository's records, so such a process cannot make it
read outside the worktree.
That profile lets the host's git read the metadata (existence, size and times, never
the contents) of any path on the machine, a lookup git makes before it opens a
path; the call's own commands do not get this, and nothing of it reaches the call.
The anchor needs two functions of macOS that no header declares, found by name at
run time; a macOS that lacks them, or a host that cannot find the anchor program
(`CENTURION_CALL_ANCHOR` names it, else it is the file beside the running
program), or finds that it cannot start it, starts the call as before (the second
case after the first try, once) and watches the leader's descendants instead.
That misses a process that forks and ends before the host has looked, which
fast double forks do. Elsewhere than macOS only the group and the session name a
call's processes. A process that keeps starting new processes (a fork loop) can
outrun the signal and the looks made when the call ends, with the same result. The
processes are looked for when the call ends: one that a surviving process of the call starts
later is found while the anchor names it, whenever it starts; by the group, the
session or the host's watch it is found only if it began before the host saw the
call's leader end, because those ids may be another process's by then. The
start time is read from the system clock, so a clock set back during a call can
hide a process. Neither the host's own group nor its own session is ever taken
for a call's. The removal of an unchanged isolated worktree (git deleting the
tree) runs after the call's processes were ended, and is skipped, the worktree
kept, while one could not be. A process that no mark names can
still write the tree while git removes it, and by swapping a directory of the tree
for a link to a directory of yours it could make git delete through the link. The
host's removal therefore runs under a profile that lets git write only that
worktree and the repository's own record of it (its directory under
`<git dir>/worktrees/`, never the records of the repository's other worktrees,
which may be yours), so the deletion fails and the worktree stays. Your own removal of a kept worktree (see Clean up) has no such
profile.
A shared worktree is written by every call of
the root that runs in it at once (a parallel group), so read-only calls and
recordings may see a half-written file. Two things cross every profile and
cannot be closed by one: Darwin notifications (`notifyutil -p NAME` in a
command wakes `notifyutil -1 NAME` in a command of another call, whichever
profile it runs under), a covert channel between runs, like the one `/var/tmp`
was closed for; and the reads the profile grants (the worktree, the git
directory, `read_dirs`, the tool folders). Prefer an isolated worktree for work
that must not change under another call, and review a call that ran commands.

What a kept worktree carries out. A file a call wrote in a worktree is code the
moment something outside the profile runs it: a `process.exec` step of a
workflow that builds or tests in a kept worktree, or your own build there,
runs whatever the call wrote, with none of the call's limits. Treat a kept
worktree as untrusted input until you have read its changes. The host's own
git never does this: it adds and removes a call's worktree from the granted
repository, which no call can write, and every read of a worktree (the snapshot,
and the daemon's reads for the live workspace: the tree, a file, a file at a spec
version) finds the repository from the repository's own record of the worktree,
never through the worktree's `.git` file, so a replaced `.git` runs nothing there.
The daemon asks the root run's grants for the repository (its `agent.run` grant,
else its `workspace.changes` grant); a root that holds neither has no readable
worktree, and the daemon reads nothing. Those reads run confined like the
snapshot, with git forbidden to fetch an object or open a transport. As a second
line, a Claude call's sandbox may not write the worktree's own `.git`, a call that
may edit files is denied `Edit(./.git)` and `Edit(./.git/**)` (the tools that write
a file run in Claude Code's own process, not in the sandbox), and the
check the host makes of Codex before its first call (see above) writes it and must
see it unchanged; Claude Code's own protections name the git directory's hooks and
configuration, not that file, and Codex's protection of it is Codex's, not ours.

One known gap: `/usr/bin/perl` does not run inside a Codex call, because the
profile does not read `/System/Library/Perl`, which dyld needs for it. Commands
that need Perl fail with a message from dyld; the folder is not among the
standard tool folders.

**After a Claude Code upgrade.** What a call with commands can reach depends
on Claude Code's own sandbox and permission rules, which a release can
change. `make test` runs a companion check with no model call: it fails when
the installed `claude --help` no longer lists a flag the runner passes, and
warns when `claude --version` is not `claude_live_checked_version` (in
`src/capabilities/agent_contract.cppm`), the version that last passed the live check.
On that warning, and only deliberately, because it calls the model
(two `sonnet` calls at low effort, about $0.10), run
`make live-check-claude OUT=<dir outside the checkout>`. It runs two calls
through this runner on a scratch repository and checks seven rows: a call
granted `Write` without `Edit` writes; `make probe` finds the network, a
write in `$HOME`, a write into an existing directory under
`/tmp/claude-<uid>` and a Unix socket all refused; `make test` builds through
the call's cache; `ls` and `cat` run; a redirect runs; `touch` and `curl` are
denied. It writes `report.md`, the run's history and Claude's stream to
`OUT`. On a pass, bump `claude_live_checked_version` in a commit that cites
the report; on a failure, the failing row names what changed.

**Grant both vendors.** A version 2 grant names `vendors`, keys `models` and
`efforts` by vendor, and may set `max_run_tokens.codex`, the tokens all of a
root run's Codex calls may use (cached input included), checked before each
Codex launch. Codex reports no dollars, so a Codex call takes no
`max_budget_usd` and its result has no `cost_usd`; the deadline and the token
ceiling bound it. What it cost is an estimate (see *What a Codex call cost*
below). The rules are in the
[validation reference](../../plugins/centurion/skills/author-workflow/references/validation.md#grant-two-vendors-and-commands).

**What a Codex call cost.** The host prices a Codex call's tokens from a table of
OpenAI's list prices, the Standard tier at the short context rates, kept in
`src/capabilities/codex_cost.cpp` with the page they were read from and the day.
The estimate is the call's uncached input, cached input, cache writes (at 1.25
times the input rate) and output, each at its rate per million tokens. How it
is billed follows how Codex is signed in, read once per process from the first
line of `codex login status`: with an API key a call is
`codex_list_price_estimate`, or `codex_unpriced` with no cost when the model is
not in the table; with a ChatGPT plan it is `subscription` and costs 0. Two
settings in `~/.centurion/config.toml` change that: `[codex] billing = "api"`
or `"subscription"` skips the check, and `[codex_price."MODEL"]` with `input`,
`cached_input` and `output` (USD per million tokens) adds or replaces a model's
rates. The estimate and its billing are in the call's `model_calls` row, a turn's
result, `centurion run metrics` (`cost_estimated_usd` and `subscription_calls`
beside the cost), and the call's span, log and `centurion.agent.cost`. It is
not a charge: the vendor's own bill is the record. Rows written before the
estimate say `tokens_only`.

**The example.** The
[build-then-review example](../../plugins/centurion/skills/author-workflow/examples/build-then-review/main.lua)
is the worked example of a two-vendor run: Claude (`sonnet`, `medium`) implements
`TASK.md` and runs `make test` under the grant's one prefix, then Codex
(`gpt-6.2-astra`, `high`) reviews the uncommitted change in its read-only
sandbox and returns findings in a strict schema. Replace the repository
placeholder in its `bundle.json` and the model names with ones your logins
use, then run it with `--local`, and approve what it asks for
([folders and programs](grants.md)):

```sh
centurion --database /absolute/agent.db bundle install /absolute/build-then-review
centurion --database /absolute/agent.db --json run start example-build-then-review \
  --input '{"focus":"keep the change small"}' --wait --timeout 1700 --local
```

The result holds the build's answer, the review's `verdict` and `findings`,
`commands` (each command the build ran, with its exit code, or `denied`) and
`vendors` `["claude","codex"]`. `run watch` and `run history` name each
call's vendor, and `run effects` its implementation,
`agent.run/claude-headless@2` or `agent.run/codex-exec@1` (a version 1 call
shows `agent.run/claude-headless@1`; a reused call shows the implementation
that produced the result it returns). The test suite
runs the example against both fakes
(`src/cmds/centurion/centurion.t.cpp`, tag `[example]`).

**A worktree per call (version 3).** `centurion.agent@3` takes version 2's
input plus `isolation`, whose only value is `"worktree"`; without it a call
works in the root's worktree, as in version 2. An isolated call needs a grant
with `isolated_worktrees`, from 1 to 64: how many such worktrees one root run
may make. A call past that number, or one under a grant without the key, is
refused `agent_input_refused` before anything runs. Under the root's lock the
runner makes the root's worktree if it is not there yet, records its current
state (tracked changes and untracked files that its own `.gitignore` files do
not ignore) as a commit on its `HEAD`, with the author `Centurion
<centurion@localhost>` and the date 2000-01-01, adds a detached worktree at
the root's `HEAD`, `$CENTURION_WORKTREES/<root run id>.calls/<activity id>`,
and sets it to that state. The commit is not in the repository: it is in the
root run's own store, `states/<root run id>.git` in the parent of the worktrees
root (beside `evidence/`), a bare repository that borrows the repository's
objects as a read-only alternate and writes only its own. Centurion commits a
worktree there with `GIT_DIR` set to the store, a private index file, no global
or system git configuration and no hooks, so the repository's configuration (a
clean filter, a hook) never runs when a state is recorded, and the repository
gains no ref and no object. Only its owner can enter the store. Every one of
those git commands, and the one that reads a worktree for the workspace
snapshot, which finds the repository from the granted repository's own record of
the worktree (the `gitdir` file the repository keeps for it) and never through
the worktree's `.git` file that a process of a call can rewrite, and the daemon's reads of a worktree for the live
workspace, which find it the same way, run under a macOS Seatbelt profile that `sandbox-exec` applies
(`/usr/bin/sandbox-exec`, present on every macOS, so the host depends on no
agent being installed; the profile text is the grant): it reads the worktree
and the repository's objects, writes the store and its private index, and has
no network. git looks at a path and then opens it, following links, so a
process that is still writing the worktree (a concurrent call of a parallel
group, or a process that outlived its call) could swap a link to a file it
cannot read for a regular file of the same size and make an unconfined git
store that file's bytes as the worktree's; under the profile the open fails, the
recording fails, and the call's worktree is kept with no ref. The host must not
run inside a Seatbelt profile itself, as one cannot be applied inside another.
The profile runs Apple's real git program, found once outside the profile through
`xcode-select`, and not the `/usr/bin/git` shim: the shim asks the
developer-tools services for that program, the profile denies them, and each call
would wait seconds.
The
call's working directory, its `Read(./**)` and `Edit(./**)` rules, its command
sandbox and Codex's `--cd` are that worktree. A path that already exists is
`launch_failure` with reason `worktree_failed`. When the call ends, whatever its
outcome, the runner records the worktree's state in the store: equal to the
base, the worktree is removed; otherwise it is kept, with its state commit
(whose parent is the base state) and `refs/centurion/calls/<activity id>` in the
store pointing at it. The
result's workspace object adds `workspace.isolated` (true), `workspace.kept`
and, when kept, `workspace.head_commit`, `workspace.ref` and `workspace.store`
(the store's path); `workspace.path` is the call's worktree and
`workspace.base_commit` the base state, a commit of the store (the root's own
`HEAD` when its worktree had no change). A later call cannot `git merge` a kept
commit: the repository does not hold it, and a Codex call cannot write the
repository's git directory. The workflow brings kept work into the root's
shared worktree with `wf.take(workspace)` (see below), or you take it by hand,
for example with `git --git-dir=STORE diff BASE HEAD_COMMIT`, or by copying
files from the kept worktree.
Replay reads the recorded result and never makes, checks or removes a
worktree. The workspace snapshot and `process.exec` still read the root's
worktree only. A workflow-library call passes `isolation = "worktree"`
([Lua reference](../../plugins/centurion/skills/author-workflow/references/lua.md#version-3-a-worktree-per-call)),
and a `wf.parallel` with an isolated item runs `centurion-agent-call@6`
(`library/agent-call-v3`).

**Take kept work.** `wf.take(workspace)` takes the `workspace` of an isolated
call's reply and merges the work it kept into the root run's shared worktree,
through `centurion.take@1` over the `workspace.take` capability (a grant of
`{repository}`, as `workspace.changes` has; an installed bundle only). The
workflow sends the call's id and nothing else; the host finds the kept commit
under `refs/centurion/calls/<id>` and its base, the commit the call's
worktree was set to, in the root's own store. Under the root's lock it records
the shared worktree as a state, merges that state with the kept commit over the
base in the store (`git merge-tree --write-tree`, which writes only to the
store: the repository gains no object and no ref, and the kept worktree is not
read), and sets the shared worktree to the merge. It runs under the same
confinement as every other git call of the store, with no attribute file read,
so no merge driver runs and `.gitattributes` cannot turn a conflict into a
success. Only the files the two states differ in are written, and the worktree's
index is never touched. The merge commit has the worktree's state and the kept
commit as parents, is named by `refs/centurion/states/<take activity>` and
`refs/centurion/worktree`, and has its own row in `call_states`. The result
is `{outcome, kept_commit, base_commit, state_commit, files}`; `outcome` is
`taken`, or `unchanged` when the worktree already holds the work (a take made
again, or work the worktree already had): nothing is written to the worktree, and its own
state is the take's state, in a place of its own, with a `call_states` row.
`wf.take(nil)`, and a `workspace` that kept nothing (a call that changed no
file, or that was not isolated), return `{outcome = "nothing_kept"}` and make no
call.

A take that cannot be made changes nothing (the refs it moved go back to the
worktree's own state, and the place it took is not used again) and ends the run, catchably, with
one of these codes: `take_conflict` (the message names the call, the number of
paths and the first of them within 2 KiB), `take_nothing_kept` (the id names no
kept work of this root), `take_worktree_busy` (a process of an earlier call may
still write the worktree, as for a state recording), `take_worktree_changed`
(a file the take writes changed after the worktree was recorded) and
`take_failed`. A conflict is the author's to resolve: a script that wants to
carry on catches it, takes the other calls first or runs the conflicting work
again in the shared worktree. Several takes are made in the order they are written
(`for _, w in ipairs(workspaces) do wf.take(w) end`); a take in a parallel group
(a child bundle that calls the activity) is serialized by the lock, and the order
among its items is not defined. `wf.take` is refused inside a `wf.parallel` thunk.
The kept worktree stays where it is after a take: removing it is the clean up
below. Translated scripts take nothing: Claude Code merges no isolated work
either, so `isolation: 'worktree'` is translated as a call that keeps its work.
Telemetry: the call's span has `kept_activity_id`, `kept_commit`, `state_commit`,
`files` and `conflicts` (counts and ids, never a path, a diff or the message);
the log has `kept work taken` or `kept work conflict` (component
`centurion.workspace`), and `centurion.workspace.takes` counts takes by outcome.

**Clean up.** Nothing removes a worktree but an unchanged isolated one. Remove a kept worktree only when no
process of the call that ran in it is alive: a process of the call that left its group and session may
still write the tree, and swapping a directory of the tree for a link to a directory of yours while `git
worktree remove` or `rm -r` deletes it makes the removal delete through the link, with your permissions. The
host's own removal is confined; yours is not. Check `ps` for what the call started before you remove it.
After you have read or taken what
you need from it, remove the worktree, its `<root run id>.lock` file and
`<root run id>.home` directory (the `HOME` of the run's `process.exec` commands) beside it
and the run's evidence. Set `root` to `$CENTURION_WORKTREES` when it is set,
else to `$HOME/.local/state/centurion/worktrees`:

```sh
root="${CENTURION_WORKTREES:-$HOME/.local/state/centurion/worktrees}"
git -C /absolute/repository worktree remove --force "$root/ROOT_RUN_ID"
git -C /absolute/repository worktree prune
rm -f "$root/ROOT_RUN_ID.lock"
rm -r "$root/ROOT_RUN_ID.home"
rm -r "$(dirname "$root")/evidence/RUN_ID"
```

A root whose calls asked for isolation also has `ROOT_RUN_ID.calls/`: remove
each kept worktree in it, then the directory, and then the root's state store,
which holds the kept commits (the repository holds none of them, so nothing
else of the run is left in it):

```sh
for path in "$root/ROOT_RUN_ID.calls"/*/; do git -C /absolute/repository worktree remove --force "$path"; done
rm -r "$root/ROOT_RUN_ID.calls"
rm -r "$(dirname "$root")/states/ROOT_RUN_ID.git"
```

**Live smoke.** Not part of any test and not yet run. It checks the points
the fake `claude` cannot: the flags and exit codes of the installed Claude
Code and the login under the explicit environment. Run it once against a scratch
repository, approving its folders and programs when asked
([folders and programs](grants.md)), and record the output in the pull request:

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

`centurion.turn@1` is the other way to call a model: one
turn with no tool of the vendor's own, in an empty private directory, over
the `turn.call` capability. Claude Code runs as `claude -p` with `--tools ""`
and a forced reply schema; Codex as `codex exec` under a read-only profile with a
private `CODEX_HOME`, and a turn in which Codex ran a command is
`vendor_action_used`. The conversation is rendered as one transcript and sent
on the CLI's stdin, so it never appears in the process list. The turn runs
under Centurion's supervisor, not in a terminal, and so has no cast. Centurion's tools, starting with
`centurion.read_file@1` over `workspace.read`, are activities the workflow
runs when the model asks. Use the workflow library's `wf.model` and
`wf.tool_loop`, as the
[Lua reference](../../plugins/centurion/skills/author-workflow/references/lua.md#model-turns-and-tools)
says, and the
[read-and-answer example](../../plugins/centurion/skills/author-workflow/examples/read-and-answer/main.lua).

## Worktree states and resuming

After a call in the run's shared worktree finishes `completed`, the runner
commits the worktree's state (tracked and untracked files that git does not
ignore) to a bare repository of the root run's own, at
`<worktrees root's parent>/states/<root run id>.git`, and names it in the
store's `call_states`. The repository's own git directory gains no ref and no
file: the store borrows its objects through `objects/info/alternates`, uses a
private index, and runs git with `GIT_CONFIG_GLOBAL=/dev/null` and
`GIT_CONFIG_NOSYSTEM=1`. A call that runs in a worktree of its own keeps its
state as its own result says, not here.

The runner records a state under the root run's lock, after the call, and
names it `refs/centurion/states/<activity>` in the store. The ref
`refs/centurion/worktree` names the state the shared worktree was last
recorded or set to.

A run started with `delivery start --resume RUN` makes its worktree at the
commit `RUN`'s worktree started from, and each reused call sets it, under the
same lock and before the call returns, to the state `RUN` recorded after that
call: the state is fetched from `RUN`'s store into the new run's store, so
removing `RUN`'s worktrees and store leaves the new run whole, and a row in
`call_states` names it, so the new run can itself be resumed. The worktree is
there, and as the last reused call left it, before anything reads it: the
workspace changes, the spec capability, a call that runs live and a run whose
calls were all reused. A reused call's result names the new run's worktree
(`workspace.path`), and a reused isolated call's `workspace.store` names the
new run's store, which holds a copy of the kept commit under the same ref.
The edits of a call that failed in `RUN` are never in it. The worktree takes
the state that `RUN` recorded last, which each row in `call_states` says by a
sequence number given under the root's lock as the state was recorded, never by its
time, so two states recorded in the same millisecond keep their order. The largest of
those numbers that a resumed run has set is kept in a file beside the root's worktree,
replaced whole under the same lock, and `advance` decides from it: a process that
continues the run never sets an older state than one already set, and a call fails
when the state the worktree already holds cannot be read, instead of going back to
an older one. A call is reused from a state only when every state `RUN` recorded
before it was answered in this run too (`earlier_call_skipped` otherwise): a call that
this run no longer makes, or makes as another kind of call, leaves its edits out of
the worktree, and a later call must not stand on them.

A take is answered like a shared agent call: from the `workspace.take` call of
`RUN` at the same place with the same input (the id of the isolated call, which the
reused isolated call keeps), when it ended `taken`. The worktree is set to the state
`RUN`'s take left, and the new run's `call_states` row for the take names the earlier run
and its activity (`source_run_id`, `source_activity_id`; the row of an agent call
answered from `RUN` names them too), so a process that continues the run counts the take
as answered. A take answers no `model_calls` row. A take that ended `unchanged` is
answered the same way, with the worktree's own state it left. If the isolated call was
answered, the kept commit is in the new run's store, and a take made live there (one the
earlier run did not make) merges it.

A shared-worktree call inside a parallel group is reused only when no other item of
the group in `RUN` made a shared-worktree call, an `agent.run` call without
`isolation: 'worktree'`, any `workspace.take` call or any `process.exec` call (`group_sibling_state` otherwise),
whatever became of that call: one that completed, failed, was cancelled or recorded
no state may still have edited the worktree that a later item's state holds. The
items of a group are answered at once and in any order, so when one is answered it
cannot be known whether this run reaches the others, and a state taken after a
sibling's edits would hold them silently. This gives up some reuse for correctness:
a group of two or more items that made shared-worktree calls is made again whole
(one item that makes two calls is still reused). Items that run
with `isolation: 'worktree'` have no state in the shared worktree and are reused as
before.

It needs the commit the earlier worktree started from: if the repository no
longer has it, nothing is reused (`resume_base_missing`) and the worktree is
cut at the repository's `HEAD`. A state that cannot be set because the
worktree holds changes of a parallel sibling that run live is a miss
(`worktree_state_conflict`). Each miss is stored with the call's place in the
run tree, so a process that continues the run (a daemon that retired, or a
gate answered after a restart) ends the prefix at the same call. The first miss
of a call stays: a call made again at the same place does not replace it. A
miss whose place could not be read is stored with an empty one, which ends the
prefix for every later call. In a
parallel group, a call whose state was set while a sibling ran live, or that
ran live after a sibling's state was set, has a `mixed_state` note.
`centurion run metrics` counts a reused call apart from a real one, with no
tokens, cost or latency, and lists the notes of a resumed run. Telemetry
tells them apart too: a reused call's span has `reused` true and
`reuse_source_run`, the log has one `agent call reused` record and no
`agent run started` or `agent run exited`, and the counter
`centurion.agent.calls_reused` counts it, while `centurion.agent.tokens`,
`centurion.agent.cost` and `centurion.agent.duration` count only calls that ran
(the recorded result of a reused call still carries the earlier call's usage).
Those three series also count model turns: they carry `kind` (`agent` or
`turn`), tokens and cost carry `billing`, duration carries `outcome`, and a
panel for agent calls alone filters `kind="agent"`. A turn is logged as `model
turn started` and `model turn exited` (component `centurion.model`).
A call that ran live in a resumed run has `reused` false and `resume_miss`, the
reason's name (such as `input_changed`), on its span and its `agent run exited`
record; `agent run started` is logged when the process is about to launch.

Limits that stay. The resume wrapper's plans, and the reader of the start's choices, keep one entry for
each root run they have seen until the process ends: a daemon that lives long holds one entry per
resumed root run. Only `agent.run` cuts the worktree at the earlier run's base: in a run whose
shared-worktree work is driven by `turn.call` and tool activities alone, the worktree is not cut
there. A start whose `--key` already names a start that chose nothing refuses `--model` and
`--resume`.
