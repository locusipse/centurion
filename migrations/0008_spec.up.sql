-- Centurion's own store (ADR-0084, ADR-0092): spec versions, comment batches, comments and answers,
-- and the spec gate's revisions limit on the delivery request (ADR-0096 section 4).
--
-- run_id is the engine's root run identifier and conductor_run_id the run that asks the spec
-- gate; both are opaque text. Nothing here refers to a table of the engine's database, and no
-- row is ever joined to one. The foreign keys below name tables of Centurion's own file only: a
-- batch names the gates row (migration 0003) that it answers by gate_run_id and gate_key.
-- A version is written once per (run, conductor, revision) and a batch once per (run, batch
-- id). A repeat with the same content changes nothing; other content under the same key is
-- refused by the writer.
create table spec_versions (
    run_id text not null check (length(run_id) between 1 and 128),
    conductor_run_id text not null check (length(conductor_run_id) between 1 and 128),
    revision integer not null check (revision >= 1),
    path text not null check (length(path) between 1 and 256),
    blob text not null check (length(blob) in (40, 64)),  -- noqa: RF04
    bytes integer not null check (bytes between 0 and 65536),
    line_count integer not null check (line_count >= 0),
    text text not null check (length(cast(text as blob)) = bytes),  -- noqa: RF04
    batch_id text check (batch_id is null or length(batch_id) = 64),
    recorded_at_ms integer not null,
    primary key (run_id, conductor_run_id, revision)
) without rowid;

create table spec_batches (
    run_id text not null check (length(run_id) between 1 and 128),
    batch_id text not null check (length(batch_id) = 64),
    conductor_run_id text not null check (length(conductor_run_id) between 1 and 128),
    gate_run_id text not null check (length(gate_run_id) between 1 and 128),
    gate_key text not null check (length(gate_key) between 1 and 64),
    spec_path text not null check (length(spec_path) between 1 and 256),
    blob text not null check (length(blob) in (40, 64)),  -- noqa: RF04
    actor_kind text not null check (actor_kind in ('person', 'workflow')),
    by_claimed text not null check (length(by_claimed) between 1 and 128),
    comment_count integer not null check (comment_count between 1 and 64),
    canonical text not null check (length(cast(canonical as blob)) <= 61440),
    sent_at_ms integer not null,
    primary key (run_id, batch_id),
    foreign key (run_id, gate_run_id, gate_key)
    references gates (run_id, gate_run_id, gate_key)
) without rowid;

create table spec_comments (
    run_id text not null,
    batch_id text not null,
    position integer not null check (position between 1 and 64),
    comment_id text not null check (length(comment_id) between 1 and 32),
    kind text not null check (kind in ('delete', 'insert', 'replace', 'remark')),
    line_start integer not null check (line_start >= 1),
    line_end integer not null check (line_end >= line_start and line_end <= 10000000),
    quote text not null check (length(cast(quote as blob)) <= 2048),
    requirement_id text check (requirement_id is null or length(requirement_id) between 1 and 64),
    text text not null check (  -- noqa: RF04
        length(cast(text as blob)) <= 2048 and (kind = 'delete' or length(text) >= 1)
    ),
    replacement text check (
        (kind in ('insert', 'replace')) = (replacement is not null)
        and (replacement is null or length(cast(replacement as blob)) between 1 and 4096)
    ),
    primary key (run_id, batch_id, position),
    unique (run_id, batch_id, comment_id),
    foreign key (run_id, batch_id) references spec_batches (run_id, batch_id) on delete cascade
) without rowid;

create table spec_answers (
    run_id text not null,
    conductor_run_id text not null,
    revision integer not null,
    batch_id text not null,
    comment_id text not null,
    verdict text not null check (verdict in ('applied', 'declined', 'answered')),
    text text not null check (length(cast(text as blob)) between 1 and 1024),  -- noqa: RF04
    primary key (run_id, batch_id, comment_id),
    foreign key (run_id, batch_id, comment_id)
    references spec_comments (run_id, batch_id, comment_id),
    foreign key (run_id, conductor_run_id, revision)
    references spec_versions (run_id, conductor_run_id, revision)
) without rowid;

-- The most spec revisions the run allows (ADR-0092 section 7), a limit of the request like
-- max_rounds. Every delivery run resolves it (default 3), so it is never null; the default
-- fills a row written before this migration with the value the conductor resolves.
alter table delivery_requests add column max_revisions integer not null default 3 check (
    max_revisions between 0 and 8
);
