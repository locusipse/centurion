# Translate a Claude Code workflow script

A Claude Code dynamic workflow script (JavaScript: `export const meta`, `agent()`, `parallel()`, `phase()`,
`log()`, `args`) becomes a Centurion bundle with
[`translate/js2lua.py`](../translate/js2lua.py) ([ADR-0090](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0090-the-workflow-translator.md)).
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
| templates, `String(x)`, string `+`, `Boolean(x)`, `JSON.parse(s)` | `..` with `js_str` (an array joins its items' text with `,`, a hole or `null` is empty, an object is `[object Object]`, as JavaScript does), `json.decode` |
| `JSON.stringify(x)`, `JSON.stringify(x, null, indent)` (a number or a string; `undefined` for the replacer works too) | `js_stringify`: one walker that reads each array's length, compact when the indent is absent, `0` or `''`, JavaScript's layout otherwise, with the encoder's keys and scalars (see [JSON text](#json-text-sets-and-sorting)) |
| `[a, ...b, c]` | `js_spread` over runs of items and the arrays to spread |
| `xs.flatMap(f)` | `js_flatMap`: an array a callback returns is flattened one level, any other value is kept |
| `new Set(xs)`, `[...s]`, `for (const x of s)`, `s.size`, `s.has(x)`, `s.add(x)` | `js_set_new` (an array without repeats, in insertion order), `js_spread`, `js_len`, `js_includes`, `js_set_add` |
| `xs.sort()` with no comparator | `js_sort`: in place, by string, stable; a missing item ends the run |
| `Object.keys(o)`, `Object.entries(o)` | `js_keys`, `js_entries` (pairs are two-item arrays: `e[0]`, `e[1]`) |
| `let x = null; try { x = await agent(...) } catch { x = EXPR }` | `x = wf.agent(...)`, then `if x == nil then x = EXPR end` (see [The try fallback](#the-try-fallback)) |
| `typeof x`, `Array.isArray(x)` | `js_typeof`, `type(x) == "table"` |
| `.length`, `.map`, `.filter` (also `.filter(Boolean)`), `.find`, `.some`, `.every`, `.forEach`, `.join`, `.concat`, `.includes`, `.push`, `.slice`, `.trim`, `.split`, `.startsWith`, `.endsWith`, `.toLowerCase`, `.toUpperCase` | prelude helpers, emitted only when used |

Literal options set the grant: each call's `model`, `effort`, `tools` and `max_budget_usd`/`deadline_ms` are
the grant's limits, together with the library defaults for the budget and the deadline of a call that omits them.
The grant always lists `tools`; a call that names none gets the read-only set `Read`, `Grep`, `Glob`.

### JSON text, sets and sorting

`JSON.stringify` and the helpers behind it write what the engine's encoder writes ([ADR-0007](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0007-lua-v5-standard-library-and-json.md)),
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
the run here ([ADR-0088](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0088-the-workflow-library.md)).
Every other `try`, such as one with a `finally`, a second statement, a `catch` that reads the error or assigns
another name, or a `const` inside the `try`, is `try_catch`.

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
not check itself before its first read (an `if (!x)`, `x ? …`, `x || …`, `x ?? …`, `x === null` or
`x !== null` over its name; a check after a read comes too late) gets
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
| `try_fallback` | The `catch` of the [try fallback](#the-try-fallback) takes fewer failures than in Claude Code |
| `json_format` | `JSON.stringify` writes the encoder's text, not JavaScript's (key order, number format): a script that parses the text back or compares it is affected |
| `key_order` | `Object.keys` and `Object.entries` return the keys sorted, not in insertion order |
| `string_order` | `.sort()` compares bytes, not UTF-16 code units: the same for ASCII, different past the first Unicode plane |

The two prompt heuristics and the untrusted-input check read literal text and syntactic flow only. They have false
positives and false negatives: a clean list does not prove the same behaviour. **Never give `Edit` or `Write` to a
call that reads another agent's output**: a prompt that carries it can be injected by whatever it came from.

## What the translator reports

Each entry is `construct (line N)`. These are the constructs the translator does not handle, and the way
to write the same thing:

| Construct | Why it is reported | Write instead |
|---|---|---|
| `try_catch` | A failed call ends the run (ADR-0088); it does not throw into the script, so only the [try fallback](#the-try-fallback) translates | check the value: `agent` returns `nil` when the outcome is not `completed` |
| `pipeline` | No counterpart yet (ADR-0088 section 5) | chain `parallel` calls |
| `global_call:Promise.all`, `global_call:Promise.resolve` | Concurrency comes only from `parallel` | `parallel(thunks)` |
| `parallel_item_not_thunk`, `parallel_item_not_agent_call` | A thunk must return its call, and a user function that calls `agent()` cannot run inside one | write the call inline in the arrow |
| `unsupported_option:agentType`, `unsupported_option:isolation` | The library cannot honour them | remove the option; the call runs the default agent |
| `implicit_model`, `implicit_effort` | The call leaves the value to the session | name it, or pass `--default-model` / `--default-effort` |
| `unsupported_tool:NAME`, `invalid_option_value:KEY`, `invalid_bundle_name` | The host would refuse the grant or the bundle name | use `Read`, `Grep`, `Glob`, `Edit`, `Write`; a valid model, effort and name |
| `dynamic_option:model` (and `effort`, `tools`, `max_budget_usd`, `deadline_ms`) | The grant must be closed and known at install | write the literal value |
| `null_property:KEY` | A `null` in an object is dropped from a Lua table, and the JSON would lose it | leave the key out, or give it a string or number |
| `json_replacer`, `global_call:JSON.stringify` (no argument, or more than three) | Only `JSON.stringify(x)` and `JSON.stringify(x, null, indent)` translate | write the pieces out |
| `new_expression` | Only `new Error(msg)` and `new Set(...)` are translated | build the value with the subset |
| `set_used_as_value`, `set_method:NAME`, `set_of_non_primitive` | A Set is read only through the [shapes above](#json-text-sets-and-sorting) and holds only strings, numbers and booleans | read it through one of them, or keep an array |
| `array_destructuring`, `array_hole`, `spread_argument` | Not translated | index the array or use `push` |
| `method:sort` (with a comparator), `method:flat`, `global_call:Object.values` | Not translated | `xs.flatMap(x => x)` flattens one level |
| `regex_literal`, `method:replace`, `method:test`, `method:replaceAll` | No regular expressions in the bundle | `split`/`includes`/`startsWith` |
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
