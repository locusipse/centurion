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

Four facts shape the design:

1. A script is not Lua. Its semantics are JavaScript's: `await` on `agent()`, arrow functions
   that return the call, `.then` on a promise, `async` helpers. Without a parser the
   translator cannot tell an arrow that returns an agent call from one that calls a helper.
2. The library's `parallel` takes thunks that return a prompt and options, and each thunk
   runs in a child run (ADR-0088). A JavaScript item that is a promise has no such form when
   the promise comes from a user function that itself calls `agent()`.
3. A bundle has no `setmetatable`, and its JSON encoder writes an empty Lua table as `{}`. The
   grant must list all seven limits.
4. A faithful translation can still mean something different. A call that names no model runs
   on the session's model in Claude Code and on an explicit one here; a failed call throws
   there and returns `nil` here; the agent there may run a shell and here it may not
   ([ADR-0085](0085-the-agent-activity.md)). A script is also input from outside the
   repository: text it supplies must never become code in the bundle. The translator
   therefore does two jobs beyond translating: it refuses what it cannot translate, and it
   reports every change of meaning in a list the operator reads before install.

## Decision

### 1. The translator is one standard-library Python program

`plugins/centurion/skills/author-workflow/translate/js2lua.py` tokenizes the script, parses a
subset of JavaScript with a recursive-descent parser, and emits `bundle.json` and `main.lua`.
It imports only the Python standard library, which the repository's scripts already use
(`scripts/publish-attempt-output.py`). No JavaScript parser is added. A parser such as acorn
or esprima would need Node.js or a third-party Python package. The convention forbids both
for this repository (ADR-0058, and the dependency rule in `CLAUDE.md`), and the subset that
workflow scripts use is small enough to parse directly. There is one translator and it
serves Centurion only: no other target and no second implementation.

### 2. Unsupported constructs are named, never dropped

The parser and the emitter record every construct outside the subset as `(construct, line)`.
When the list is not empty, no bundle is written, the report names each construct, and the exit
status is 2. A file that is not readable JavaScript, and an invalid command-line value
(section 4), exit 1. Only a script with no recorded construct yields a bundle. A construct the
translator emits with a different meaning is a bug, not a case of the rule: the rule is that
such a construct is listed, either here as unsupported or in the meaning-change list of
[section 8](#8-the-meaning-change-report).

The subset covers: `export const meta`; `const`, `let`, `var`; function declarations and arrow
and function expressions; `return`, `if`, `for…of`, C-style `for`, `while`, `break`,
`continue`, `throw`; template literals, object and array literals (object spread included);
the operators of [section 5](#5-the-expressions); `args`, `agent`, `parallel`, `phase`, `log`;
the array and string methods listed in the translator; array spread, `flatMap`,
`new Set` over primitive values, `.sort()`, `JSON.stringify` with an indent, `Object.keys`
and `Object.entries`, and the `try` fallback of section 5.
`try`/`catch` in any other shape, `pipeline`, `Promise.all`, `Date`, regular expressions,
classes, `switch`, labels and generators are reported.

### 3. Text from the script never becomes code

The script is untrusted input to the translator, and `main.lua` is code that the host runs
with the bundle's grant. Four rules keep the first from becoming the second. Each has a test
that feeds the translator a hostile script.

1. **Construct names.** Every name in the report is built from fixed words and an optional
   suffix after a colon that comes from the script (an option key, a tool, a method, an
   identifier). A name is limited to the characters `[A-Za-z0-9_:.-]`: every other character,
   including every control character, quote, space and non-ASCII character, is replaced by
   `_`, and a name is cut at 80 characters. A name is therefore safe in the text report, in
   `--json`, and in the `main.lua` header.
2. **Header lines.** `main.lua` begins with comment lines. A line that carries script text
   (`meta.description`, `meta.name`) is one line: every character outside printable ASCII is
   replaced by a space, the text is cut at 120 characters, and it is written after `-- `.
   A newline or a line separator in a description cannot start a statement. The header
   never carries a path.
3. **Literals and identifiers.** A string from the script is emitted as a Lua string
   literal with `\`, `"` and every byte outside printable ASCII escaped. An identifier is
   limited to `[A-Za-z_][A-Za-z0-9_]*` after the existing mapping of `$` and of Lua
   keywords; a name that cannot be mapped is reported.
4. **Paths stay in the report.** The script's path, the output directory and the repository
   path appear in the report and in `bundle.json` (the grant's `repository`), never in
   `main.lua`.

A bundle name, from `--name` or `meta.name`, is 1 to 64 characters of `a-z`, `0-9` and `-`,
starting with a letter. A name outside that set is the unsupported construct
`invalid_bundle_name`; the translator never repairs it.

### 4. The grant follows the script's literal options

The grant's limits are the union of the literal `model`, `effort`, `tools`, `max_budget_usd`
and `deadline_ms` of every call, with the library's defaults for the budget and the deadline
(1 USD, 600,000 ms) for every call that names none. A value that is not a literal is reported
(`dynamic_option:<key>`), because the grant must be closed and known at install. The grant
always lists all seven limits, since the host requires them. The repository path is an
argument the operator supplies; the translator writes no placeholder that would fail install.

Three rules refine the options.

- **Tools.** A literal tool must be in the set ADR-0085 allows
  (`Read`, `Grep`, `Glob`, `Edit`, `Write`). Any other, `Bash` first among them, is the
  unsupported construct `unsupported_tool:<name>`: the host would refuse the grant, so the
  translator refuses first. A call that names no tools gets the read-only set. In Claude
  Code the same call may use every tool, so the call is recorded as `implicit_tools` in the
  meaning-change list.
- **Model and effort.** A call that names no `model` is the unsupported construct
  `implicit_model`, and one that names no `effort` is `implicit_effort`: Claude Code picks the
  session's value, a bundle needs an explicit one, and a silent `haiku` and `low` would change
  both cost and quality. The operator may choose the value: `--default-model M` and
  `--default-effort E` give every such call that value, and each use is recorded in the
  meaning-change list as `default_model:M` or `default_effort:E`. `M` must pass ADR-0085's
  model rule (1 to 64 characters of `[A-Za-z0-9._-]`) and `E` must be one of `low`, `medium`,
  `high`, `xhigh`, `max`; a value outside the rule is a command-line error and exits 1. A
  literal `model` or `effort` that breaks the same rules is the unsupported construct
  `invalid_option_value:<key>`.
- **Sandbox.** The grant's `repository` must pass ADR-0085's rule (absolute, a real,
  non-bare git work tree). It is required whenever the script calls `agent` or `parallel`.

### 5. The expressions

- `await e` is `e`: `agent()` is synchronous in a bundle, so `await` changes nothing.
- `a && b`, `a || b` and `a ?? b` evaluate `b` in a closure, so a call on the right runs only
  when the value needs it, as in JavaScript.
- `===` and `!==` are Lua `==` and `~=`. Loose `==` and `!=` are reported.
- A template literal, `String(x)` and a string `+` are `..` over `js_str`, which prints `null` for
  nil (JavaScript's `undefined` and `null` are one value here) and follows JavaScript for a
  table. An array is its items' string forms joined with `,`, so `${['a','b']}` is `a,b`; a hole
  or a `null` item is the empty string; a nested array flattens through its own string form; an
  empty array is `''`; any other table is `[object Object]`. It is never JSON, and it never
  ends the run for a hole. Before this rule a table was written as JSON, which changed the text
  without a report, and a table with a hole ended the run with a bare `lua_runtime_error`.
  An object inside an array is `[object Object]` too. The text of an object carries none of its
  fields, as in JavaScript: a script that wants them writes `JSON.stringify` (`json_format`).
- `JSON.stringify(x)` and `JSON.stringify(x, null, indent)` are one prelude walker
  (`js_stringify`) that reads each array's length, so a missing item is written as `null` and
  never shortens the array; the plain form and an indent of `0` or `''` are compact, and the
  scalars and keys are the encoder's. `JSON.parse` is `json.decode`. Every use is recorded as
  `json_format` (section 8).
- An empty array literal is `json.array({})`, so a schema's `required: []` encodes as `[]`.
- Array spread (`[a, ...b]`) and `flatMap` (one level of arrays, as JavaScript flattens) translate
  to prelude helpers. A spread over a value that is not an array ends the run through
  `wf.fail("spread_of_non_array")`. JavaScript spreads a string into its characters and throws
  for a number or a missing value, so a source that may be a string fails here where JavaScript
  succeeds: the failure is loud, never a wrong result. An array literal whose items may be
  missing is sized, so a leading `null` or `undefined` stays an array. A helper that returns an empty array
  returns one that encodes as `[]`, so an empty array and an empty object stay different. Spread in
  a call's arguments stays `spread_argument`.
- **Sets.** A `Set` is an array without repeats, in insertion order, over strings, numbers and
  booleans. It is read only through a spread, `for…of`, `.size`, `.has(x)` and `.add(x)`. Any
  other use of its name, or a `new Set(...)` outside those shapes, is `set_used_as_value` (the
  value would not be a `Set`: it would encode as an array, not as `{}`), and any other method is
  `set_method:<name>`. A source known to hold objects, arrays or functions (an array literal of
  them, or a `map` whose callback returns one) is reported (`set_of_non_primitive`); a source whose
  values are not known is checked when the Set is built, and such a value ends the run through
  `wf.fail("set_of_non_primitive")`.
- `.sort()` without a comparator sorts in place, stably, by `ToString` as JavaScript does (numbers
  as strings), comparing bytes where JavaScript compares UTF-16 code units. It is recorded as
  `string_order` unless the receiver is an array literal of ASCII strings and numbers. A value that
  is not a string, a number or a boolean, and a missing item (JavaScript sorts `undefined` to the
  end), ends the run through `wf.fail("sort_of_non_primitive")`.
  A comparator is `method:sort`.
- `JSON.stringify(x, null, indent)` (a number of spaces or a string, as JavaScript reads it)
  writes JavaScript's layout with the encoder's keys and scalars; `[]` and `{}` stay empty. A
  replacer is `json_replacer`.
- `Object.keys` and `Object.entries` return the keys sorted, not in insertion order, and are
  recorded as `key_order`. An entry is a two-item array.
- **The `try` fallback.** `try { x = await agent(...) } catch { x = EXPR }` (the same name on
  both sides, a `let` or earlier declaration, a catch block that does not read the
  caught error, and an `EXPR` that calls neither `agent` nor `parallel`) is `x = wf.agent(...)`
  followed by `if x == nil then x = EXPR end`. It is
  recorded as `try_fallback`: in Claude Code the `catch` also takes a refused input or an
  unknown outcome, which here end the run (ADR-0088 section 2, "Failures"). Every near
  miss, such as a `finally`, a `try` with two statements, a `catch` that reads the error
  or assigns another name, stays `try_catch`. A `try` inside code the translator does not
  emit, such as an arrow that is not a thunk, is named too.
- **A read result is checked.** `agent()` throws in Claude Code when a call fails and returns
  `nil, reply` here. When a result is read (indexed, measured, passed to a function, used in a
  template) and the script has no check of its own before its first read, the translator emits
  `if r == nil then wf.fail("agent_failed", ...) end` after the call, so the run ends with
  a recorded code where JavaScript would have thrown. The message names the outcome and the
  reason of the reply. A result that reaches code the translator cannot follow without a
  check, such as a value stored in a table and read in a later function, is recorded as
  `unchecked_agent_result`. A check counts if a check form over the name comes before the first
  read. Known limit: the translator does not test that the check guards the read, so one under an
  unrelated condition (`if (flag) { if (!note) throw } log(note.text)`) or one that does not guard
  (`const bad = !note; log(note.text)`) still suppresses the emitted check.

### 6. parallel items are thunks, and helper fan-out uses child runs

A `parallel` item must be an arrow with no parameters whose body is `agent(...)`, or
`agent(...).then(f)`. The translator emits `function() return prompt, options, post end`; the
prelude's `js_parallel` runs the library's `parallel` on the prompt-and-options part, then
applies `post` to every slot, including a nil one, as JavaScript applies `.then` to a null
result. `parallel(xs.map(x => () => agent(...)))` is the common form and translates to
`js_map` over the callback.

An item that calls a top-level helper, such as `xs.map(x => () => review(x))` where
`review` is a function declaration or a `const` arrow that calls `agent()`, is **helper
fan-out**. The library cannot run such a function inside a thunk (`agent_in_thunk`), so the
translator does what the library does for thunks, one level up:

1. It writes a **child bundle** per helper, named `<bundle name>-fn-<helper in kebab case>`
   (for example `audit-fn-review-file`), under `children/` in the output directory. The name
   follows the bundle-name rule of section 3 and is checked for collisions with the parent,
   with `centurion-agent-call` and with the other children; a collision is reported
   (`child_name_collision`). The child's `main.lua` runs the helper on its input and
   returns its value through `wf.finish`. Its grant is the parent's.
2. The parent's prelude starts one child run per item through the engine's child calls
   ([ADR-0015](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0015-child-workflows-and-fan-out.md)),
   with `collect_all`, concurrency 1 to 256 (default 4) and grants narrowed to `agent.run`,
   exactly as the library's `parallel` does. The group key is `fanout-N`, counted over the
   parent run, so it never collides with the library's `phase-N.*` keys, and a second run
   of the same script uses the same keys.
3. A child that settles other than `completed` ends the parent as `parallel_child_failed`
   through `wf.fail`.
4. **The child's logs reach the parent.** Each child's `wf.log` lines are appended to the
   parent's log, prefixed `fanout-N.item-K: `, in item order. A `phase()` inside a helper is
   local to the child run and is recorded as `helper_phase_in_child`.
5. The helper may use only its parameters and top-level `const` values that are literals. A
   free variable that is mutable (a `let` or `var`, or a `const` that is assigned
   through) cannot be shared with a child run and is reported
   (`parallel_helper_free_variable:<name>`).

Any other item is reported as `parallel_item_not_thunk`.

The translator does not change the library. The fan-out code is in the prelude of each
translated bundle, which duplicates library behaviour until the library takes it in (open
point 3). The orchestrator-dispatch class of [section 10](#10-out-of-scope-the-orchestrator-dispatch-class)
is not helper fan-out and is not translated.

### 7. Lengths, nil slots and the prelude

The library returns results with `n` and nil holes. The prelude keeps each sized table's
length in a registry (`js_lengths`), so `length` and `for…of` over a result with holes are
right, and no `n` key leaks into a JSON encoding. The registry is an ordinary table because
bundles have no `setmetatable`. The prelude carries only the helpers a script uses.

### 8. The meaning-change report

A translation that succeeds can still behave differently from the script. The report lists
every such difference as a **meaning change**: a name from the table below (built by the
rule of section 3, with its line). The list appears in the text report, in `--json` as
`meaning_changes`, and in the `main.lua` header as names only. It does not block: the bundle
is written and exit status is 0, so the operator can read the list with the grant before
install. `--strict` makes a non-empty list behave as an unsupported one (exit 2, no bundle).

| Name | The difference |
|---|---|
| `implicit_tools` | The call names no tools: Claude Code gives its agent every tool, the bundle `Read`, `Grep`, `Glob` |
| `default_model:<m>`, `default_effort:<e>` | The operator's `--default-model` or `--default-effort` stood in for a value the script left to the session |
| `prompt_needs_shell` | The prompt text asks for something a read-only file agent cannot do, such as running a command or a test. A heuristic on literal text: it has false positives and false negatives |
| `path_outside_repository` | The prompt text names an absolute path or a parent directory outside the grant's repository. A heuristic of the same kind |
| `untrusted_input_with_write` | A call that can `Edit` or `Write` has a prompt built from another agent's output, which is untrusted input (ADR-0088). The check follows names, templates, concatenation and `JSON.stringify` |
| `parallel_write` | A call inside `parallel` can `Edit` or `Write`: every child shares the root run's single worktree and the library cannot make the writes disjoint |
| `unchecked_agent_result` | See section 5: a result is read where the translator emits no nil check |
| `try_fallback` | See section 5: the `catch` takes fewer failures than in Claude Code |
| `json_format` | `JSON.stringify` output, with or without an indent, is the encoder's (escapes, number format, key order), not byte-equal to JavaScript's, and a script that parses the text back or compares it is affected |
| `key_order` | Object keys come back sorted, not in insertion order (`Object.keys`, `Object.entries`) |
| `string_order` | `.sort()` on strings is by byte, which differs from the UTF-16 code-unit order only when the text has characters past the first Unicode plane |
| `helper_phase_in_child` | See section 6: a `phase()` in a helper is lost to the parent's phase |

The two heuristics (`prompt_needs_shell`, `path_outside_repository`) and the taint check
(`untrusted_input_with_write`) are documented as heuristics: they read literal prompt text
and syntactic flow only. A clean list is not a proof of the same behaviour.

### 9. Sequential and parallel behaviour are the library's

The translated script runs its calls in the order of the source, as the library does. A
`Promise.all` over agent calls is reported, not run sequentially, so a script never gets a
concurrency it did not ask for. The engine's tree-wide bounds (ADR-0088 section 5) apply to a
translated script exactly as to a hand-written one, helper fan-out included. The translator
counts the calls and the report names them as lower bounds: a loop or a data-dependent fan-out
can pass the 16 attempts and the 30 minutes and end the run as `resource_exhausted`, though
the bundle installs. Raising those bounds is a host decision outside this piece.

### 10. Out of scope: the orchestrator-dispatch class

Some scripts do not run a fixed fan-out; they dispatch work as an orchestrator: an `async`
block as the body of a dispatch, an `agentType`, or a model chosen per dispatch. Their
meaning is a conductor's, not a pipeline's, and they follow R72's later orchestrator item.
The translator names their constructs (`unsupported_option:agentType`,
`dynamic_option:model`) like any other unsupported construct and writes no bundle.

**The translator does not classify them.** There is no `orchestrator_dispatch` class in its
report, and nothing counts the class on its own. A count of this class exists only as a
by-hand reading of the past catalogue (16 of the 40 files), not produced by a tool in this
repository and not reproduced by the rerun of section 12. A class in the report is not built; it is an open point (point 7).

### 11. Catalogue mode and the structural comparison are not built

Two things were designed for this piece and are **not built**:

- **Catalogue mode.** `js2lua.py --catalogue DIR`, to translate every script under a directory,
  install each translated bundle and run a chosen few against the fake `claude` in a
  temporary database, so that the catalogue check is repeatable, is not in `js2lua.py`
  (`--help` has no such option). The catalogue counts in section 12 were produced by a
  scratch script outside the repository, with the fake `claude` (ADR-0085's test double), a
  temporary database and a temporary `CENTURION_WORKTREES`. That script is not part of the
  piece and the counts are not repeatable from the repository.
- **The structural comparison.** The verdicts `match`, `differs`, `data_dependent` and
  `no_record`, from walking a translated run against Claude Code's record of the original,
  do not exist. Nothing in the translator compares a translation with its original.

R72 asks for a check that runs the translation and the original and compares them. **That
check is not answered by this piece, in whole or in part.** The unit and run tests of
section 12 show that a bundle installs and finishes with the fake `claude`; they do not show
that it does what the original does. Running the original needs live Claude Code and a
budget (open point 4); the structural comparison would be the part that needs only the
original's record (open point 7).

### 12. Verification

The unit tests (`translate/test_js2lua.py`) check the translated text of every fixture and
the named list of the unsupported ones. Each rule above has a test, hostile-script cases
included. When the `centurion` binary is built, the same test installs the translated
bundles with `bundle install`, runs each to `completed` with the fake `claude` (ADR-0085),
and so covers the three common shapes of R72: fan-out and verify (`review`), sequential
steps (`sequence`) and plan, build and fix rounds with an early break. The run test is
required under `make test-all`: `CENTURION_BIN` names the built binary of the preset and
`CENTURION_REQUIRE_RUN=1` makes a missing binary or a missing fake `claude` a failure, not
a skip. **It runs only in `make test-all`**, never in `make test`, so `make test PRESET=asan`
(the gate's second command) does not run it. Running it against the asan binary needs
`make test-all PRESET=asan`; that is a separate command, not part of the gate as written.

The past catalogue (28 workflow scripts, 40 files including versions) was translated for the
record, by a scratch script outside the repository (section 11). At the head of this piece,
with `--default-model haiku --default-effort low`: **8 of the 40 files translate to a bundle,
and all 8 install** with `bundle install`; 32 yield a named list of unsupported constructs;
none crashes and none is unreadable. **The 8 translate only with `--default-model` and
`--default-effort`:** without them, a run of the same script stops at `implicit_model` or
`implicit_effort` and none of the 40 translates. The most common entries of the 32 lists are
`try_catch` (22 entries in 18 files), `parallel_item_not_thunk` (19 entries in 18 files),
`method:<name>` (14) and `dynamic_option` (11).

**The rerun criterion "fewer `try_catch` entries" was not met.** There were 22 entries before and 22
after the try fallback was built. The reason is that every remaining `try` of the catalogue is
in a script of the orchestrator class (21 entries, which dispatch by `agentType`) or declares
a `const` in the `try` block (1 entry, in a script that is not of that class), and neither
shape is the fallback of section 5. The fallback is built and covered by the unit tests and a
fixture, but the past catalogue holds no script it translates.

## Open points for the owner

This ADR stays proposed. Seven points are not decided here.

1. **Should the meaning-change list block by default?** It does not: `--strict` makes it
   block. A script with `implicit_tools` or `parallel_write` still translates.
2. **The `implicit_tools` default.** A call with no tools gets `Read`, `Grep`, `Glob`.
   Refusing instead would make every unmarked call explicit but would block most of the past
   catalogue.
3. **Move helper fan-out into the library.** The prelude duplicates `parallel` for helpers
   and a later library fix does not reach a bundle already generated. A library call for it
   is an ADR-0088 change for piece c, and is the owner's decision.
4. **R72's check by running the original.** It is not answered by this piece (section 11).
   The full check needs live Claude Code and a budget, and stays open beyond this piece.
5. **The orchestrator class.** It follows R72's later orchestrator item; what a translator
   for it should produce is not decided.
6. **The `try_catch` criterion of the catalogue rerun was not met** (section 12: 22 before
   and after). Whether to widen the fallback to a `try` that declares a `const` in its block,
   or to accept the count because the rest is the orchestrator class, is not decided.
7. **Catalogue mode, the structural comparison and the orchestrator class in the report are
   not built** (sections 10 and 11). Build them in a later change, or drop them from the
   design. They are `js2lua.py --catalogue DIR` (a repeatable catalogue run with the fake
   `claude`, a temporary database and a temporary worktrees directory), the verdicts `match`,
   `differs`, `data_dependent` and `no_record` from comparing a run with Claude Code's record
   of the original, and an `orchestrator_dispatch` class that counts the dispatching scripts on
   their own. Until then the catalogue counts are not repeatable from the repository.

## Consequences

- Authors can port a proven script without rewriting it: the bundle is the same script with
  the library's calls, and the translator's lists tell them what to change by hand and what to
  read before install.
- The translator is a tool for authors, not part of the host. It changes no engine, host or
  library contract, so this ADR records no new grant, activity or signal, and needs no
  engine ADR.
- The unsupported list is the roadmap of the translator: `pipeline` can be added over
  `parallel` later, as ADR-0088 section 2 says.
- A translated bundle is only as safe as its grant: the translator widens the grant to the
  literal values of the script, and an operator reviews the grant and the meaning-change list
  before install. Never give `Edit` or `Write` to a call that reads another agent's output.
- Most past scripts need a shell, git or more than one repository. A faithful translation
  cannot do that work under ADR-0085 until a check or shell capability exists. That is a
  product gap, not a translator gap, and `prompt_needs_shell` points at it.
- The translated share of the catalogue stays low, because the orchestrator class is out of
  scope and many scripts need a shell.

## Alternatives considered

- **A JavaScript parser library.** Rejected: it adds a dependency outside the convention (see
  section 1), and its AST would still need the same subset checks.
- **Running the JavaScript in the engine.** Rejected: the engine never learns JavaScript, and
  the grants and recording would have to move into a new runtime (ADR-0058).
- **Translating unsupported constructs approximately.** Rejected: a silent change of meaning
  (for example, a `try` that no longer catches) is worse than a named refusal.
- **Defaulting an unmarked model to `haiku` and `low` without saying so.** Rejected: it
  changes cost and quality without a record. The operator chooses, or the call is refused.
- **Escaping script text in the header instead of limiting it.** Rejected: a character set
  that is checked is simpler to test than an escape that must be complete.
