-- Centurion's own store (ADR-0095): the snapshots of a run's worktree.
--
-- run_id is the engine's root run identifier and writer_run_id the identifier of
-- the run that made the call, both opaque text. call_key is the workflow's key
-- for the call. The first snapshot recorded under a key stays: a repeat of the
-- call returns it. Nothing here refers to a table of the engine's database.
create table workspace_snapshots (
    run_id text not null check (length(run_id) between 1 and 128),
    writer_run_id text not null check (length(writer_run_id) between 1 and 128),
    call_key text not null check (length(call_key) between 1 and 64),
    label text not null check (length(cast(label as blob)) <= 128),
    base_commit text not null check (length(base_commit) = 40),
    head text not null check (length(head) = 40),
    files_json text not null,
    diff text not null check (length(cast(diff as blob)) <= 32768),
    truncated integer not null check (truncated in (0, 1)),
    sha256 text not null check (length(sha256) = 64),
    recorded_at_ms integer not null,
    primary key (run_id, writer_run_id, call_key)
) without rowid;
