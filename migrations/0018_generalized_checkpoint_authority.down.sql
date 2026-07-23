drop trigger agent_turn_checkpoints_validate_references;

create trigger agent_turn_checkpoints_validate_references
before insert on agent_turn_checkpoints
when
  exists (
    select 1 from json_each(new.context_references_json) as reference
    where
      reference.type <> 'text'
      or not exists (
        select 1 from agent_turns
        inner join agent_sessions on agent_turns.session_id = agent_sessions.id
        where
          agent_turns.id = new.turn_id
          and agent_sessions.context_snapshot_id = cast(reference.value as text)
      )
  )
  or exists (
    select 1 from json_each(new.entry_references_json) as reference
    where
      reference.type <> 'text'
      or not exists (
        select 1 from console_entries
        where console_entries.id = cast(reference.value as text)
      )
  )
  or exists (
    select 1 from json_each(new.tool_call_references_json) as reference
    where
      reference.type <> 'text'
      or not exists (
        select 1 from tool_calls
        where
          tool_calls.id = cast(reference.value as text) and tool_calls.record_version = 2
          and tool_calls.turn_id = new.turn_id and tool_calls.status in ('tool_succeeded', 'tool_failed')
      )
  )
  or exists (
    select 1 from json_each(new.artifact_references_json) as reference
    where
      reference.type <> 'text'
      or not exists (
        select 1 from artifacts
        inner join agent_turns on artifacts.run_id = agent_turns.run_id
        where artifacts.id = cast(reference.value as text) and agent_turns.id = new.turn_id
      )
  )
begin
  select raise(abort, 'agent turn checkpoint contains non-authoritative references');
end;
