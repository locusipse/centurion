-- Reverses 0035. The column's CHECK names only itself, so SQLite (3.35+)
-- drops it cleanly. A lease still held for an unconfirmed execution stays
-- held; reverting does not release what the survivor check has not.
alter table command_executions
drop column termination_unconfirmed;
