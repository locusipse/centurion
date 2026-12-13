-- Centurion's own store (ADR-0116 section 10): one row for each model turn of
-- the anthropic vendor while it streams, for the live view.
--
-- run_id is the engine's root run identifier, caller_run_id the run that made
-- the turn, activity_id the calling activity and attempt_id its attempt, all
-- opaque text. The capability writes the row at most once a second while the
-- turn streams and deletes it when the turn ends, so a row outlives its turn
-- only when the process stopped mid-turn. output_tokens is the count so far,
-- an estimate until the API reports the final one; block_type is the block
-- being written, empty between blocks. Nothing here refers to a table of the
-- engine's database.
create table turn_progress (
    run_id text not null check (length(run_id) between 1 and 128),
    caller_run_id text not null check (length(caller_run_id) between 1 and 128),
    activity_id text not null check (length(activity_id) between 1 and 128),
    attempt_id text not null check (length(attempt_id) between 1 and 128),
    model text not null check (length(model) between 1 and 64),
    output_tokens integer not null check (output_tokens >= 0),
    block_type text not null check (
        block_type in ('', 'text', 'thinking', 'redacted_thinking', 'tool_use')
    ),
    started_at_ms integer not null,
    last_event_at_ms integer not null,
    primary key (run_id, caller_run_id, activity_id, attempt_id)
) without rowid;
