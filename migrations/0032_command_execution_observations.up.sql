-- What a supervised command produced, and what recovery concluded about it
-- (plan 1047 task 5794).
--
-- Migration 0029 recorded policy lineage, the argument digest, how a command
-- ended, and its timing. It did not record how MUCH the command said, whether
-- either stream was cut short, or what a reconciler later decided. Those are
-- three different questions a reader of this ledger asks, and none of them is
-- answerable from the transcript alone: a transcript can be absent, expired,
-- or truncated by a ceiling that left no trace in the ledger itself.
alter table command_executions
add column standard_output_bytes integer not null default 0 check (standard_output_bytes >= 0);

alter table command_executions
add column standard_error_bytes integer not null default 0 check (standard_error_bytes >= 0);

-- Per stream, because a command can exhaust the ceiling on one and not the
-- other, and "the transcript is short" reads very differently depending on
-- which. Stored rather than derived from the byte counts: the counts record
-- what was KEPT, so a count at the ceiling cannot be told from a command that
-- happened to stop exactly there.
alter table command_executions
add column output_truncated integer not null default 0 check (output_truncated in (0, 1));

alter table command_executions
add column error_truncated integer not null default 0 check (error_truncated in (0, 1));

-- What recovery concluded, in the vocabulary reconciliation already uses
-- (`effect_disposition`, ADR-0045/0046) rather than a second one invented
-- here. NULL means no reconciler has looked at this execution yet, which is
-- different from every conclusion it could reach — including
-- `no_effect_admitted`, which is a positive finding that the command provably
-- never started.
alter table command_executions
add column recovery_resolution text check (
  recovery_resolution is null
  or recovery_resolution in ('no_effect_admitted', 'ambiguous_start', 'unresolved', 'resolved')
);

alter table command_executions
add column recovery_resolved_at integer;

-- A conclusion and the time it was reached travel together: one without the
-- other is a row no reader can date or trust.
create index command_executions_recovery on command_executions (recovery_resolution, started_at);

-- A provisional conclusion may be refined; a PROOF may not be overwritten.
-- `resolved` and `no_effect_admitted` are both proofs — one that the effect
-- happened and one that it provably never started — and replacing either
-- would discard the evidence that established it. `unresolved` and
-- `ambiguous_start` are states of not knowing, so a later reconciler may
-- improve on them.
create trigger command_executions_keep_a_proven_recovery
before update of recovery_resolution on command_executions
when
  old.recovery_resolution in ('resolved', 'no_effect_admitted')
  and new.recovery_resolution is not old.recovery_resolution
begin
  select raise(abort, 'a proven recovery resolution cannot be replaced');
end;
