# centurion

Agent-facing harness substrate: the building blocks for constructing, running,
watching and evaluating agent loops. Loops are Lua workflows on
[centurion-engine](https://github.com/locumipsum/centurion-engine); model calls
and tools are native activities. Product shape: CI for agent loops. See
[docs/direction.md](docs/direction.md).

**State, 2026-12-05:** the previous product (the `centuriond` daemon, the
console CLI and TUI, the `centurion.v1` gRPC contract and an embedded copy of
the engine) is retired and removed from `main`
([ADR-0058](docs/adr/0058-centurion-consumes-centurion-engine.md)). Its code is
at the tag `legacy/daemon-final`. Centurion is being rebuilt on the engine; the
build arrives with the next change. Until then this repository holds docs only.

## Context routing table

| If the work is about… | Read first |
|---|---|
| Product direction, repository roles, substrate design decisions | [docs/direction.md](docs/direction.md) |
| Delivery order and status of the substrate slice | [docs/substrate-roadmap.md](docs/substrate-roadmap.md) |
| Workflow engine: replay, runs, activities, extensions, bundles, Lua host surface | [centurion-engine](https://github.com/locumipsum/centurion-engine) (`docs/architecture.md`, `docs/adr/`, `docs/use-cases.md`) |
| Recorded architecture decisions | [docs/adr/](docs/adr/README.md) |
| Documentation authoring | [docs/documentation-guide.md](docs/documentation-guide.md) |
| The retired product's docs (historical, not authoritative) | [docs/legacy/](docs/legacy/) and the tag `legacy/daemon-final` |

## Rules

- **ADR first** for anything that changes Centurion's own contracts: activity
  contracts (model call, tools, sandbox), the content-block message format and
  provider adapters, the run-event stream, eval and trace records, Centurion's
  own tables, security boundaries, or a dependency outside the convention.
  Engine-surface changes need an engine ADR in centurion-engine. Conventions
  and the index are in [docs/adr/README.md](docs/adr/README.md); accepted ADRs
  are immutable.
- **Engine first.** A feature Centurion needs from the engine lands in
  centurion-engine before Centurion uses it.
- **One source of truth per fact.** Link, never duplicate. Update docs in the
  same change as what they describe. Register every new README or spec in the
  routing table above.
- **Git.** Branch by intent (`feat/`, `fix/`, `docs/`, `chore/`), never commit
  to `main`, open draft pull requests; the owner merges. Conventional commit
  subjects, signed off (`git commit -s`).
- **The legacy tag is reference only.** Bring code back from
  `legacy/daemon-final` only when a roadmap step needs it, rewritten onto the
  engine's libraries.

Check ADR ratification with `scripts/check-adr-ratification.sh`.
