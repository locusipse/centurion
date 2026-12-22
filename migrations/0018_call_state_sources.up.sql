-- Centurion's store: call_states names the call that answered it. A take of an isolated
-- call's kept work, or an agent call, that a resumed run answers from an earlier run writes
-- no model call of its own, but its worktree state still stands in the new run's worktree:
-- source_run_id and source_activity_id are the earlier run and its calling activity, both
-- null for a state this run made itself.
alter table call_states
add column source_run_id text check (
    source_run_id is null or length(source_run_id) between 1 and 128
);
alter table call_states
add column source_activity_id text check (
    source_activity_id is null or length(source_activity_id) between 1 and 128
);
