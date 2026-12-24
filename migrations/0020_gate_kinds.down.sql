-- The question grant, the delegation and the source go. A delegated actor is removed with its
-- grants and records, which would otherwise read as a person who may act; so is every answer
-- record made under `question.answer`, which the old check does not know.
delete from action_records
where
    action = 'question.answer'
    or actor_id in (
        select a.actor_id
        from actors as a
        where a.acts_for is not null
    );

create table action_grants_previous (
    actor_id text not null,
    action text not null check (  -- noqa: RF04
        action in ('comment', 'ready', 'begin', 'gate.answer', 'steer', 'manage', 'publish')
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
where action <> 'question.answer';
drop table action_grants;
alter table action_grants_previous rename to action_grants;

delete from actors
where acts_for is not null;
alter table actors drop column acts_for;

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
        action in (
            'comment', 'ready', 'begin', 'gate.answer', 'steer', 'publish', 'revise_loop'
        )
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
from action_records;
drop index action_records_by_request;
drop table action_records;
alter table action_records_previous rename to action_records;
create index action_records_by_request on action_records (principal, request_key);
