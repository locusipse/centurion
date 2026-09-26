-- The capabilities a workflow definition is GRANTED, as opposed to those it
-- declares it uses (`capabilities_json`) (ADR-0068, task 6935).
--
-- A contract can require capabilities, and until now only the host granted
-- them: once `registry::authorize` admitted a contract, every workflow on the
-- host could call it. This column is the per-workflow half. The Lua contract
-- resolver refuses a contract whose required capabilities the running
-- definition does not list here, before any activity row exists.
--
-- Written only by bundle installation, from the manifest's optional
-- `capabilities` array, validated against the gap register's vocabulary.
-- Definitions are immutable (0001's triggers), so a definition's grants are
-- fixed for every run pinned to it, and replay re-resolves against the same
-- answer.
--
-- The default is the empty array, not NULL: every existing definition is
-- granted nothing, and nothing gains authority by upgrade (ADR-0040). Stored
-- as a JSON array of strings, sorted and unique, written by the host only.
alter table workflow_definitions
add column capability_grants_json text not null default '[]' check (
  json_valid(capability_grants_json) and json_type(capability_grants_json) = 'array'
);
