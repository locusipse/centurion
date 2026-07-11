-- Rolls back 0002_activities.up.sql.

drop trigger terminal_activity_attempts_are_immutable;
drop index activity_attempts_activity_started_at_idx;
drop table activity_attempts;

drop trigger completed_activities_are_immutable;
drop index activities_run_created_at_idx;
drop index activities_expired_lease_idx;
drop index activities_ready_idx;
drop table activities;
