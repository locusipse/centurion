-- Centurion's store: question gates, delegated actors and the route an action came by.
--
-- The action `question.answer` answers a question gate. Every person who may answer an approval
-- gate (`gate.answer`) is given it. An actor with `acts_for` is delegated: it speaks for the person
-- of that principal from a conversation or another program, and may hold `question.answer` only.
-- An action record's source says how the action reached Centurion: through the daemon's socket,
-- in the command's own process, or from a workflow. SQLite cannot change a check, so the two
-- tables that name actions are rebuilt with their rows.
alter table actors add column acts_for text check (
    acts_for is null or (kind = 'person' and length(acts_for) between 1 and 64)
);

create table action_grants_next (
    actor_id text not null,
    action text not null check (  -- noqa: RF04
        action in (
            'comment', 'ready', 'begin', 'gate.answer', 'steer', 'manage', 'publish',
            'question.answer'
        )
    ),
    granted_at_ms integer not null,
    granted_by_actor_id text not null check (length(granted_by_actor_id) = 36),
    primary key (actor_id, action),
    foreign key (actor_id) references actors (actor_id) on delete cascade
) without rowid;

insert into action_grants_next (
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
from action_grants;
drop table action_grants;
alter table action_grants_next rename to action_grants;

insert into action_grants (actor_id, action, granted_at_ms, granted_by_actor_id)
select
    held.actor_id,
    'question.answer' as granted_action,
    held.granted_at_ms,
    held.granted_by_actor_id
from action_grants as held
inner join actors as a on held.actor_id = a.actor_id
where a.kind = 'person' and held.action = 'gate.answer';

create table action_records_next (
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
            'comment', 'ready', 'begin', 'gate.answer', 'steer', 'publish', 'question.answer',
            'revise_loop'
        )
    ),
    principal text check (principal is null or length(principal) between 1 and 64),
    request_key text check (request_key is null or length(request_key) between 1 and 128),
    state text not null check (state in ('pending', 'delivered', 'failed', 'recorded')),
    error text check (error is null or length(error) between 1 and 64),
    acted_at_ms integer not null,
    source text check (source is null or source in ('daemon', 'local', 'workflow')),
    primary key (run_id, record, record_key),
    foreign key (actor_id) references actors (actor_id)
) without rowid;

insert into action_records_next (
    run_id,
    record,
    record_key,
    actor_id,
    action,
    principal,
    request_key,
    state,
    error,
    acted_at_ms,
    source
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
    acted_at_ms,
    null as source
from action_records;
drop index action_records_by_request;
drop table action_records;
alter table action_records_next rename to action_records;
create index action_records_by_request on action_records (principal, request_key);
