# 0021 — Console-bound workflow agent context

- Status: accepted
- Date: 2026-07-16

## Context

ADR-0020 requires interactive and workflow-started `agent.run` activities to
share one workspace authority, tool snapshot, durable call ledger, executor,
and recovery path. The first implementation admitted only
`interactive.chat.turn`: its context snapshot required a `console_turns` row
and the `interactive.chat.turn.agent` command key. Although the accepted
workflow-start APIs can launch another frozen Lua definition and that workflow
can schedule `agent.run`, the store rejects the activity because it has no chat
turn. Reusing or fabricating a chat turn would obscure the true workflow/run
lineage and would not prove the required parity.

The existing `/workflow run` path already creates a durable
`console_run_links` row in the same authenticated transaction as its command
entry and workflow run. That link is the appropriate authority source for this
bounded slice. A bare `StartRun` has no selected-console provenance and must not
gain workspace authority from caller-supplied principal or session text.

## Decision

Add a second explicit context kind for a console-linked workflow-owned
`agent.run`. `interactive_turn` retains the exact ADR-0013 turn, command-key,
transcript-entry, and replay invariants. `workflow_run` instead requires:

1. an immutable `console_run_links` row with relationship `workflow_command`;
2. the linked console and source command entry to share one session;
3. an `agent.run` activity owned by that exact workflow run;
4. the authenticated principal to own the linked console at admission; and
5. a SHA-256 reference to the activity's immutable input as the authoritative
   prompt source.

The workflow context snapshot records the linked console, run, activity,
compiler/tokenizer versions, lowered limits, exact prompt byte/token usage, and
activity-input digest. It has no `console_turns` identity and no transcript
entry children. Replay re-reads the immutable activity input, verifies its
digest and canonical prompt rendering, and fails closed on drift.

Seed one deterministic builtin workflow definition whose only effect is a
stable `workflow.agent.run` activity followed by workflow completion with that
activity's exact result. `/workflow run` recognizes only this frozen definition
and replaces the operator's bounded prompt request with a daemon-owned activity
input containing the authenticated principal, linked console, qualified route
snapshot, capabilities, and lowered budgets. Neither Lua nor the caller may
author those authority fields. Bare `StartRun` remains unable to construct this
input and therefore cannot acquire selected-console tools.

Both context kinds enter the same atomic agent-session/tool-snapshot admission.
Workspace and grant authority are derived from the linked console's current
selection at admission, not from mount presence or caller input. Releasing the
selection or revoking/removing its grant before a later workflow admission
produces an immutable empty tool snapshot. The model request then contains no
tools, and no tool call, attempt, or filesystem read may occur.

## Alternatives considered

- **Create a synthetic `console_turns` row.** Rejected because it falsely
  attributes a workflow command to interactive chat and weakens inspection.
- **Trust a session/principal pair in workflow input.** Rejected because
  possession of identifiers is not authenticated provenance.
- **Give every `StartRun` ambient workspace access.** Rejected because a run
  has no selected-console authority and mount visibility is not a grant.
- **Introduce generalized prompt/message tables now.** Rejected because the
  immutable activity input is already the exact durable source needed by this
  one bounded workflow path.

## Consequences

The context schema and triggers must distinguish interactive and workflow
lineage while preserving every existing interactive row unchanged. Migration
0014 performs that reversible evolution. Runtime inspection can attribute each
agent session, model attempt, tool call, result, and filesystem execution to a
distinct workflow run and activity.

This decision does not add a wire method, generalize arbitrary workflows into
model authorities, expose a new Lua host function, or grant tools to unlinked
`StartRun` calls. General prompt sources, child workflows, remote principals,
and non-console workflow triggers remain future decisions.
