create trigger agent_tool_snapshots_validate_context_principal
before insert on agent_tool_snapshots
when
  new.workspace_id is not null
  and not exists (
    select 1
    from agent_sessions
    inner join agent_context_snapshots on agent_sessions.context_snapshot_id = agent_context_snapshots.id
    inner join console_sessions on agent_context_snapshots.console_session_id = console_sessions.id
    inner join workspace_grants on workspace_grants.id = new.workspace_grant_id
    where
      agent_sessions.id = new.session_id
      and workspace_grants.workspace_id = new.workspace_id
      and console_sessions.owner_principal = workspace_grants.principal
  )
begin
  select raise(abort, 'agent tool snapshot context principal is not authorized');
end;

create trigger agent_tool_snapshot_entries_validate_exact_authority
before insert on agent_tool_snapshot_entries
when
  new.ordinal <> 1
  or new.tool_definition_id <> '019e0000-0000-7000-8000-000000000001'
  or new.definition_sha256 <> '0f8c2b74f6bf751b40a81c8e1251b30004fe17d0c06f0fadcb671cbc28099874'
  or not exists (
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
