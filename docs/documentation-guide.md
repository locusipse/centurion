# Documentation authoring guide

How to decide *where* a piece of documentation goes, *what voice* it uses, and
*how to keep it from rotting*. This governs prose documentation — directory
READMEs and `docs/` pages. It does **not** cover in-code comments or Doxygen
(that policy lives in project-standards' [C++ guide](https://github.com/locusipse/project-standards/tree/main/cpp),
which Centurion follows) or architecture decision records (ADRs), which the
maintainers keep privately.

This guide is itself normative and timeless — it describes rules, not an
evolving implementation, so it carries no status matrix.

## The one principle

**Document what is true but not visible.** A document should carry only what a
reader cannot recover by reading the code in an hour: the *why*, the *boundary*,
the *invariant*, the *reading order*, the *intent*. The *what* — the mechanics,
the control flow — belongs in the code, because a prose retelling of mechanics
competes with the source and drifts the moment the code changes.

## Split documents by rate-of-change and normative-vs-descriptive

Do **not** split documentation by "now vs. future" — that produces an as-built
doc that must change on every commit, drifts within weeks, and duplicates the
one artifact that is never wrong about what exists (the code). Split instead by
what each document is *for*:

| Document | Voice | Changes when | Authority |
|----------|-------|--------------|-----------|
| **Spec** (kept privately by the maintainers) | Target, timeless present tense | intent changes | Normative — what it *should* be |
| **ADR** (kept privately by the maintainers) | Point-in-time decision | never (immutable) | Normative — why, dated |
| **Construction plan** ([substrate-roadmap](substrate-roadmap.md)) | what each step builds and what is built | a step's status changes | Descriptive — current status |
| **Guide** ([guides/](guides/)) | How to use what exists | the commands or contracts it shows change | Descriptive — how to |
| **Directory README** | Orientation map | the directory's contract/layout changes | Descriptive — where things are |
| **Code + tests** | — | every commit | Ground truth of as-built |

"Is it built yet?" is answered by the README's status section and the
construction plan, never re-litigated in a spec's prose.

## Which document do I write?

- **About one directory's internal contract, layout, or orientation?** → a
  README in that directory.
- **Spans directories, or describes how to use or build something?** → a
  `docs/` page or a guide in `docs/guides/`.
- **Describes intent, a target or a cross-cutting contract?** → the
  maintainers' spec; propose it in an issue.
- **A significant, hard-to-reverse architecture decision?** → an ADR, which
  the maintainers write or ratify; say so in the issue or pull request.
- **Recoverable by reading the code?** → an in-code comment, or nothing —
  not a document.

## The now-vs-future convention (specs)

Specs describe the **target** architecture in a **timeless present tense** — no
"currently we only…" hedging woven through the prose. All the volatile "is it
built?" signal is concentrated in **one status matrix near the top**, so the
prose stays stable and the matrix is the single cell you flip when something
lands:

```
## Implementation status
| Capability        | Status  | Reference |
|-------------------|---------|-----------|
| Command history   | Built   | step 2    |
| Lua host surface  | Partial | #42       |
| parallel_children | Planned | —         |

## Command history
Effectful host calls emit a command with a stable key. During replay the
worker returns the recorded result or schedules the command.
```

- `Built` = implemented and exercised. `Partial` = a narrow slice exists; note
  the delta in the referenced source or issue. `Planned` = specified, not yet built.
- The `Reference` column points at the construction step, issue, or source
  file that is authoritative for that row.
- **Narrow exception:** a subsection that is *wholly* future may tag its heading
  `## parallel_children [Planned]` rather than forcing it into the matrix.
- Prose that commits to a *new* contract is an ADR decision — the spec
  describes; the ADR decides.

### Spec structure

A spec follows this shape (the retired product's
[workflow-engine.md](legacy/workflow-engine.md) and
[transport.md](legacy/transport.md) follow it; they are historical and
describe code that no longer exists, so copy their shape, not their content):

1. **Status and scope** — what this doc owns, and what it defers to siblings
   (with links). Be explicit about the boundary.
2. **Implementation status** — the matrix.
3. **The architecture** — timeless prose, diagrams where they earn their place.
4. **Invariants** — the load-bearing rules, listed.
5. **Cross-references** — sibling specs and the relevant ADRs.

## Directory READMEs

A README is a **map, not a manual**. It orients someone who just opened the
directory; it does not narrate how the code runs.

**Include:** the directory's one-line purpose; what lives where (a short table);
the layering / dependency direction; the load-bearing invariant(s); a reading
order; links into the relevant `docs/` page or guide.

**Exclude:** line-by-line control flow, function-by-function description, and
anything restated from a spec. Point at the code for mechanics and at `docs/` for
architecture — one source of truth per fact.

**Rules:**

- **Only where warranted.** Add a README where a directory has a stable,
  non-obvious contract or a real orientation need. Do not carpet-bomb every
  directory. A build-constraint rationale that already lives in a `CMakeLists.txt`
  comment may not need a second home.
- **Register it for discovery.** Every directory README and `docs/` spec is
  linked from the [AGENTS.md](../AGENTS.md) routing table or from a parent doc. An unlinked
  document is invisible and dies unread.
- **Keep it short.** If it's growing a mechanics section, that content belongs in
  the code or a spec.

## Keeping documentation alive

- **One source of truth per fact.** Link; never duplicate. Duplicated facts drift
  apart.
- **Concentrate volatile signal.** Fast-changing information (status) goes in
  small, structured, scannable places (the matrix), so the surrounding prose can
  stay stable and rarely needs editing.
- **A doc outside an editing path dies.** Prefer docs whose content is stable
  (contracts, boundaries, invariants, intent) over docs that must change with
  every refactor (mechanics) — the latter belong in code.
- **Update docs in the same change as the code they describe** when a contract,
  boundary, status, or schema moves. The rules in [AGENTS.md](../AGENTS.md) name the
  specific same-commit obligations (a schema change → the next migration pair;
  a step's status → the construction plan).

## The reading-tier pattern

For a subsystem, aim for three tiers a reader can descend:

```
directory README   →   docs/ page or guide      →   architecture
(where things are)     (how this subsystem works)   (whole system; the maintainers')
```

Each tier links down to the next; each answers a different question; none
restates another.
