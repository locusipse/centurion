-- Reverses 0030. The index goes before the column it covers.
--
-- SQLite can drop a column since 3.35, and the runner's foreign-key check runs
-- against the result; nothing references this column, so the drop is clean.
drop index command_executions_network;

alter table command_executions
drop column network_access;
