# Translate a Claude Code workflow script

A Claude Code dynamic workflow script (JavaScript: `export const meta`, `agent()`, `parallel()`, `phase()`,
`log()`, `args`) becomes a Centurion bundle with
[`translate/js2lua.py`](../translate/js2lua.py) ([ADR-0090](https://github.com/locusipse/centurion/blob/main/docs/adr/0090-the-workflow-translator.md)).
The bundle uses the [workflow library](lua.md#the-workflow-library) (ADR-0088), so it keeps every rule of the
[validation reference](validation.md#check-a-bundle-that-uses-the-workflow-library).

## Run the translator

```sh
python3 plugins/centurion/skills/author-workflow/translate/js2lua.py SCRIPT.js \
  --out DIR --repository /abs/path/to/repository [--name NAME] [--version N] \
  [--default-model MODEL] [--default-effort EFFORT] [--strict] [--json]
```

- `--repository` is required when the script calls `agent` or `parallel`: the grant names it, and it must be a
  real, non-bare git work tree.
- `--name` defaults to `meta.name`.
- `--name` must be 1 to 64 characters of `a-z`, `0-9` and `-`, starting with a letter; anything else is the
  unsupported construct `invalid_bundle_name`.
- `--default-model M` and `--default-effort E` give a call that names no `model` or `effort` that value (see
  [Model and effort](#model-and-effort)). `E` is one of `low`, `medium`, `high`, `xhigh`, `max`; `M` is 1 to 64
  characters of `A-Z`, `a-z`, `0-9`, `.`, `_` and `-`. An invalid value exits 1.
- `--strict` makes every [meaning change](#what-changes-meaning) block the bundle, like an unsupported construct.
- `--json` prints the report as JSON: `unsupported`, `meaning_changes`, the call counts and the bundle path.

The exit status is 0 when a bundle was written to `DIR` (`bundle.json` and `main.lua`), 2 when the script has
constructs the translator does not handle, or has a meaning change under `--strict` (nothing is written; each one
is listed with its line), and 1 when the file is not readable JavaScript or an option is invalid. The list is the
whole answer: the translator never drops a construct silently.

Text from the script never becomes code in the bundle. A construct name in the report is limited to
`[A-Za-z0-9_:.-]` and 80 characters (anything else becomes `_`); the `main.lua` header carries only the
description as one line of printable ASCII and the meaning-change names; a string literal escapes every byte
outside printable ASCII; and no path appears in `main.lua` (the grant's `repository` is in `bundle.json`).

Install the child bundle first, because `parallel` runs its items through it:

```sh
centurion --database DB bundle install plugins/centurion/skills/author-workflow/library/agent-call
centurion --database DB bundle install DIR
centurion --database DB run start NAME@1 --input '{"repos":["a"]}' --wait --local
```

Check with the fake `claude` only (`CENTURION_CLAUDE` set to `src/host/testdata/fake-claude`), as the
[validation reference](validation.md) says. A live call is the operator's decision.

## What translates

| Script | Bundle |
|---|---|
| `export const meta = { name, description }` | the bundle name (`--name` overrides) and a header comment |
| `const`, `let`, `var`, object destructuring of a name (`const { a } = args`) | `local` declarations |
| `function f(...)`, `async function`, arrows, function expressions | Lua functions; `await` is dropped (`agent()` is synchronous in a bundle) |
| `args.x` | the input's field `x` (`args` is the decoded input) |
| `agent(prompt, opts)`, `await agent(...)` | `wf.agent(prompt, opts)`; `opts` keys are `model`, `effort`, `tools`, `system`, `schema`, `max_budget_usd`, `deadline_ms`, and `label` and `phase` (logged, not sent) |
| `parallel(xs.map(x => () => agent(...)))`, `parallel([() => agent(...), ...])` | `js_parallel` over `wf.parallel`; each item returns its prompt and options |
| `agent(...).then(r => expr)` as a parallel item | the item's post-processing; it runs on every slot, nil included, as `.then` runs on a null result |
| `phase(title)`, `log(msg)` | `wf.phase`, `wf.log` |
| `return value` at top level | `wf.finish(value)` |
| `throw new Error(msg)` or `throw x` | `wf.fail("script_error", msg)` |
| `if`, `for…of`, C-style `for`, `while`, `break`, `continue` | Lua loops (`continue` is a `goto`) |
| `a && b`, `a || b`, `a ?? b`, `c ? a : b`, `===`, `!==`, `+` on strings | the same meaning (right operands are lazy) |
| templates, `JSON.stringify(x)`, `JSON.parse(s)`, `String(x)`, `Boolean(x)` | `..` with `js_str`, `json.encode`, `json.decode` |
| `typeof x`, `Array.isArray(x)` | `js_typeof`, `type(x) == "table"` |
| `.length`, `.map`, `.filter` (also `.filter(Boolean)`), `.find`, `.some`, `.every`, `.forEach`, `.join`, `.concat`, `.includes`, `.push`, `.slice`, `.trim`, `.split`, `.startsWith`, `.endsWith`, `.toLowerCase`, `.toUpperCase` | prelude helpers, emitted only when used |

Literal options set the grant: each call's `model`, `effort`, `tools` and `max_budget_usd`/`deadline_ms` are
the grant's limits, together with the library defaults for the budget and the deadline of a call that omits them.
The grant always lists `tools`; a call that names none gets the read-only set `Read`, `Grep`, `Glob`.

### Model and effort

A call that names no `model` is the unsupported construct `implicit_model`, and one that names no `effort` is
`implicit_effort`: Claude Code uses the session's value, a bundle needs an explicit one, and a silent default would
change cost and quality. Name them in the script, or choose them for every such call with `--default-model` and
`--default-effort`; each use is then listed as the meaning change `default_model:M` or `default_effort:E`, and the
value is written into the call itself and into the grant. A literal value that the host would refuse is
`invalid_option_value:model` or `invalid_option_value:effort`.

### Tools

A literal tool must be one of `Read`, `Grep`, `Glob`, `Edit`, `Write`. Any other, `Bash` first among them, is the
unsupported construct `unsupported_tool:NAME`: the host would refuse the grant. A call with no `tools` gets the
read-only set and is the meaning change `implicit_tools`.

### Results

`agent()` throws in Claude Code when a call fails; here it returns `nil` and the reply. A result the script does
not check itself (an `if (!x)`, `x ? …`, `x || …`, `x ?? …`, `x === null` or `x !== null` over its name) gets
`if x == nil then wf.fail("agent_failed", …) end` after the call, so the run ends with a recorded code where
JavaScript would have thrown. The same holds for a call whose value is dropped or returned. A result the
translator cannot follow this way (a call inside an object literal, an argument or an expression-bodied arrow) is
the meaning change `unchecked_agent_result`.

## What changes meaning

A translation that succeeds can still behave differently. These differences do not block unless `--strict` is given.
Each is listed with its line in the text report, in `--json` as `meaning_changes`, and, as names only, in the
`main.lua` header. **Read the list with the grant before you install the bundle.**

| Name | The difference |
|---|---|
| `implicit_tools` | The call names no tools: Claude Code gives its agent every tool, the bundle `Read`, `Grep`, `Glob` |
| `default_model:M`, `default_effort:E` | `--default-model` or `--default-effort` stood in for a value the script left to the session |
| `prompt_needs_shell` | A heuristic: the literal prompt text asks to run a command, a test, a build, `git` or `npm`, which a read-only file agent cannot do (ADR-0085 refuses `Bash`) |
| `path_outside_repository` | A heuristic: the literal prompt text names an absolute path, `~/` or `../` outside the grant's repository |
| `untrusted_input_with_write` | A call that can `Edit` or `Write` has a prompt (or `system`) built from another agent's output, followed through names, templates, concatenation, loops, callbacks and `JSON.stringify` |
| `parallel_write` | A call inside `parallel` can `Edit` or `Write`; every item shares the root run's one worktree |
| `unchecked_agent_result` | A result is read where the translator emits no nil check (see [Results](#results)) |

The two prompt heuristics and the untrusted-input check read literal text and syntactic flow only. They have false
positives and false negatives: a clean list does not prove the same behaviour. **Never give `Edit` or `Write` to a
call that reads another agent's output**: a prompt that carries it can be injected by whatever it came from.

## What the translator reports

Each entry is `construct (line N)`. These are the constructs the translator does not handle, and the way
to write the same thing:

| Construct | Why it is reported | Write instead |
|---|---|---|
| `try_catch`, `try_finally` | A failed call ends the run (ADR-0088); it does not throw into the script | check the value: `agent` returns `nil` when the outcome is not `completed` |
| `pipeline` | No counterpart yet (ADR-0088 section 5) | chain `parallel` calls |
| `global_call:Promise.all`, `global_call:Promise.resolve` | Concurrency comes only from `parallel` | `parallel(thunks)` |
| `parallel_item_not_thunk`, `parallel_item_not_agent_call` | A thunk must return its call, and a user function that calls `agent()` cannot run inside one | write the call inline in the arrow |
| `unsupported_option:agentType`, `unsupported_option:isolation` | The library cannot honour them | remove the option; the call runs the default agent |
| `implicit_model`, `implicit_effort` | The call leaves the value to the session | name it, or pass `--default-model` / `--default-effort` |
| `unsupported_tool:NAME`, `invalid_option_value:KEY`, `invalid_bundle_name` | The host would refuse the grant or the bundle name | use `Read`, `Grep`, `Glob`, `Edit`, `Write`; a valid model, effort and name |
| `dynamic_option:model` (and `effort`, `tools`, `max_budget_usd`, `deadline_ms`) | The grant must be closed and known at install | write the literal value |
| `null_property:KEY` | A `null` in an object is dropped from a Lua table, and the JSON would lose it | leave the key out, or give it a string or number |
| `global_call:JSON.stringify` with an indent argument | No pretty-printing in the encoder | `JSON.stringify(x)` |
| `new_expression`, `new Set(...)` | Only `new Error(msg)` is translated | build the value with the subset |
| `array_spread`, `array_destructuring`, `array_hole` | Not translated | index the array or use `push` |
| `regex_literal`, `method:replace`, `method:test`, `method:replaceAll`, `method:flatMap` | No regular expressions in the bundle | `split`/`includes`/`startsWith` |
| `unknown_identifier:NAME`, `unknown_function:NAME`, `global_value:NAME` | Not a name the library provides | define it in the script or pass it as `args` |
| `loose_equality`, `loose_inequality` (`==`, `!=`) | Lua and JavaScript compare loose values differently | use `===` and `!==` |
| `operator:NAME` (for example `operator:or` for `\|`, `operator:xor`, `operator:plus` for a unary `+`) | Not translated; the name spells the operator in words | rewrite with `&&`, `||` and arithmetic |
| `closure_in_classic_for` | A closure in a C-style `for` with `let` would share the variable | use `for…of` over an array |
| `parallel_arity`, `agent_arity`, `parallel_option` | Calls with the wrong shape | match the library's signature |

A script with any of these produces no bundle. Fix the script (or port the construct) and translate it again.

## Limits to report in the handoff

- The engine's bounds are tree-wide (16 calls, 4 live, 30 minutes): count the calls the translator reports
  (`agent_calls`, `parallel_calls` in the JSON report) against them.
- `parallel` items share the root run's worktree, so a translated `parallel` must use read-only tools
  (`parallel_write` says when it does not).
- A `js_map`, `filter`, or other helper over a `null` element follows the library's nil slots: check each one.
- Identifiers that are Lua keywords or collide with the bundle (`end`, `wf`, `args`) are renamed with a `u_`
  prefix; the report does not mention it.
