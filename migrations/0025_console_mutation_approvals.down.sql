-- Removes the console mutation-consent record.
--
-- Unlike the 0023 and 0024 downgrades this does not need a fail-closed guard, and
-- the asymmetry is the point rather than an oversight. Those downgrades narrow a
-- column that carries *authority*, so discarding a row would remove authority with
-- no audit record and would not round-trip. A consent row carries no authority: it
-- is the second of two independent conditions dispatch requires, and the first --
-- an active grant carrying filesystem.workspace.write -- survives untouched here.
-- Dropping this table therefore removes only permission to proceed, so the
-- downgrade fails closed by construction: on a 0024 database no mutation dispatch
-- can find an approval, so none is admitted.
--
-- The consequence an operator should expect is that a downgrade discards consent
-- rather than preserving it. Re-applying 0025 restores the gate with no approvals,
-- so every console session in flight raises its approval once more. That is the
-- correct direction to lose state in.
drop trigger console_workspace_mutation_approvals_are_not_deleted;
drop trigger console_workspace_mutation_approvals_are_immutable;
drop trigger console_workspace_mutation_approvals_validate_authority;
drop table console_workspace_mutation_approvals;
