# Centurion

An agent-facing harness substrate: the building blocks a person or an agent
uses to construct, run, watch and evaluate agent loops. Loops are Lua workflows
on [centurion-engine](https://github.com/locumipsum/centurion-engine); model
calls and tools are native activities. The product shape is CI for agent loops.

- Direction: [docs/direction.md](docs/direction.md)
- What gets built next: [docs/substrate-roadmap.md](docs/substrate-roadmap.md)
- Decisions: [docs/adr/](docs/adr/README.md)

**Status, 2026-12-05:** being rebuilt on centurion-engine
([ADR-0058](docs/adr/0058-centurion-consumes-centurion-engine.md)). The
previous product, the `centuriond` daemon with its console, TUI and gRPC
contract, is retired; its code is at the tag `legacy/daemon-final` and its docs
are in [docs/legacy/](docs/legacy/).
