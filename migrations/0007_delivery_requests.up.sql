-- Centurion's own store (ADR-0096 section 4): what a person asked a delivery run
-- to do, recorded by the conductor as its first step.
--
-- run_id is the engine's root run identifier and writer_run_id the identifier
-- of the run that wrote the row (the conductor), both opaque text. The row may
-- be written before any other record of the run and stays when the run ends.
-- Money is whole micro-USD. Nothing here refers to a table of the engine's
-- database.
create table delivery_requests (
    run_id text not null check (length(run_id) between 1 and 128),
    writer_run_id text not null check (length(writer_run_id) between 1 and 128),
    prompt text not null check (length(cast(prompt as blob)) between 1 and 40960),
    spec_path text not null check (length(cast(spec_path as blob)) between 1 and 256),
    branch text not null check (length(cast(branch as blob)) between 1 and 255),
    shape_name text not null check (length(cast(shape_name as blob)) between 1 and 64),
    max_rounds integer not null check (max_rounds between 1 and 5),
    fix_rounds integer not null check (fix_rounds between 0 and 3),
    attempt_budget integer not null check (attempt_budget between 1 and 4096),
    budget_micro_usd integer not null check (budget_micro_usd between 1 and 100000000),
    max_call_micro_usd integer not null check (max_call_micro_usd between 1 and 20000000),
    lenses_json text not null,
    block_on_major integer not null check (block_on_major in (0, 1)),
    sha256 text not null check (length(sha256) = 64),
    recorded_at_ms integer not null,
    primary key (run_id, writer_run_id)
) without rowid;
