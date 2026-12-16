# The retired product's documents

These documents describe the previous product: the `centuriond` daemon with
its console, TUI and gRPC contract. That product was retired on 2026-12-05,
and Centurion was rebuilt on
[centurion-engine](https://github.com/locusipse/centurion-engine) (see the
[construction plan](../substrate-roadmap.md)). They are kept as history only;
nothing in them describes the current code. The `centuriond` of today is a
different program, described in [AGENTS.md](../../AGENTS.md).

The retired product's code is at the tag `legacy/daemon-final`. Links into its
source files point at that tag.

**Decision records.** `ADR-0001` to `ADR-0057` in these documents are the
retired product's own architecture decision records. They are in this
repository's history, in
[`docs/adr/` at the tag `legacy/daemon-final`](https://github.com/locusipse/centurion/tree/legacy/daemon-final/docs/adr).
They are not the decisions of the current product.

| Document | What it covered |
|---|---|
| [product-spec.md](product-spec.md) | The product: who it was for and what it did |
| [tech-spec.md](tech-spec.md) | The whole-system architecture |
| [workflow-engine.md](workflow-engine.md) | The workflow engine, since moved to centurion-engine |
| [transport.md](transport.md) | The daemon's gRPC transport |
| [data-model.md](data-model.md) | The SQLite schema |
| [library-consumption.md](library-consumption.md) | Consuming the daemon as a library |
| [consumer-integration.md](consumer-integration.md) | A worked integration for a consumer |
| [toolchain-parity.md](toolchain-parity.md) | Host and container toolchains |
| [coding_style_guide.md](coding_style_guide.md) | The C++ style of the time |
| [roadmap.md](roadmap.md) | The product's roadmap |
| [gap-analysis.md](gap-analysis.md) | The gaps between the specs and the code |
