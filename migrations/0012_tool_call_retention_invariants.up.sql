drop trigger tool_calls_validate_transition;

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
