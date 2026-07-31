-- A checkpoint may cite assistant output selected into its immutable console
-- history from any completed turn in that same console, not only its own run.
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
        select 1
        from console_entries
        inner join agent_turns on agent_turns.id = new.turn_id
        inner join agent_sessions on agent_turns.session_id = agent_sessions.id
        inner join agent_context_snapshots on agent_sessions.context_snapshot_id = agent_context_snapshots.id
        inner join console_run_links
          on
            agent_context_snapshots.console_session_id = console_run_links.console_session_id
            and agent_turns.run_id = console_run_links.run_id
        where
          console_entries.id = cast(reference.value as text)
          and console_entries.console_session_id = agent_context_snapshots.console_session_id
          and (
            (
              console_entries.kind = 'user_input'
              and exists (
                select 1 from agent_context_snapshot_entries
                where
                  agent_context_snapshot_entries.snapshot_id = agent_context_snapshots.id
                  and agent_context_snapshot_entries.entry_id = console_entries.id
              )
            )
            or (
              console_entries.kind = 'assistant_output'
              and exists (
                select 1 from console_turns
                where
                  console_turns.response_entry_id = console_entries.id
                  and console_turns.console_session_id = agent_context_snapshots.console_session_id
                  and console_turns.status = 'completed'
              )
            )
            or (
              console_entries.kind = 'command_result'
              and exists (
                select 1 from rpc_requests
                where
                  rpc_requests.id = console_entries.rpc_request_id
                  and rpc_requests.status = 'completed'
                  and rpc_requests.response_ref = console_entries.id
              )
            )
          )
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
          and tool_calls.completed_at is not null
      )
  )
  or exists (
    select 1 from json_each(new.artifact_references_json) as reference
    where
      reference.type <> 'text'
      or not exists (
        select 1 from artifacts
        inner join agent_turns on artifacts.run_id = agent_turns.run_id
        where
          artifacts.id = cast(reference.value as text) and agent_turns.id = new.turn_id
          and (artifacts.session_id is null or artifacts.session_id = agent_turns.session_id)
      )
  )
begin
  select raise(abort, 'agent turn checkpoint contains non-authoritative references');
end;
