-- Remove only the additive reconciliation column. No trigger or index references
-- it, so the drop reverses this migration cleanly and preserves every migration
-- 0016 upload row, its declaration, generation, offset, and terminal state.
alter table artifact_uploads drop column commit_object_key;
