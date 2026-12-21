-- Centurion's store: what a run needs to be resumed from an earlier run's calls, and
-- to use other models than its script names.
--
-- start_choices holds what `delivery start` was asked for and the run's own ids do
-- not carry: the run whose calls may answer this run's calls (resume_run_id, null
-- for none) and the models that replace the script's (models_json: the object
-- {"vendors": {VENDOR: MODEL}, "models": {OLD: MODEL}}). It is written before the run
-- starts, under the start's principal and request key; the run's admission names the
-- same key, so a reader finds the row from the root run alone. created_at_ms is when it
-- was written, in Unix milliseconds.
create table start_choices (
    principal text not null check (length(principal) between 1 and 128),
    request_key text not null check (length(request_key) between 1 and 256),
    resume_run_id text check (resume_run_id is null or length(resume_run_id) between 1 and 128),
    models_json text not null check (length(cast(models_json as blob)) <= 4096),
    created_at_ms integer not null,
    primary key (principal, request_key)
) without rowid;

-- One row for each agent call that ended in the root run's shared worktree: the state of
-- that worktree right after the call, as a commit (state_commit, 40 lowercase hexadecimal
-- digits) on top of base_commit, the commit the worktree stands at (also 40 digits). The
-- commit is kept in a bare repository of the root run's own, never in the repository
-- the worktree is cut from: store_path names that repository, and the state is its ref
-- refs/centurion/states/<activity>. sequence is the place of the state among the root run's
-- states, given under the root's lock as each was recorded or set: it never ties, which the
-- time (recorded_at_ms, a millisecond) can. run_id is the run that made the call and
-- activity_id the calling activity. The root run leads the key, so a run's rows are one
-- range.
create table call_states (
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

-- What a resumed run says about a call: kind `miss` names why no earlier call answered it
-- (reason is one fixed word, detail the text for people), and kind `mixed_state` says that
-- the call's recorded worktree state may hold the concurrent edits of a sibling in the same
-- parallel group. run_id is the run that made the call and activity_id the calling
-- activity; a call that is reused or live writes at most one note of each kind. position is
-- where a missed call stands in the run tree, as the text the host reads back (null for a
-- note that is not a miss): a run that continues in another process rebuilds from it which
-- calls the first miss ended.
create table resume_notes (
    root_run_id text not null check (length(root_run_id) between 1 and 128),
    run_id text not null check (length(run_id) between 1 and 128),
    activity_id text not null check (length(activity_id) between 1 and 128),
    kind text not null check (kind in ('miss', 'mixed_state')),
    reason text not null check (length(reason) between 1 and 64),
    detail text not null check (length(cast(detail as blob)) <= 512),
    position text check (position is null or length(cast(position as blob)) <= 16384),
    recorded_at_ms integer not null,
    primary key (root_run_id, run_id, activity_id, kind)
) without rowid;

-- model_calls gains the implementation `reuse`, a call answered from an earlier run's
-- recorded result, and names that call: source_run_id and source_activity_id are the
-- earlier run and its calling activity, both null for any other call. SQLite cannot change
-- a check, so the table is rebuilt with its rows.
create table model_calls_next (
    run_id text not null check (length(run_id) between 1 and 128),
    caller_run_id text not null check (length(caller_run_id) between 1 and 128),
    activity_id text not null check (length(activity_id) between 1 and 128),
    attempt_id text not null check (length(attempt_id) between 1 and 128),
    kind text not null check (kind in ('model', 'agent')),
    vendor text not null check (vendor in ('anthropic', 'claude', 'codex')),
    model text not null check (length(model) between 1 and 128),
    outcome text not null check (length(outcome) between 1 and 64),
    input_tokens integer check (input_tokens is null or input_tokens >= 0),
    output_tokens integer check (output_tokens is null or output_tokens >= 0),
    cache_read_tokens integer check (cache_read_tokens is null or cache_read_tokens >= 0),
    cache_write_tokens integer check (cache_write_tokens is null or cache_write_tokens >= 0),
    cost_usd real check (cost_usd is null or cost_usd >= 0),
    billing text check (
        billing is null
        or billing in ('cli_reported', 'tokens_only', 'api_list_price', 'api_unpriced')
    ),
    latency_ms integer not null check (latency_ms >= 0),
    implementation text not null check (implementation in ('real', 'replay', 'reuse')),
    ended_at_ms integer not null,
    source_run_id text check (source_run_id is null or length(source_run_id) between 1 and 128),
    source_activity_id text check (
        source_activity_id is null or length(source_activity_id) between 1 and 128
    ),
    primary key (run_id, caller_run_id, activity_id, attempt_id)
) without rowid;

insert into model_calls_next (
    run_id, caller_run_id, activity_id, attempt_id, kind, vendor, model, outcome,
    input_tokens, output_tokens, cache_read_tokens, cache_write_tokens, cost_usd, billing,
    latency_ms, implementation, ended_at_ms
)
select
    run_id,
    caller_run_id,
    activity_id,
    attempt_id,
    kind,
    vendor,
    model,
    outcome,
    input_tokens,
    output_tokens,
    cache_read_tokens,
    cache_write_tokens,
    cost_usd,
    billing,
    latency_ms,
    implementation,
    ended_at_ms
from model_calls;

drop table model_calls;
alter table model_calls_next rename to model_calls;
