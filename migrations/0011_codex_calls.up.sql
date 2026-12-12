-- Centurion's own store (ADR-0106 section 6): the Codex calls of a run tree
-- and the tokens each one used, for the per-run Codex token ceiling.
--
-- run_id is the engine's root run identifier, caller_run_id the run that made
-- the call, activity_id the calling activity and attempt_id its attempt, all
-- opaque text. A row is written when a Codex call launches and gets its
-- tokens and finished_at_ms when the call ends, in the same capability call;
-- a retried attempt writes its own row. input_tokens is Codex's input count,
-- which includes cached input. The ceiling sums the finished rows of one root
-- run, so the primary key starts with run_id. Nothing here refers to a table
-- of the engine's database.
create table codex_calls (
    run_id text not null check (length(run_id) between 1 and 128),
    caller_run_id text not null check (length(caller_run_id) between 1 and 128),
    activity_id text not null check (length(activity_id) between 1 and 128),
    attempt_id text not null check (length(attempt_id) between 1 and 128),
    input_tokens integer check (input_tokens is null or input_tokens >= 0),
    output_tokens integer check (output_tokens is null or output_tokens >= 0),
    launched_at_ms integer not null,
    finished_at_ms integer,
    check ((finished_at_ms is null) = (input_tokens is null)),
    check ((finished_at_ms is null) = (output_tokens is null)),
    primary key (run_id, caller_run_id, activity_id, attempt_id)
) without rowid;
