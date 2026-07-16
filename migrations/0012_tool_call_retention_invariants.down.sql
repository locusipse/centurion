drop trigger tool_calls_validate_retention_update;
drop trigger tool_calls_validate_transition;

create trigger tool_calls_validate_transition
before update on tool_calls
when
  new.generation < old.generation
  or not (
    (old.status = 'tool_call_accepted' and new.status in ('tool_pending', 'tool_failed'))
    or (old.status = 'tool_pending' and new.status in ('tool_dispatched', 'tool_failed'))
    or (old.status = 'tool_dispatched' and new.status in ('tool_succeeded', 'tool_failed'))
    or (old.status = new.status and new.status not in ('tool_succeeded', 'tool_failed'))
  )
begin
  select raise(abort, 'illegal tool call transition or stale generation');
end;
