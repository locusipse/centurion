# 0090 — The workflow translator: Claude Code workflow scripts into Centurion bundles

- Status: proposed
- Date: 2026-12-08
- Author: Claude Code agent, workspace delivery chain piece g
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending

## Context

Claude Code runs dynamic workflow scripts: JavaScript that calls `agent()`, `parallel()`,
`phase()` and `log()` and reads `args`. The workflow library
([ADR-0088](0088-the-workflow-library.md)) offers the same calls to a Centurion bundle, so a
script that already works can run as a durable, recorded workflow. Piece g of the delivery
chain (PRD R72) is the translator from one to the other. The catalogue of past scripts is
the test: each script must translate to a bundle that installs and validates, or yield a named
list of constructs it cannot translate.

Three facts shape the design:

1. A script is not Lua. Its semantics are JavaScript's: `await` on `agent()`, arrow functions
   that return the call, `.then` on a promise, `async` helpers. Without a parser the
   translator cannot tell an arrow that returns an agent call from one that calls a helper.
2. The library's `parallel` takes thunks that return a prompt and options, and each thunk
   runs in a child run (ADR-0088). A JavaScript item that is a promise has no such form when
   the promise comes from a user function that itself calls `agent()`.
3. A bundle has no `setmetatable`, and its JSON encoder writes an empty Lua table as `{}`. The
   grant must list all seven limits.

## Decision

### 1. The translator is one standard-library Python program

`plugins/centurion/skills/author-workflow/translate/js2lua.py` tokenizes the script, parses a
subset of JavaScript with a recursive-descent parser, and emits `bundle.json` and `main.lua`.
It imports only the Python standard library, which the repository's scripts already use
(`scripts/publish-attempt-output.py`). No JavaScript parser is added. A parser such as acorn
or esprima would need Node.js or a third-party Python package. The convention forbids both
for this repository (ADR-0058, and the dependency rule in `CLAUDE.md`), and the subset that
workflow scripts use is small enough to parse directly.

### 2. Unsupported constructs are named, never dropped

The parser and the emitter record every construct outside the subset as `(construct, line)`.
When the list is not empty, no bundle is written, the report names each construct, and the exit
status is 2. A file that is not readable JavaScript exits 1. Only a script with no recorded
construct yields a bundle. A construct the translator emits with a different meaning is a bug,
not a case of the rule: the rule is that such a construct is listed.

The subset covers: `export const meta`; `const`, `let`, `var`; function declarations and arrow
and function expressions; `return`, `if`, `for…of`, C-style `for`, `while`, `break`,
`continue`, `throw`; template literals, object and array literals (object spread included);
the operators of [§4](#4-the-expressions); `args`, `agent`, `parallel`, `phase`, `log`; and
the array and string methods listed in the translator. `try`/`catch`, `pipeline`,
`Promise.all`, `JSON.stringify` with an indent argument, `Date`, regular expressions, classes,
`switch`, labels and generators are reported.

### 3. The grant follows the script's literal options

The grant's limits are the union of the literal `model`, `effort`, `tools`, `max_budget_usd`
and `deadline_ms` of every call, with the library's defaults (`haiku`, `low`, 1 USD, 600,000
ms) for every call that names none. A value that is not a literal is reported
(`dynamic_option:<key>`), because the grant must be closed and known at install. The grant
always lists all seven limits, since the host requires them: `tools` gets the read-only set
(`Read`, `Grep`, `Glob`) when a call names none. The repository path is an argument the
operator supplies; the translator writes no placeholder that would fail install.

### 4. The expressions

- `await e` is `e`: `agent()` is synchronous in a bundle, so `await` changes nothing.
- `a && b`, `a || b` and `a ?? b` evaluate `b` in a closure, so a call on the right runs only
  when the value needs it, as in JavaScript.
- `===` and `!==` are Lua `==` and `~=`. Loose `==` and `!=` are reported.
- A template literal is `..` over `js_str`, which prints `null` for nil (JavaScript's
  `undefined` and `null` are one value here).
- `JSON.stringify(x)` is `json.encode(x)`; `JSON.parse` is `json.decode`.
- An empty array literal is `json.array({})`, so a schema's `required: []` encodes as `[]`.

### 5. parallel items are thunks, and `.then` is a post-processing function

A `parallel` item must be an arrow with no parameters whose body is `agent(...)`, or
`agent(...).then(f)`. The translator emits `function() return prompt, options, post end`; the
prelude's `js_parallel` runs the library's `parallel` on the prompt-and-options part, then
applies `post` to every slot, including a nil one, as JavaScript applies `.then` to a null
result. `parallel(xs.map(x => () => agent(...)))` is the common form and translates to
`js_map` over the callback. Any other item, such as a call to a user function that calls
`agent()`, is reported as `parallel_item_not_thunk`: the library cannot run such a function
inside a thunk, which is `agent_in_thunk`.

### 6. Lengths, nil slots and the prelude

The library returns results with `n` and nil holes. The prelude keeps each sized table's
length in a registry (`js_lengths`), so `length` and `for…of` over a result with holes are
right, and no `n` key leaks into a JSON encoding. The registry is an ordinary table because
bundles have no `setmetatable`. The prelude carries only the helpers a script uses.

### 7. Sequential and parallel behaviour are the library's

The translated script runs its calls in the order of the source, as the library does. A
`Promise.all` over agent calls is reported, not run sequentially, so a script never gets a
concurrency it did not ask for. The engine's tree-wide bounds (ADR-0088 section 7) apply to a
translated script exactly as to a hand-written one; the translator counts the calls and the
report names them.

### 8. Verification

The unit tests (`translate/test_js2lua.py`) check the translated text of three fixtures and
the named list of a fourth. When the `centurion` binary is built, the same test installs three
translated bundles with `bundle install`, runs each to `completed` with the fake `claude`
(ADR-0085), and so covers the `review`, `sequence` and `then-parallel` shapes. The past
catalogue (28 workflow scripts, 40 files including versions) was translated for the record:
7 translate to a bundle, and the rest yield named lists (chiefly `try_catch`,
`parallel_item_not_thunk`, `JSON.stringify` with an indent, `new`, and array destructuring).

## Consequences

- Authors can port a proven script without rewriting it: the bundle is the same script with
  the library's calls, and the translator's list tells them what to change by hand.
- The translator is a tool for authors, not part of the host. It changes no engine, host or
  library contract, so this ADR records no new grant, activity or signal.
- The unsupported list is the roadmap of the translator: `try`/`catch` needs an engine
  decision about failures as values, and `pipeline` can be added over `parallel` later, as
  ADR-0088 section 5 says.
- A translated bundle is only as safe as its grant: the translator widens the grant to the
  literal values of the script, and an operator reviews the grant before install, as for any
  hand-written bundle.

## Alternatives considered

- **A JavaScript parser library.** Rejected: it adds a dependency outside the convention (see
  §1), and its AST would still need the same subset checks.
- **Running the JavaScript in the engine.** Rejected: the engine never learns JavaScript, and
  the grants and recording would have to move into a new runtime (ADR-0058).
- **Translating unsupported constructs approximately.** Rejected: a silent change of meaning
  (for example, a `try` that no longer catches) is worse than a named refusal.
