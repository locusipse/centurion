-- The durable evidence a `conditional_mutation` needs to be *provable* after process loss.
--
-- ADR-0040 makes recovery behaviour a function of tool_calls.effect_class alone, and for
-- 'conditional_mutation' it prescribes an exact procedure: re-read the target through the
-- same handle-relative traversal and compare its digest against a recorded postimage and a
-- recorded preimage. A digest matching the postimage proves the mutation completed; a digest
-- matching the preimage proves it did not take effect and one fenced dispatch may proceed;
-- anything else, including a missing or unreadable file, is ambiguous and fails closed.
--
-- Nothing in the schema as it stands can hold those two digests. tool_calls.arguments_json
-- holds what the model asked for, which is not evidence: it is the request, it says nothing
-- about what the filesystem looked like when the daemon was about to act, and it is not
-- readable as a digest without re-parsing model-supplied JSON during recovery. This table is
-- where the two digests, and the one observation that later decided between them, live.
--
-- THIS IS NOT A SECOND TOOL LEDGER. ADR-0040's boundaries section is explicit that "mutation
-- and execution calls are tool_calls rows under the existing generation-fenced,
-- single-assignment terminal contract", and every structural choice below exists to keep that
-- true rather than to work around it:
--
--   * There is no status column and no lifecycle here. The mutation's state is its call's
--     tool_calls.status, and the four states that machine admits are unchanged.
--   * The recovery worklist is still tool_calls_recovery_idx (0011, rebuilt by 0026), which
--     selects non-terminal calls. Recovery joins *to* this table to decide an item it already
--     found; it never scans this table to discover work.
--   * The outcome of a recovery decision is written to tool_calls, not here. A proven
--     postimage completes the call through the existing terminal single-assignment; a proven
--     preimage advances the call's generation and re-dispatches under the existing fence; an
--     ambiguous observation fails the call. recovery_resolution below records *which
--     observation was made*, which is the evidence for that decision and not a duplicate of it.
--   * Retention is not re-litigated. The row has no retention_status, no audit_hold, and no
--     delete trigger; the foreign key cascades from tool_calls, so mutation evidence lives and
--     dies with exactly the call it is evidence for and inherits 0012's retention contract
--     whole. A second retention lifecycle is the most load-bearing half of "second ledger".
--
-- ORDERING. The row must be durable BEFORE the write, or a crash between the two leaves
-- recovery nothing to read and every interrupted mutation is ambiguous by construction. That
-- ordering is why the workspace_mutations_validate_call trigger admits an insert only while
-- the owning call is still 'tool_pending' or 'tool_dispatched': evidence cannot be back-filled
-- onto a call that already reached a terminal result, which is the one shape that would let a
-- write be described after the fact by whatever the filesystem happened to show. It is also
-- why the store records this in its own committed transaction rather than in the transaction
-- that commits the result -- the file write is not transactional at all, so the only ordering
-- available is "commit, then write".
--
-- NO PATH IS STORED. Only path_sha256, the digest of the normalized relative path. The path
-- itself already has exactly one durable home in tool_calls.arguments_json, where the model
-- put it, and recovery reads it from there to perform the traversal. Storing it twice would
-- create a second copy to redact and a second copy that could disagree. What the digest buys
-- is that this table is projectable into telemetry and operator reconciliation output as a
-- whole row -- see the mutation-telemetry redaction slice -- without any call site having to
-- know which of its columns is sensitive. The digest is a stable correlation key, not a
-- confidentiality control: a relative path inside a known project is guessable, and nothing
-- here claims otherwise.
create table workspace_mutations (
  tool_call_id text not null references tool_calls (id) on delete cascade,
  -- The call generation this evidence was recorded under. Equal to tool_calls.generation at
  -- insert (enforced below), which is what binds this table to the existing fence instead of
  -- introducing a second one. See workspace_mutations_fence_redispatch.
  dispatch_generation integer not null check (dispatch_generation > 0),
  -- Frozen workspace lineage. These are a projection of the owning call's, pinned equal to it
  -- by workspace_mutations_validate_call, not an independent authority record: recovery must
  -- traverse from the root at the exact revision the mutation was admitted against, and it
  -- reads that from the row it is already holding rather than from a join it would have to be
  -- trusted to write correctly.
  workspace_id text not null references workspaces (id) on delete restrict,
  workspace_revision integer not null check (workspace_revision > 0),
  workspace_grant_id text not null references workspace_grants (id) on delete restrict,
  grant_revision integer not null check (grant_revision > 0),
  -- The closed ADR-0040 mutation surface. Deletion is absent deliberately and not for
  -- brevity: a deleted file leaves no digest distinguishing a completed deletion from an
  -- external one, so a delete operation would be unprovable by the exact mechanism this
  -- table exists to provide.
  operation text not null check (operation in ('replace_with_expected_digest', 'create_if_absent')),
  path_sha256 text not null check (
    length(path_sha256) = 64 and path_sha256 = lower(path_sha256)
    and path_sha256 not glob '*[^0-9a-f]*'
  ),
  -- Null means "the target must be absent", which is the only preimage create_if_absent has.
  preimage_sha256 text check (
    preimage_sha256 is null
    or (
      length(preimage_sha256) = 64 and preimage_sha256 = lower(preimage_sha256)
      and preimage_sha256 not glob '*[^0-9a-f]*'
    )
  ),
  -- Never null. Whole-file replacement means the intended content, and therefore its digest,
  -- is known before the write rather than observed after it.
  postimage_sha256 text not null check (
    length(postimage_sha256) = 64 and postimage_sha256 = lower(postimage_sha256)
    and postimage_sha256 not glob '*[^0-9a-f]*'
  ),
  recorded_at integer not null,
  -- The three outcomes ADR-0040 enumerates, and nothing else. Null while no recovery has
  -- observed this row, which is the state every mutation that completed normally stays in
  -- forever: this column is not a status, and its absence does not mean "in flight".
  recovery_resolution text constraint workspace_mutations_resolution_vocabulary check (recovery_resolution in (
    'postimage_proved_complete', 'preimage_proved_unattempted', 'ambiguous'
  )),
  -- What the re-read actually returned. Null means the target was absent or unreadable.
  observed_sha256 text check (
    observed_sha256 is null
    or (
      length(observed_sha256) = 64 and observed_sha256 = lower(observed_sha256)
      and observed_sha256 not glob '*[^0-9a-f]*'
    )
  ),
  resolved_at integer,
  primary key (tool_call_id, dispatch_generation),
  -- The constraints below are NAMED, unlike every other CHECK in this schema. SQLite reports an
  -- unnamed CHECK by its expression text and a named one by its name, and three of these refuse
  -- overlapping shapes of the same UPDATE: a caller who mistypes a resolution trips the
  -- vocabulary rule, one who mismatches observation and resolution trips
  -- workspace_mutations_resolution_follows_observation, and one who claims the benign case
  -- completed trips workspace_mutations_equal_digests_prove_nothing. Without names a refusal
  -- test can only assert that *something* refused, which is how a test that meant to pin one of
  -- them silently pins another. The names are the operator diagnostic too.
  -- The preimage's shape is decided by the operation, so the two cannot disagree. Written over
  -- `operation`, which is NOT NULL, so neither disjunct can evaluate to NULL and pass silently
  -- the way a CHECK over two nullable columns does.
  constraint workspace_mutations_preimage_matches_operation check (
    (operation = 'replace_with_expected_digest' and preimage_sha256 is not null)
    or (operation = 'create_if_absent' and preimage_sha256 is null)
  ),
  -- An observation and the time it was made are one fact. Every operand here is `is`/`is not`
  -- or a comparison against a non-null literal, so the constraint is three-valued nowhere.
  constraint workspace_mutations_observation_accompanies_resolution check (
    (recovery_resolution is null and observed_sha256 is null and resolved_at is null)
    or (recovery_resolution is not null and resolved_at is not null)
  ),
  -- The resolution must be the one the observation supports. `is` is null-safe, which matters
  -- for exactly one case: create_if_absent proved unattempted has a null preimage and a null
  -- observation -- the file is still absent -- and `=` would make that row unrepresentable.
  constraint workspace_mutations_resolution_follows_observation check (
    recovery_resolution is null
    or recovery_resolution = 'ambiguous'
    or (recovery_resolution = 'postimage_proved_complete' and observed_sha256 is postimage_sha256)
    or (recovery_resolution = 'preimage_proved_unattempted' and observed_sha256 is preimage_sha256)
  ),
  -- THE BENIGN CASE, and the only place the schema takes a position a comparison alone would
  -- get wrong. A mutation whose new content equals the current content has a postimage equal
  -- to its preimage, so an interrupted instance of it is undecidable by construction: the
  -- observation matches both recorded digests. ADR-0040 resolves it as unattempted and
  -- re-dispatches, and is explicit that this is the single case separating "exactly-once
  -- observable effect" from "exactly-once execution". The row is legal -- nothing above
  -- forbids equal digests -- but resolving it as proven complete is not, because the
  -- preceding CHECK would otherwise accept it on an observation that proves nothing.
  constraint workspace_mutations_equal_digests_prove_nothing check (
    recovery_resolution is null
    or recovery_resolution <> 'postimage_proved_complete'
    or preimage_sha256 is not postimage_sha256
  )
);

-- Ambiguous rows are the operator-visible reconciliation queue ADR-0040 names. They are a
-- vanishing fraction of rows, so the index is partial; it is the only access path here that
-- is not a lookup by owning call.
create index workspace_mutations_reconciliation_idx
on workspace_mutations (workspace_id, resolved_at)
where recovery_resolution = 'ambiguous';

-- The attachment to tool_calls, enforced rather than assumed. Four things are proved at once:
-- the call exists and is a write-capable conditional mutation, its frozen workspace lineage is
-- what this row claims, its live generation is the one being recorded under, and it has not
-- yet reached a terminal result.
--
-- The last of those is the ordering rule in the header. The first two are what stop this table
-- from becoming an authority in its own right: every value it carries about *who may do what*
-- is required to equal the call's, so it can only ever narrate the call, never contradict it.
create trigger workspace_mutations_validate_call
before insert on workspace_mutations
when
  not exists (
    select 1
    from tool_calls
    where
      tool_calls.id = new.tool_call_id
      and tool_calls.effect_class = 'conditional_mutation'
      and tool_calls.capability = 'filesystem.workspace.write'
      and tool_calls.generation = new.dispatch_generation
      and tool_calls.workspace_id = new.workspace_id
      and tool_calls.workspace_revision = new.workspace_revision
      and tool_calls.workspace_grant_id = new.workspace_grant_id
      and tool_calls.grant_revision = new.grant_revision
      and tool_calls.status in ('tool_pending', 'tool_dispatched')
  )
begin
  select raise(abort, 'workspace mutation does not attach to a live write-capable conditional mutation call');
end;

-- THE FENCE on "one fenced dispatch may proceed". A second evidence row for one call is
-- admitted only when the previous one was resolved 'preimage_proved_unattempted' -- proof that
-- the earlier attempt had no effect -- and only at a strictly newer generation. Combined with
-- the generation equality above, that means the call's own fence must have advanced first, so
-- re-dispatch rides the existing tool_calls generation contract instead of a private counter.
--
-- Re-dispatch is therefore bounded by proof rather than by a count. No attempt ceiling is
-- declared here: ADR-0040 records the attempt-ordinal ceiling as still open, and a number
-- invented in DDL would be a decision this schema has no authority to make. What is closed is
-- every path that does not go through a proof: an unresolved row, an ambiguous row, and a
-- proven-complete row each refuse a successor outright, and a null resolution reaches the
-- abort because `is not` is null-safe where `<>` would yield NULL and let the insert through.
create trigger workspace_mutations_fence_redispatch
before insert on workspace_mutations
when
  exists (
    select 1
    from workspace_mutations as prior
    where
      prior.tool_call_id = new.tool_call_id
      and (
        prior.dispatch_generation >= new.dispatch_generation
        or prior.recovery_resolution is not 'preimage_proved_unattempted'
      )
  )
begin
  select raise(abort, 'workspace mutation re-dispatch requires a proven non-effect at a newer generation');
end;

-- A re-dispatch is the same mutation again, not a new one. The call's arguments are already
-- immutable, so a successor row that changed target or content would be evidence for something
-- the call never asked for. Separate from the fence above so its diagnostic is separate.
create trigger workspace_mutations_redispatch_keeps_target
before insert on workspace_mutations
when
  exists (
    select 1
    from workspace_mutations as prior
    where
      prior.tool_call_id = new.tool_call_id
      and (
        prior.operation is not new.operation
        or prior.path_sha256 is not new.path_sha256
        or prior.preimage_sha256 is not new.preimage_sha256
        or prior.postimage_sha256 is not new.postimage_sha256
      )
  )
begin
  select raise(abort, 'workspace mutation re-dispatch must target the same file with the same digests');
end;

-- Evidence is write-once. The only legal update is assigning a resolution to a row that has
-- none; everything recorded before the write is frozen, and a resolution already assigned
-- cannot be revised, which is the same single-assignment discipline terminal_tool_calls_keep_result
-- applies to the result this evidence supports.
create trigger workspace_mutations_resolution_is_single_assignment
before update on workspace_mutations
when
  old.tool_call_id is not new.tool_call_id or old.dispatch_generation is not new.dispatch_generation
  or old.workspace_id is not new.workspace_id or old.workspace_revision is not new.workspace_revision
  or old.workspace_grant_id is not new.workspace_grant_id or old.grant_revision is not new.grant_revision
  or old.operation is not new.operation or old.path_sha256 is not new.path_sha256
  or old.preimage_sha256 is not new.preimage_sha256 or old.postimage_sha256 is not new.postimage_sha256
  or old.recorded_at is not new.recorded_at
  or old.recovery_resolution is not null
  or new.recovery_resolution is null
begin
  select raise(abort, 'workspace mutation evidence is immutable except for a single recovery resolution');
end;

-- Evidence has no retention lifecycle of its own -- no retention_status, no audit_hold -- and
-- this is what makes that a guarantee rather than an omission. A direct delete is refused
-- while the owning call exists, so evidence cannot be removed from under a call that still
-- claims it. The cascade is unaffected: by the time SQLite fires this trigger for a cascaded
-- delete the parent row is already gone, so the guard sees no call and the row goes with it.
-- That holds with recursive_triggers both off and on -- the guard does not depend on whether
-- the cascade fires triggers at all, only on what it sees if it does.
-- Retention is therefore decided in exactly one place, by 0012's contract on tool_calls.
create trigger workspace_mutations_are_deleted_only_with_their_call
before delete on workspace_mutations
when
  exists (
    select 1
    from tool_calls
    where tool_calls.id = old.tool_call_id
  )
begin
  select raise(abort, 'workspace mutation evidence outlives nothing and is removed only with its tool call');
end;
