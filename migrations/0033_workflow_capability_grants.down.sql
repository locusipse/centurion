-- Reverses 0033. Nothing references the column, and its CHECK names only
-- itself, so SQLite (3.35+) drops it cleanly. Grants are lost with it, which
-- is the point of reverting: every definition returns to host-wide
-- authorization only.
alter table workflow_definitions
drop column capability_grants_json;
