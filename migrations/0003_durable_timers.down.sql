-- Rolls back 0003_durable_timers.up.sql.

drop trigger terminal_durable_timers_are_immutable;
drop index durable_timers_due_idx;
drop index durable_timers_one_pending_per_activity_idx;
drop table durable_timers;
