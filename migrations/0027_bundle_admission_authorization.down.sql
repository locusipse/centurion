-- Dropping the trigger discards no recorded row: it is an insert-time fence, so
-- the durable admission evidence 0026's own downgrade guard protects is
-- untouched here. A database that downgrades past 0027 but stops short of 0026
-- keeps every admission it recorded and merely stops enforcing the bundle's
-- authorized-principal set on *new* inserts, which is exactly the pre-0027
-- posture.
drop trigger bundle_run_admissions_validate_bundle_authorization;
