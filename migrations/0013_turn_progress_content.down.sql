-- Back to migration 0012's turn_progress. A row lives only while its turn
-- runs, so the table is made again empty rather than copied: a turn running
-- across the downgrade writes its row again within a second.
drop table turn_progress;
create table turn_progress (
    run_id text not null check (length(run_id) between 1 and 128),
    caller_run_id text not null check (length(caller_run_id) between 1 and 128),
    activity_id text not null check (length(activity_id) between 1 and 128),
    attempt_id text not null check (length(attempt_id) between 1 and 128),
    model text not null check (length(model) between 1 and 64),
    output_tokens integer not null check (output_tokens >= 0),
    block_type text not null check (
        block_type in ('', 'text', 'thinking', 'redacted_thinking', 'tool_use')
    ),
    started_at_ms integer not null,
    last_event_at_ms integer not null,
    primary key (run_id, caller_run_id, activity_id, attempt_id)
) without rowid;
