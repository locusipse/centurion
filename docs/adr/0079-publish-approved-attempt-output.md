# 0079 — Publish approved process output per capability call

- Status: accepted
- Date: 2026-12-07
- Author: Codex
- Accepted-by: Codex
- Accepted-on: 2026-12-07
- Ratification: self

## Context

A terminal screen combines display updates, input echo and control sequences. Authors also need to follow approved lines with their original stdout or stderr labels.

## Decision

An opting-in worker reads the two descriptors separately. After its release policy approves a line it publishes the source and text in a bounded, private snapshot named `<run>.<attempt>.<position>.output.json`. Each update replaces the file atomically. Each row gets the next integer sequence in observation order. A withheld row carries only the source and sequence. The snapshot names the owning run, activity, attempt and call position and holds at most 128 rows, each at most 4096 UTF-8 bytes. The worker marks the final snapshot closed.

The host operator chooses the source directory. A reader rechecks the scoped call on every poll, checks full capture and all four identifiers, and displays gaps when older rows have rotated away or the source has been removed. A reader never reads the underlying process descriptors. Existing vendor profiles keep their own release policies.

## Alternatives

Parsing a terminal screen loses channel attribution. Recording every byte in the engine history would change durable replay and retention costs for every workflow.

## Consequences

Producers can stream independently of workflow progress or terminal playback. A retry has its own sequence and files. The reference wrapper releases complete, explicitly allowed lines from a worker-selected command. The private directory must be stable and writable only by trusted producers.
