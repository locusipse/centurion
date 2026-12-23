-- Centurion's store: a draft pull request after a person's gate.
--
-- A publication is what a workflow asks to publish: the remote, the base, the branch, its head
-- commit, the title and the body, and the block of text the host rendered from them for the gate.
-- A gate may be linked to one publication and then holds the block in its summary. A result
-- records the pull request a publication opened. The action `publish` is the grant a person
-- needs to approve such a gate. run_id is the engine's root run identifier, opaque text; nothing
-- here refers to a table of the engine's database.

-- A gate that shows a publication may hold up to 32 KiB of summary. SQLite cannot change a
-- check, so the gate tables are rebuilt with their rows: the children go first, so dropping the
-- parent cascades nothing, and the spec batches, which refer to the gates without a cascade, are
-- checked again when the transaction ends.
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

create table gates_next (
    run_id text not null check (length(run_id) between 1 and 128),
    gate_run_id text not null check (length(gate_run_id) between 1 and 128),
    gate_key text not null check (length(gate_key) between 1 and 64),
    name text not null check (length(name) between 1 and 64),
    summary text not null check (length(cast(summary as blob)) between 1 and 32768),
    answers_json text not null,
    opened_at_ms integer not null,
    sha256 text not null check (length(sha256) = 64),
    primary key (run_id, gate_run_id, gate_key)
) without rowid;

insert into gates_next (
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
from gates;

drop table gates;
alter table gates_next rename to gates;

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
from gate_answers_kept;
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
    run_id,
    gate_run_id,
    gate_key,
    answer_id,
    decision,
    settled_at_ms,
    sha256
from gate_settlements_kept;
drop table gate_answers_kept;
drop table gate_settlements_kept;

-- `publish` joins the actions: the grant of the person who approves a publishing gate. The
-- action grants and the action records are rebuilt with their rows for the same reason.
create table action_grants_next (
    actor_id text not null,
    action text not null check (  -- noqa: RF04
        action in ('comment', 'ready', 'begin', 'gate.answer', 'steer', 'manage', 'publish')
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

-- The person `owner` holds it, as it holds every other action.
insert into action_grants (actor_id, action, granted_at_ms, granted_by_actor_id)
select
    owner.actor_id,
    'publish' as granted_action,
    cast((julianday('now') - 2440587.5) * 86400000 as integer) as granted_at_ms,
    owner.actor_id as granted_by_actor_id
from actors as owner
where owner.kind = 'person' and owner.name = 'owner';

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
alter table action_records_next rename to action_records;
create index action_records_by_request on action_records (principal, request_key);

create table publications (
    run_id text not null check (length(run_id) between 1 and 128),
    publication_id text not null check (length(publication_id) = 64),
    step_key text not null check (length(step_key) between 1 and 160),
    owner text not null check (length(owner) between 1 and 100),
    repo text not null check (length(repo) between 1 and 100),
    base text not null check (length(base) between 1 and 128),
    merge_base text not null check (length(merge_base) in (40, 64)),
    branch text not null check (length(branch) between 1 and 128),
    head text not null check (length(head) in (40, 64)),
    commit_count integer not null check (commit_count between 1 and 64),
    title text not null check (length(cast(title as blob)) between 1 and 256),
    body text not null check (length(cast(body as blob)) <= 16384),
    block text not null check (length(cast(block as blob)) between 1 and 30000),
    created_at_ms integer not null,
    primary key (run_id, publication_id)
) without rowid;

-- The publication a gate shows. A gate shows at most one; a publication may be shown by several.
create table gate_publications (
    run_id text not null,
    gate_run_id text not null,
    gate_key text not null,
    publication_id text not null check (length(publication_id) = 64),
    primary key (run_id, gate_run_id, gate_key),
    foreign key (run_id, gate_run_id, gate_key)
    references gates (run_id, gate_run_id, gate_key) on delete cascade,
    foreign key (run_id, publication_id)
    references publications (run_id, publication_id)
) without rowid;

-- The pull request a publication opened or adopted, written once, after the branch and the
-- pull request exist.
create table publication_results (
    run_id text not null,
    publication_id text not null check (length(publication_id) = 64),
    pr_number integer not null check (pr_number >= 1),
    node_id text not null check (length(node_id) between 1 and 128),
    url text not null check (length(url) between 1 and 512),
    head text not null check (length(head) in (40, 64)),
    branch text not null check (length(branch) between 1 and 128),
    outcome text not null check (outcome in ('opened', 'adopted')),
    recorded_at_ms integer not null,
    primary key (run_id, publication_id),
    foreign key (run_id, publication_id)
    references publications (run_id, publication_id)
) without rowid;
