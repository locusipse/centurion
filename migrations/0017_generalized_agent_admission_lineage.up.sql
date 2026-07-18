drop trigger agent_context_snapshots_validate_lineage;

create trigger agent_context_snapshots_validate_lineage
before insert on agent_context_snapshots
when
  (
    new.context_kind = 'interactive_turn'
    and not exists (
      select 1
      from console_turns
      inner join activities on activities.id = new.activity_id
      where
        console_turns.id = new.turn_id
        and console_turns.console_session_id = new.console_session_id
        and console_turns.run_id = new.run_id
        and activities.run_id = new.run_id
        and activities.activity_type = 'agent.run'
        and activities.command_key = 'interactive.chat.turn.agent'
    )
  )
  or
  (
    new.context_kind = 'workflow_run'
    and not exists (
      select 1
      from console_run_links
      inner join console_entries on console_run_links.source_entry_id = console_entries.id
      inner join activities on activities.id = new.activity_id
      inner join workflow_runs on activities.run_id = workflow_runs.id
      inner join workflow_definitions on workflow_runs.definition_id = workflow_definitions.id
      where
        console_run_links.console_session_id = new.console_session_id
        and console_run_links.run_id = new.run_id
        and console_run_links.relationship = 'workflow_command'
        and console_entries.console_session_id = new.console_session_id
        and console_entries.kind = 'command_request'
        and activities.run_id = new.run_id
        and activities.activity_type = 'agent.run'
        and activities.command_key = 'workflow.agent.run'
        and activities.input_sha256 = new.workflow_input_sha256
        and (
          (
            workflow_definitions.id = '00000000-0000-7000-8000-0000000000c2'
            and workflow_definitions.version = 1
          )
          or
          (
            workflow_definitions.id = '00000000-0000-7000-8000-0000000000c5'
            and workflow_definitions.version = 2
          )
        )
        and workflow_definitions.source_sha256 = '1b89b8e961738419c3e26b2ec74683d95ed22d67a18f59425f655bc17242b447'
        and lower(hex(cast(workflow_definitions.source as blob)))
        = '6c6f63616c20726573756c74203d20776f726b666c6f772e6163746976697479280a202022776f72'
        || '6b666c6f772e6167656e742e72756e222c0a2020226167656e742e72756e222c0a2020776f726b66'
        || '6c6f772e696e70757428290a290a776f726b666c6f772e636f6d706c65746528726573756c74290a'
    )
  )
begin
  select raise(abort, 'agent context snapshot has invalid console, run, or activity lineage');
end;
