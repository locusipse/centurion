# 0078 — Bind retained artifact downloads to attempt receipts

- Status: accepted
- Date: 2026-12-07
- Author: Codex
- Accepted-by: Codex
- Accepted-on: 2026-12-07
- Ratification: self

## Context

Workflow authors want a stable artifact link from an activity attempt. The engine already checks permission on capability records. Capture policies can prune or withhold these records.

## Decision

A trusted capability producer may publish explicitly released bytes in its private evidence directory. After atomic publication it adds an entry to `artifacts_v1` on the recorded output, with `name`, `sha256` and `size_bytes`. The operator controls the directory. The storage name is `artifact-<sha256>`. A reader repeats the scoped effect read, selects the entry on that call, verifies the bytes, and serves a download. Loss of the receipt or file ends access. The first producer publishes the fixed file state that the Colours guest census just verified.

## Alternatives

A caller-provided URL or path would move access decisions outside the run. Embedding file contents in the receipt would tie artifact retention to the lifetime of the log.

## Consequences

Published bytes can be removed independently of the run. Old receipts remain valid. A consumer can explain unavailable evidence without re-executing the task.
