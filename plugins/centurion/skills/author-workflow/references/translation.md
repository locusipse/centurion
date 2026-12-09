# Translate a Claude Code workflow script

A Claude Code dynamic workflow script (JavaScript: `export const meta`, `agent()`, `parallel()`, `phase()`,
`log()`, `args`) becomes a Centurion bundle with
[`translate/js2lua.py`](../translate/js2lua.py) ([ADR-0090](https://github.com/locusipse/centurion/blob/main/docs/adr/0090-the-workflow-translator.md)).
The bundle uses the [workflow library](lua.md#the-workflow-library) (ADR-0088), so it keeps every rule of the
[validation reference](validation.md#check-a-bundle-that-uses-the-workflow-library).

## Run the translator

```sh
python3 plugins/centurion/skills/author-workflow/translate/js2lua.py SCRIPT.js \
  --out DIR --repository /abs/path/to/repository [--name NAME] [--version N] [--json]
```

- `--repository` is required when the script calls `agent` or `parallel`: the grant names it, and it must be a
  real, non-bare git work tree.
- `--name` defaults to `meta.name`.
- `--json` prints the report as JSON.

The exit status is 0 when a bundle was written to `DIR` (`bundle.json` and `main.lua`), 2 when the script has
constructs the translator does not handle (nothing is written; each one is listed with its line), and 1 when the
file is not readable JavaScript. The list is the whole answer: the translator never drops a construct silently.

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
the grant's limits, together with the library defaults for the ones a call omits. The grant always lists
`tools`; a script that names none gets the read-only set `Read`, `Grep`, `Glob`.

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
| `dynamic_option:model` (and `effort`, `tools`, `max_budget_usd`, `deadline_ms`) | The grant must be closed and known at install | write the literal value |
| `null_property:KEY` | A `null` in an object is dropped from a Lua table, and the JSON would lose it | leave the key out, or give it a string or number |
| `global_call:JSON.stringify` with an indent argument | No pretty-printing in the encoder | `JSON.stringify(x)` |
| `new_expression`, `new Set(...)` | Only `new Error(msg)` is translated | build the value with the subset |
| `array_spread`, `array_destructuring`, `array_hole` | Not translated | index the array or use `push` |
| `regex_literal`, `method:replace`, `method:test`, `method:replaceAll`, `method:flatMap` | No regular expressions in the bundle | `split`/`includes`/`startsWith` |
| `unknown_identifier:NAME`, `unknown_function:NAME`, `global_value:NAME` | Not a name the library provides | define it in the script or pass it as `args` |
| `loose_equality` (`==`, `!=`) | Lua and JavaScript compare loose values differently | use `===` and `!==` |
| `closure_in_classic_for` | A closure in a C-style `for` with `let` would share the variable | use `for…of` over an array |
| `parallel_arity`, `agent_arity`, `parallel_option` | Calls with the wrong shape | match the library's signature |

A script with any of these produces no bundle. Fix the script (or port the construct) and translate it again.

## Limits to report in the handoff

- The engine's bounds are tree-wide (16 calls, 4 live, 30 minutes): count the calls the translator reports
  (`agent_calls`, `parallel_calls` in the JSON report) against them.
- `parallel` items share the root run's worktree, so a translated `parallel` must use read-only tools.
- A `js_map`, `filter`, or other helper over a `null` element follows the library's nil slots: check each one.
- Identifiers that are Lua keywords or collide with the bundle (`end`, `wf`, `args`) are renamed with a `u_`
  prefix; the report does not mention it.
