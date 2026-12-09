-- Centurion's own store (ADR-0084, ADR-0093): the plan of a delivery run.
--
-- run_id is the engine's root run identifier, opaque text. Nothing here refers
-- to a table of the engine's database, and no row is ever joined to one.
-- A plan revision is written once. A repeat with the same digest changes
-- nothing; a different digest under the same key is refused by the writer.
create table plans (
    run_id text not null check (length(run_id) between 1 and 128),
    revision integer not null check (revision >= 1),
    writer_run_id text not null check (length(writer_run_id) between 1 and 128),
    summary text not null,
    step_count integer not null check (step_count >= 1),
    plan_sha256 text not null check (length(plan_sha256) = 64),
    recorded_at_ms integer not null,
    primary key (run_id, revision)
) without rowid;

create table plan_steps (
    run_id text not null,
    revision integer not null,
    position integer not null check (position >= 1),
    step_id text not null,
    title text not null,
    commit_message text not null,
    paths_json text not null,
    checks_json text not null,
    instructions text not null,
    primary key (run_id, revision, position),
    unique (run_id, revision, step_id),
    foreign key (run_id, revision) references plans (run_id, revision) on delete cascade
) without rowid;
