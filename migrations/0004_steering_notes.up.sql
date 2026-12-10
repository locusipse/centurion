-- Centurion's own store (ADR-0094 section 6): the steering notes a person sends
-- to a run.
--
-- run_id is the engine's root run identifier and target_run_id the run the note
-- is for, both opaque text. The signal that wakes the run carries note_id and
-- nothing else. A retry of a request (same principal, same request key) finds
-- its note instead of adding another.
create table steering_notes (
    run_id text not null check (length(run_id) between 1 and 128),
    note_id text not null check (length(note_id) between 1 and 128),
    target_run_id text not null check (length(target_run_id) between 1 and 128),
    request_key text not null check (length(request_key) between 1 and 128),
    by_principal text not null check (length(by_principal) between 1 and 128),
    note text not null check (length(cast(note as blob)) between 1 and 8192),
    sent_at_ms integer not null,
    sha256 text not null check (length(sha256) = 64),
    primary key (run_id, note_id),
    unique (run_id, by_principal, request_key)
) without rowid;
