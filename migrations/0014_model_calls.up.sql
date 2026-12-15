-- Centurion's own store (ADR-0126): one row for each finished model turn
-- (`turn.call`) and agent call (`agent.run`), for `centurion run metrics`.
--
-- run_id is the engine's root run identifier, caller_run_id the run that made
-- the call, activity_id the calling activity and attempt_id its attempt, all
-- opaque text. A retried attempt writes its own row. kind is `model` for a
-- turn and `agent` for an agent call. outcome is the call's own outcome, such
-- as `completed`. The four token counts are null when the vendor reported none
-- of them; cost_usd is null when the call is unpriced, and billing says why
-- (null when no call reached the vendor). latency_ms is the call's duration.
-- implementation is `real` for a call to a vendor and `replay` for a call
-- answered from a recording. ended_at_ms is when the call ended, in Unix
-- milliseconds. The root run leads the key, so a run's rows are one range.
-- Nothing here refers to a table of the engine's database.
create table model_calls (
    run_id text not null check (length(run_id) between 1 and 128),
    caller_run_id text not null check (length(caller_run_id) between 1 and 128),
    activity_id text not null check (length(activity_id) between 1 and 128),
    attempt_id text not null check (length(attempt_id) between 1 and 128),
    kind text not null check (kind in ('model', 'agent')),
    vendor text not null check (vendor in ('anthropic', 'claude', 'codex')),
    model text not null check (length(model) between 1 and 128),
    outcome text not null check (length(outcome) between 1 and 64),
    input_tokens integer check (input_tokens is null or input_tokens >= 0),
    output_tokens integer check (output_tokens is null or output_tokens >= 0),
    cache_read_tokens integer check (cache_read_tokens is null or cache_read_tokens >= 0),
    cache_write_tokens integer check (cache_write_tokens is null or cache_write_tokens >= 0),
    cost_usd real check (cost_usd is null or cost_usd >= 0),
    billing text check (
        billing is null
        or billing in ('cli_reported', 'tokens_only', 'api_list_price', 'api_unpriced')
    ),
    latency_ms integer not null check (latency_ms >= 0),
    implementation text not null check (implementation in ('real', 'replay')),
    ended_at_ms integer not null,
    primary key (run_id, caller_run_id, activity_id, attempt_id)
) without rowid;
