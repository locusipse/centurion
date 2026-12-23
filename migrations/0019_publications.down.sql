-- The publication tables go. A gate whose summary holds more than 16 KiB cannot be kept under
-- the old check and goes with its answers and its outcome; so does every answer record made
-- under `publish`, which the old check does not know.
drop table publication_results;
drop table gate_publications;
drop table publications;

pragma defer_foreign_keys = on;

create table gate_answers_kept as
select
    run_id,
    gate_run_id,
    gate_key,
    answer_id,
    interaction_id,
    decision,
    reason,
    by_principal,
    answered_at_ms,
    sha256
from gate_answers;
create table gate_settlements_kept as
select
    run_id,
    gate_run_id,
    gate_key,
    answer_id,
    decision,
    settled_at_ms,
    sha256
from gate_settlements;
drop table gate_answers;
drop table gate_settlements;

create table gates_previous (
    run_id text not null check (length(run_id) between 1 and 128),
    gate_run_id text not null check (length(gate_run_id) between 1 and 128),
    gate_key text not null check (length(gate_key) between 1 and 64),
    name text not null check (length(name) between 1 and 64),
    summary text not null check (length(cast(summary as blob)) between 1 and 16384),
    answers_json text not null,
    opened_at_ms integer not null,
    sha256 text not null check (length(sha256) = 64),
    primary key (run_id, gate_run_id, gate_key)
) without rowid;

insert into gates_previous (
    run_id, gate_run_id, gate_key, name, summary, answers_json, opened_at_ms, sha256
)
select
    run_id,
    gate_run_id,
    gate_key,
    name,
    summary,
    answers_json,
    opened_at_ms,
    sha256
from gates
where length(cast(summary as blob)) <= 16384;

drop table gates;
alter table gates_previous rename to gates;

create table gate_answers (
    run_id text not null,
    gate_run_id text not null,
    gate_key text not null,
    answer_id text not null check (length(answer_id) between 1 and 128),
    interaction_id text not null check (length(interaction_id) between 1 and 128),
    decision text not null check (length(decision) between 1 and 32),
    reason text not null check (length(cast(reason as blob)) <= 8192),
    by_principal text not null check (length(by_principal) between 1 and 128),
    answered_at_ms integer not null,
    sha256 text not null check (length(sha256) = 64),
    primary key (run_id, gate_run_id, gate_key, answer_id),
    foreign key (run_id, gate_run_id, gate_key)
    references gates (run_id, gate_run_id, gate_key) on delete cascade
) without rowid;

create table gate_settlements (
    run_id text not null,
    gate_run_id text not null,
    gate_key text not null,
    answer_id text check (answer_id is null or length(answer_id) between 1 and 128),
    decision text not null check (length(decision) between 1 and 32),
    settled_at_ms integer not null,
    sha256 text not null check (length(sha256) = 64),
    primary key (run_id, gate_run_id, gate_key),
    foreign key (run_id, gate_run_id, gate_key)
    references gates (run_id, gate_run_id, gate_key) on delete cascade
) without rowid;

insert into gate_answers (
    run_id,
    gate_run_id,
    gate_key,
    answer_id,
    interaction_id,
    decision,
    reason,
    by_principal,
    answered_at_ms,
    sha256
)
select
    kept.run_id,
    kept.gate_run_id,
    kept.gate_key,
    kept.answer_id,
    kept.interaction_id,
    kept.decision,
    kept.reason,
    kept.by_principal,
    kept.answered_at_ms,
    kept.sha256
from gate_answers_kept as kept
inner join gates
    on
        kept.run_id = gates.run_id and kept.gate_run_id = gates.gate_run_id
        and kept.gate_key = gates.gate_key;
insert into gate_settlements (
    run_id,
    gate_run_id,
    gate_key,
    answer_id,
    decision,
    settled_at_ms,
    sha256
)
select
    kept.run_id,
    kept.gate_run_id,
    kept.gate_key,
    kept.answer_id,
    kept.decision,
    kept.settled_at_ms,
    kept.sha256
from gate_settlements_kept as kept
inner join gates
    on
        kept.run_id = gates.run_id and kept.gate_run_id = gates.gate_run_id
        and kept.gate_key = gates.gate_key;
drop table gate_answers_kept;
drop table gate_settlements_kept;

-- The answer records made under `publish` go, and so do the grants.
create table action_records_previous (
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

insert into action_records_previous (
    run_id,
    record,
    record_key,
    actor_id,
    action,
    principal,
    request_key,
    state,
    error,
    acted_at_ms
)
select
    run_id,
    record,
    record_key,
    actor_id,
    action,
    principal,
    request_key,
    state,
    error,
    acted_at_ms
from action_records
where action <> 'publish';
drop index action_records_by_request;
drop table action_records;
alter table action_records_previous rename to action_records;
create index action_records_by_request on action_records (principal, request_key);

create table action_grants_previous (
    actor_id text not null,
    action text not null check (  -- noqa: RF04
        action in ('comment', 'ready', 'begin', 'gate.answer', 'steer', 'manage')
    ),
    granted_at_ms integer not null,
    granted_by_actor_id text not null check (length(granted_by_actor_id) = 36),
    primary key (actor_id, action),
    foreign key (actor_id) references actors (actor_id) on delete cascade
) without rowid;

insert into action_grants_previous (
    actor_id,
    action,
    granted_at_ms,
    granted_by_actor_id
)
select
    actor_id,
    action,
    granted_at_ms,
    granted_by_actor_id
from action_grants
where action <> 'publish';
drop table action_grants;
alter table action_grants_previous rename to action_grants;
