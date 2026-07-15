-- Rolls back 0005_console_sessions.up.sql. All console transcript, turn, and
-- run-link rows are intentionally lost; workflow runs and the RPC ledger remain.

drop trigger console_turns_validate_terminal_notice;
drop trigger console_turns_validate_response_entry;
drop trigger terminal_console_turns_are_immutable;
drop trigger console_turns_keep_identity;
drop trigger console_turns_validate_admission;
drop index console_turns_session_created_at_idx;
drop index console_turns_one_active_per_session_idx;
drop table console_turns;

drop trigger console_run_links_are_not_deleted;
drop trigger console_run_links_are_not_updated;
drop trigger console_run_links_validate_source_entry;
drop trigger console_run_links_require_open_session;
drop index console_run_links_session_created_at_idx;
drop table console_run_links;

drop trigger console_entries_are_not_deleted;
drop trigger console_entries_are_not_updated;
drop trigger console_entries_advance_session_sequence;
drop trigger console_entries_require_next_sequence;
drop trigger console_entries_validate_rpc_principal;
drop trigger console_entries_reject_closed_submissions;
drop index console_entries_rpc_request_idx;
drop index console_entries_session_commit_key_idx;
drop table console_entries;

drop trigger closed_console_sessions_keep_close_state;
drop index console_sessions_owner_status_updated_at_idx;
drop table console_sessions;
