# Translate a Claude Code workflow script

A Claude Code dynamic workflow script (JavaScript: `export const meta`, `agent()`, `parallel()`, `phase()`,
`log()`, `args`) becomes a Centurion bundle with
[`translate/js2lua.py`](../translate/js2lua.py).
The bundle uses the [workflow library](lua.md#the-workflow-library), so it keeps every rule of the
[validation reference](validation.md#check-a-bundle-that-uses-the-workflow-library).

## Run the translator

`$SKILL` is the skill's directory inside the plugin: `<home>/share/centurion/plugins/centurion/skills/author-workflow`
for an install (the home is `$CENTURION_HOME`, else `~/.centurion`), and
`plugins/centurion/skills/author-workflow` in a checkout. The translator is Python with the standard library only, so
translating needs `python3` and nothing else.

```sh
python3 "$SKILL/translate/js2lua.py" SCRIPT.js \
  --out DIR --repository /abs/path/to/repository [--name NAME] [--version N] \
  [--default-model MODEL] [--default-effort EFFORT] [--default-vendor claude|codex] [--allow-model VENDOR=MODEL ...] \
  [--command-prefix "make test" ...] [--max-run-usd USD] [--read-dir /abs/dir ...] [--strict] [--json]
```

- `--repository` is required when the script calls `agent` or `parallel`: the grant names it, and it must be a
  real, non-bare git work tree.
- `--name` defaults to `meta.name`.
- `--version N` is the bundle version written to `bundle.json` (and, with `--run`, installed). Without it a written
  bundle is version 1, and `--run` installs [the first free or unchanged version](#bundle-versions).
- `--name` must be 1 to 64 characters of `a-z`, `0-9` and `-`, starting with a letter; anything else is the
  unsupported construct `invalid_bundle_name`.
- `--default-model M` and `--default-effort E` give a call that names no `model` or `effort` that value (see
  [Model and effort](#model-and-effort)). `E` is one of `low`, `medium`, `high`, `xhigh`, `max`; `M` is 1 to 64
  characters of `A-Z`, `a-z`, `0-9`, `.`, `_` and `-`. An invalid value exits 1.
- `--default-vendor V` gives a call that names no `vendor` the vendor `V`, `claude` or `codex`; without it the
  vendor is `claude` (see [Vendor](#vendor)). Any other value exits 1.
- `--allow-model VENDOR=MODEL`, repeatable, adds `MODEL` to the grant's models for `VENDOR` (`claude` or `codex`)
  besides the ones the script names, so a later start can run the workflow on that model. The calls keep the
  script's models; `--run` prints the grant before it installs anything. The script must call that vendor (a
  vendor the grant does not list is refused: choose it with `--default-vendor` or a call's `vendor` option). An invalid
  value exits 1.
- `--command-prefix "make test"`, repeatable, lets a call whose `tools` hold `Bash` run commands under the grant
  (see [Commands](#commands)). Each value is 1 to 8 words, each 1 to 128 characters of `A-Z`, `a-z`, `0-9` and
  `._/=:@+-`, and at most 32 values are given; anything else (a shell metacharacter, a glob, quoting) exits 1.
- `--max-run-usd USD` is the bundle's [run cost ceiling](#the-run-cost-ceiling), more than 0 and at most 10000;
  the default is 5.
- `--read-dir PATH`, repeatable up to 8 times, names a directory beside the repository that every call may
  read and never write (see [Read directories](#read-directories)). Each must be an absolute path to an existing
  directory, neither inside the repository nor holding it; anything else exits 1.
- `--isolated-worktrees N` is the grant's `isolated_worktrees`, 1 to 64, default 16: how many worktrees of their own
  the calls with `isolation: 'worktree'` may make in one run. It is written only when the script isolates a call.
- `--strict` makes every [meaning change](#what-changes-meaning) block the bundle, like an unsupported construct.
- `--json` prints the report as JSON: `unsupported`, `meaning_changes`, the call counts and the bundle path.

A written `bundle.json` lists its `needs`, `children` and `steps`, and leaves
`output_contract` empty; a translated script has no gates. Fill the contract
and add `rehearsal.json`, as
[Describe the bundle and rehearse it](validation.md#describe-the-bundle-and-rehearse-it)
says.

The exit status is 0 when a bundle was written to `DIR` (`bundle.json` and `main.lua`), 2 when the script has
constructs the translator does not handle, or has a meaning change under `--strict` (nothing is written; each one
is listed with its line), and 1 when the file is not readable JavaScript or an option is invalid. The list is the
whole answer: the translator never drops a construct silently.

Text from the script never becomes code in the bundle. A construct name in the report is limited to
`[A-Za-z0-9_:.-]` and 80 characters (anything else becomes `_`; a `schema_not_strict` name's pointer may also hold `/`, `~` and `$`); the `main.lua` header carries only the
description as one line of printable ASCII and the meaning-change names; a string literal escapes every byte
outside printable ASCII; and no path appears in `main.lua` (the grant's `repository` is in `bundle.json`).

### Paste and run

A translated bundle that names a folder or program waits at its start until a person approves it with a typed `yes`
([folders and programs](https://github.com/locusipse/centurion/blob/main/docs/guides/grants.md)).

```sh
python3 "$SKILL/translate/js2lua.py" SCRIPT.js --run --repository /abs/path/to/repository \
  --default-model MODEL --default-effort EFFORT [--command-prefix "make test" ...] [--max-run-usd USD] \
  [--input '{"files":["a"]}'] [--database DB] [--centurion PATH] [--local] [--timeout SECONDS] [--out DIR]
```

`--run` translates the script and, when it translates, prints the bundle's grant, its child bundles, the run cost
ceiling and every meaning change, then installs `centurion-agent-call@5` and `@6`, the child bundles and the bundle, and starts
the bundle as `centurion delivery start` does: a 24-hour run deadline, 4096 attempts and 4 calls at once, instead of a
plain `run start`'s 30 minutes and 16 attempts. It starts the run under a fresh idempotency key without waiting, prints
`run: ID`, then waits for that run (`--timeout`, default 24 hours) and prints how it settled. `--input` is the run's
input, the script's `args` (default `{}`). The binary is `--centurion`, else `$CENTURION_BIN`, else `centurion` on
the `PATH`, else `<home>/bin/centurion`; `--database` and `--local` go to it. With `--local` the wait runs the
database's work in that process, alone: a second `--run --local` on the same database is refused with `conflict` until
the first returns, so run several at once without `--local` (through the daemon) or each on its own `--database`.
Without `--out` the bundles are written to a temporary directory.

Before it installs anything, `--run` also prints one `warning:` line naming each `args.X` (or `args['X']`) the script
reads that `--input` does not give. The run still starts: the script reads each as undefined, as JavaScript would.

`--default-model` and `--default-effort` stay the operator's choice: a call that names neither is still
`implicit_model` or `implicit_effort` without them, and `--run` prints each `default_model:M` it used. Read the grant
and the meaning changes before the run starts: `--run` is for a script you would run in Claude Code as it is.

The exit status is 0 when the run completed, centurion's own when it did not (3 when it failed), 2 when the script does
not translate and 1 when an option is invalid or a step before the start failed. With `--version N`, a bundle of that
name and version installed with other text is not reinstalled: pass the next `--version`, or leave it out.

### Bundle versions

Without `--version`, `--run` installs the bundle and its child bundles at version 1, 2, ... and stops at the first
version where every install answers `installed` (new) or `unchanged` (the same text); an install refused because the
version holds other text moves on to the next. So the same script, translated with the same options, reuses its
installed version; an edited script gets the next free one; and an edit reverted reuses the older one. A child bundle is installed before the bundle itself, so when the bundle's
version turns out to hold other text, the child bundles already installed at that version stay installed, unused;
`--run` names each in a note and prints the answers only of the version it accepts. The walk is
part of `--run`: a translation written with `--out` is version 1 unless `--version` says otherwise. At most 1000
versions are tried.

Every `main.lua` header records the SHA-256 of the script's bytes and the translator's version
(`-- Script SHA-256: ...`, `-- Translator version: N`). The header is frozen with the bundle, so the installed source
(`centurion run export RUN`) says which script made it. The script's path is not recorded, and an option that changes
the translation (a default model, a command prefix) is a different text of the same script, so a new version.

### The run cost ceiling

Claude Code has no dollar bound on a workflow. A translated bundle has one: each call goes through the prelude's
`js_agent`, which adds the call's recorded `cost_usd` to the run's sum, and `parallel` adds its `costs.total`. Before a
call, a `parallel`, a fan-out or a `pipeline` starts, the sum is compared with the ceiling (`--max-run-usd`, default
5 USD); once it is reached, the run ends through `wf.fail("run_cost_ceiling")`, with its log and phase in the record,
and no further call starts. This is the meaning change `run_cost_ceiling`.

The ceiling is checked before a call, so the calls already running when it is reached can pass it, each by at most its
own `max_budget_usd`. A child run of a fan-out or a `pipeline` gets an equal share of what its parent had left when the
group started (the remainder divided by the number of items), and its own calls are held to that share; each child
returns what it spent, and the parent adds it to its sum. A child that reaches its share ends the parent with
`run_cost_ceiling`, naming the share. So the run tree's recorded cost stays within the ceiling plus the calls live when
it, or a share, was reached: at most one call a child. A share is fixed when the group starts, so a child that spends
little leaves its rest unused by the others. The children of a `parallel` of agent calls are one call each, bounded by
their `max_budget_usd`. A Codex call records no cost and counts as nothing: Codex reports none, so a run of Codex
calls is bounded by their deadlines and the grant's `max_run_tokens`, never by this ceiling.

### Per-call caps

Claude Code bounds a call by neither cost nor time. A translated Claude call that sets no `max_budget_usd` gets the
run cost ceiling as its budget (`--max-run-usd`, at most the grant's greatest, 20 USD), and any call that sets no
`deadline_ms` gets the grant's greatest deadline, 25 minutes (1500000 ms). The caps are written into the call; where
the options come from a variable they are written first, so a script's own values still win, within the grant. A
Codex call gets the deadline and no budget, as Codex has none.

### Read directories

`--read-dir PATH` gives every call a directory to read beside the repository: a reference checkout, a
specification, another project's sources. The grant gains `read_dirs`, the real paths in the order given, and `--run`
prints it with the rest of the grant before anything is installed. Claude Code has no read-only flag for an extra
directory, so a call gets each one as a working directory (`--add-dir PATH`), where `Read`, `Grep` and `Glob` read
without a prompt, plus a deny rule `Edit(//PATH/**)` (`--disallowedTools`), which covers every tool that writes a file
and wins over any allow rule. A call with commands also has each directory in its sandbox's `denyWrite`, and runs no
command there beyond the granted prefixes. Before the call starts, the host checks that each directory exists, is
named by its own real path and lies apart from the worktrees, the evidence and the state stores; a call outside that is refused `agent_input_refused`.
A Codex call gets the same directories as read entries of the permission profile the host writes for it, and the host
makes the same checks of each directory; this needs a host that bounds Codex calls by that profile. A write there is
refused like any other, and with the meaning change `refusals_not_fatal` the call goes on with its answer and the
refusal is listed in the run's result.

### The live comparison check

`translate/compare.py`, in a checkout (an install leaves it out), compares a Claude Code run of a script with the run
of its translation. Its fixture repository (`translate/compare/repo/`) is tic-tac-toe for the terminal in C: a
README that specifies the game and its functions, `include/ttt.h`, stubbed functions in `src/board.c`, `src/rules.c`,
`src/render.c` and `src/computer.c`, a game loop in `src/main.c`, and `tests/test_ttt.c`, which `make test` builds
with `cc` (`-std=c11 -Wall -Wextra -Werror -pedantic`, no dependency, no network) and runs; it fails until the functions
are written. Its three scripts (`translate/compare/scripts/`) are the three shapes a translation must keep: a fan-out
that studies each source file, then a build and a verify call; a `pipeline` that implements, then reviews, each file;
and a sequential plan, build, verify and fix loop. The calls that build or check run commands under three prefixes,
`make test`, `make ttt` and `cc`.

```sh
python3 compare.py prepare DIR                         # two git copies of the fixture per pair
python3 compare.py centurion DIR PAIR [--database DB]   # the translation, through --run
python3 compare.py compare DIR PAIR --claude-record wf_ID.json [--claude-usd USD]
python3 compare.py summary DIR
```

`prepare` prints, for each pair, the copy to start Claude Code in, the script and the arguments to run it with; the
run record is the `wf_<id>.json` Claude Code writes beside its scripts. The scripts' agents work in the current
directory: Claude Code's session's, and on the Centurion side the run's own worktree of the pair's other copy, where
`compare` reads its end state. `compare` gives each pair a verdict from the structure (phases in order, agent calls,
null items, the shape of the returned value, the status) and the end state (the files changed from the fixture commit
and whether `make test` passes after a clean build): `match`; `data_dependent` when only what the models' answers
decide differs (a count, a loop's rounds, a phase one side never entered, other files changed to the same test
result); `differs` otherwise. A pair may spend 10 USD on both sides and the check 100 USD in all, retries included:
the Centurion side's run cost ceiling is what is left of both, and a Claude Code side whose cost is not given counts
as the pair's whole ceiling. Its state file records ids, statuses, counts and amounts, never a prompt or an answer.

### Translate a catalogue

```sh
python3 "$SKILL/translate/js2lua.py" --catalogue DIR \
  [--default-model MODEL] [--default-effort EFFORT] [--default-vendor claude|codex] \
  [--command-prefix "make test" ...] [--repository /abs/path] [--json]
```

`--catalogue DIR` translates every `.js` file under `DIR`, at any depth, into a temporary directory that is removed
afterwards, and installs and runs nothing. It prints one line per script, in the order of its path relative to `DIR`:
`translated`, `unsupported:` with the names of its unsupported constructs, or `error:` when the file is not readable
JavaScript. Then it prints the totals, and for each construct and each meaning change the number of entries and of
files, most files first. A second run over the same directory prints the same text. The options mean what they mean
for one script; without `--repository` the grant names a placeholder path. It exits 0 when it ran, whatever the
scripts hold, and 1 when `DIR` is not a directory or a script, `--out` or `--name` is given with it.

Install the child bundle first, because `parallel` runs its items through it, and the child bundles the translator
wrote for a [helper fan-out or a pipeline](#helper-fan-out-and-pipeline), which are in `DIR.children/`, beside `DIR`:

```sh
centurion --database DB bundle install "$SKILL/library/agent-call"
for child in DIR.children/*; do centurion --database DB bundle install "$child"; done
centurion --database DB bundle install DIR
centurion --database DB run start NAME@1 --input '{"repos":["a"]}' --wait --local
```

Check with the fake `claude` only (`CENTURION_CLAUDE` set to `src/host/testdata/fake-claude`), and for a bundle
with Codex calls the fake `codex` too (`CENTURION_CODEX` set to `src/host/testdata/fake-codex`), as the
[validation reference](validation.md) says. A live call is the operator's decision.

## What translates

| Script | Bundle |
|---|---|
| `export const meta = { name, description }` | the bundle name (`--name` overrides) and a header comment |
| `const`, `let`, `var`, object destructuring of a name (`const { a } = args`), flat array destructuring (`const [a, , b] = await parallel(...)`) | `local` declarations; an array pattern evaluates its value once and reads `value[1]`, `value[3]`, ... for the names, none for a hole. Only a list is destructured: a string gives nil where JavaScript gives its characters, so a value not known to be a list (see `array_pattern_on_list`) is named |
| `function f(...)`, `async function`, arrows, function expressions | Lua functions; `await` is dropped (`agent()` is synchronous in a bundle) |
| `args.x` | the input's field `x` (`args` is the decoded input) |
| `agent(prompt, opts)`, `await agent(...)` | `wf.agent(prompt, opts)`; `opts` keys are `vendor` (a Centurion extension, see [Vendor](#vendor)), `model`, `effort`, `tools`, `system`, `schema`, `max_budget_usd`, `deadline_ms`, and `label` and `phase` (logged, not sent) |
| `parallel(xs.map(x => () => agent(...)))`, `parallel([() => agent(...), ...])` | `js_parallel` over `wf.parallel`; each item returns its prompt and options |
| `parallel(xs.map(x => () => helper(x)))`, `parallel([() => helper(a), ...])` with a top-level helper | one child run per item of the helper's child bundle (see [Helper fan-out and pipeline](#helper-fan-out-and-pipeline)) |
| `pipeline(items, stage, ...)` | one child run per item of the pipeline's child bundle, which runs every stage in order |
| `agent(...).then(r => expr)` as a parallel item | the item's post-processing; it runs on every slot, nil included, as `.then` runs on a null result |
| `phase(title)`, `log(msg)` | `wf.phase`, `wf.log` |
| `return value` at top level | `wf.finish(value)` |
| `throw new Error(msg)` or `throw x` | `wf.fail("script_error", msg)`; in a script with a `try`, an error a `catch` takes inside one (see [Try and catch](#try-and-catch)) |
| `if`, `for…of`, C-style `for`, `while`, `break`, `continue` | Lua loops (`continue` is a `goto`) |
| `a && b`, `a || b`, `a ?? b`, `c ? a : b`, `===`, `!==`, `+` on strings | the same meaning (right operands are lazy) |
| templates, `String(x)`, string `+`, `Boolean(x)`, `JSON.parse(s)` | `..` with `js_str` (an array joins its items' text with `,`, a hole or `null` is empty, an object is `[object Object]`, as JavaScript does), `json.decode` |
| `JSON.stringify(x)`, `JSON.stringify(x, null, indent)` (a number or a string; `undefined` for the replacer works too) | `js_stringify`: one walker that reads each array's length, compact when the indent is absent, `0` or `''`, JavaScript's layout otherwise, with the encoder's keys and scalars (see [JSON text](#json-text-sets-and-sorting)) |
| `[a, ...b, c]` | `js_spread` over runs of items and the arrays to spread |
| `xs.flatMap(f)` | `js_flatMap`: an array a callback returns is flattened one level, any other value is kept |
| `new Set(xs)`, `[...s]`, `for (const x of s)`, `s.size`, `s.has(x)`, `s.add(x)` | `js_set_new` (an array without repeats, in insertion order), `js_spread`, `js_len`, `js_includes`, `js_set_add` |
| `xs.sort()` with no comparator | `js_sort`: in place, by string, stable; a missing item ends the run |
| `Object.keys(o)`, `Object.entries(o)` | `js_keys`, `js_entries` (pairs are two-item arrays: `e[0]`, `e[1]`) |
| `let x = null; try { x = await agent(...) } catch { x = EXPR }` | `x = wf.agent(...)`, then `if x == nil then x = EXPR end` (see [The try fallback](#the-try-fallback)) |
| any other `try { A } catch (e) { B }` | a `pcall` over a closure holding `A`, then `B` with `e` bound (see [Try and catch](#try-and-catch)) |
| `typeof x`, `Array.isArray(x)` | `js_typeof`, `type(x) == "table"` |
| `.length`, `.map`, `.filter` (also `.filter(Boolean)`), `.find`, `.some`, `.every`, `.forEach`, `.join`, `.concat`, `.includes`, `.push`, `.slice`, `.trim`, `.split`, `.startsWith`, `.endsWith`, `.toLowerCase`, `.toUpperCase` | prelude helpers, emitted only when used |

Literal options set the grant, which is `agent.run`'s version 2 limits:
`vendors` lists each vendor the calls use; `models` and `efforts` are keyed by vendor and hold each call's
`model` and `effort` under its vendor; `max_budget_usd` is the largest budget of a Claude call (the
cap for one that names none, see [Per-call caps](#per-call-caps)) and is left out when no call runs on Claude;
`max_deadline_ms` is the largest `deadline_ms`, with the cap for a call that omits it. `read_dirs` is written only
with `--read-dir` (see [Read directories](#read-directories)). The grant always lists `tools`, for both vendors,
with the tools of a call that names none (see [Tools](#tools)). `commands` is written only when a call
needs it (see [Commands](#commands)):

```json
{
  "repository": "/abs/repo",
  "vendors": ["claude", "codex"],
  "models": { "claude": ["haiku"], "codex": ["gpt-6.2-astra"] },
  "efforts": { "claude": ["low"], "codex": ["high"] },
  "max_budget_usd": 0.5,
  "max_deadline_ms": 600000,
  "tools": ["Edit", "Glob", "Grep", "Read", "Write"],
  "commands": { "claude": { "prefixes": [["make", "test"]] } }
}
```

### Helper fan-out and pipeline

A closure cannot cross into a child run; only data can. So when a `parallel` item calls a top-level helper, or a
script calls `pipeline`, the translator writes a **child bundle** and the parent starts one child run of it per item,
four at a time (or the `parallel`'s `concurrency`), with the parent's `agent.run` grant narrowed to that grant, and
waits for all of them.

- **Helper fan-out.** `parallel(xs.map(x => () => review(x, 1)))`, where `review` is a function declaration or a
  `const` arrow at the top of the script, runs `review` once per item in the child bundle `NAME-fn-review` (the helper's
  name in kebab case; `reviewFile` is `fn-review-file`). The arguments are evaluated in the parent and passed as data,
  so a function is not an argument (`fan_out_function_argument`). One child bundle serves every fan-out of the same
  helper. The group key of the `N`th fan-out is `fanout-N`.
- **A thunk with a body of its own.** `parallel(xs.map((x, i) => async () => { ...; return agent(...) }))`, and any
  other item that is a thunk but neither one agent call nor a helper call (a block body, `async`, another expression),
  runs its body once per item in a child bundle made for that thunk, `NAME-item-N` (the `N`th such thunk of the
  script). It follows the helper's rule: the `map` callback's parameters are evaluated in the parent and passed as data,
  so the item must not assign to them or change them in place (`parallel_item_changes_variable:NAME`: a copy would change
  where every JavaScript item shares one value); any other name of the enclosing code is
  `parallel_item_free_variable:NAME`. In a `parallel` with such an item or a helper item, a `() => agent(...)` item runs
  in a child run too, so a failed call there is a `null` with a `threw agent_failed` line in the log.
- **`pipeline(items, ...stages)`** runs one child run per item of the child bundle `NAME-pipe-N` (the `N`th
  `pipeline` of the script), which runs every stage on that item in order: a stage gets `(prev, item, index)`, where
  `prev` is the previous stage's value and, for the first stage, the item. Items do not wait for each other: an item
  can be in its second stage while another is still in its first, as in Claude Code. A stage is an arrow, a function
  expression or the name of a top-level function. The result is the last stage's values, in item order. The group key
  is `pipeline-N`.
- **A throw is a null.** A `throw`, a failed agent call whose result the stage or helper reads without a check
  (`agent_failed`), a script-level check of the prelude (a spread over a non-array, say) and a Lua error in the item
  make that item `null`, as a thrown item is in Claude Code; the parent's log gets `<group>.item-K: threw CODE:
  MESSAGE` and the other items go on. An activity failure, a library refusal or an engine limit in a child (the
  attempt ceiling, the run deadline) still ends the parent with `parallel_child_failed`, naming the group, the item,
  its status and the error.
- **The child's logs reach the parent**, each line prefixed `<group>.item-K: `, in item order. A `phase()` inside a
  helper or a stage is local to the child run and is the meaning change `helper_phase_in_child`.
- **What a child may read.** Its parameters, `args` (the parent's input, passed to every child), and top-level
  functions and `const` values whose value has no side effect: no `agent`, `parallel`, `pipeline`, `phase` or `log`
  in it, and nothing assigns to it or changes it in place (`push`, `sort`). The translator declares those again in the
  child. Any other top-level name is reported, `parallel_helper_free_variable:NAME` for a helper and
  `pipeline_stage_free_variable:NAME` for a stage. A `parallel` or `pipeline` inside a helper or a stage would need a
  grandchild run, and is reported (`nested_fan_out_in_stage`).
- **Untrusted text.** A stage's `prev` holds an agent's answer, and so does an item of a list another agent wrote, so
  a call that carries them and names no tools keeps the read-only set (see [Tools](#tools)). Every writing call in a
  child is `parallel_write` unless it has `isolation: 'worktree'`: all other children share the root run's worktree.
- **Where the files go.** A bundle's folder holds only its own modules (every `.lua` file in it is one), so the child
  bundles are written beside the bundle, in `DIR.children/NAME-fn-HELPER/` and `DIR.children/NAME-pipe-N/`. A child
  bundle has no grant of its own; it holds its parent's. Its calls' models, efforts, tools and budgets are in the
  parent's grant.

More than 64 items in
one fan-out or `pipeline` pass the engine's bound on a run's children and end the run.

### JSON text, sets and sorting

`JSON.stringify` and the helpers behind it write what the engine's encoder writes,
so every use is the meaning change `json_format`: object keys are sorted by their bytes and not in insertion order,
a number is written in the encoder's form (`1.5`, `3`), and text outside ASCII is written as it is. An empty array and
an empty object stay different (`[]` and `{}`), including the empty result of `filter`, `map`, a spread or `flatMap`.
A replacer (`JSON.stringify(x, f)`) is the unsupported construct `json_replacer`.
Every form goes through one walker, so an array always keeps all its items: a missing item inside an array is written
as `null`, as JavaScript writes it, in the compact form and the indented one alike (`JSON.stringify([1, args.missing])`
is `[1,null]`). A missing property of an object is left out, as JavaScript leaves out `undefined`.

A `Set` is an array without repeats, in insertion order, so it can hold only strings, numbers and booleans:

- A Set is read only through a spread, `for…of`, `.size`, `.has(x)` and `.add(x)`. Any other use of the name, or a
  `new Set(...)` that is not bound to a name or read at once through one of these, is `set_used_as_value`, because
  the value would not be a JavaScript `Set` (it would stringify as an array, not as `{}`); any other method is
  `set_method:NAME`.
- A source that is known to hold objects, arrays or functions (an array literal of them, or a `map` whose callback
  returns one) is `set_of_non_primitive`. A source whose values are not known is checked when the run builds the Set,
  and a value that is not a string, a number or a boolean ends the run through `wf.fail("set_of_non_primitive")`.

`.sort()` with no comparator sorts as JavaScript does (strings by `ToString`, so numbers sort as text, and stably),
in place. It compares bytes and JavaScript compares UTF-16 code units, which differ only past the first Unicode
plane; the translator records `string_order` unless the receiver is an array literal of ASCII strings and numbers.
A value that is not a string, a number or a boolean, and a missing item (`null` or `undefined`, which JavaScript sorts
to the end), ends the run through `wf.fail("sort_of_non_primitive")`. A
comparator is the unsupported construct `method:sort`.

`Object.keys` and `Object.entries` return the keys sorted, not in insertion order (`key_order`). They end the run
through `wf.fail("object_keys_of_non_object")` for a value that is not a table.

An array spread over a value that is not an array ends the run through `wf.fail("spread_of_non_array")`.
JavaScript spreads a string into its characters and throws a `TypeError` for a number or a missing value, so a spread
whose source may be a string fails here where JavaScript succeeds. The failure is loud. An array literal whose items
may be missing (a variable, a member, a call) is built with its length, so a leading `null` or `undefined` stays an
array for `flatMap`, spread, `sort`, `Set` and `JSON.stringify`.

### The try fallback

`agent()` throws in Claude Code and returns `nil` here, so `try`/`catch` around a call has one translation:

```js
let note = null
try { note = await agent(prompt, opts) } catch { note = 'none' }
```

becomes `note = wf.agent(prompt, opts)` and `if note == nil then note = "none" end`. The shape is exact: one
assignment of one already declared name to the call in the `try`, and in the `catch` one assignment of the same name to
an expression that does not read the caught error and does not call `agent` or `parallel`. The translation is the
meaning change `try_fallback`: the `catch` of Claude Code also takes a refused input and an unknown outcome, which end
the run here.
Every other `try` is translated as a general one, below.

### Try and catch

`try { A } catch (e) { B }`, with or without the binding, becomes a `pcall` over a closure holding `A`; when it fails,
`B` runs with `e` bound to what was caught:

- **What a `catch` takes.** Script-level errors only: a `throw` (then `e` is the thrown value, and `new Error(msg)` is
  `{name = "Error", message = msg}`), the translator's own checks (`agent_failed` for a failed call the script reads
  without a check, `spread_of_non_array`, `set_of_non_primitive`, `sort_of_non_primitive`, `object_keys_of_non_object`;
  `e` is `{name = "Error", message, code}`) and any other Lua error, such as a read of a missing value (`e` is
  `{name = "TypeError", message}`). This holds at any depth of the calls the translator emits: the prelude keeps a
  `try` depth, and a check raises an error while it is above 0 and ends the run through `wf.fail` otherwise. Outside
  every `try` nothing changes.
- **What it never takes.** An activity failure (a refused input, `agent_input_refused`; an unclear outcome), a library
  refusal (such as `invalid_options`), a child run that did not complete (`parallel_child_failed`), the run cost
  ceiling, an engine limit (`resource_exhausted`, the run deadline) and the instruction and memory limits end the run
  inside a `try` too, with the code, the log and the phase they carry: they leave through `workflow.fail` or the engine,
  which no `pcall` catches. This is the meaning change `catch_narrower`, recorded for every such `try`.
- **Control flow.** `return`, `break` and `continue` inside `A` or `B` leave the closure as a tag that the code after
  the `pcall` acts on, through any number of nested `try`s. A `const` or `let` inside `A` is local to `A`.
- **Replay.** An agent call inside `A` suspends the run as anywhere else; the next evaluation runs `A` again from the
  start and reads the call's recorded result, so a `try` around calls is deterministic.
- **In a child run** (a helper fan-out item or a pipeline item) a check and a `throw` raise an error whether or not a
  `try` is open: a `catch` in the helper takes it, and without one the item is `null`.

`finally` is not translated (`try_finally`): it would not run when one of the failures above unwinds the body. A
`catch` that destructures its error is `catch_binding_pattern`. A `try` inside code the translator does not emit is
still `try_catch`.

### Options built in a variable

A call's options need not be written in the call. The translator resolves, before the run:

- a `const` (or a `let` nothing reassigns) bound to an object literal: `agent(p, READER)`;
- a spread of one, with keys of the call's own: `agent(p, { ...READER, label: 'x' })`;
- `Object.assign` onto an object literal: `Object.assign({ tools: ['Read'] }, opts, { label })`;
- a parameter of a named helper, when every use of the helper is a call and every call passes options it can resolve
  this way, or none.

The call then sees one or more option sets (one for each caller of a helper). `vendor`, `model`, `effort`, `tools`,
`system`, `max_budget_usd`, `deadline_ms`, `isolation` and `agentType` decide the grant or the cost: they must be
literals in every set. The grant is the union of the sets, `tools` must be the same in every set, and so must
`isolation`. `--default-model`, `--default-effort` and `--default-vendor` fill a key only the sets that do not name
it: the operator's value is written first in the call, so a caller that names one wins. `label`, `phase` and `schema`
only shape the output or the display, so they may come from the run, including a later `opts.label = ...`. The
bundle builds the object when the run reaches the call, as the script does.

Anything else is refused by name: `dynamic_options_spread` for a spread of a value the translator cannot see (such as
`...args.options`), `dynamic_option:KEY` for a key that decides the grant set from the run or set later on the
object, and `dynamic_options` for the rest (options from `args` or another call, a conditional, a name declared more
than once, a helper used other than by calling it).

### Model and effort

A call that names no `model` is the unsupported construct `implicit_model`, and one that names no `effort` is
`implicit_effort`: Claude Code uses the session's value, a bundle needs an explicit one, and a silent default would
change cost and quality. Name them in the script, or choose them for every such call with `--default-model` and
`--default-effort`; each use is then listed as the meaning change `default_model:M` or `default_effort:E`, and the
value is written into the call itself and into the grant. A literal value that the host would refuse is
`invalid_option_value:model` or `invalid_option_value:effort`.

The operator's defaults apply to a call of either vendor: with `--default-vendor codex`, pass the Codex model with
`--default-model`, since the library has no default Codex model.

### Vendor

Claude Code workflow scripts have no vendor option. The translator accepts one as a Centurion extension: a literal `vendor: "codex"` or `vendor: "claude"` in a call's
options is carried into the bundle. A vendor that is not a literal is `dynamic_option:vendor`, and any other
literal is `invalid_option_value:vendor`. A call that names none runs on the vendor `--default-vendor` gives,
written into the call, or on Claude without it.

Every call that runs on Codex is the meaning change `vendor:codex`: the script would have run it on Claude Code,
and the original cannot be run with that option on Claude Code to compare. Codex has no budget, so a Codex call that
names `max_budget_usd` is `invalid_option_value:max_budget_usd`, and the grant's budget counts Claude's calls only.
A Codex call that can `Edit` or `Write` runs in Codex's `workspace-write` sandbox, so the grant gets
`commands.codex` (`{"any_in_sandbox": true}`): in that sandbox Codex can run any command that writes in the worktree.

### Schemas

Codex accepts only a strict subset of JSON Schema, and the host refuses a Codex call outside it with
`schema_not_strict:<pointer>` when the call starts, after the calls before it have been paid for. The translator
checks a Codex call's schema when it translates, for a literal object or a top-level `const` that holds one:

- It sets `additionalProperties: false` on each object schema and lists every property in `required`. The strict form
  only narrows the schema, so every answer still satisfies the script's own; a property that was optional becomes
  required. A change is the meaning change `schema_made_strict`; a schema already strict changes nothing.
- A keyword outside the subset (`minLength`, `pattern`, `oneOf`, `minimum`, ...), a root that is not an object, or an
  `additionalProperties` that is a schema is the unsupported construct `schema_not_strict:<pointer>`, the host's own
  reason, with the JSON pointer of the first place (such as `schema_not_strict:/properties/a/minLength`). Take the
  keyword out, or keep the call on Claude, whose schema is passed on unchanged.
- A schema the translator cannot read as a literal (built from `args`, a function's result, a spread) on a Codex call is
  the meaning change `schema_unchecked`: the host's check at the call stands. So is a schema chosen at run time, even
  between two constants that are strict or not: `schema: args.deep ? DEEP : SHALLOW` stays as written, and a constant
  that is not strict fails at the call; choose the schema in a `const` that holds one literal, or make each constant
  strict yourself. The same holds when the call's `vendor` is not a literal (which the call refuses anyway).
- A literal schema of more than 16384 bytes as compact JSON is `schema_too_large`, for both vendors; a Codex schema is
  measured after it is made strict.

The translator's rule and the host's follow the same vectors, `src/host/testdata/strict-schema-vectors.json`, which the
tests of both read.

### Tools

A literal tool must be one of `Read`, `Grep`, `Glob`, `Edit`, `Write`, or `Bash` under `--command-prefix`. Any
other, and `Bash` without `--command-prefix`, is the unsupported construct `unsupported_tool:NAME`: the host would
refuse the grant.

Claude Code gives a call that names no `tools` every tool of the session. The translator gives it as much as the
host can grant, written into the call and into the grant, and no more:

- `Read`, `Grep`, `Glob`, `Edit` and `Write`, so the agent can change files in the run's worktree, and, when the
  operator passes `--command-prefix`, `commands = true` with the grant's `commands.claude.prefixes`. Such a call is
  the meaning change `implicit_tools`: it runs no command outside the prefixes (a denied command is recorded and does
  not end the call) and reaches no MCP server, since every call runs with an empty MCP configuration.
- A call whose prompt or `system` carries another agent's output keeps the read-only set `Read`, `Grep`, `Glob`,
  with no commands even under `--command-prefix`, and is the meaning change `implicit_tools_tainted`: that output is
  untrusted text, and a call that reads it is never given a write. The check reads the whole script before it
  translates a call, so an answer fed back into the prompt of a later round, or returned by a helper, makes the call
  read-only in every round.
- A Codex call that names no tools can `Edit` and `Write`, so it runs in Codex's `workspace-write` sandbox and the
  grant gets `commands.codex` (`{"any_in_sandbox": true}`); with `--command-prefix` it also gets `commands = true`.

No text of the script widens the grant: a tool name, a `commands` or an MCP option in a call is reported
(`unsupported_tool:NAME`, `agent_option:commands`, `agent_option:mcpServers`), and the command prefixes come only from
`--command-prefix`. Read the grant in `bundle.json` before install.

### Commands

`Bash` is not a tool the host grants. With `--command-prefix` it becomes commands under the grant: the call loses `Bash` from its `tools`, gains `commands = true`, and is the
meaning change `commands_prefixes`. A call whose only tool was `Bash` gets the read-only set.

- A Claude call runs the granted prefixes and the read-only commands Claude Code allows by itself; the grant gets
  `commands.claude.prefixes`, one argv prefix per `--command-prefix` value (`"make test"` is `["make", "test"]`),
  without repeats. A denied command is recorded in the call's `commands` and does not end the call.
- A Codex call cannot be held to a list of commands: the prefixes do not bind it, and the grant gets
  `commands.codex` (`{"any_in_sandbox": true}`), any command the `workspace-write` sandbox allows.
- Every command of either vendor runs with the network off.

Without `--command-prefix`, `Bash` stays `unsupported_tool:Bash`.

### Results

`agent()` throws in Claude Code when a call fails; here it returns `nil` and the reply. A result the script does
not check itself before its first read (an `if (!x)`, `x ? …`, `x || …`, `x ?? …`, `x === null` or
`x !== null` over its name; a check after a read comes too late) gets
`if x == nil then wf.fail("agent_failed", …) end` after the call, so the run ends with a recorded code where
JavaScript would have thrown. The same holds for a call whose value is dropped or returned. A result the
translator cannot follow this way (a call inside an object literal, an argument or an expression-bodied arrow) is
the meaning change `unchecked_agent_result`.

A call whose vendor refused a tool use (a write outside the worktree, a command outside the prefixes) is not a
failure, as in Claude Code: every translated call sets the library's `on_refusal = "return"`, so it returns the answer
the vendor gave after the refusal, and the run goes on. Each refusal, `{call, tool, target}`, is logged and listed
in the run's result under `refusals`, a child run's with the child's name before its call; the call's span keeps its
denials too. A call the vendor ended without an answer is still `agent_failed`. This is the meaning change
`refusals_not_fatal`, recorded once per bundle.

## What changes meaning

A translation that succeeds can still behave differently. These differences do not block unless `--strict` is given.
Each is listed with its line in the text report, in `--json` as `meaning_changes`, and, as names only, in the
`main.lua` header. **Read the list with the grant before you install the bundle.**

| Name | The difference |
|---|---|
| `implicit_tools` | The call names no tools: Claude Code gives its agent every tool, the bundle `Read`, `Grep`, `Glob`, `Edit`, `Write` and only the commands under `--command-prefix`, and no MCP server (see [Tools](#tools)) |
| `implicit_tools_tainted` | The call names no tools and its prompt or `system` carries another agent's output: it keeps `Read`, `Grep`, `Glob`, with no commands |
| `vendor:codex` | The call runs on Codex, through its literal `vendor` option or `--default-vendor`; the script would have run it on Claude Code (see [Vendor](#vendor)) |
| `commands_prefixes` | `Bash` became commands under `--command-prefix`: a Claude call runs only the granted prefixes and the read-only commands Claude Code allows by itself, a Codex call any command its sandbox allows, and neither reaches the network (see [Commands](#commands)) |
| `default_model:M`, `default_effort:E` | `--default-model` or `--default-effort` stood in for a value the script left to the session |
| `prompt_needs_shell` | A heuristic: the literal prompt text of a call without commands, of either vendor, asks to run a command, a test, a build, `git` or `npm`. A Claude call without commands has no shell; a Codex call can run read-only commands, but a test that writes build output fails in its read-only sandbox |
| `path_outside_repository` | A heuristic: the literal prompt text names an absolute path, `~/` or `../` outside the grant's repository |
| `untrusted_input_with_write` | A call that can `Edit` or `Write`, or has commands, has a prompt (or `system`) built from another agent's output, followed through names, templates, concatenation, loops, callbacks and `JSON.stringify` |
| `parallel_write` | A call inside `parallel` without `isolation: 'worktree'` can `Edit` or `Write`, has commands, or runs on Codex with `workspace-write` (it can `Edit` or `Write`); every such item shares the root run's one worktree, and two builds in one tree collide |
| `unchecked_agent_result` | A result is read where the translator emits no nil check (see [Results](#results)) |
| `try_fallback` | The `catch` of the [try fallback](#the-try-fallback) takes fewer failures than in Claude Code |
| `isolated_worktree` | A call with `isolation: 'worktree'` runs in a worktree of its own set to the run's worktree as it stands, removed when unchanged and kept under `refs/centurion/calls/<activity>` in the run's own state store (not in the repository) when changed; the translation takes nothing (Claude Code merges no isolated work; a script that wants it calls `wf.take` itself), and the grant's `isolated_worktrees` (`--isolated-worktrees`, default 16) bounds how many a run makes. Until a live comparison with Claude Code, the base and the cleanup may differ from its own |
| `catch_narrower` | A [general `catch`](#try-and-catch) takes script-level errors only: an activity failure, a library refusal and an engine limit end the run where Claude Code's `catch` would take them |
| `json_format` | `JSON.stringify` writes the encoder's text, not JavaScript's (key order, number format): a script that parses the text back or compares it is affected |
| `key_order` | `Object.keys` and `Object.entries` return the keys sorted, not in insertion order |
| `string_order` | `.sort()` compares bytes, not UTF-16 code units: the same for ASCII, different past the first Unicode plane |
| `schema_made_strict` | A Codex call's literal schema got `additionalProperties: false` and every property in `required`; a property that was optional is now required (see [Schemas](#schemas)) |
| `schema_unchecked` | A Codex call's schema is not a literal the translator can read, so the host's strict check at the call stands (see [Schemas](#schemas)) |
| `array_pattern_on_list` | An array pattern's value is not known to be a list (a literal, the answer of `parallel` or `pipeline`, a list method, or a `const` bound to one is known): a string would be read by its characters in JavaScript and gives nil here |
| `refusals_not_fatal` | A refused tool use does not end the call or the run: the call returns its answer and the refusals are listed in the run's result (see [Results](#results)) |
| `run_cost_ceiling` | The bundle stops calling agents once their recorded cost reaches `--max-run-usd` (see [The run cost ceiling](#the-run-cost-ceiling)); Claude Code has no such bound |
| `helper_phase_in_child` | A `phase()` inside a helper or a pipeline stage is local to its child run; the parent's phase does not change (see [Helper fan-out and pipeline](#helper-fan-out-and-pipeline)) |

The two prompt heuristics and the untrusted-input check read literal text and syntactic flow only. They have false
positives and false negatives: a clean list does not prove the same behaviour. **Never give `Edit` or `Write` to a
call that reads another agent's output**: a prompt that carries it can be injected by whatever it came from.

## What the translator reports

Each entry is `construct (line N)`. These are the constructs the translator does not handle, and the way
to write the same thing:

| Construct | Why it is reported | Write instead |
|---|---|---|
| `try_finally`, `catch_binding_pattern` | A `finally` would not run when a boundary failure unwinds the body; a destructured error is not translated (see [Try and catch](#try-and-catch)) | move the `finally` code after the `try`; bind the error to a name |
| `try_catch` | A `try` inside code the translator does not emit, such as an item it reports | fix the construct around it |
| `pipeline_arity`, `pipeline_option`, `pipeline_stage` | A `pipeline` needs items and at least one stage, takes no options, and a stage is an arrow, a function expression or a top-level function's name | write the stages inline |
| `parallel_helper_free_variable:NAME`, `pipeline_stage_free_variable:NAME` | A child run cannot share a value that changes, or one whose value calls an agent (see [Helper fan-out and pipeline](#helper-fan-out-and-pipeline)) | pass it as an argument, or through `args` |
| `nested_fan_out_in_stage`, `fan_out_function_argument`, `child_name_collision`, `invalid_child_name` | A fan-out inside a child run, a function passed to a helper, two helpers whose names differ only in case or `_`, a child name past 64 characters | move the fan-out to the top level, rename |
| `parallel_item_free_variable:NAME`, `parallel_item_changes_variable:NAME` | A thunk with a body reads a name of the enclosing code a child run cannot get, or changes a `map` parameter it gets as a copy (see [Helper fan-out and pipeline](#helper-fan-out-and-pipeline)) | pass the value through the list being mapped, or through `args`; return a new value instead of changing the item |
| `global_call:Promise.all`, `global_call:Promise.resolve` | Concurrency comes only from `parallel` | `parallel(thunks)` |
| `parallel_item_not_thunk`, `parallel_item_not_agent_call` | An item must be a function of no parameters; a list the translator cannot see (a spread, a variable) is not one | write the thunks in the `parallel` call |
| `unsupported_option:agentType` | The library cannot honour it | remove the option; the call runs the default agent |
| `unsupported_option:isolation` | `isolation` other than the literal `'worktree'` | write `isolation: 'worktree'`, or remove it |
| `schema_not_strict:POINTER`, `schema_too_large` | A Codex call's schema has a keyword outside the strict subset at that JSON pointer, or a schema is over 16384 bytes (see [Schemas](#schemas)) | remove the keyword, or run the call on Claude; shorten the schema |
| `implicit_model`, `implicit_effort` | The call leaves the value to the session | name it, or pass `--default-model` / `--default-effort` |
| `unsupported_tool:NAME`, `invalid_option_value:KEY`, `invalid_bundle_name` | The host would refuse the grant or the bundle name (`invalid_option_value:max_budget_usd` is a budget on a Codex call) | use `Read`, `Grep`, `Glob`, `Edit`, `Write`, or `Bash` with `--command-prefix`; a valid vendor, model, effort and name; no budget for Codex |
| `dynamic_option:model` (and `vendor`, `effort`, `tools`, `system`, `max_budget_usd`, `deadline_ms`, `isolation`) | The grant must be closed and known at install (see [Options built in a variable](#options-built-in-a-variable)) | write the literal value, in the call or in a `const` object |
| `dynamic_options`, `dynamic_options_spread` | Options the translator cannot resolve before the run | bind them to a `const` object literal, or pass literals to the helper |
| `null_property:KEY` | A `null` in an object is dropped from a Lua table, and the JSON would lose it | leave the key out, or give it a string or number |
| `json_replacer`, `global_call:JSON.stringify` (no argument, or more than three) | Only `JSON.stringify(x)` and `JSON.stringify(x, null, indent)` translate | write the pieces out |
| `new_expression` | Only `new Error(msg)` and `new Set(...)` are translated | build the value with the subset |
| `set_used_as_value`, `set_method:NAME`, `set_of_non_primitive` | A Set is read only through the [shapes above](#json-text-sets-and-sorting) and holds only strings, numbers and booleans | read it through one of them, or keep an array |
| `array_destructuring`, `array_hole`, `spread_argument` | An array pattern in a parameter, a `for...of` or a `catch`; a hole in an array literal; a spread as an argument. A pattern in a `const`, `let` or `var` of plain names and holes translates | index the array or use `push` |
| `rest_pattern`, `destructuring_default`, `nested_destructuring` | A rest element, a default value or a nested pattern inside `[...]` or `{...}` | bind the whole value and index it |
| `method:sort` (with a comparator), `method:flat`, `global_call:Object.values` | Not translated | `xs.flatMap(x => x)` flattens one level |
| `regex_literal`, `method:replace`, `method:test`, `method:replaceAll` | No regular expressions in the bundle | `split`/`includes`/`startsWith` |
| `unknown_identifier:NAME`, `unknown_function:NAME`, `global_value:NAME` | Not a name the library provides | define it in the script or pass it as `args` |
| `loose_equality`, `loose_inequality` (`==`, `!=`) | Lua and JavaScript compare loose values differently | use `===` and `!==` |
| `operator:NAME` (for example `operator:or` for `\|`, `operator:xor`, `operator:plus` for a unary `+`) | Not translated; the name spells the operator in words | rewrite with `&&`, `||` and arithmetic |
| `closure_in_classic_for` | A closure in a C-style `for` with `let` would share the variable | use `for…of` over an array |
| `parallel_arity`, `agent_arity`, `parallel_option` | Calls with the wrong shape | match the library's signature |

A script with any of these produces no bundle. Fix the script (or port the construct) and translate it again.

## Limits to report in the handoff

- The engine's bounds are tree-wide: 16 calls, 4 live and 30 minutes under a plain `run start`, 4096 calls, 4 live and
  24 hours under `delivery start` and `--run`. Count the calls the translator reports (`agent_calls`,
  `parallel_calls` in the JSON report) against them, and more than 64 items in one fan-out or `pipeline` end the run.
- `parallel` items, fan-out items and pipeline items share the root run's worktree unless a call isolates, so writing
  calls in them can collide (`parallel_write` says when they can write). A kept isolated worktree waits for the script
  to merge it, or for the operator to remove it.
- A bundle with Codex calls: whether to add `max_run_tokens` (`{"codex": N}`) to the grant by hand, since the
  translator writes none.
- A `js_map`, `filter`, or other helper over a `null` element follows the library's nil slots: check each one.
- Identifiers that are Lua keywords or collide with the bundle (`end`, `wf`, `args`) are renamed with a `u_`
  prefix; the report does not mention it.
