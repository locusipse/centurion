# C++ Style Guide

> Archived: this document describes the retired product (tag `legacy/daemon-final`); it is kept for history and is not current. See [the legacy README](README.md).

The conventions for all C++ in this repository. `.clang-format` owns mechanical
layout, and `.clang-tidy` enforces identifier naming. Language use, source
ownership, module boundaries, declaration ordering, and API documentation are
conventions that must be followed by hand.

## Formatting

Layout is owned by `.clang-format` — run it, don't hand-format:

```sh
/opt/homebrew/opt/llvm/bin/clang-format -i <file>   # host (macOS, Homebrew)
/usr/lib/llvm-22/bin/clang-format -i <file>         # linux-container* presets
```

**Use the pinned toolchain's `clang-format`, not whichever one `PATH` finds
first.** `.clang-format` is a versioned dialect — options are added, renamed,
and given new defaults between LLVM releases — so two different formatters
disagreeing about the same file under the same config is the expected outcome,
not a bug. Formatting evidence is only comparable between two people when both
ran the same binary; this has already cost a review, in which one measurement
reported 23 violations in a file another measured as clean.

The formatter to use is the one shipping with the LLVM already pinned for the
compiler on whichever platform you are building on — see the Clang/LLVM row of
the pinned-versions table in [toolchain-parity.md](toolchain-parity.md), which
is the source of truth for both the pinned major and each platform's prefix;
this one does not restate them. Under the `linux-container*` presets the
Homebrew prefix does not exist at all. Confirm the binary before reporting any
formatting result:

```sh
/opt/homebrew/opt/llvm/bin/clang-format --version   # host (macOS, Homebrew)
/usr/lib/llvm-22/bin/clang-format --version         # linux-container* presets
```

A standalone `clang-format` formula, an LLVM installed by another package
manager, or an editor-bundled copy can each shadow it under the same name. If
plain `clang-format` does not report the pinned major, it is not the formatter
this repository's config was written against — call the absolute path.

There is no automated format gate: nothing in CI or `ctest` checks layout, so
formatting is verified by running the pinned binary by hand.

`.clang-format` is the source of truth for whitespace, wrapping, include
ordering, and brace/body layout. One consequence worth calling out: function
bodies are **never collapsed onto one line**
(`AllowShortFunctionsOnASingleLine: None`) — even a trivial accessor or an
empty constructor body spans multiple lines.

## Language and idioms

**C++23 and beyond, always.** This is a modern C++ codebase — target C++23
features freely and prefer modern idioms (ranges, `std::expected`, concepts,
`constexpr`, RAII, value semantics, `auto`-returning trailing syntax) over legacy
patterns. Don't reach for a C++17-or-earlier-era workaround when a current
language feature does the job.

## Coroutines

Use standard C++ coroutine primitives (`std::coroutine_handle`,
`std::coroutine_traits`, and custom promise/awaiter types) for asynchronous
engine work. Coroutines are the live-execution mechanism for RPC, timers, model
streams, tools, subprocesses, and activity workers; they are not the durable
workflow state. SQLite history and Lua replay own restart recovery, so never
attempt to serialize or restore a coroutine frame.

Project coroutine abstractions belong in C++ modules and return typed values,
for example `task<T>` or `async_stream<T>`. Do not expose raw coroutine handles
as ordinary application APIs. Every suspended coroutine must be owned by a
structured scope, supervisor, or scheduler. Detached fire-and-forget coroutines
are prohibited unless a documented daemon-lifetime supervisor owns, observes,
and cancels them.

Cancellation uses `std::stop_token` and must propagate through child operations.
Awaiters must resume on their documented executor and must not unexpectedly run
user code inline. Never suspend while holding a mutex, SQLite transaction,
borrowed stack reference, or other resource whose lifetime/invariant cannot span
the suspension. In particular, commit durable state before awaiting external
work.

Coroutine errors are values at subsystem boundaries (`std::expected<T, error>`
inside the task result where appropriate), not unobserved exceptions escaping a
detached frame. Tests must cover completion, cancellation, timeout, exception or
error propagation, and destruction while suspended.

## Modules

**Modules first.** Author new code as C++ modules (`.cppm` / `export module`),
not translation-unit-plus-header pairs. Reach for a module before reaching for a
header.

**Avoid header files.** Do not create `.h`/`.hpp` headers for our own code as the
default — interfaces belong in module interface units. If a header is genuinely
unavoidable (a toolchain/library gap with no module-based path), that's
acceptable, but treat it as the exception and prefer `.hpp` for our own headers.
Reserve `.h` for C headers and third-party libraries.

**Export individual members, not whole namespaces.** Open the namespace *without*
`export`, and mark each entity that belongs to the public API with `export`
individually (`export class …`, `export auto …`). Do not write
`export namespace centurion { … }` — that exports everything in the block
indiscriminately. Per-entity `export` keeps the public surface deliberate and lets
a module hold internal helpers alongside its public types.

## Source ownership and dependency direction

Language modules do not automatically belong in the shared-library tree. Place
code according to its architectural owner:

- `src/cmd/daemon` owns stock-host application policy: invocation parsing,
  signal handling, health checks, and exit policy. `src/lib/runtime` owns the
  reusable runtime composition, lifecycle wiring, recovery coordination, and
  daemon-side service adapters.
- `src/cmd/cli` owns terminal application policy: commands, client transport
  adaptation, REPL behavior, TUI state, rendering, and input handling.
- `src/lib` owns command-neutral substrates and shared contracts with a real
  reusable consumer. Do not place code there solely for possible future reuse.

Shared libraries must not depend on command projects, and the CLI must not
depend on daemon-private modules. The CLI and TUI interact with workflow and
agent execution only through the daemon wire contract; they never open the
daemon store or execute workflows locally. Command-private modules may use a
private CMake library target without becoming a shared `src/lib` component.

When a second concrete consumer justifies extracting command-owned code, first
identify the smaller command-neutral contract. Do not promote an application
facade wholesale. See
ADR-0010 for the governing
decision.

## Class and struct layout

**Member variables at the top.** Declare member variables at the **top** of a
`class`/`struct`, before constructors and methods. Do not move them below the
methods.

*Convention only* — neither clang-format nor clang-tidy can enforce member
ordering, so respect it by hand.

## Naming

**Member variables use underscores to encode visibility:**

- **Private** (and protected) members take a **leading** underscore: `_id`.
- **Public** members take a **trailing** underscore: `id_`.

*Enforced* by `.clang-tidy`'s `readability-identifier-naming`:
`PrivateMemberPrefix` / `ProtectedMemberPrefix` = `_` and `PublicMemberSuffix` =
`_`. Identifiers are otherwise `lower_case` (classes, structs, functions,
methods, namespaces, enums, variables, parameters).

## Comments and documentation

Public API carries Doxygen comments, and they are written and updated **with the
code, in the same change** — never deferred to "later." A missing or stale doc
comment is a defect, exactly like a failing test. When you generate or modify a
declaration, write or update its comment in the same edit.

### File-level documentation

Every repository-authored C++ source file (`*.cppm`, `*.cpp`, and `*.hpp`)
starts with a Doxygen file comment. Put it before the global module fragment,
module declaration, include guard, `#pragma once`, or first include. A required
legal notice may precede it. Vendored and generated sources are exempt; when the
project owns the generator or template, make it emit the file comment.

The comment is the file's orientation layer. A reader should be able to read it
before the code and understand:

- **what the file owns** — its role and primary responsibility;
- **how it works** — the important control flow, data flow, or implementation
  strategy, at a stable architectural level; and
- **how it fits** — the modules, translation units, services, or files that
  provide its inputs, consume its outputs, or share an important invariant with
  it.

Use `@file` followed by a one-line `@brief`, then prose for the mechanism and
relationships. Use `@see` for useful navigational references. Do not mechanically
repeat every import/include or narrate functions line by line; record the
relationships and behavior that help a new reader form the correct mental model.

Apply the rule according to the file kind:

- A `*.cppm` comment names the module's boundary, summarizes what it exports or
  implements, and identifies its architecturally significant upstream and
  downstream modules.
- A `*.cpp` comment identifies the implementation, executable entry point, test,
  or adapter it contributes to and the contract it implements or exercises.
- A `*.hpp` comment identifies the exceptional header contract, why it remains a
  header, and its significant providers and consumers.

Keep the file comment synchronized with changes to ownership, behavior, or
dependencies in the same change. Moving a responsibility between files therefore
requires updating both files' comments.

**What must be documented.** Every exported entity in a module interface unit
(`*.cppm`): public types, their member functions, free functions, template
parameters, enums. Non-exported implementation details use plain `//` comments
where they aid understanding — explain *why*, not *what* — and are not part of
the public-doc requirement.

**Style.** Doxygen block comment `/** ... */` on the declaration; trailing
`/**< ... */` to document a member inline. clang-format preserves and reflows
both. Only these tags are recognized (they're the configured doc pragmas):

> `@file` `@brief` `@param` `@return` `@tparam` `@note` `@see` `@throws`
> `@pre` `@post`

**Minimum per entity:**

- `@brief` — one line, always.
- `@param <name>` — one for **every** parameter.
- `@return` — whenever the function returns a value.
- `@tparam <name>` — one for every template parameter.
- `@throws` / `@pre` / `@post` / `@note` / `@see` — when they convey something the
  signature doesn't.

**Keep it in sync.** Change a signature or behavior → update the `@brief`,
`@param`, `@return`, etc. in the same edit. Never leave a comment describing what
the code no longer does.

**Linting.** `Doxyfile.lint` checks the module interfaces:

```sh
doxygen Doxyfile.lint   # requires doxygen (brew install doxygen)
```

It warns on undocumented entities, undocumented parameters, and
incomplete/erroneous docs (`WARN_IF_UNDOCUMENTED`, `WARN_NO_PARAMDOC`,
`WARN_IF_INCOMPLETE_DOC`, `WARN_IF_DOC_ERROR`). Treat every warning as a defect to
fix, even though the lint is non-fatal (`WARN_AS_ERROR = NO`).

## Example

Putting layout, naming, and documentation together:

```cpp
/**
 * @file
 * @brief Defines the public session value used by the example service.
 *
 * The module owns session identity and exposes it as a lifetime-bound view. The
 * example service constructs sessions and passes them to the example repository
 * for persistence; neither collaborator owns the identity contract.
 *
 * @see centurion.example_service
 * @see centurion.example_repository
 */
export module centurion.example;

import std;

namespace centurion {

/** @brief A named example session. */
export class session {
  std::string _id;  ///< members at the top; private -> leading underscore

public:
  /** @brief Construct an empty session. */
  session() = default;

  /**
   * @brief Construct a session with the given id.
   * @param id Unique identifier for the session.
   */
  explicit session(std::string id) : _id(std::move(id)) {
  }

  /**
   * @brief The session's unique identifier.
   * @return A view of the id, valid for the session's lifetime.
   */
  [[nodiscard]] auto id() const -> std::string_view {
    return _id;
  }
};

}  // namespace centurion
```
