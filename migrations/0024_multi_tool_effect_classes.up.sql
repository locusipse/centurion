-- Widens the tool registry and the tool-call ledger from the single-tool shape
-- migration 0011 pinned, and lifts the single-definition assumption out of the
-- snapshot-entry authority trigger.
--
-- Three literal pins are widened here:
--   tool_definitions.effect_class  (0011:235) -- one literal to the ADR-0040 vocabulary
--   tool_calls.effect_class        (0011:382) -- the same vocabulary, frozen into the call
--   tool_calls.tool_name           (0011:377) -- one literal to a bounded audit string
--
-- Three literal pins are deliberately NOT widened. tool_definitions.capability and
-- tool_calls.capability stay pinned to 'filesystem.workspace.read', and their widening
-- plus its fail-closed downgrade belong to the capability rule tracked separately. Keeping
-- them pinned is what makes this migration safe to land ahead of that work: a definition
-- whose effect class is conditional_mutation or opaque_effect still cannot be registered,
-- because every such tool needs a capability outside the read-only literal. Widening the
-- effect vocabulary therefore adds classification room, not reachable write authority.
--
-- Widening a CHECK requires a table rebuild, and both tables are referenced by foreign keys
-- and named by triggers on other tables, so this uses the checked deferred foreign-key
-- rebuild pattern of migrations 0015, 0020, and 0023. The runner validates
-- pragma_foreign_key_check and clears the transient deferred counter before committing.
--
-- Schema presence alone grants nothing new. No producer writes any effect class other than
-- idempotent_read, no tool other than workspace.read_file.v1 is compiled or advertised, and
-- the read path in src/lib/store/store.cpp still rejects any effect class it does not know.
pragma defer_foreign_keys = on;

drop trigger tool_definitions_are_immutable;
drop trigger tool_definitions_are_not_deleted;

create table tool_definitions_next (
  id text primary key not null check (
    length(id) = 36 and id = lower(id) and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-' and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-' and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-' and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  name text not null,
  version integer not null check (version > 0),
  -- The closed ADR-0040 vocabulary, pinned in DDL on the same reasoning migration 0023 used
  -- for the capability vocabulary, which applies more strongly here. Effect class is not a
  -- label: recovery behavior is derived mechanically from it, and the three values select
  -- three different answers to "may an interrupted dispatch be repeated" -- fail closed,
  -- repeat only under digest proof, never repeat. A typo would land on an immutable row and
  -- be read back as an unrecognized class by a recovery path that has no fourth branch, so
  -- refusing the write is strictly better than discovering it during reconciliation.
  -- Adding a fourth class therefore requires a migration, which is the intended cost.
  effect_class text not null check (effect_class in ('idempotent_read', 'conditional_mutation', 'opaque_effect')),
  -- Deliberately still the single read-only literal; see the header note.
  capability text not null check (capability = 'filesystem.workspace.read'),
  arguments_schema_json text not null check (json_valid(arguments_schema_json)),
  result_schema_json text not null check (json_valid(result_schema_json)),
  implementation_version text not null check (length(implementation_version) between 1 and 128),
  definition_sha256 text not null check (
    length(definition_sha256) = 64 and definition_sha256 = lower(definition_sha256)
    and definition_sha256 not glob '*[^0-9a-f]*'
  ),
  limits_json text not null check (json_valid(limits_json)),
  created_at integer not null,
  unique (name, version),
  unique (id, definition_sha256)
);

insert into tool_definitions_next (
  id, name, version, effect_class, capability, arguments_schema_json, result_schema_json,
  implementation_version, definition_sha256, limits_json, created_at
)
select
  id,
  name,
  version,
  effect_class,
  capability,
  arguments_schema_json,
  result_schema_json,
  implementation_version,
  definition_sha256,
  limits_json,
  created_at
from tool_definitions;

drop table tool_definitions;

-- tool_definitions is named by tool_calls_validate_lineage, a trigger on another table, so a
-- modern ALTER TABLE RENAME would reparse that trigger against a tool_definitions that does not
-- exist between the drop above and the rename below and fail. See the same note in
-- 0023_grant_capability_sets.up.sql and the rule in migrations/README.md: the stored DDL keeps
-- the quoted name, which is textual only.
pragma legacy_alter_table = on;
alter table tool_definitions_next rename to tool_definitions;
pragma legacy_alter_table = off;

create trigger tool_definitions_are_immutable before update on tool_definitions
begin
  select raise(abort, 'tool definitions are immutable');
end;

create trigger tool_definitions_are_not_deleted before delete on tool_definitions
begin
  select raise(abort, 'tool definitions are durable compiled evidence');
end;

drop trigger tool_calls_validate_lineage;
drop trigger tool_calls_validate_generalized_lineage;
drop trigger tool_calls_frozen_fields_are_immutable;
drop trigger tool_calls_generalized_fields_are_immutable;
drop trigger tool_calls_validate_transition;
drop trigger tool_calls_validate_retention_update;
drop trigger terminal_tool_calls_keep_result;
drop trigger tool_calls_require_explicit_retention_delete;
drop index tool_calls_recovery_idx;
drop index tool_calls_retention_idx;
drop index tool_calls_turn_batch_position_idx;

create table tool_calls_next (
  id text primary key not null check (
    length(id) = 36 and id = lower(id) and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-' and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-' and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-' and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  session_id text not null references agent_sessions (id) on delete restrict,
  model_attempt_id text not null references model_attempts (id) on delete restrict,
  call_key text not null check (length(call_key) between 1 and 512),
  tool_definition_id text not null references tool_definitions (id) on delete restrict,
  tool_snapshot_id text not null references agent_tool_snapshots (id) on delete restrict,
  -- A bounded audit string rather than a vocabulary, which is the opposite of the choice made
  -- for effect_class one column down, and deliberately so. tool_name is a denormalized frozen
  -- copy of tool_definitions.name; the register of which tools exist is the registry, not this
  -- DDL, so pinning a name list here would duplicate that register and demand a migration per
  -- tool. Its value is not left unchecked either: tool_calls_validate_lineage requires equality
  -- against the referenced definition's name, so the authority for the value is the joined
  -- definition and this bound is the backstop that survives a narrowed trigger. Recovery routes
  -- on tool_definition_id and reads tool_name for legibility, so no recovery branch is selected
  -- by this text. The bound is 128 bytes, matching implementation_version; tool_definitions.name
  -- carries no bound of its own, so a longer registered name would be uncallable -- a narrowing
  -- of the pre-existing asymmetry, in which every name but one was already uncallable.
  tool_name text not null check (length(tool_name) between 1 and 128),
  workspace_id text not null references workspaces (id) on delete restrict,
  workspace_revision integer not null check (workspace_revision > 0),
  workspace_grant_id text not null references workspace_grants (id) on delete restrict,
  grant_revision integer not null check (grant_revision > 0),
  -- The same closed vocabulary as tool_definitions.effect_class, frozen into the call at
  -- admission. tool_calls_validate_lineage additionally requires it to equal the definition's.
  effect_class text not null check (effect_class in ('idempotent_read', 'conditional_mutation', 'opaque_effect')),
  -- Deliberately still the single read-only literal; see the header note.
  capability text not null check (capability = 'filesystem.workspace.read'),
  status text not null check (status in (
    'tool_call_accepted', 'tool_pending', 'tool_dispatched', 'tool_succeeded', 'tool_failed'
  )),
  arguments_json text not null check (json_valid(arguments_json) and length(cast(arguments_json as blob)) <= 16384),
  arguments_sha256 text not null check (
    length(arguments_sha256) = 64 and arguments_sha256 = lower(arguments_sha256)
    and arguments_sha256 not glob '*[^0-9a-f]*'
  ),
  generation integer not null default 1 check (generation > 0),
  provider_call_id text check (provider_call_id is null or length(provider_call_id) between 1 and 512),
  dispatch_evidence_json text check (dispatch_evidence_json is null or json_valid(dispatch_evidence_json)),
  result_json text check (result_json is null or (json_valid(result_json) and length(cast(result_json as blob)) <= 393216)),
  result_sha256 text check (
    result_sha256 is null
    or (
      length(result_sha256) = 64 and result_sha256 = lower(result_sha256)
      and result_sha256 not glob '*[^0-9a-f]*'
    )
  ),
  error_json text check (error_json is null or (json_valid(error_json) and length(cast(error_json as blob)) <= 16384)),
  authorization_json text not null check (json_valid(authorization_json)),
  reconciliation_policy_json text not null check (json_valid(reconciliation_policy_json)),
  retention_status text not null default 'retained' check (retention_status in ('retained', 'archive_eligible', 'archived')),
  audit_hold integer not null default 0 check (audit_hold in (0, 1)),
  started_at integer not null,
  completed_at integer,
  -- Migration 0016 added these five by ALTER TABLE, and its downgrade drops them by name in
  -- reverse order. They are declared last, in that same order, so the downgrade path is
  -- unchanged by this rebuild.
  record_version integer not null default 1 check (record_version in (1, 2)),
  turn_id text references agent_turns (id) on delete restrict,
  input_checkpoint_id text references agent_turn_checkpoints (id) on delete restrict,
  batch_ordinal integer check (batch_ordinal > 0),
  batch_position integer check (batch_position > 0),
  unique (session_id, call_key),
  check (
    (
      status in ('tool_call_accepted', 'tool_pending') and dispatch_evidence_json is null
      and result_json is null and result_sha256 is null and error_json is null and completed_at is null
    )
    or (
      status = 'tool_dispatched' and dispatch_evidence_json is not null
      and result_json is null and result_sha256 is null and error_json is null and completed_at is null
    )
    or (
      status = 'tool_succeeded' and dispatch_evidence_json is not null
      and result_json is not null and result_sha256 is not null and error_json is null and completed_at is not null
    )
    or (
      status = 'tool_failed' and result_json is null and result_sha256 is null
      and error_json is not null and completed_at is not null
    )
  )
);

insert into tool_calls_next (
  id, session_id, model_attempt_id, call_key, tool_definition_id, tool_snapshot_id, tool_name,
  workspace_id, workspace_revision, workspace_grant_id, grant_revision, effect_class, capability,
  status, arguments_json, arguments_sha256, generation, provider_call_id, dispatch_evidence_json,
  result_json, result_sha256, error_json, authorization_json, reconciliation_policy_json,
  retention_status, audit_hold, started_at, completed_at, record_version, turn_id,
  input_checkpoint_id, batch_ordinal, batch_position
)
select
  id,
  session_id,
  model_attempt_id,
  call_key,
  tool_definition_id,
  tool_snapshot_id,
  tool_name,
  workspace_id,
  workspace_revision,
  workspace_grant_id,
  grant_revision,
  effect_class,
  capability,
  status,
  arguments_json,
  arguments_sha256,
  generation,
  provider_call_id,
  dispatch_evidence_json,
  result_json,
  result_sha256,
  error_json,
  authorization_json,
  reconciliation_policy_json,
  retention_status,
  audit_hold,
  started_at,
  completed_at,
  record_version,
  turn_id,
  input_checkpoint_id,
  batch_ordinal,
  batch_position
from tool_calls;

drop table tool_calls;

-- tool_calls is named by workspaces_fence_active_tool_calls and by
-- tool_call_attempts_require_next_ordinal, both triggers on other tables, so the same legacy
-- rename applies here as above.
pragma legacy_alter_table = on;
alter table tool_calls_next rename to tool_calls;
pragma legacy_alter_table = off;

create index tool_calls_recovery_idx on tool_calls (status, started_at, id)
where status not in ('tool_succeeded', 'tool_failed');
create index tool_calls_retention_idx on tool_calls (retention_status, audit_hold, completed_at)
where status in ('tool_succeeded', 'tool_failed');
create unique index tool_calls_turn_batch_position_idx
on tool_calls (turn_id, batch_ordinal, batch_position)
where record_version = 2;

create trigger tool_calls_validate_lineage
before insert on tool_calls
when
  not exists (
    select 1
    from model_attempts
    inner join agent_tool_snapshots on agent_tool_snapshots.id = new.tool_snapshot_id
    inner join agent_tool_snapshot_entries
      on agent_tool_snapshots.id = agent_tool_snapshot_entries.snapshot_id
    inner join tool_definitions on tool_definitions.id = new.tool_definition_id
    inner join workspace_grants on workspace_grants.id = new.workspace_grant_id
    where
      model_attempts.id = new.model_attempt_id and model_attempts.session_id = new.session_id
      and agent_tool_snapshots.session_id = new.session_id
      and agent_tool_snapshots.workspace_id = new.workspace_id
      and agent_tool_snapshots.workspace_revision = new.workspace_revision
      and agent_tool_snapshots.workspace_grant_id = new.workspace_grant_id
      and agent_tool_snapshots.grant_revision = new.grant_revision
      and agent_tool_snapshot_entries.tool_definition_id = new.tool_definition_id
      and tool_definitions.name = new.tool_name and tool_definitions.effect_class = new.effect_class
      and tool_definitions.capability = new.capability and workspace_grants.workspace_id = new.workspace_id
  )
begin
  select raise(abort, 'tool call has invalid agent, definition, or workspace lineage');
end;

create trigger tool_calls_validate_generalized_lineage
before insert on tool_calls
when
  (new.record_version = 1 and (
    new.turn_id is not null or new.input_checkpoint_id is not null
    or new.batch_ordinal is not null or new.batch_position is not null
  ))
  or (new.record_version = 2 and (
    new.turn_id is null or new.input_checkpoint_id is null
    or new.batch_ordinal is null or new.batch_position is null
    or not exists (
      select 1 from agent_turn_checkpoints
      where
        agent_turn_checkpoints.id = new.input_checkpoint_id
        and agent_turn_checkpoints.turn_id = new.turn_id
    )
    or not exists (
      select 1 from model_attempts
      where
        model_attempts.id = new.model_attempt_id and model_attempts.turn_id = new.turn_id
        and model_attempts.record_version = 2
    )
  ))
begin
  select raise(abort, 'tool call version and generalized lineage disagree');
end;

create trigger tool_calls_frozen_fields_are_immutable
before update on tool_calls
when
  old.id is not new.id or old.session_id is not new.session_id or old.model_attempt_id is not new.model_attempt_id
  or old.call_key is not new.call_key or old.tool_definition_id is not new.tool_definition_id
  or old.tool_snapshot_id is not new.tool_snapshot_id or old.tool_name is not new.tool_name
  or old.workspace_id is not new.workspace_id or old.workspace_revision is not new.workspace_revision
  or old.workspace_grant_id is not new.workspace_grant_id or old.grant_revision is not new.grant_revision
  or old.effect_class is not new.effect_class or old.capability is not new.capability
  or old.arguments_json is not new.arguments_json or old.arguments_sha256 is not new.arguments_sha256
  or old.provider_call_id is not new.provider_call_id or old.authorization_json is not new.authorization_json
  or old.reconciliation_policy_json is not new.reconciliation_policy_json or old.started_at is not new.started_at
begin
  select raise(abort, 'tool call identity and authority are immutable');
end;

create trigger tool_calls_generalized_fields_are_immutable
before update on tool_calls
when
  old.record_version is not new.record_version or old.turn_id is not new.turn_id
  or old.input_checkpoint_id is not new.input_checkpoint_id
  or old.batch_ordinal is not new.batch_ordinal or old.batch_position is not new.batch_position
begin
  select raise(abort, 'tool call generalized lineage is immutable');
end;

create trigger tool_calls_validate_transition
before update on tool_calls
when
  new.generation < old.generation
  or not (
    (old.status = 'tool_call_accepted' and new.status in ('tool_pending', 'tool_failed'))
    or (old.status = 'tool_pending' and new.status in ('tool_dispatched', 'tool_failed'))
    or (old.status = 'tool_dispatched' and new.status in ('tool_succeeded', 'tool_failed'))
    or old.status = new.status
  )
begin
  select raise(abort, 'illegal tool call transition or stale generation');
end;

create trigger tool_calls_validate_retention_update
before update on tool_calls
when
  (new.retention_status = 'archived' and new.audit_hold <> 0)
  or (
    old.retention_status is not new.retention_status
    and (
      old.status not in ('tool_succeeded', 'tool_failed')
      or old.audit_hold <> 0
      or exists (
        select 1
        from agent_sessions
        inner join workflow_runs as owning_run on agent_sessions.run_id = owning_run.id
        inner join workflow_runs as root_run on owning_run.root_run_id = root_run.id
        where
          agent_sessions.id = old.session_id
          and (
            agent_sessions.status = 'running'
            or owning_run.status not in ('completed', 'failed', 'cancelled', 'nondeterministic')
            or root_run.status not in ('completed', 'failed', 'cancelled', 'nondeterministic')
          )
      )
      or not (
        (old.retention_status = 'retained' and new.retention_status = 'archive_eligible')
        or (old.retention_status = 'archive_eligible' and new.retention_status = 'archived')
      )
    )
  )
  or (
    old.audit_hold is not new.audit_hold
    and old.status not in ('tool_succeeded', 'tool_failed')
  )
begin
  select raise(abort, 'tool call retention transition is protected or illegal');
end;

create trigger terminal_tool_calls_keep_result
before update on tool_calls
when
  old.status in ('tool_succeeded', 'tool_failed')
  and (
    new.status is not old.status or new.generation is not old.generation
    or new.dispatch_evidence_json is not old.dispatch_evidence_json
    or new.result_json is not old.result_json or new.result_sha256 is not old.result_sha256
    or new.error_json is not old.error_json or new.completed_at is not old.completed_at
  )
begin
  select raise(abort, 'terminal tool result is immutable');
end;

create trigger tool_calls_require_explicit_retention_delete
before delete on tool_calls
when old.retention_status <> 'archived' or old.audit_hold <> 0
begin
  select raise(abort, 'tool call is protected by retention lineage');
end;

-- Lifts the single-definition assumption out of the snapshot-entry guard. Migration 0013
-- introduced it and 0014 recreated it unchanged; both pinned ordinal 1, one definition id, and
-- one definition digest, which is the schema's statement that a snapshot holds exactly one
-- known tool. The three literal disjuncts are dropped and nothing replaces them, because each
-- already has a structural enforcer that survives:
--   ordinal density -- agent_tool_snapshot_entries_require_next_ordinal requires the next
--     ordinal, so entries stay dense from 1 whether there are one or many
--   definition and digest -- the composite foreign key on (tool_definition_id,
--     definition_sha256) already requires the pair to name a registered definition at its
--     exact recorded digest
-- The exact-authority half is retained verbatim: the entry's parent snapshot must still sit
-- beneath an active workspace at the frozen revision and an active unexpired grant at the
-- frozen revision, owned by the same principal as the session's context console. The trigger
-- keeps its name because that half is what the name describes and what it still enforces.
--
-- This does not make a second tool presentable. The registry admits no definition outside the
-- read-only capability, so the only definition a snapshot can name is still the compiled read
-- tool; what changes is that the schema no longer hard-codes which one that is.
drop trigger agent_tool_snapshot_entries_validate_exact_authority;

create trigger agent_tool_snapshot_entries_validate_exact_authority
before insert on agent_tool_snapshot_entries
when
  not exists (
    select 1
    from agent_tool_snapshots
    inner join agent_sessions on agent_tool_snapshots.session_id = agent_sessions.id
    inner join agent_context_snapshots on agent_sessions.context_snapshot_id = agent_context_snapshots.id
    inner join console_sessions on agent_context_snapshots.console_session_id = console_sessions.id
    inner join workspace_grants on agent_tool_snapshots.workspace_grant_id = workspace_grants.id
    inner join workspaces on agent_tool_snapshots.workspace_id = workspaces.id
    where
      agent_tool_snapshots.id = new.snapshot_id
      and agent_tool_snapshots.workspace_id is not null
      and workspaces.revision = agent_tool_snapshots.workspace_revision
      and workspaces.status = 'active'
      and workspace_grants.workspace_id = agent_tool_snapshots.workspace_id
      and workspace_grants.revision = agent_tool_snapshots.grant_revision
      and workspace_grants.status = 'active'
      and console_sessions.owner_principal = workspace_grants.principal
      and (workspace_grants.expires_at is null or workspace_grants.expires_at > agent_tool_snapshots.created_at)
  )
begin
  select raise(abort, 'agent tool snapshot entry lacks exact authorized lineage');
end;
