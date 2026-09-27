-- An execution whose force termination could not be confirmed keeps its
-- workspace lease (decision 1153, task 6940).
--
-- The supervisor reports `unconfirmed` when, after SIGKILL, something of the
-- process group may still exist. Recording that outcome used to release the
-- lease in the same transaction as every other ending, so a second command
-- could enter a workspace a survivor might still be writing to. The flag
-- keeps the row's real terminal class (the child DID end, by deadline,
-- cancellation or signal) and says the group's end is unproven:
-- `command_execution_repository::finish` leaves the lease in place, and only
-- the survivor check releases it (`release_unconfirmed`).
--
-- A flag rather than a new `terminal_class` value: adding a value means
-- rebuilding the table under its CHECK, which SQLite allows only with foreign
-- keys off, outside the transaction every migration runs in, and
-- `workspace_execution_leases` references this table. The default is 0, so
-- every existing row reads as confirmed, which is what finishing it assumed.
alter table command_executions
add column termination_unconfirmed integer not null default 0 check (termination_unconfirmed in (0, 1));
