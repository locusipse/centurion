-- The names of the answering calls go; every state stays. SQLite cannot drop a column that
-- a check names, so the table is rebuilt with its rows.
create table call_states_previous (
    root_run_id text not null check (length(root_run_id) between 1 and 128),
    run_id text not null check (length(run_id) between 1 and 128),
    activity_id text not null check (length(activity_id) between 1 and 128),
    base_commit text not null check (length(base_commit) = 40),
    state_commit text not null check (length(state_commit) = 40),
    store_path text not null check (length(cast(store_path as blob)) between 1 and 4096),
    sequence integer not null check (sequence >= 1),
    recorded_at_ms integer not null,
    primary key (root_run_id, run_id, activity_id)
) without rowid;

insert into call_states_previous
select
    root_run_id,
    run_id,
    activity_id,
    base_commit,
    state_commit,
    store_path,
    sequence,
    recorded_at_ms
from call_states;

drop table call_states;
alter table call_states_previous rename to call_states;
