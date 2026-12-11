-- Centurion's own store (ADR-0101): actors and the actions each may take on a run.
--
-- An actor is a person, mapped from exactly one principal (the scope a socket caller sent in
-- hello), or a workflow, mapped from exactly one bundle name (the calling run's bundle, from the
-- capability call context). These are Centurion's action grants, about what an actor may do to
-- a run; they are distinct from the engine's capability grants, which say what a run may do to
-- the world. Nothing here refers to a table of the engine's database.
--
-- The migration creates the first two actors in the transaction that creates the tables
-- (ADR-0101 section 4): the person owner for principal local, with every action, and the
-- workflow centurion-delivery-conductor for the bundle of that name, with none. It runs once
-- per store, whichever writer runs it first, so they are created once.
create table actors (
    actor_id text not null check (length(actor_id) = 36),
    kind text not null check (kind in ('person', 'workflow')),
    name text not null check (
        length(name) between 1 and 64 and name not glob '*[^a-z0-9._-]*'
    ),
    principal text check (principal is null or length(principal) between 1 and 64),
    bundle text check (bundle is null or length(bundle) between 1 and 128),
    created_at_ms integer not null,
    primary key (actor_id),
    unique (kind, name),
    unique (principal),
    unique (bundle),
    check ((kind = 'person') = (principal is not null)),
    check ((kind = 'workflow') = (bundle is not null))
) without rowid;

create table action_grants (
    actor_id text not null,
    action text not null check (  -- noqa: RF04
        action in ('comment', 'ready', 'begin', 'gate.answer', 'steer', 'manage')
    ),
    granted_at_ms integer not null,
    granted_by_actor_id text not null check (length(granted_by_actor_id) = 36),
    primary key (actor_id, action),
    foreign key (actor_id) references actors (actor_id) on delete cascade
) without rowid;

-- A version 4 UUID for each first actor, made in SQL so the script stays the same text.
insert into actors (actor_id, kind, name, principal, bundle, created_at_ms)
select
    lower(
        hex(randomblob(4)) || '-' || hex(randomblob(2)) || '-4'
        || substr(hex(randomblob(2)), 2) || '-'
        || substr('89ab', 1 + (abs(random()) % 4), 1)
        || substr(hex(randomblob(2)), 2) || '-' || hex(randomblob(6))
    ) as actor_id,
    seed.kind,
    seed.name,
    seed.principal,
    seed.bundle,
    cast((julianday('now') - 2440587.5) * 86400000 as integer) as created_at_ms
from (
    select
        'person' as kind,
        'owner' as name,
        'local' as principal,
        null as bundle
    union all
    select
        'workflow' as kind,
        'centurion-delivery-conductor' as name,
        null as principal,
        'centurion-delivery-conductor' as bundle
) as seed;

with granted (granted_action) as (
    values
    ('comment'),
    ('ready'),
    ('begin'),
    ('gate.answer'),
    ('steer'),
    ('manage')
)

insert into action_grants (actor_id, action, granted_at_ms, granted_by_actor_id)
select
    owner.actor_id,
    granted.granted_action,
    owner.created_at_ms,
    owner.actor_id as granted_by_actor_id
from actors as owner
cross join granted
where owner.kind = 'person' and owner.name = 'owner';
