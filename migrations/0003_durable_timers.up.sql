CREATE TABLE durable_timers (
    id TEXT PRIMARY KEY NOT NULL CHECK (
        length(id) = 36
        AND id = lower(id)
        AND substr(id, 9, 1) = '-'
        AND substr(id, 14, 1) = '-'
        AND substr(id, 15, 1) = '7'
        AND substr(id, 19, 1) = '-'
        AND substr(id, 20, 1) GLOB '[89ab]'
        AND substr(id, 24, 1) = '-'
        AND length(replace(id, '-', '')) = 32
        AND replace(id, '-', '') NOT GLOB '*[^0-9a-f]*'
    ),
    activity_id TEXT NOT NULL REFERENCES activities(id) ON DELETE RESTRICT,
    timer_type TEXT NOT NULL CHECK (timer_type IN ('activity_retry')),
    fire_at INTEGER NOT NULL,
    status TEXT NOT NULL CHECK (status IN ('pending', 'fired', 'cancelled')),
    created_at INTEGER NOT NULL,
    fired_at INTEGER,
    CHECK (status <> 'fired' OR fired_at IS NOT NULL)
);

CREATE UNIQUE INDEX durable_timers_one_pending_per_activity_idx
    ON durable_timers (activity_id)
    WHERE status = 'pending';

CREATE INDEX durable_timers_due_idx
    ON durable_timers (status, fire_at)
    WHERE status = 'pending';

CREATE TRIGGER terminal_durable_timers_are_immutable
BEFORE UPDATE ON durable_timers
WHEN OLD.status <> 'pending'
BEGIN
    SELECT RAISE(ABORT, 'terminal durable timers are immutable');
END;
