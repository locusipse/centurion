-- Centurion's own store (ADR-0096): what the delivery conductor records of a
-- run: the pull request text it presents, each round's review with its
-- findings, and each round's decision.
--
-- run_id is the engine's root run identifier and writer_run_id the identifier
-- of the run that wrote the row (the conductor), both opaque text. Every key
-- includes writer_run_id, so two conductors under one root never collide.
-- Nothing here refers to a table of the engine's database.
create table pull_requests (
    run_id text not null check (length(run_id) between 1 and 128),
    writer_run_id text not null check (length(writer_run_id) between 1 and 128),
    verdict text not null check (verdict in ('done', 'escalated')),
    reason text not null check (length(cast(reason as blob)) <= 2048),
    title text not null check (length(cast(title as blob)) between 1 and 200),
    body text not null check (length(cast(body as blob)) between 1 and 16384),
    branch text not null check (length(cast(branch as blob)) between 1 and 255),
    head text check (head is null or length(head) = 40),
    sha256 text not null check (length(sha256) = 64),
    recorded_at_ms integer not null,
    primary key (run_id, writer_run_id)
) without rowid;

-- One review a round: the verdict the review stage gave, or the one the
-- conductor synthesized when a step failed and no review ran.
create table reviews (
    run_id text not null,
    writer_run_id text not null,
    round integer not null check (round between 1 and 99),
    actor text not null check (length(cast(actor as blob)) between 3 and 96),
    summary text not null check (length(cast(summary as blob)) between 1 and 2000),
    lenses_json text not null,
    truncated integer not null check (truncated in (0, 1)),
    files_changed integer check (files_changed is null or files_changed >= 0),
    sha256 text not null check (length(sha256) = 64),
    recorded_at_ms integer not null,
    primary key (run_id, writer_run_id, round)
) without rowid;

create table review_findings (
    run_id text not null,
    writer_run_id text not null,
    round integer not null,
    position integer not null check (position >= 1),
    severity text not null check (severity in ('blocking', 'major', 'minor', 'nit')),
    scope text not null check (scope in ('build', 'plan')),
    title text not null check (length(cast(title as blob)) between 1 and 200),
    detail text not null check (length(cast(detail as blob)) between 1 and 2000),
    path text check (path is null or length(cast(path as blob)) between 1 and 256),
    line integer check (line is null or line between 1 and 10000000),
    lens text check (lens is null or length(cast(lens as blob)) between 1 and 32),
    primary key (run_id, writer_run_id, round, position),
    foreign key (run_id, writer_run_id, round)
    references reviews (run_id, writer_run_id, round) on delete cascade
) without rowid;

-- One decision a round. An escalation before the decide stage is a decision
-- with action escalate. acceptance_json holds every acceptance check as
-- {name, passed}, steps_json every build step as {id, passed, commit?,
-- failure?}, and rework_json the findings sent back, when the round was.
create table decisions (
    run_id text not null,
    writer_run_id text not null,
    round integer not null check (round between 1 and 99),
    action text not null  -- noqa: RF04
    check (action in ('done', 'rework_build', 'rework_plan', 'escalate')),
    reason text not null check (length(cast(reason as blob)) between 1 and 2048),
    blocking integer not null check (blocking between 0 and 64),
    acceptance_json text not null,
    steps_json text not null,
    rework_json text,
    sha256 text not null check (length(sha256) = 64),
    recorded_at_ms integer not null,
    primary key (run_id, writer_run_id, round)
) without rowid;
