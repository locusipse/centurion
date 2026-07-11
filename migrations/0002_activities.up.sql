CREATE TABLE activities (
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
    run_id TEXT NOT NULL REFERENCES workflow_runs(id) ON DELETE RESTRICT,
    command_key TEXT NOT NULL CHECK (length(command_key) > 0),
    activity_type TEXT NOT NULL CHECK (length(activity_type) > 0),
    effect_class TEXT NOT NULL CHECK (effect_class IN (
        'pure', 'idempotent', 'reconcilable', 'at_most_once', 'unsafe'
    )),
    idempotency_key TEXT,
    reconciliation_policy_json TEXT NOT NULL CHECK (json_valid(reconciliation_policy_json)),
    late_result_policy_json TEXT NOT NULL CHECK (json_valid(late_result_policy_json)),
    status TEXT NOT NULL CHECK (status IN (
        'pending',
        'running',
        'waiting_retry',
        'waiting_user',
        'completed',
        'failed',
        'cancelled',
        'abandoned',
        'reconciliation_required'
    )),
    input_json TEXT NOT NULL CHECK (json_valid(input_json)),
    input_sha256 TEXT NOT NULL CHECK (
        length(input_sha256) = 64
        AND input_sha256 = lower(input_sha256)
        AND input_sha256 NOT GLOB '*[^0-9a-f]*'
    ),
    result_json TEXT CHECK (result_json IS NULL OR json_valid(result_json)),
    error_json TEXT CHECK (error_json IS NULL OR json_valid(error_json)),
    retry_policy_json TEXT NOT NULL CHECK (json_valid(retry_policy_json)),
    timeout_at INTEGER,
    next_attempt_at INTEGER,
    lease_owner TEXT,
    lease_expires_at INTEGER,
    heartbeat_at INTEGER,
    lease_generation INTEGER NOT NULL DEFAULT 0 CHECK (lease_generation >= 0),
    attempt_count INTEGER NOT NULL DEFAULT 0 CHECK (attempt_count >= 0),
    created_at INTEGER NOT NULL,
    started_at INTEGER,
    completed_at INTEGER,
    UNIQUE (run_id, command_key),
    CHECK (
        status = 'running'
        OR (lease_owner IS NULL AND lease_expires_at IS NULL AND heartbeat_at IS NULL)
    ),
    CHECK (
        status <> 'completed'
        OR (result_json IS NOT NULL AND completed_at IS NOT NULL)
    )
);

CREATE INDEX activities_ready_idx
    ON activities (status, next_attempt_at, created_at);

CREATE INDEX activities_expired_lease_idx
    ON activities (status, lease_expires_at)
    WHERE status = 'running';

CREATE INDEX activities_run_created_at_idx
    ON activities (run_id, created_at);

CREATE TRIGGER completed_activities_are_immutable
BEFORE UPDATE ON activities
WHEN OLD.status = 'completed'
BEGIN
    SELECT RAISE(ABORT, 'completed activities are immutable');
END;

CREATE TABLE activity_attempts (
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
    ordinal INTEGER NOT NULL CHECK (ordinal > 0),
    worker_id TEXT NOT NULL CHECK (length(worker_id) > 0),
    lease_generation INTEGER NOT NULL CHECK (lease_generation > 0),
    dispatch_state TEXT NOT NULL CHECK (dispatch_state IN (
        'not_dispatched', 'dispatched', 'acknowledged', 'ambiguous'
    )),
    status TEXT NOT NULL CHECK (status IN (
        'running', 'completed', 'failed', 'cancelled', 'abandoned'
    )),
    error_class TEXT,
    error_message TEXT,
    retry_after_at INTEGER,
    started_at INTEGER NOT NULL,
    heartbeat_at INTEGER,
    completed_at INTEGER,
    UNIQUE (activity_id, ordinal),
    UNIQUE (activity_id, lease_generation),
    CHECK (
        status = 'running'
        OR completed_at IS NOT NULL
    )
);

CREATE INDEX activity_attempts_activity_started_at_idx
    ON activity_attempts (activity_id, started_at);

CREATE TRIGGER terminal_activity_attempts_are_immutable
BEFORE UPDATE ON activity_attempts
WHEN OLD.status <> 'running'
BEGIN
    SELECT RAISE(ABORT, 'terminal activity attempts are immutable');
END;
