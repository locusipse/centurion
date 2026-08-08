-- Durable record of human consent to file mutation, per ADR-0040's session-level
-- mutation default. A grant makes mutation *authorized*; this table records that a
-- human *consented* to it. The two are independent, and dispatch requires both.
--
-- The subject is the console session, not the agent session. A console session is
-- the identity a human actually occupies and is already what selects the workspace
-- (console_session_workspaces, 0011:126), so consent and selection share a subject
-- instead of being correlated across two tables. Binding to agent_sessions would
-- re-prompt on every agent run inside one sitting, which trains approval-fatigue
-- clicking -- a security failure mode of its own.
--
-- This is deliberately not an `interactions` row. That table is a workflow run's
-- deterministic command journal: run_id is not null and references workflow_runs,
-- requested_event_sequence must name a workflow event in the same run, and
-- interactions_one_pending_per_run_idx admits one pending row per run. Console
-- consent has no run, no event sequence, and outlives every run in its sitting, so
-- hosting it there would mean making run_id nullable and loosening
-- workflow_events_validate_interaction -- weakening replay determinism to store a
-- non-replay fact.
create table console_workspace_mutation_approvals (
  console_session_id text not null references console_sessions (id) on delete restrict,
  workspace_id text not null references workspaces (id) on delete restrict,
  workspace_grant_id text not null,
  grant_revision integer not null check (grant_revision > 0),
  approved_at integer not null,
  -- The authority generation is part of the key rather than a mutable column, which
  -- is what makes consent append-only. Revoking and re-granting advances the grant
  -- revision, so the prior row stops matching and the next mutation raises again:
  -- consent does not survive a change in the authority it was given against. Keying
  -- on console_session_id and workspace_id together is the whole of requirements 3
  -- and 5 -- a new console session and a second workspace each miss every existing
  -- row, so neither can inherit another's consent.
  primary key (console_session_id, workspace_id, workspace_grant_id, grant_revision),
  foreign key (workspace_grant_id, workspace_id) references workspace_grants (id, workspace_id) on delete restrict
);

-- Recording consent re-proves the authority it is consent to, so an approval that
-- arrives after revocation cannot be stored at all. This is the record-side half of
-- the fail-closed pair; the dispatch-side half re-proves the same facts again at
-- execution time, because a live approval is not authority.
--
-- Unlike the 0023 capability-set trigger, no JSON call here needs a validity
-- wrapper. That trigger screens a NEW value the column CHECK has not seen yet;
-- every scopes_json this one reads belongs to a committed workspace_grants row
-- whose CHECK already proved it well-formed.
create trigger console_workspace_mutation_approvals_validate_authority
before insert on console_workspace_mutation_approvals
when
  not exists (
    select 1
    from console_sessions
    inner join console_session_workspaces
      on console_sessions.id = console_session_workspaces.console_session_id
    inner join workspace_grants on workspace_grants.id = new.workspace_grant_id
    where
      console_sessions.id = new.console_session_id and console_sessions.status = 'open'
      and console_session_workspaces.workspace_id = new.workspace_id
      and console_session_workspaces.released_at is null
      and console_session_workspaces.workspace_grant_id = new.workspace_grant_id
      and console_session_workspaces.grant_revision = new.grant_revision
      and workspace_grants.workspace_id = new.workspace_id
      and workspace_grants.principal = console_sessions.owner_principal
      and workspace_grants.status = 'active' and workspace_grants.revision = new.grant_revision
      and (workspace_grants.expires_at is null or workspace_grants.expires_at > new.approved_at)
      and exists (
        select 1 from json_each(workspace_grants.scopes_json) as capability
        where capability.value = 'filesystem.workspace.write'
      )
  )
begin
  select raise(abort, 'console workspace mutation approval is not authorized');
end;

create trigger console_workspace_mutation_approvals_are_immutable
before update on console_workspace_mutation_approvals
begin
  select raise(abort, 'console workspace mutation approvals are immutable');
end;

create trigger console_workspace_mutation_approvals_are_not_deleted
before delete on console_workspace_mutation_approvals
begin
  select raise(abort, 'console workspace mutation approvals are durable consent history');
end;
