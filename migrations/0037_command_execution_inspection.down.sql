-- Reverses 0037. Each column's CHECK names only itself, so SQLite (3.35+)
-- drops them cleanly; inspection loses the model and staged transcript key,
-- and nothing else reads them.
alter table command_executions
drop column transcript_staged_key;

alter table command_executions
drop column model;
