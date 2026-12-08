# 0076 — Publish vendor measurements in the session receipt

- Status: accepted
- Date: 2026-12-07
- Author: Codex
- Accepted-by: Codex
- Accepted-on: 2026-12-07
- Ratification: self

## Context

Explorer needs attributable model usage and cost for a call and for comparisons. The headless host already validates the bounded vendor response before issuing a receipt. The engine serves that receipt under the owning run's permissions.

## Decision

Copy numeric measurements from the validated final response into an optional `model_usage` object in the recorded receipt. Use explicit token categories and preserve the vendor's reported USD cost when available. The vendor name supplies the accounting convention. Codex input includes cached input. Claude reports uncached input and separate cache counters. A reader must preserve missing measurements when aggregating calls.

## Alternatives

A client-side price calculation would need a model, price schedule and billing terms. It could diverge from the amount the vendor recorded. Sending raw vendor output would disclose content outside the receipt contract.

## Consequences

Historical receipts and profiles without measurements remain readable. Local comparison and hosted inspection use the same scoped effect read. The engine requires no model-specific fields.
