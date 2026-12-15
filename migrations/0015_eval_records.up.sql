-- Centurion's own store (ADR-0125 section 6): what an eval run records. One root
-- run evaluates one eval file; each of its cases is a row, and the file's
-- summary is one more.
--
-- run_id is the engine's root run identifier and writer_run_id the identifier of
-- the run that wrote the row (the eval workflow), both opaque text. Nothing here
-- refers to a table of the engine's database.
--
-- position is the case's place in the eval, from 1. verdict is `pass` when every
-- scorer held, `fail` when one did not, `error` when the case's run did not
-- complete or a scorer raised, and `skipped` when the cost ceiling stopped the
-- eval before the case started. scores_json holds each scorer's outcome as
-- {name, kind, passed | score, threshold, met, note}. case_run_id is the identifier of
-- the case's own run, the child of the root run, opaque text; it is null for a case
-- whose run never started (`skipped`, or refused before it began).
create table eval_cases (
    run_id text not null check (length(run_id) between 1 and 128),
    writer_run_id text not null check (length(writer_run_id) between 1 and 128),
    position integer not null check (position between 1 and 64),
    name text not null check (length(cast(name as blob)) between 1 and 128),
    verdict text not null check (verdict in ('pass', 'fail', 'error', 'skipped')),
    scores_json text not null check (length(cast(scores_json as blob)) <= 65536),
    note text check (note is null or length(cast(note as blob)) between 1 and 512),
    case_run_id text check (case_run_id is null or length(case_run_id) between 1 and 128),
    sha256 text not null check (length(sha256) = 64),
    recorded_at_ms integer not null,
    primary key (run_id, writer_run_id, position)
) without rowid;

-- One summary for each eval run. mode is `replay` or `live`; models_json maps a
-- vendor to the model that replaced the grant's (`--model`); spent_usd is what
-- the eval's real calls cost, and ceiling_usd the spend this eval was allowed
-- (null without `--max-usd`). case_files_json maps each case file to its
-- SHA-256, and eval_sha256 and recordings_sha256 hash the eval file and its
-- recordings file (null when there is none).
create table eval_summaries (
    run_id text not null check (length(run_id) between 1 and 128),
    writer_run_id text not null check (length(writer_run_id) between 1 and 128),
    mode text not null check (mode in ('replay', 'live')),
    models_json text not null check (length(cast(models_json as blob)) <= 4096),
    spent_usd real not null check (spent_usd >= 0),
    ceiling_usd real check (ceiling_usd is null or ceiling_usd >= 0),
    cases integer not null check (cases between 0 and 64),
    passed integer not null check (passed between 0 and 64),
    failed integer not null check (failed between 0 and 64),
    errors integer not null check (errors between 0 and 64),
    skipped integer not null check (skipped between 0 and 64),
    eval_sha256 text not null check (length(eval_sha256) = 64),
    case_files_json text not null check (length(cast(case_files_json as blob)) <= 65536),
    recordings_sha256 text check (recordings_sha256 is null or length(recordings_sha256) = 64),
    sha256 text not null check (length(sha256) = 64),
    recorded_at_ms integer not null,
    primary key (run_id, writer_run_id)
) without rowid;
