DROP TRIGGER terminal_activity_attempts_are_immutable;
DROP INDEX activity_attempts_activity_started_at_idx;
DROP TABLE activity_attempts;

DROP TRIGGER completed_activities_are_immutable;
DROP INDEX activities_run_created_at_idx;
DROP INDEX activities_expired_lease_idx;
DROP INDEX activities_ready_idx;
DROP TABLE activities;
