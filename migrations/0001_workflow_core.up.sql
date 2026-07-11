CREATE TABLE workflow_definitions (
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
    name TEXT NOT NULL CHECK (length(name) > 0),
    version INTEGER NOT NULL CHECK (version > 0),
    source TEXT NOT NULL CHECK (length(source) > 0),
    source_sha256 TEXT NOT NULL CHECK (
        length(source_sha256) = 64
        AND source_sha256 = lower(source_sha256)
        AND lower(source_sha256) NOT GLOB '*[^0-9a-f]*'
    ),
    lua_version TEXT NOT NULL CHECK (length(lua_version) > 0),
    engine_version TEXT NOT NULL CHECK (length(engine_version) > 0),
    capabilities_json TEXT NOT NULL DEFAULT '{}' CHECK (json_valid(capabilities_json)),
    default_policy_json TEXT NOT NULL DEFAULT '{}' CHECK (json_valid(default_policy_json)),
    origin TEXT NOT NULL CHECK (origin IN ('builtin', 'file', 'generated', 'imported')),
    created_by_session_id TEXT,
    created_at INTEGER NOT NULL,
    UNIQUE (name, version)
);

CREATE TRIGGER workflow_definitions_are_not_updated
BEFORE UPDATE ON workflow_definitions
BEGIN
    SELECT RAISE(ABORT, 'workflow definitions are immutable');
END;

CREATE TRIGGER workflow_definitions_are_not_deleted
BEFORE DELETE ON workflow_definitions
BEGIN
    SELECT RAISE(ABORT, 'workflow definitions are immutable');
END;

CREATE TABLE workflow_runs (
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
    definition_id TEXT NOT NULL REFERENCES workflow_definitions(id) ON DELETE RESTRICT,
    parent_run_id TEXT REFERENCES workflow_runs(id) ON DELETE RESTRICT,
    root_run_id TEXT NOT NULL REFERENCES workflow_runs(id) ON DELETE RESTRICT,
    continued_from_run_id TEXT REFERENCES workflow_runs(id) ON DELETE RESTRICT,
    history_generation INTEGER NOT NULL DEFAULT 0 CHECK (history_generation >= 0),
    parent_command_key TEXT,
    status TEXT NOT NULL CHECK (status IN (
        'pending',
        'runnable',
        'running',
        'waiting_activity',
        'waiting_retry',
        'waiting_user',
        'paused',
        'suspended',
        'completed',
        'failed',
        'cancelled',
        'nondeterministic'
    )),
    input_json TEXT NOT NULL CHECK (json_valid(input_json)),
    result_json TEXT CHECK (result_json IS NULL OR json_valid(result_json)),
    error_json TEXT CHECK (error_json IS NULL OR json_valid(error_json)),
    policy_snapshot_json TEXT NOT NULL CHECK (json_valid(policy_snapshot_json)),
    budget_snapshot_json TEXT NOT NULL CHECK (json_valid(budget_snapshot_json)),
    auto_resume INTEGER NOT NULL CHECK (auto_resume IN (0, 1)),
    replay_count INTEGER NOT NULL DEFAULT 0 CHECK (replay_count >= 0),
    resume_count INTEGER NOT NULL DEFAULT 0 CHECK (resume_count >= 0),
    last_event_sequence INTEGER NOT NULL DEFAULT 0 CHECK (last_event_sequence >= 0),
    started_at INTEGER,
    suspended_at INTEGER,
    completed_at INTEGER,
    created_at INTEGER NOT NULL,
    updated_at INTEGER NOT NULL,
    CHECK (parent_run_id IS NULL OR parent_run_id <> id),
    CHECK (continued_from_run_id IS NULL OR continued_from_run_id <> id)
);

CREATE INDEX workflow_runs_status_updated_at_idx
    ON workflow_runs (status, updated_at);

CREATE INDEX workflow_runs_root_created_at_idx
    ON workflow_runs (root_run_id, created_at);

CREATE INDEX workflow_runs_parent_created_at_idx
    ON workflow_runs (parent_run_id, created_at);

CREATE TABLE workflow_events (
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
    sequence INTEGER NOT NULL CHECK (sequence > 0),
    event_type TEXT NOT NULL CHECK (length(event_type) > 0),
    command_key TEXT,
    activity_id TEXT,
    causation_event_id TEXT REFERENCES workflow_events(id) ON DELETE RESTRICT,
    correlation_id TEXT NOT NULL CHECK (
        length(correlation_id) = 36
        AND correlation_id = lower(correlation_id)
        AND substr(correlation_id, 9, 1) = '-'
        AND substr(correlation_id, 14, 1) = '-'
        AND substr(correlation_id, 15, 1) = '7'
        AND substr(correlation_id, 19, 1) = '-'
        AND substr(correlation_id, 20, 1) GLOB '[89ab]'
        AND substr(correlation_id, 24, 1) = '-'
        AND length(replace(correlation_id, '-', '')) = 32
        AND replace(correlation_id, '-', '') NOT GLOB '*[^0-9a-f]*'
    ),
    payload_json TEXT NOT NULL CHECK (json_valid(payload_json)),
    created_at INTEGER NOT NULL,
    UNIQUE (run_id, sequence)
);

CREATE INDEX workflow_events_run_created_at_idx
    ON workflow_events (run_id, created_at);

CREATE TRIGGER workflow_events_require_next_sequence
BEFORE INSERT ON workflow_events
FOR EACH ROW
WHEN NEW.sequence <> (
    SELECT last_event_sequence + 1
    FROM workflow_runs
    WHERE id = NEW.run_id
)
BEGIN
    SELECT RAISE(ABORT, 'workflow event sequence is not next');
END;

CREATE TRIGGER workflow_events_advance_run_sequence
AFTER INSERT ON workflow_events
FOR EACH ROW
BEGIN
    UPDATE workflow_runs
    SET last_event_sequence = NEW.sequence
    WHERE id = NEW.run_id;
END;

CREATE TRIGGER workflow_events_are_not_updated
BEFORE UPDATE ON workflow_events
BEGIN
    SELECT RAISE(ABORT, 'workflow events are append-only');
END;

CREATE TRIGGER workflow_events_are_not_deleted
BEFORE DELETE ON workflow_events
BEGIN
    SELECT RAISE(ABORT, 'workflow events are append-only');
END;
