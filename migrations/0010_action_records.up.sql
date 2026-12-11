-- Centurion's own store (ADR-0102 sections 2 and 3): who acted, under which
-- grant, and whether the action reached the run; and the ready verdicts on a
-- spec version.
--
-- An action record describes one row another table holds: record names the
-- kind of row (gate_answer, steering_note, spec_batch, spec_ready,
-- spec_version) and record_key its key within the root run run_id. It is
-- written in the transaction that writes the row. action is the grant the
-- write operation checked, or revise_loop for the conductor's own writes,
-- which check none. state is pending until the engine call that carries the
-- row's ids returns, then delivered, or failed with the engine's code in
-- error; recorded is a row that reaches no run. principal is the caller's for
-- a person and null for a workflow. Nothing here refers to a table of the
-- engine's database.
create table action_records (
    run_id text not null check (length(run_id) between 1 and 128),
    record text not null check (
        record in (
            'gate_answer', 'steering_note', 'spec_batch', 'spec_ready', 'spec_version'
        )
    ),
    record_key text not null check (length(record_key) between 1 and 512),
    actor_id text not null,
    action text not null check (  -- noqa: RF04
        action in ('comment', 'ready', 'begin', 'gate.answer', 'steer', 'revise_loop')
    ),
    principal text check (principal is null or length(principal) between 1 and 64),
    request_key text check (request_key is null or length(request_key) between 1 and 128),
    state text not null check (state in ('pending', 'delivered', 'failed', 'recorded')),
    error text check (error is null or length(error) between 1 and 64),
    acted_at_ms integer not null,
    primary key (run_id, record, record_key),
    foreign key (actor_id) references actors (actor_id)
) without rowid;

create index action_records_by_request on action_records (principal, request_key);

-- A ready verdict on one spec version of a conductor (ADR-0102 section 3). It
-- counts for the version only while its action record is delivered.
create table spec_ready (
    run_id text not null check (length(run_id) between 1 and 128),
    verdict_id text not null check (length(verdict_id) between 1 and 128),
    conductor_run_id text not null check (length(conductor_run_id) between 1 and 128),
    revision integer not null check (revision >= 1),
    blob text not null check (length(blob) in (40, 64)),  -- noqa: RF04
    actor_id text not null,
    recorded_at_ms integer not null,
    primary key (run_id, verdict_id),
    foreign key (actor_id) references actors (actor_id)
) without rowid;
