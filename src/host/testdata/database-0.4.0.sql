PRAGMA foreign_keys=OFF;
BEGIN TRANSACTION;
CREATE TABLE _engine_migrations (
    version BIGINT PRIMARY KEY,
    description TEXT NOT NULL,
    installed_on TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
    success BOOLEAN NOT NULL,
    checksum BLOB NOT NULL,
    execution_time BIGINT NOT NULL
);
INSERT INTO "_engine_migrations" VALUES(1,'engine core','2026-12-30 20:55:04',1,X'94FCA926662C8410D27E718E28CD919F89DAEB21C8825CCE885B16FF9F0C4A165FCBBB9D1854D576C36E9BCDCE125276',4231042);
INSERT INTO "_engine_migrations" VALUES(2,'evaluation leases','2026-12-30 20:55:04',1,X'BBADFC5F29D282C99C5AF07F89BDED46CC57B1F8F4367F9CA111E10E5B5A2D82CD950DBEA24859F0EE08096D0BA411F6',3529000);
INSERT INTO "_engine_migrations" VALUES(3,'child workflows','2026-12-30 20:55:04',1,X'61E53FD3816F839BD73F31D3C8CFEC6D603039EB3D3F2B13C38849FDBB41EA7263FD31182D59EEAC2E5A4507F70FD9D8',33281625);
INSERT INTO "_engine_migrations" VALUES(4,'activity timeouts','2026-12-30 20:55:04',1,X'E3F1A77965D21374F9184801E441C5E859531F567D6DA8414076A09BEFBC94FDBC039A5D2BAB0261653D60BF39A53CB0',129916);
INSERT INTO "_engine_migrations" VALUES(5,'durable timers','2026-12-30 20:55:04',1,X'664C24B0BE036C87A31224D94611824EFC61B7186A3AC6175E49233A9BC9A8AF0C6F12C9FE48CF12C0A87F0F73CAEEA5',11586625);
INSERT INTO "_engine_migrations" VALUES(6,'signals','2026-12-30 20:55:04',1,X'D80FB6A17B995AA4BB5FB158613AC2FC44AC29EB4EB9D753AC94B2AA731B7CE2474A398195F16D73FABC75440EB3A6CC',11453625);
INSERT INTO "_engine_migrations" VALUES(7,'resource reservation overruns','2026-12-30 20:55:04',1,X'936F0ABDB53703C25BCD757EF5D615BE1F4D082733D6E905D17281F22A095726AD6190552BE8D116D4908332495198BC',7566750);
INSERT INTO "_engine_migrations" VALUES(8,'capability grants','2026-12-30 20:55:04',1,X'44671FA35F596C3D2D5FC2A2644EB52805E114DFE65DDA10C62A0BB792F2E1667D0107CD45D42A6F3B4DE0B49E234EC8',263875);
INSERT INTO "_engine_migrations" VALUES(9,'lua modules','2026-12-30 20:55:04',1,X'4080F696E8E8F4B3F4E20DC51B6F6F48A993A030C37B61507BBCCFF84D0899623E231C3C9E8AC83340A0094E32BF59B4',289708);
INSERT INTO "_engine_migrations" VALUES(10,'effect log','2026-12-30 20:55:04',1,X'28E2C81CB9FB1344F470BBB0399AA2E985459A3C53D2A10A1F7E68E8260E867FC2EE023507EB96AA90FF1C2118935960',538625);
INSERT INTO "_engine_migrations" VALUES(11,'lua activities','2026-12-30 20:55:04',1,X'4ECD59779F5C59B0F3974629A5B08707CF3F3B5E13652A85A03287AB7BB904D6FDCAE66434D99D14C1A38F53A94E3563',387375);
INSERT INTO "_engine_migrations" VALUES(12,'child grants','2026-12-30 20:55:04',1,X'681AA9B68779C38158E1A8D1C82D9465FD373C024CD9F22622718FB7C8509E40D419498B9DC2F3502FFB514CAA49E182',1156833);
INSERT INTO "_engine_migrations" VALUES(13,'pools','2026-12-30 20:55:04',1,X'5A9858702917F90EC839479621BA413EF52436461C4D22D4053C370260A37318B024A32BDE6520DDD8D53E3D069DF17F',2620500);
CREATE TABLE activities (
  id text primary key not null check (
    length(id) = 36
    and id = lower(id)
    and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-'
    and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-'
    and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-'
    and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  run_id text not null references workflow_runs (id) on delete restrict,
  command_key text not null check (length(command_key) > 0),
  activity_type text not null check (length(activity_type) > 0),
  effect_class text not null check (effect_class in (
    'pure', 'idempotent', 'reconcilable', 'at_most_once', 'unsafe'
  )),
  idempotency_key text,
  reconciliation_policy_json text not null check (json_valid(reconciliation_policy_json)),
  late_result_policy_json text not null check (json_valid(late_result_policy_json)),
  status text not null check (status in (
    'pending',
    'running',
    'waiting_retry',
    'waiting_user',
    'completed',
    'failed',
    'cancelled',
    'abandoned',
    'reconciliation_required'
  )),
  input_json text not null check (json_valid(input_json)),
  input_sha256 text not null check (
    length(input_sha256) = 64
    and input_sha256 = lower(input_sha256)
    and input_sha256 not glob '*[^0-9a-f]*'
  ),
  result_json text check (result_json is null or json_valid(result_json)),
  error_json text check (error_json is null or json_valid(error_json)),
  retry_policy_json text not null check (json_valid(retry_policy_json)),
  timeout_at integer,
  next_attempt_at integer,
  lease_owner text,
  lease_expires_at integer,
  heartbeat_at integer,
  lease_generation integer not null default 0 check (lease_generation >= 0),
  attempt_count integer not null default 0 check (attempt_count >= 0),
  created_at integer not null,
  started_at integer,
  completed_at integer, cancellation_generation integer not null default 0
check (cancellation_generation >= 0), contract_id text references activity_contracts (id) on delete restrict,
  unique (run_id, command_key),
  check (
    status = 'running'
    or (lease_owner is null and lease_expires_at is null and heartbeat_at is null)
  ),
  check (
    status <> 'completed'
    or (result_json is not null and completed_at is not null)
  )
);
CREATE TABLE activity_attempt_resource_reservations (
  attempt_id text primary key not null references activity_attempts (id) on delete restrict,
  run_id text not null references workflow_runs (id) on delete restrict,
  input_bytes_reserved integer not null check (input_bytes_reserved >= 0),
  result_bytes_reserved integer not null check (result_bytes_reserved >= 0),
  evidence_bytes_reserved integer not null check (evidence_bytes_reserved >= 0),
  status text not null check (status in ('reserved', 'settled', 'uncertain')),
  input_bytes_used integer check (input_bytes_used is null or input_bytes_used >= 0),
  result_bytes_used integer check (result_bytes_used is null or result_bytes_used >= 0),
  evidence_bytes_used integer check (evidence_bytes_used is null or evidence_bytes_used >= 0),
  completion_evidence_json text check (completion_evidence_json is null or json_valid(completion_evidence_json)),
  settled_at integer, overran integer not null default 0 check (overran in (0, 1)),
  check (
    (
      status = 'settled' and input_bytes_used is not null and result_bytes_used is not null
      and evidence_bytes_used is not null and completion_evidence_json is not null and settled_at is not null
    )
    or (
      status in ('reserved', 'uncertain') and input_bytes_used is null and result_bytes_used is null
      and evidence_bytes_used is null and completion_evidence_json is null and settled_at is null
    )
  )
);
CREATE TABLE activity_attempts (
  id text primary key not null check (
    length(id) = 36
    and id = lower(id)
    and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-'
    and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-'
    and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-'
    and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  activity_id text not null references activities (id) on delete restrict,
  ordinal integer not null check (ordinal > 0),
  worker_id text not null check (length(worker_id) > 0),
  lease_generation integer not null check (lease_generation > 0),
  dispatch_state text not null check (dispatch_state in (
    'not_dispatched', 'dispatched', 'acknowledged', 'ambiguous'
  )),
  status text not null check (status in (
    'running', 'completed', 'failed', 'cancelled', 'abandoned'
  )),
  error_class text,
  error_message text,
  retry_after_at integer,
  started_at integer not null,
  heartbeat_at integer,
  completed_at integer,
  unique (activity_id, ordinal),
  unique (activity_id, lease_generation),
  check (
    status = 'running'
    or completed_at is not null
  )
);
CREATE TABLE activity_contracts (
  id text primary key not null check (
    length(id) = 36
    and id = lower(id)
    and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-'
    and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-'
    and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-'
    and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  contract_namespace text not null check (length(contract_namespace) > 0),
  contract_name text not null check (length(contract_name) > 0),
  contract_version integer not null check (contract_version > 0),
  qualified_name text not null check (
    qualified_name = contract_namespace || '.' || contract_name || '@' || contract_version
  ),
  input_schema_digest text not null check (
    length(input_schema_digest) = 64
    and input_schema_digest = lower(input_schema_digest)
    and input_schema_digest not glob '*[^0-9a-f]*'
  ),
  result_schema_digest text not null check (
    length(result_schema_digest) = 64
    and result_schema_digest = lower(result_schema_digest)
    and result_schema_digest not glob '*[^0-9a-f]*'
  ),
  result_nullable integer not null check (result_nullable in (0, 1)),
  effect_class text not null check (effect_class in (
    'pure', 'idempotent', 'reconcilable', 'at_most_once', 'unsafe'
  )),
  required_capabilities_json text not null check (
    json_valid(required_capabilities_json)
    and json_type(required_capabilities_json) = 'array'
  ),
  max_concurrent_attempts integer not null check (max_concurrent_attempts > 0),
  recorded_at integer not null,
  -- The whole frozen tuple is the identity: two contracts that differ in any
  -- field are two rows, so a redefined implementation never overwrites the
  -- contract an older activity already resolved.
  unique (
    qualified_name, input_schema_digest, result_schema_digest, result_nullable,
    effect_class, required_capabilities_json, max_concurrent_attempts
  )
);
CREATE TABLE activity_effect_records (
  id text primary key not null check (
    length(id) = 36
    and id = lower(id)
    and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-'
    and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-'
    and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-'
    and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  activity_id text not null references activities (id) on delete restrict,
  attempt_id text not null references activity_attempts (id) on delete restrict,
  -- Caller-chosen and attempt-scoped: a later attempt reusing the same logical
  -- key gets its own row, so a retry can never inherit an earlier attempt's
  -- intent and skip the commit that makes absence provable.
  operation_key text not null check (length(operation_key) between 1 and 512),
  record_kind text not null check (record_kind in (
    'intent', 'checkpoint', 'evidence'
  )),
  content_json text not null check (json_valid(content_json)),
  content_sha256 text not null check (
    length(content_sha256) = 64
    and content_sha256 = lower(content_sha256)
    and content_sha256 not glob '*[^0-9a-f]*'
  ),
  cancellation_generation integer not null check (cancellation_generation >= 0),
  lease_generation integer not null check (lease_generation >= 0),
  -- An obsolete generation may document a prior effect but may never admit a
  -- new one, so only evidence is ever recorded as documentary.
  disposition text not null check (
    disposition in ('admitted', 'documentary')
    and (disposition = 'admitted' or record_kind = 'evidence')
  ),
  -- Terminality is a durable, constrained column rather than a convention
  -- buried in the content, so recovery can prove an outcome without parsing
  -- caller-defined JSON.
  terminal integer not null check (
    terminal in (0, 1)
    and (terminal = 0 or record_kind = 'evidence')
  ),
  -- Process identity is typed and complete or wholly absent. A pid alone is
  -- never ownership: the start token separates a reused pid from the original
  -- process, the group establishes process-tree ownership, and operation_key
  -- above names the operation the process was started for.
  process_pid integer check (process_pid is null or process_pid > 0),
  process_start_token text check (
    process_start_token is null
    or length(process_start_token) between 1 and 256
  ),
  process_group text check (
    process_group is null
    or length(process_group) between 1 and 256
  ),
  staged_object_key text check (
    staged_object_key is null
    or length(staged_object_key) between 1 and 512
  ),
  published_at integer not null,
  unique (attempt_id, operation_key),
  -- A table constraint, because it spans columns: process identity is either
  -- wholly recorded on a checkpoint or wholly absent, so a partial identity can
  -- never be mistaken for a complete one.
  check (
    (
      process_pid is null
      and process_start_token is null
      and process_group is null
    )
    or (
      process_pid is not null
      and process_start_token is not null
      and process_group is not null
      and record_kind = 'checkpoint'
    )
  )
);
CREATE TABLE activity_lua_modules (
  activity_id text not null references activity_lua_sources (activity_id) on delete restrict,
  name text not null check (
    length(name) between 1 and 128
    and name not glob '*[^a-z0-9_.]*'
  ),
  source_sha256 text not null references lua_module_sources (source_sha256) on delete restrict,
  primary key (activity_id, name)
) without rowid;
CREATE TABLE activity_lua_sources (
  activity_id text primary key not null references activities (id) on delete restrict,
  surface text not null check (
    length(surface) between 1 and 64
    and surface glob 'lua-5.5-activity-v[1-9]*'
  ),
  source_sha256 text not null references lua_module_sources (source_sha256) on delete restrict,
  pinned_at integer not null
) without rowid;
CREATE TABLE activity_park_deadlines (
  activity_id text not null references activities (id) on delete restrict,
  attempt_id text not null references activity_attempts (id) on delete restrict,
  expires_at integer not null,
  primary key (activity_id, attempt_id)
) without rowid;
CREATE TABLE bundle_run_admissions (
  run_id text primary key not null references workflow_runs (id) on delete restrict,
  bundle_id text not null references workflow_bundles (id) on delete restrict,
  principal text not null check (length(principal) > 0),
  engine_request_id integer not null references engine_requests (id) on delete restrict,
  admitted_at integer not null
);
INSERT INTO "bundle_run_admissions" VALUES('01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','01a2c8bc-2b84-7e51-ae84-37d6464eb315','local',1,1798664104915);
CREATE TABLE capability_calls (
  id integer primary key,
  run_id text not null references workflow_runs (id) on delete restrict,
  activity_id text not null references activities (id) on delete restrict,
  attempt_id text not null references activity_attempts (id) on delete restrict,
  position integer not null check (position >= 0),
  capability text not null check (
    length(capability) between 1 and 64
    and capability not glob '*[^a-z0-9_.]*'
  ),
  capability_version integer not null check (capability_version > 0),
  implementation text not null check (length(implementation) between 1 and 64),
  rule text not null check (rule in ('run_again', 'fresh', 'once')),
  input_digest text not null check (length(input_digest) = 64 and input_digest not glob '*[^0-9a-f]*'),
  input_json text check (input_json is null or json_valid(input_json)),
  output_json text check (output_json is null or json_valid(output_json)),
  output_is_value integer not null default 0 check (output_is_value in (0, 1)),
  capture text not null check (capture in ('full', 'metadata', 'ceiling', 'pruned')),
  state text not null check (state in ('started', 'finished', 'failed', 'memoized')),
  reuses integer references capability_calls (id) on delete restrict,
  started_at integer not null,
  finished_at integer,
  failure_json text check (failure_json is null or json_valid(failure_json)),
  check ((state = 'memoized') = (reuses is not null)),
  check ((state = 'started') = (finished_at is null)),
  check ((state = 'failed') = (failure_json is not null)),
  check (finished_at is null or finished_at >= started_at),
  check (capture = 'full' or (input_json is null and output_json is null)),
  check (output_json is null or state = 'finished'),
  check (output_is_value = 0 or state = 'finished'),
  unique (attempt_id, position)
);
CREATE TABLE "durable_timers" (
  id text primary key not null check (
    length(id) = 36
    and id = lower(id)
    and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-'
    and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-'
    and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-'
    and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  activity_id text references activities (id) on delete restrict,
  run_id text references workflow_runs (id) on delete restrict,
  command_key text check (command_key is null or length(cast(command_key as blob)) between 1 and 256),
  timer_type text not null check (timer_type in ('activity_retry', 'workflow_sleep')),
  fire_at integer not null,
  status text not null check (status in ('pending', 'fired', 'cancelled')),
  created_at integer not null,
  fired_at integer,
  check (status <> 'fired' or fired_at is not null),
  check (
    (timer_type = 'activity_retry' and activity_id is not null and run_id is null and command_key is null)
    or (timer_type = 'workflow_sleep' and activity_id is null and run_id is not null and command_key is not null)
  )
);
CREATE TABLE "engine_requests" (
  -- One row per admitted engine operation that carried an idempotency key
  -- (ADR-0002). A retried request with the same scope and key replays the
  -- recorded outcome; a different operation or digest is a conflict.
  id integer primary key,
  scope text not null check (length(cast(scope as blob)) between 1 and 512),
  request_key text not null check (length(cast(request_key as blob)) between 1 and 256),
  operation text not null check (
    operation in ('run.start', 'bundle.start', 'run.control', 'interaction.answer', 'signal.send')
  ),
  operation_digest text not null check (
    length(operation_digest) = 64
    and operation_digest = lower(operation_digest)
    and operation_digest not glob '*[^0-9a-f]*'
  ),
  status text not null check (status in ('running', 'completed', 'failed')),
  outcome_ref text,
  -- What a completed operation achieved, when the operation distinguishes
  -- outcomes a replay must reproduce (interaction.answer: 'answered' or
  -- 'achieved', an identical answer already committed).
  outcome_kind text check (outcome_kind is null or length(cast(outcome_kind as blob)) between 1 and 64),
  error_code text,
  error_message text,
  created_at integer not null,
  completed_at integer,
  unique (scope, request_key),
  check (
    (
      status = 'running' and completed_at is null and outcome_ref is null and outcome_kind is null
      and error_code is null and error_message is null
    )
    or (
      status = 'completed' and completed_at is not null and outcome_ref is not null
      and error_code is null and error_message is null
    )
    or (
      status = 'failed' and completed_at is not null and outcome_ref is null and outcome_kind is null
      and error_code is not null and error_message is not null
    )
  )
);
INSERT INTO "engine_requests" VALUES(1,'local','01a2c8bc-2bd3-77b9-88b2-7dc779360f30','bundle.start','5f307a6023cbd25109edb6dfc14226f79221c2939fa52902dfb9a1ac6ec6a21c','completed','01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3',NULL,NULL,NULL,1798664104915,1798664104915);
CREATE TABLE interactions (
  id text primary key not null check (
    length(id) = 36
    and id = lower(id)
    and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-'
    and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-'
    and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-'
    and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  run_id text not null references workflow_runs (id) on delete restrict,
  command_key text not null check (length(cast(command_key as blob)) between 1 and 256),
  activity_id text references activities (id) on delete restrict,
  requester_ref text check (requester_ref is null or length(cast(requester_ref as blob)) between 1 and 256),
  interaction_version integer not null check (interaction_version = 1),
  interaction_type text not null check (interaction_type in ('question', 'approval', 'choice')),
  status text not null check (status in ('pending', 'answered', 'expired', 'cancelled')),
  prompt text not null check (length(cast(prompt as blob)) between 1 and 16384),
  options_json text check (
    options_json is null
    or (
      json_valid(options_json)
      and json_type(options_json) = 'array'
      and length(cast(options_json as blob)) <= 65536
    )
  ),
  spec_json text not null check (
    json_valid(spec_json)
    and json_type(spec_json) = 'object'
    and length(cast(spec_json as blob)) between 1 and 65536
  ),
  spec_sha256 text not null check (
    length(spec_sha256) = 64
    and spec_sha256 = lower(spec_sha256)
    and spec_sha256 not glob '*[^0-9a-f]*'
  ),
  response_json text check (
    response_json is null
    or (
      json_valid(response_json)
      and json_type(response_json) = 'text'
      and length(cast(response_json as blob)) between 1 and 16384
    )
  ),
  response_sha256 text check (
    response_sha256 is null
    or (
      length(response_sha256) = 64
      and response_sha256 = lower(response_sha256)
      and response_sha256 not glob '*[^0-9a-f]*'
    )
  ),
  requested_event_sequence integer not null check (requested_event_sequence > 0),
  terminal_event_sequence integer check (terminal_event_sequence is null or terminal_event_sequence > 0),
  requested_at integer not null,
  resolved_at integer,
  expires_at integer,
  unique (run_id, command_key),
  unique (run_id, requested_event_sequence),
  unique (run_id, terminal_event_sequence),
  check (
    (interaction_type in ('question', 'approval') and options_json is null)
    or (interaction_type = 'choice' and options_json is not null)
  ),
  check (
    (
      status = 'pending'
      and response_json is null
      and response_sha256 is null
      and terminal_event_sequence is null
      and resolved_at is null
    )
    or (
      status = 'answered'
      and response_json is not null
      and response_sha256 is not null
      and terminal_event_sequence is not null
      and resolved_at is not null
    )
    or (
      status in ('expired', 'cancelled')
      and response_json is null
      and response_sha256 is null
      and terminal_event_sequence is not null
      and resolved_at is not null
    )
  )
);
CREATE TABLE lua_module_sources (
  source_sha256 text primary key not null check (
    length(source_sha256) = 64
    and source_sha256 = lower(source_sha256)
    and source_sha256 not glob '*[^0-9a-f]*'
  ),
  source text not null check (length(source) > 0),
  created_at integer not null
);
INSERT INTO "lua_module_sources" VALUES('f328b7c9d1f01d707f3616649e9fb37c7a70e3802e461bf623255c961861fa16','-- centurion.workflow: Claude Code''s dynamic workflow calls over the agent activity and child runs.
--
--   local wf = require("centurion.workflow")
--   local answer, reply = wf.agent("Summarise NOTES.md", { schema = { ... } })   -- reply.cost_usd is the recorded cost
--   local review = wf.agent("Review the change", { vendor = "codex", model = "gpt-6.2-astra", schema = { ... } })
--   wf.defaults({ vendor = "codex", model = "gpt-6.2-astra", effort = "high" })   -- once, before the first call
--   local results = wf.parallel({ function() return "Review A", { schema = S } end, ... })
--   wf.phase("Verify")
--   wf.log("two reviewers returned")
--   local approved, answer = wf.gate("review", "Review the change before the merge step")
--   local notes = wf.steering()
--   local snapshot = wf.changes("before the review")
--
-- The host embeds this module, so a bundle reads it with require("centurion.workflow") and no copy is needed. It
-- needs `lua-5.5-v11` (require and child grants) and an `agent.run` grant in the bundle''s manifest. Every call that
-- reaches the world is a `centurion.agent@2` activity or a child run, so each one is recorded and replays from history.
-- A call runs on Claude Code (`vendor = "claude"`, the default) or on Codex (`vendor = "codex"`), and one run may mix them;
-- a version 1 grant, which names Claude alone, admits the Claude calls.
-- The module keeps no state outside one evaluation: its counters restart with the run, so replay makes the same keys.
--
-- An agent outcome that is not `completed` is a value: wf.agent returns nil and the reply, and wf.parallel leaves a nil
-- slot and lists the item in its failures. An infrastructure failure (an activity that failed, a child that did not
-- complete) and a refused call end the run through workflow.fail, with the code, the logs and the phase in its record.
-- Bounds (16 attempts, 4 live, 30 minutes, 1 MiB of results and of inputs, 64 owned children) are the engine''s, tree
-- wide; this module counts none of them.
--
-- A spec under review: wf.spec_version records a spec file of the root run''s worktree as a version, named by its
-- git blob id, through the `centurion.store-document@1` activity, which writes the version (and the answers that produced it) to
-- Centurion''s own store; wf.gate(name, summary, { revise = true }) lets a person answer `revise` and name a batch of comments;
-- wf.spec_batch reads that batch from the same store and wf.validate_batch checks it against the version and the gate. The
-- store is the record: the engine carries the call and its result only as a by-product.
--
-- A gate (wf.gate) is recorded in Centurion''s store, then asked as one engine `question` interaction whose prompt is a
-- fixed reference, `centurion gate <key>`; a person answers it and the run waits in `waiting_user`, holding no worker and no
-- lease. The store, not the engine, is the record of the gate''s name and summary, of each answer (its reason and the
-- approver) and of the outcome. A bundle that gates holds `store.put` for the records gate and gate_settlement and
-- `store.read` for gate_answer and steering_note, and is installed from a file. Steering (wf.steering) reads the
-- `centurion.steer` signals sent to the run, each of which carries only the id of a note in the store, and reads the notes from
-- the store. Both are sequential calls with keys from the same counter, refused inside a
-- parallel thunk, and allowed in a child run.

local wf = {}

-- The activity every agent call uses, and the bundle `parallel` runs once per item. It is installed beside the bundle
-- that calls parallel: `plugins/centurion/skills/author-workflow/library/agent-call`.
wf.AGENT_ACTIVITY = "centurion.agent@2"
wf.CHILD_BUNDLE = "centurion-agent-call@2"

-- The activity and child bundle of a call with `isolation = "worktree"`: version 3, which runs the call in a worktree of
-- its own (`plugins/centurion/skills/author-workflow/library/agent-call-v3`). A call without it stays on version 2.
wf.AGENT_ACTIVITY_V3 = "centurion.agent@3"
wf.CHILD_BUNDLE_V3 = "centurion-agent-call@3"

-- The version 1 activity, which wf.run_child() without a version still calls: `centurion-agent-call@1`, installed before
-- version 2, keeps its meaning (`plugins/centurion/skills/author-workflow/library/agent-call-v1`).
wf.AGENT_ACTIVITY_V1 = "centurion.agent@1"

-- The activity wf.changes uses: a read-only snapshot of the root run''s worktree.
wf.WORKSPACE_ACTIVITY = "centurion.workspace@1"

-- The activity wf.take uses: the merge of an isolated call''s kept work into the root run''s shared worktree.
wf.TAKE_ACTIVITY = "centurion.take@1"

-- The activity wf.spec_version and wf.spec_batch use: the record of a spec version and the read of a comment batch, both in
-- Centurion''s store.
wf.DOCUMENT_ACTIVITY = "centurion.store-document@1"

-- Defaults for an agent call. A bundle''s grant must allow them, or the call passes its own values, or wf.defaults sets the
-- bundle''s own. The model and effort defaults are Claude''s: Codex has no default model.
wf.DEFAULT_VENDOR = "claude"
wf.DEFAULT_MODEL = "haiku"
wf.DEFAULT_EFFORT = "low"
wf.DEFAULT_BUDGET_USD = 1
wf.DEFAULT_DEADLINE_MS = 600000

-- The attempt''s timeout is the call''s deadline plus this margin.
local ATTEMPT_MARGIN_MS = 60000

-- The activities a gate records and reads through: the record is Centurion''s store, never the engine''s history.
wf.STORE_ACTIVITY = "centurion.store@1"
wf.STORE_READ_ACTIVITY = "centurion.store-read@1"
-- The activities that prepare and publish a branch: `git.publish` behind two names, one for each step.
wf.PUBLISH_PREPARE_ACTIVITY = "centurion.publish-prepare@1"
wf.PUBLISH_ACTIVITY = "centurion.publish@1"

-- Gates and steering.
local GATE_NAME_MAX_BYTES = 64
local GATE_SUMMARY_MAX_BYTES = 16 * 1024 -- the store''s bound on a gate''s summary
local PUBLISHING_GATE_SUMMARY_MAX_BYTES = 32 * 1024 -- the bound of a gate that shows a publication
local PUBLISH_ATTEMPT_TIMEOUT_MS = 10 * 60 * 1000
local PUBLISH_ATTEMPTS = 3
local GATE_ANSWER_ID_MAX_BYTES = 128 -- the store''s bound on an answer attempt''s identifier
local GATE_ANSWERS = { "approve", "reject" }
local GATE_REVISE_ANSWERS = { "approve", "reject", "revise" } -- a gate opened with { revise = true }
local QUESTION_MARKER = "answer" -- the first answer of a question gate, which marks its kind
local MAX_CHOICES = 7 -- the store''s bound of 8 answers, less the marker
local STORE_ATTEMPT_TIMEOUT_MS = 60000
-- The prompt of a gate''s engine interaction: a fixed reference to the gate''s key, never its name or summary. A reader finds
-- a gate by the run and by exact equality with the reference, not by parsing the prompt.
wf.GATE_REFERENCE_PREFIX = "centurion gate "
local STEER_SIGNAL = "centurion.steer"
wf.STEER_SIGNAL = STEER_SIGNAL
local STEER_NOTES_PER_DRAIN = 32
local STEER_NOTE_ID_MAX_BYTES = 128 -- the store''s bound on a note''s identifier
local STEER_READ_ATTEMPTS = 2 -- attempts of the one store read of a drain
-- A ready verdict on a spec version: `centurion.spec.ready` records it in Centurion''s store and signals the run that
-- records the versions (its conductor) with `{verdict_id, blob}`, which wf.ready() drains.
local READY_SIGNAL = "spec.ready"
wf.READY_SIGNAL = READY_SIGNAL
local READY_VERDICTS_PER_DRAIN = 32
local READY_VERDICT_ID_MAX_BYTES = 128 -- the store''s bound on a verdict''s identifier
local SPEC_TIMEOUT_MS = 120000 -- the version''s git read ends within a minute
local SPEC_PATH_MAX_BYTES = 256
local CHANGES_LABEL_MAX_BYTES = 128
local CHANGES_TIMEOUT_MS = 120000 -- the snapshot''s git read ends within a minute
local TAKE_TIMEOUT_MS = 120000 -- the merge''s git commands end within a minute
local MAX_CONCURRENCY = 256
local DEFAULT_CONCURRENCY = 4

-- The vendors an agent call can name.
local VENDORS = { claude = true, codex = true }

-- Options sent to the agent call.
local AGENT_OPTIONS = {
  vendor = true,
  commands = true,
  isolation = true,
  model = true,
  effort = true,
  tools = true,
  system = true,
  schema = true,
  max_budget_usd = true,
  deadline_ms = true,
}

-- Options past scripts pass that only describe the call: they are logged, never sent.
local METADATA_OPTIONS = {
  label = true,
  phase = true,
}

-- The option that says what a call takes of the host''s pools: an option of the activity call, never of its input. It needs
-- `lua-5.5-v12`: on an older surface the run fails `invalid_argument`, "unknown option uses".
local CALL_OPTIONS = {
  uses = true,
}

-- Options the library reads itself and never sends: `on_refusal` is "fail" (the default) or "return".
local LIBRARY_OPTIONS = {
  on_refusal = true,
}
local ON_REFUSAL = { fail = true, ["return"] = true }

-- Options of Claude Code scripts this library cannot honour.
local UNSUPPORTED_OPTIONS = {
  agentType = true,
}

-- The defaults wf.defaults may set, and the bundle''s own, set before the first call.
local DEFAULT_OPTIONS = { vendor = true, model = true, effort = true }

local phase_index = 0
local phase_title = "start"
local sequence = 0
local collecting = false
local log_lines = {}
local bundle_defaults = {}
local called = false
-- The tool uses a vendor refused in calls that returned their answer anyway (`on_refusal = "return"`), each
-- {call, tool, target}, in the order the calls ended; wf.finish puts them in the run''s result.
local refusals = {}
local MAX_REFUSALS = 256

local function logs_copy()
  local copy = {}
  for index, line in ipairs(log_lines) do
    copy[index] = line
  end
  return copy
end

-- Ends the run as failed, with the code, the message, the log and the phase in the record. It never returns.
local function end_run(code, message, extra)
  local failure = extra or {}
  failure.code = code
  failure.message = message
  failure.retryable = false
  failure.logs = logs_copy()
  failure.phase = phase_title
  return workflow.fail(json.encode(failure))
end

local function refuse(code, message)
  return end_run(code, message)
end

local function check_options(opts)
  if opts == nil then
    return {}
  end
  if type(opts) ~= "table" then
    refuse("invalid_options", "agent options must be a table")
  end
  for key in pairs(opts) do
    if UNSUPPORTED_OPTIONS[key] then
      refuse("unsupported_option", "agent option " .. tostring(key) .. " is not supported by the workflow library")
    end
    if not AGENT_OPTIONS[key] and not METADATA_OPTIONS[key] and not LIBRARY_OPTIONS[key] and not CALL_OPTIONS[key] then
      refuse("invalid_options", "agent option " .. tostring(key) ..
        " is not one of vendor, model, effort, tools, system, schema, max_budget_usd, deadline_ms, commands, isolation, " ..
        "label, phase, on_refusal, uses")
    end
  end
  for key in pairs(METADATA_OPTIONS) do
    if opts[key] ~= nil and type(opts[key]) ~= "string" then
      refuse("invalid_options", "agent option " .. key .. " must be a string")
    end
  end
  if opts.vendor ~= nil and not VENDORS[opts.vendor] then
    refuse("invalid_options", "agent option vendor must be \"claude\" or \"codex\"")
  end
  if opts.commands ~= nil and type(opts.commands) ~= "boolean" then
    refuse("invalid_options", "agent option commands must be a boolean")
  end
  if opts.isolation ~= nil and opts.isolation ~= "worktree" then
    refuse("invalid_options", "agent option isolation must be \"worktree\"")
  end
  if opts.on_refusal ~= nil and not ON_REFUSAL[opts.on_refusal] then
    refuse("invalid_options", "agent option on_refusal must be \"fail\" or \"return\"")
  end
  return opts
end

-- The model and effort a call gets when it names none: the bundle''s defaults when they are for the call''s vendor, otherwise
-- the library''s, which are Claude''s. A Codex call has no default model.
local function default_for(vendor, key, builtin)
  if bundle_defaults[key] ~= nil and (bundle_defaults.vendor or wf.DEFAULT_VENDOR) == vendor then
    return bundle_defaults[key]
  end
  if vendor == "claude" then
    return builtin
  end
  return nil
end

-- The closed request of centurion.agent@2 for one prompt and its options. The vendor is the
-- call''s, else the bundle''s default, else Claude. A Codex call needs a model and sends no budget: Codex has none.
local function request_for(prompt, opts)
  if type(prompt) ~= "string" then
    refuse("invalid_prompt", "agent prompt must be a string")
  end
  opts = check_options(opts)
  local vendor = opts.vendor or bundle_defaults.vendor or wf.DEFAULT_VENDOR
  local request = {
    vendor = vendor,
    prompt = prompt,
    model = opts.model or default_for(vendor, "model", wf.DEFAULT_MODEL),
    effort = opts.effort or default_for(vendor, "effort", wf.DEFAULT_EFFORT) or wf.DEFAULT_EFFORT,
    deadline_ms = opts.deadline_ms or wf.DEFAULT_DEADLINE_MS,
  }
  if request.model == nil then
    refuse("invalid_options", "a " .. vendor .. " call needs a model: pass model, or set one with wf.defaults")
  end
  if vendor == "codex" then
    if opts.max_budget_usd ~= nil then
      refuse("invalid_options", "agent option max_budget_usd is refused for codex, which has no budget")
    end
  else
    request.max_budget_usd = opts.max_budget_usd or wf.DEFAULT_BUDGET_USD
  end
  request.tools = opts.tools
  request.system = opts.system
  request.schema = opts.schema
  if opts.commands then
    request.commands = true
  end
  request.isolation = opts.isolation
  called = true
  return request, opts
end

-- One attempt per call: the engine''s retry policy stays at a single attempt, and the attempt ends with the deadline.
-- @p uses is what the call takes of the host''s pools, or nil.
local function call_options(request, uses)
  return {
    attempt_timeout_ms = request.deadline_ms + ATTEMPT_MARGIN_MS,
    retry = { max_attempts = 1 },
    uses = uses,
  }
end

-- The error an activity failed with, as a table.
local function decode_cause(error_json)
  local ok, cause = pcall(json.decode, error_json)
  if ok and type(cause) == "table" then
    return cause
  end
  return { code = "agent_call_failed", message = tostring(error_json) }
end

local function failure_code(cause)
  if type(cause.code) == "string" and cause.code ~= "" then
    return cause.code
  end
  return "agent_call_failed"
end

-- Logs the label and phase an author gave a call, when it gave any.
local function log_metadata(key, opts)
  if opts.label ~= nil or opts.phase ~= nil then
    local line = "call " .. key
    if opts.label ~= nil then
      line = line .. ": " .. opts.label
    end
    if opts.phase ~= nil then
      line = line .. " (" .. opts.phase .. ")"
    end
    wf.log(line)
  end
end

-- True when @p reply is a call the vendor refused some tool uses in and that still ended in an answer: the host keeps
-- the answer of a blocked call when the vendor gave one.
local function returns_despite_refusal(reply, request)
  if reply.outcome ~= "blocked" then
    return false
  end
  if request.schema ~= nil then
    return reply.structured ~= nil
  end
  return reply.answer ~= nil
end

-- The refusals of a blocked reply, each {tool, target}: the tool and what it was refused on, a path or a command.
local function refusals_of(reply)
  local list = {}
  for _, denial in ipairs(reply.permission_denials or {}) do
    list[#list + 1] = { tool = denial.tool_name, target = denial.target }
  end
  return list
end

-- Records @p list, the refusals a call or child under @p call met, for the run''s result, and logs each one.
local function note_refusals(call, list)
  for _, entry in ipairs(list) do
    if #refusals >= MAX_REFUSALS then
      return
    end
    refusals[#refusals + 1] = { call = call, tool = entry.tool, target = entry.target }
    wf.log("call " .. call .. " was refused " .. tostring(entry.tool) ..
      (entry.target ~= nil and (" " .. tostring(entry.target)) or ""))
  end
end

-- Makes one centurion.agent@2 call under @p key. It returns the answer (the structured object when the request had a
-- schema, the text otherwise) and the reply when the outcome is `completed`, and nil and the reply for any other outcome. An activity
-- that failed ends the run. The key must be unique in the run.
local function call_agent(key, request, on_refusal, uses)
  local activity = request.isolation and wf.AGENT_ACTIVITY_V3 or wf.AGENT_ACTIVITY
  local body, error_json = workflow.try_activity(key, activity, json.encode(request), call_options(request, uses))
  if body == nil then
    local cause = decode_cause(error_json)
    end_run(failure_code(cause), "agent call " .. key .. " failed: " .. tostring(cause.message), { key = key, cause = cause })
  end
  local reply = json.decode(body)
  if on_refusal == "return" and returns_despite_refusal(reply, request) then
    reply.refusals = refusals_of(reply)
    note_refusals(key, reply.refusals)
  elseif reply.outcome ~= "completed" then
    return nil, reply
  end
  if request.schema ~= nil then
    return reply.structured, reply
  end
  return reply.answer, reply
end

-- Starts a new phase. Phases number the keys of the calls under them, so the history shows which phase made each call.
function wf.phase(title)
  if type(title) ~= "string" or title == "" then
    refuse("invalid_phase", "phase title must be a non-empty string")
  end
  phase_index = phase_index + 1
  phase_title = title
  wf.log("phase: " .. title)
end

-- Adds a line to the run''s log. The engine has no log sink yet: the lines return with wf.finish, or from wf.logs().
function wf.log(message)
  if type(message) ~= "string" then
    refuse("invalid_log", "log message must be a string")
  end
  log_lines[#log_lines + 1] = message
end

-- The log lines so far, oldest first.
function wf.logs()
  return logs_copy()
end

-- Ends the run as failed with a code of the bundle''s own, and the message, the log and the phase in the record.
function wf.fail(code, message)
  if type(code) ~= "string" or code == "" then
    code = "workflow_failed"
  end
  return end_run(code, type(message) == "string" and message or code)
end

-- Sets the bundle''s own defaults for its agent calls: `vendor` ("claude" or "codex"), and the `model`
-- and `effort` of that vendor''s calls. A call''s own option wins, and a call on the other vendor gets that vendor''s
-- defaults (Claude''s are wf.DEFAULT_MODEL and wf.DEFAULT_EFFORT; Codex has no default model). Call it once, before the
-- first agent call or parallel: later it is refused `invalid_defaults`, so every call of a run reads the same defaults.
-- @param opts {vendor, model, effort}, each optional.
function wf.defaults(opts)
  if collecting then
    refuse("invalid_defaults", "defaults() cannot run inside a parallel thunk")
  end
  if called then
    refuse("invalid_defaults", "defaults() must come before the first agent call")
  end
  if type(opts) ~= "table" then
    refuse("invalid_defaults", "defaults takes a table of vendor, model and effort")
  end
  for key, value in pairs(opts) do
    if not DEFAULT_OPTIONS[key] then
      refuse("invalid_defaults", "default " .. tostring(key) .. " is not one of vendor, model, effort")
    end
    if type(value) ~= "string" then
      refuse("invalid_defaults", "default " .. key .. " must be a string")
    end
  end
  if opts.vendor ~= nil and not VENDORS[opts.vendor] then
    refuse("invalid_defaults", "default vendor must be \"claude\" or \"codex\"")
  end
  bundle_defaults = { vendor = opts.vendor, model = opts.model, effort = opts.effort }
end

-- One agent call. Returns the answer, or the structured object when `opts.schema` is given, and the reply when the outcome
-- is `completed`: the reply''s `cost_usd` is what the call cost, recorded, so a workflow that sums it replays the same
-- spend (a Codex call reports no cost: its reply has none). For any other outcome it returns nil and the reply, whose
-- `outcome` and `reason` say why; `reply.vendor` names the vendor that ran it and `reply.commands` the commands it ran.
-- An activity that failed, as a call outside the grant does (`agent_input_refused`), ends the run. Not allowed inside a
-- parallel thunk, which only describes its call.
-- @param opts vendor ("claude", the default, or "codex"), model, effort, tools, system, schema, max_budget_usd (Claude
-- only), deadline_ms, commands (true to run commands under the grant); label and phase are logged, not sent. `uses`,
-- such as `{ heavy = 1 }`, says what the call takes of the host''s pools while it runs (the bundle''s manifest states it in
-- `pools`, and it needs `lua-5.5-v12`).
function wf.agent(prompt, opts)
  if collecting then
    refuse("agent_in_thunk", "agent() cannot run inside a parallel thunk: return the prompt and options instead")
  end
  local request, checked = request_for(prompt, opts)
  sequence = sequence + 1
  local key = "phase-" .. phase_index .. ".agent-" .. sequence
  log_metadata(key, checked)
  return call_agent(key, request, checked.on_refusal, checked.uses)
end

-- True when @p name is 1 to 64 bytes of [a-z0-9._-]. The sandbox has no string patterns, so it reads the bytes.
-- A publication''s id is 64 lowercase hexadecimal digits.
local function valid_publication_id(id)
  if type(id) ~= "string" or #id ~= 64 then
    return false
  end
  for index = 1, #id do
    local byte = string.byte(id, index)
    if not ((byte >= 48 and byte <= 57) or (byte >= 97 and byte <= 102)) then
      return false
    end
  end
  return true
end

local function valid_gate_name(name)
  if type(name) ~= "string" or #name < 1 or #name > GATE_NAME_MAX_BYTES then
    return false
  end
  for index = 1, #name do
    local byte = string.byte(name, index)
    local lower = byte >= 97 and byte <= 122
    local digit = byte >= 48 and byte <= 57
    local mark = byte == 46 or byte == 95 or byte == 45
    if not (lower or digit or mark) then
      return false
    end
  end
  return true
end

-- @p text without the spaces, tabs and line breaks around it.
local function trim(text)
  local first = 1
  local last = #text
  local function blank(byte)
    return byte == 32 or byte == 9 or byte == 10 or byte == 13
  end
  while first <= last and blank(string.byte(text, first)) do
    first = first + 1
  end
  while last >= first and blank(string.byte(text, last)) do
    last = last - 1
  end
  return string.sub(text, first, last)
end

local function text_or_nil(value)
  if type(value) == "string" and value ~= "" then
    return value
  end
  return nil
end

-- True when @p text is 64 lowercase hex digits: a comment batch''s id.
local function batch_id_ok(text)
  return type(text) == "string" and regex.find(text, [[^[0-9a-f]{64}$]]) ~= nil
end

-- The decision an engine answer''s text means, with the identifiers it carries. The engine''s answer is control data: the
-- decision, and the ids that point at the record in Centurion''s store (`{decision, interaction_id, answer_id}`). It fails
-- closed: only `approve` or a JSON object naming approve approves; `reject`, `reject: <why>`, a JSON reject, a malformed
-- object and any other text reject. A typo can stop a run and cannot approve one. Text after `reject:` and in any other
-- answer is not a reason: a reason comes from the store.
-- When @p revise is true (the gate was opened with the option) a JSON object `{"decision":"revise",
-- "batch": <64 hex digits>, "interaction_id", "answer_id"}` is a third answer; without the option, or with a batch that is not
-- an id, it is a reject. The batch is an id: its comments are in the store.
local function parse_gate_answer(text, revise)
  local trimmed = trim(text)
  if string.sub(trimmed, 1, 1) == "{" then
    local ok, document = pcall(json.decode, trimmed)
    if ok and type(document) == "table" and (document.decision == "approve" or document.decision == "reject") then
      return {
        decision = document.decision,
        interaction_id = text_or_nil(document.interaction_id),
        answer_id = text_or_nil(document.answer_id),
      }
    end
    if revise and ok and type(document) == "table" and document.decision == "revise" and batch_id_ok(document.batch) then
      return {
        decision = "revise",
        batch = document.batch,
        interaction_id = text_or_nil(document.interaction_id),
        answer_id = text_or_nil(document.answer_id),
      }
    end
    return { decision = "reject" }
  end
  if trimmed == "approve" then
    return { decision = "approve" }
  end
  return { decision = "reject" }
end

-- The note id a steering signal carries: the payload is `{note_id}`, an identifier that points at a note in Centurion''s store.
-- It is nil for any other payload (a raw text note, a payload with no id, an id that is not a plain
-- identifier of at most 128 bytes), which the drain skips: the text of a note is read from the store and never from a signal.
local function steering_note_id(payload)
  local ok, document = pcall(json.decode, payload)
  if not ok or type(document) ~= "table" then
    return nil
  end
  local id = document.note_id
  if type(id) ~= "string" or #id < 1 or #id > STEER_NOTE_ID_MAX_BYTES or utf8.len(id) == nil then
    return nil
  end
  for index = 1, #id do
    local byte = string.byte(id, index)
    if byte < 32 or byte == 127 then
      return nil
    end
  end
  return id
end

-- Ends the run for a call to Centurion''s store that failed, by the code of the failure: `record_conflict` (other content is
-- already recorded under the key), `store_mismatch` (the store belongs to another engine database) or `store_unavailable`
-- (anything else: no store, no grant, a file that cannot be opened or written, a workflow that was not installed from a file).
local function store_failed(key, what, error_json)
  local cause = decode_cause(error_json)
  local code = cause.code
  if code ~= "record_conflict" and code ~= "store_mismatch" then
    code = "store_unavailable"
  end
  return end_run(code, what .. " (" .. key .. ") failed: " .. tostring(cause.code) .. ": " .. tostring(cause.message),
    { key = key, cause = cause })
end

-- One call to Centurion''s store under the activity key @p key, at most @p attempts attempts of 60 s each. It returns the
-- activity''s result; a failure ends the run.
local function store_call(activity, key, request, attempts, what)
  local body, error_json = workflow.try_activity(key, activity, json.encode(request),
    { attempt_timeout_ms = STORE_ATTEMPT_TIMEOUT_MS, retry = { max_attempts = attempts } })
  if body == nil then
    return store_failed(key, what, error_json)
  end
  return json.decode(body)
end

-- The row of the answer attempt @p answer_id of the gate @p gate_key: its `value` {decision, reason, by, interaction_id},
-- or nil when the store holds none.
local function stored_row(gate_key, answer_id)
  if #answer_id > GATE_ANSWER_ID_MAX_BYTES then
    return nil
  end
  local row_key = gate_key .. "/" .. answer_id
  local result = store_call(wf.STORE_READ_ACTIVITY, gate_key .. ".answer", { record = "gate_answer", keys = { row_key } }, 2,
    "reading the answer of gate " .. gate_key)
  local item = type(result) == "table" and type(result.items) == "table" and result.items[1] or nil
  if type(item) ~= "table" or item.key ~= row_key or type(item.value) ~= "table" then
    return nil
  end
  return item.value
end

-- That row when it agrees with the engine''s answer (`decision`, `interaction_id`), so a row that does not belong to this
-- answer is never used.
local function stored_answer(gate_key, answer)
  if answer.interaction_id == nil then
    return nil
  end
  local row = stored_row(gate_key, answer.answer_id)
  if row == nil or row.decision ~= answer.decision or row.interaction_id ~= answer.interaction_id then
    return nil
  end
  return row
end

-- Waits for a person to approve: an approval gate, which asks for authority (wf.ask asks for information). Only a person
-- who is not delegated answers it, never a conversation or a workflow. It records the gate in Centurion''s store under the key phase-N.gate-M (the name, the summary
-- and the decisions it accepts), then opens one engine `question` interaction under that key whose prompt is the reference
-- `centurion gate <key>`, and the run waits in waiting_user, holding no worker and no lease. A person answers with
-- `centurion gate approve|reject`, which records the answer attempt (its reason and the approver) in the store and answers
-- the engine with the decision and the ids of the record. The decision is read from the engine''s answer and fails closed;
-- the reason and the approver are read from the stored attempt, and used only when it agrees with the engine''s answer. The
-- outcome is then recorded in the store. It returns `approved, answer` with `answer` = {decision = "approve" | "reject",
-- key, reason, by_claimed, interaction_id}; `key` is the gate''s key in the store (`phase-N.gate-M`), the one the store''s rows
-- name it by; `reason`, `by_claimed` and `interaction_id` are nil when there is none. The reason is the person''s text and
-- belongs to Centurion''s store: a workflow that ends the run on a reject names the gate by its key and says where to read the
-- reason (`centurion gate list`), and does not copy the reason into wf.fail or wf.log, which the engine stores in the run''s
-- failure and completion record. An answer
-- from the engine''s own `interaction answer` settles the decision and has no reason. `by_claimed` is the principal the
-- answering command recorded: a copy, not an authority.
--
-- It makes up to four store calls (the record, the answer read, the settlement) and needs `store.put` for the records `gate`
-- and `gate_settlement` and `store.read` for `gate_answer` in the bundle''s manifest, and a bundle installed from a file. A
-- store that cannot be used ends the run `store_unavailable`, `record_conflict` or `store_mismatch`.
--
-- With `opts.revise = true` the gate is recorded with `revise` among the decisions it accepts; the
-- summary is not changed, and no code reads a summary or a prompt as protocol: `centurion annotate send` finds such a gate by
-- the decisions the store records. A third answer is read: `{"decision":"revise","batch":<id>,
-- "interaction_id","answer_id"}` returns `false, answer` with `answer.decision` = "revise" and `answer.batch` the id of the
-- comment batch the person sent; the attempt and the outcome are recorded in the store as for any answer. The answer carries no
-- comments: wf.spec_batch reads them from the store, and the batch names this gate by `answer.key`. Without the option a
-- `revise` answer is an unrecognised answer and rejects.
--
-- There is no expiry. The run deadline is absolute and is checked when an activity is claimed, so a run that waits at a
-- gate needs a run_deadline_ms that covers the wait, or its next activity ends it with run_deadline_exceeded.
-- Sequential only: refused inside a parallel thunk. Allowed in a child run.
-- @param name 1 to 64 characters of a-z, 0-9, ''.'', ''_'' and ''-''.
-- @param summary What the person is asked to decide, at most 16 KiB (32 KiB with `publication`). It may quote agent output,
-- so a client treats it as untrusted text.
-- @param opts Optional {revise = boolean, publication = id}. With `publication`, the id `wf.publish_prepare` returned, the gate
-- shows that publication: its summary must hold the publication''s block byte for byte (the run ends `publication_not_shown`
-- otherwise), only a person who holds the action `publish` can approve it, and `wf.publish` pushes after the approval. It
-- cannot be combined with `revise`.
function wf.gate(name, summary, opts)
  if collecting then
    refuse("gate_in_thunk", "gate() cannot run inside a parallel thunk: gates are sequential")
  end
  if not valid_gate_name(name) then
    refuse("invalid_gate", "gate name must be 1 to 64 characters of a-z, 0-9, ''.'', ''_'' and ''-''")
  end
  if type(summary) ~= "string" or summary == "" or utf8.len(summary) == nil then
    refuse("invalid_gate", "gate summary must be a non-empty UTF-8 string")
  end
  local revise = false
  local publication = nil
  if opts ~= nil then
    if type(opts) ~= "table" then
      refuse("invalid_gate", "gate options must be a table")
    end
    for key in pairs(opts) do
      if key ~= "revise" and key ~= "publication" then
        refuse("invalid_gate", "gate option " .. tostring(key) .. " is not revise or publication")
      end
    end
    if opts.revise ~= nil and type(opts.revise) ~= "boolean" then
      refuse("invalid_gate", "gate option revise must be a boolean")
    end
    revise = opts.revise == true
    if opts.publication ~= nil then
      if not valid_publication_id(opts.publication) then
        refuse("invalid_gate", "gate option publication must be the id wf.publish_prepare returned")
      end
      if revise then
        refuse("invalid_gate", "a gate that shows a publication cannot also accept revise")
      end
      publication = opts.publication
    end
  end
  local summary_limit = publication ~= nil and PUBLISHING_GATE_SUMMARY_MAX_BYTES or GATE_SUMMARY_MAX_BYTES
  if #summary > summary_limit then
    refuse("invalid_gate", "gate summary is longer than " .. summary_limit .. " bytes")
  end
  local answers = revise and GATE_REVISE_ANSWERS or GATE_ANSWERS
  sequence = sequence + 1
  local key = "phase-" .. phase_index .. ".gate-" .. sequence
  store_call(wf.STORE_ACTIVITY, key .. ".record",
    { record = "gate", key = key, value = { name = name, summary = summary, answers = answers, publication = publication } },
    1, "recording gate " .. name)
  local response = workflow.interact(key, json.encode({ version = 1, type = "question", prompt = wf.GATE_REFERENCE_PREFIX .. key }))
  local ok, text = pcall(json.decode, response)
  if not ok or type(text) ~= "string" then
    text = response
  end
  local parsed = parse_gate_answer(text, revise)
  local answer = { decision = parsed.decision, interaction_id = parsed.interaction_id, batch = parsed.batch, key = key }
  local settled_by = nil
  if parsed.answer_id ~= nil then
    local row = stored_answer(key, parsed)
    if row ~= nil then
      settled_by = parsed.answer_id
      answer.reason = text_or_nil(row.reason)
      answer.by_claimed = text_or_nil(row.by)
    else
      wf.log("gate " .. name .. " (" .. key .. "): no stored answer agrees with the engine''s; its reason is not used")
    end
  end
  store_call(wf.STORE_ACTIVITY, key .. ".settled",
    { record = "gate_settlement", key = key, value = { decision = parsed.decision, answer_id = settled_by } }, 1,
    "recording the outcome of gate " .. name)
  wf.log("gate " .. name .. " (" .. key .. "): " .. answer.decision)
  return answer.decision == "approve", answer
end

-- A choice of a question: 1 to 32 of a-z, 0-9, ''_'' and ''-''.
local function valid_choice(choice)
  if type(choice) ~= "string" or #choice < 1 or #choice > 32 then
    return false
  end
  for index = 1, #choice do
    local byte = string.byte(choice, index)
    local word = (byte >= 97 and byte <= 122) or (byte >= 48 and byte <= 57) or byte == 95 or byte == 45
    if not word then
      return false
    end
  end
  return true
end

-- Asks a person for information, as a question gate. wf.gate asks for authority: a question''s answer approves nothing, so
-- never act on one as an approval. It records the gate like wf.gate does, under the key phase-N.gate-M, opens one engine
-- `question` interaction and waits. It is answered with `centurion gate answer TARGET ANSWER` or the daemon''s
-- `centurion.gate.answer`, by a person or a delegated actor holding `question.answer`.
--
-- With `opts.choices` (1 to 7 distinct words of a-z, 0-9, ''_'' and ''-'', 1 to 32 characters, none of `approve`, `reject`,
-- `revise` and `answer`) the answer is one of them; without, it is free text of 1 to 8192 bytes. It returns `value, answer`:
-- the chosen word or the text, and `answer` = {key, reason, by_claimed, interaction_id}. The value is read from the answer
-- Centurion''s store holds, so it is nil when the engine was answered some other way. It needs the same grants as wf.gate.
-- Sequential only: refused inside a parallel thunk.
-- @param name 1 to 64 characters of a-z, 0-9, ''.'', ''_'' and ''-''.
-- @param summary The question, at most 16 KiB.
-- @param opts Optional {choices = list}.
function wf.ask(name, summary, opts)
  if collecting then
    refuse("gate_in_thunk", "ask() cannot run inside a parallel thunk: gates are sequential")
  end
  if not valid_gate_name(name) then
    refuse("invalid_gate", "gate name must be 1 to 64 characters of a-z, 0-9, ''.'', ''_'' and ''-''")
  end
  if type(summary) ~= "string" or summary == "" or utf8.len(summary) == nil or #summary > GATE_SUMMARY_MAX_BYTES then
    refuse("invalid_gate", "a question must be a non-empty UTF-8 string of at most " .. GATE_SUMMARY_MAX_BYTES .. " bytes")
  end
  if opts ~= nil and type(opts) ~= "table" then
    refuse("invalid_gate", "ask options must be a table")
  end
  local answers = { QUESTION_MARKER }
  for key in pairs(opts or {}) do
    if key ~= "choices" then
      refuse("invalid_gate", "ask option " .. tostring(key) .. " is not choices")
    end
  end
  if opts ~= nil and opts.choices ~= nil then
    local choices = opts.choices
    if type(choices) ~= "table" or #choices < 1 or #choices > MAX_CHOICES then
      refuse("invalid_gate", "choices must be a list of 1 to " .. MAX_CHOICES .. " words")
    end
    local seen = { approve = true, reject = true, revise = true, [QUESTION_MARKER] = true }
    for _, choice in ipairs(choices) do
      if not valid_choice(choice) or seen[choice] then
        refuse("invalid_gate", "a choice is a distinct word of a-z, 0-9, ''_'' and ''-'', not " .. tostring(choice))
      end
      seen[choice] = true
      answers[#answers + 1] = choice
    end
  end
  sequence = sequence + 1
  local key = "phase-" .. phase_index .. ".gate-" .. sequence
  store_call(wf.STORE_ACTIVITY, key .. ".record",
    { record = "gate", key = key, value = { name = name, summary = summary, answers = answers } }, 1,
    "recording question " .. name)
  local response = workflow.interact(key, json.encode({ version = 1, type = "question", prompt = wf.GATE_REFERENCE_PREFIX .. key }))
  local ok, text = pcall(json.decode, response)
  if not ok or type(text) ~= "string" then
    text = response
  end
  local decoded, document = pcall(json.decode, trim(text))
  local answer = { key = key }
  local value = nil
  local settled_by = nil
  if decoded and type(document) == "table" and document.decision == QUESTION_MARKER then
    answer.interaction_id = text_or_nil(document.interaction_id)
    local answer_id = text_or_nil(document.answer_id)
    if answer_id ~= nil and answer.interaction_id ~= nil then
      local row = stored_row(key, answer_id)
      if row ~= nil and row.interaction_id == answer.interaction_id then
        if row.decision == QUESTION_MARKER and #answers == 1 then
          value = text_or_nil(row.reason)
        else
          for index = 2, #answers do
            if row.decision == answers[index] then
              value = row.decision
              answer.reason = text_or_nil(row.reason)
            end
          end
        end
        if value ~= nil then
          settled_by = answer_id
          answer.by_claimed = text_or_nil(row.by)
        end
      end
    end
  end
  local decision = "unanswered"
  if value ~= nil then
    decision = #answers == 1 and QUESTION_MARKER or value
  else
    wf.log("question " .. name .. " (" .. key .. "): no stored answer agrees with the engine''s; there is no value")
  end
  store_call(wf.STORE_ACTIVITY, key .. ".settled",
    { record = "gate_settlement", key = key, value = { decision = decision, answer_id = settled_by } }, 1,
    "recording the outcome of question " .. name)
  return value, answer
end

-- The notes sent to this run with `centurion steer` since the last call, oldest first: a list of {note, by_claimed, note_id}.
-- `centurion steer` records the note in Centurion''s store and sends this run a `centurion.steer` signal that carries only the
-- note''s id. The drain reads the `centurion.steer` inbox with a receive that does not wait, under the keys
-- phase-N.steer-M, until the inbox is empty or 32 signals were read, and then reads every id it got in one `store.read` call
-- under the key of the first signal plus `.notes` (none when no id arrived). A signal that carries no id (a raw text payload), a
-- repeated id, and an id the store does not have for this run (another run''s note, or no note) are logged and skipped. A note
-- sent after the call returned waits for the next call, and so does the 33rd signal. `by_claimed` is the principal `centurion
-- steer` recorded: a copy, not an authority. The root run calls this between its steps and passes the notes to its
-- children as input; a child does not drain.
-- The read takes up to two attempts and needs `store.read` for `steering_note` in the bundle''s manifest and a bundle installed
-- from a file; a store that cannot be read ends the run `store_unavailable` or `store_mismatch`.
-- Sequential only: refused inside a parallel thunk. Takes no argument.
function wf.steering(...)
  if collecting then
    refuse("steering_in_thunk", "steering() cannot run inside a parallel thunk: read the notes before it")
  end
  if select("#", ...) ~= 0 then
    refuse("invalid_steering", "steering takes no arguments")
  end
  local ids = {}
  local seen = {}
  local first_key = nil
  local received = 0
  while received < STEER_NOTES_PER_DRAIN do
    sequence = sequence + 1
    local key = "phase-" .. phase_index .. ".steer-" .. sequence
    local payload = workflow.receive(key, STEER_SIGNAL, { timeout_ms = 0 })
    if payload == nil then
      break
    end
    received = received + 1
    first_key = first_key or key
    local id = steering_note_id(payload)
    if id == nil then
      wf.log("steering: " .. key .. " carries no note id and is skipped")
    elseif seen[id] then
      wf.log("steering: " .. key .. " repeats note " .. id .. " and is skipped")
    else
      seen[id] = true
      ids[#ids + 1] = id
    end
  end
  local notes = {}
  if #ids == 0 then
    return notes
  end
  local result = store_call(wf.STORE_READ_ACTIVITY, first_key .. ".notes", { record = "steering_note", keys = ids },
    STEER_READ_ATTEMPTS, "reading the steering notes")
  local stored = {}
  local items = type(result) == "table" and type(result.items) == "table" and result.items or {}
  for _, item in ipairs(items) do
    if type(item) == "table" and type(item.key) == "string" and type(item.value) == "table" then
      stored[item.key] = item.value
    end
  end
  for _, id in ipairs(ids) do
    local value = stored[id]
    if value ~= nil and type(value.note) == "string" then
      notes[#notes + 1] = { note = value.note, by_claimed = text_or_nil(value.by), note_id = id }
    else
      wf.log("steering: note " .. id .. " is not in the store for this run and is skipped")
    end
  end
  if #notes > 0 then
    wf.log("steering: " .. #notes .. " note(s) read")
  end
  return notes
end

-- The verdict a ready signal carries: the payload is `{verdict_id, blob}`, the ids of a verdict in Centurion''s store and of the
-- version it names. It is nil for any other payload, which the drain skips.
local function ready_verdict(payload)
  local ok, document = pcall(json.decode, payload)
  if not ok or type(document) ~= "table" then
    return nil
  end
  local id, blob = document.verdict_id, document.blob
  if type(id) ~= "string" or #id < 1 or #id > READY_VERDICT_ID_MAX_BYTES or utf8.len(id) == nil then
    return nil
  end
  for index = 1, #id do
    local byte = string.byte(id, index)
    if byte < 32 or byte == 127 then
      return nil
    end
  end
  if type(blob) ~= "string" or (#blob ~= 40 and #blob ~= 64) or regex.find(blob, [[^[0-9a-f]+$]]) == nil then
    return nil
  end
  return { verdict_id = id, blob = blob }
end

-- The ready verdicts sent to this run since the last call, oldest first: a list of {verdict_id, blob}. A
-- person or a reviewer workflow marks a spec version ready with `centurion.spec.ready`, which records the verdict in Centurion''s
-- store and, for the current version, signals the run that records the versions (its conductor) `spec.ready` with the
-- verdict''s id and the version''s blob. The run waits at the spec gate, an interaction, so the signal waits in the inbox: ready is a verdict, not an answer, and
-- the gate still waits for approve or reject. The drain reads the inbox with a receive that does not wait, under the keys
-- phase-N.ready-M, until it is empty or 32 signals were read; a payload that is not a verdict is logged and skipped. It reads no
-- store row. The caller compares each blob with its current version: a verdict on another version is history and changes
-- nothing. A conductor drains before it asks the spec gate, so a version marked ready is asked again without `revise`.
-- Sequential only: refused inside a parallel thunk. Takes no argument.
function wf.ready(...)
  if collecting then
    refuse("ready_in_thunk", "ready() cannot run inside a parallel thunk: read the verdicts before it")
  end
  if select("#", ...) ~= 0 then
    refuse("invalid_ready", "ready takes no arguments")
  end
  local verdicts = {}
  local received = 0
  while received < READY_VERDICTS_PER_DRAIN do
    sequence = sequence + 1
    local key = "phase-" .. phase_index .. ".ready-" .. sequence
    local payload = workflow.receive(key, READY_SIGNAL, { timeout_ms = 0 })
    if payload == nil then
      break
    end
    received = received + 1
    local verdict = ready_verdict(payload)
    if verdict == nil then
      wf.log("ready: " .. key .. " carries no verdict and is skipped")
    else
      verdicts[#verdicts + 1] = verdict
    end
  end
  return verdicts
end

-- True when @p label is a UTF-8 string of at most 128 bytes without control characters. The sandbox has no string
-- patterns, so it reads the bytes.
local function valid_label(label)
  if type(label) ~= "string" or #label > CHANGES_LABEL_MAX_BYTES or utf8.len(label) == nil then
    return false
  end
  for index = 1, #label do
    local byte = string.byte(label, index)
    if byte < 32 or byte == 127 then
      return false
    end
  end
  return true
end

-- A snapshot of what the run''s agents changed in the shared worktree, read-only. It calls the
-- `centurion.workspace@1` activity under the key phase-N.changes-M and passes that key as the snapshot''s key, and needs a
-- `workspace.changes` grant in the bundle''s manifest ({repository}, the same repository as `agent.run`). The capability
-- records a successful snapshot in Centurion''s store under the root run, this run and the key; the store is the record, and
-- `centurion workspace history` reads it. The first snapshot under a key stays: a repeat of the call returns it. It returns
-- the snapshot
--   {base_commit, head, files = {{path, status, added, removed, path_truncated}, ...}, diff, truncated}
-- or, when there is nothing to read, `nil, reply` with `reply.error` = "no_worktree" (no agent call made a worktree yet) or
-- "git_failed"; those record nothing. A store that cannot record the snapshot ends the run `store_unavailable`. The file list
-- holds at most 256 files and the diff at most 32 KiB, so `truncated` can be true: the diff may hide most of a large change.
-- The snapshot covers the whole shared worktree, so parallel children''s writes are mixed in it. Call it before each gate so
-- the person who answers sees what changed. Its text comes from the agent''s files: treat it as untrusted. Sequential only:
-- refused inside a parallel thunk.
-- @param label Optional text, at most 128 bytes, that names the call in the record; default empty.
function wf.changes(label)
  if collecting then
    refuse("changes_in_thunk", "changes() cannot run inside a parallel thunk: read the workspace before it")
  end
  if label == nil then
    label = ""
  end
  if not valid_label(label) then
    refuse("invalid_changes", "changes label must be a UTF-8 string of at most 128 bytes without control characters")
  end
  sequence = sequence + 1
  local key = "phase-" .. phase_index .. ".changes-" .. sequence
  local body, error_json = workflow.try_activity(key, wf.WORKSPACE_ACTIVITY, json.encode({ label = label, key = key }),
    { attempt_timeout_ms = CHANGES_TIMEOUT_MS, retry = { max_attempts = 1 } })
  if body == nil then
    local cause = decode_cause(error_json)
    end_run(failure_code(cause), "changes call " .. key .. " failed: " .. tostring(cause.message), { key = key, cause = cause })
  end
  local reply = json.decode(body)
  if reply.error ~= nil then
    return nil, reply
  end
  return reply
end

-- Prepares a branch of the granted repository for publication: it checks the branch, the title and the body, reads the base on
-- the remote, and records a publication (the head commit, the commits and the changed paths) in Centurion''s store. Nothing is
-- pushed. It returns `{publication_id, block, head}`: `block` is the text the host rendered (the repository, base, branch, head,
-- commits, every changed path, the title and the body quoted line by line), which the gate that asks for approval must hold byte
-- for byte, and `publication_id` goes to `wf.gate` as `{ publication = id }` and to `wf.publish`.
-- The call needs a `git.publish` grant in the bundle''s manifest (see the Lua reference) and a bundle installed from a file. A
-- refusal ends the run with its code (`branch_invalid`, `branch_not_prefixed`, `branch_is_base`, `title_invalid`,
-- `body_too_large`, `text_invalid`, `mention_in_text`, `too_many_commits`, `too_many_paths`, `path_not_listable`,
-- `path_dropped`, `head_missing`, `no_commits`, `base_unreadable`, `url_rewritten`, `repository_unreadable`, ...). Sequential
-- only: refused inside a parallel thunk.
-- @param opts {branch = string, title = string, body = string}: the branch to publish (under the granted prefix), a one-line
-- title, and a body that may be empty. Text with an `@` that GitHub would read as a mention is refused: write it as `@` followed
-- by a zero-width space.
function wf.publish_prepare(opts)
  if collecting then
    refuse("publish_in_thunk", "publish_prepare() cannot run inside a parallel thunk: prepare before it")
  end
  if type(opts) ~= "table" then
    refuse("invalid_publish", "publish_prepare takes {branch, title, body}")
  end
  for key in pairs(opts) do
    if key ~= "branch" and key ~= "title" and key ~= "body" then
      refuse("invalid_publish", "publish_prepare option " .. tostring(key) .. " is not branch, title or body")
    end
  end
  if type(opts.branch) ~= "string" or type(opts.title) ~= "string" or type(opts.body) ~= "string" then
    refuse("invalid_publish", "publish_prepare needs the strings branch, title and body")
  end
  sequence = sequence + 1
  local key = "phase-" .. phase_index .. ".publish-" .. sequence
  local body, error_json = workflow.try_activity(key, wf.PUBLISH_PREPARE_ACTIVITY,
    json.encode({ branch = opts.branch, title = opts.title, body = opts.body, step_key = key }),
    { attempt_timeout_ms = PUBLISH_ATTEMPT_TIMEOUT_MS, retry = { max_attempts = PUBLISH_ATTEMPTS } })
  if body == nil then
    local cause = decode_cause(error_json)
    end_run(failure_code(cause), "publish_prepare " .. key .. " failed: " .. tostring(cause.message), { key = key, cause = cause })
  end
  return json.decode(body)
end

-- Publishes a prepared branch after a person approved the gate that showed it: it pushes the approved head commit to the branch
-- (which must not exist on the remote yet, or stand at that commit; it never forces) and opens a draft pull request, or adopts
-- the one an earlier attempt opened. It returns `{publication_id, pr_number, node_id, url, head, branch, outcome}` with
-- `outcome` "opened", "adopted" (found, not made) or "recorded" (an earlier call finished already). The host reads the store
-- for the approval: a gate that is not this publication''s, or was not approved by a person under the action `publish`, ends
-- the run `not_approved` or `publication_mismatch` with nothing pushed. A push or a pull request that GitHub did not answer
-- clearly is tried again, and the retry reads the remote first. It needs the same `git.publish` grant as `wf.publish_prepare`.
-- Sequential only: refused inside a parallel thunk.
-- @param publication_id The id `wf.publish_prepare` returned.
-- @param gate_key The key of the gate that showed it: the `key` of the answer `wf.gate` returned.
function wf.publish(publication_id, gate_key)
  if collecting then
    refuse("publish_in_thunk", "publish() cannot run inside a parallel thunk: publish after it")
  end
  if type(publication_id) ~= "string" or type(gate_key) ~= "string" then
    refuse("invalid_publish", "publish takes the publication id and the gate''s key")
  end
  sequence = sequence + 1
  local key = "phase-" .. phase_index .. ".publish-" .. sequence
  local body, error_json = workflow.try_activity(key, wf.PUBLISH_ACTIVITY,
    json.encode({ publication_id = publication_id, gate_key = gate_key }),
    { attempt_timeout_ms = PUBLISH_ATTEMPT_TIMEOUT_MS, retry = { max_attempts = PUBLISH_ATTEMPTS } })
  if body == nil then
    local cause = decode_cause(error_json)
    end_run(failure_code(cause), "publish " .. key .. " failed: " .. tostring(cause.message), { key = key, cause = cause })
  end
  return json.decode(body)
end

-- Takes the work an isolated call kept into the run''s shared worktree. @p workspace is the `workspace` of an isolated call''s
-- reply. Work kept in a worktree of its own is otherwise out of every other call''s reach, and the host merges it, three ways
-- against the state the isolated call began from, in the root run''s own store: the repository gains no object and no ref. The
-- call needs a `workspace.take` grant ({repository}, the same repository as `agent.run`) in the bundle''s manifest, and runs
-- the `centurion.take@1` activity under the key phase-N.take-M. It returns
--   {outcome = "taken" | "unchanged", kept_commit, base_commit, state_commit, files}
-- where `files` counts the paths the take changed in the worktree and `unchanged` says the worktree already held the work. When
-- @p workspace is nil or the call kept nothing (it changed no file, or it was not isolated) it returns `{outcome =
-- "nothing_kept"}` and makes no call. A merge that conflicts changes nothing and ends the run `take_conflict`, whose message
-- names the call and the paths in conflict; `try` of a translated script, or a pcall, catches it. The same goes for
-- `take_nothing_kept`, `take_worktree_busy`, `take_worktree_changed` and `take_failed`. The kept worktree stays where it is.
-- Takes of several calls are made in the order they are written, one after the other: write the order. Sequential only:
-- refused inside a parallel thunk, which only describes its call.
-- @param workspace The `workspace` of an isolated call''s reply, or nil.
function wf.take(workspace)
  if collecting then
    refuse("take_in_thunk", "take() cannot run inside a parallel thunk: take after the parallel call")
  end
  if workspace == nil then
    return { outcome = "nothing_kept" }
  end
  if type(workspace) ~= "table" then
    refuse("invalid_take", "take takes the workspace of an isolated call''s reply")
  end
  if workspace.kept ~= true or type(workspace.ref) ~= "string" then
    return { outcome = "nothing_kept" }
  end
  local prefix = "refs/centurion/calls/"
  local id = string.sub(workspace.ref, #prefix + 1)
  if string.sub(workspace.ref, 1, #prefix) ~= prefix
    or regex.find(id, [[^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$]]) == nil then
    refuse("invalid_take", "the workspace names no call that kept its work")
  end
  sequence = sequence + 1
  local key = "phase-" .. phase_index .. ".take-" .. sequence
  local body, error_json = workflow.try_activity(key, wf.TAKE_ACTIVITY, json.encode({ activity_id = id }),
    { attempt_timeout_ms = TAKE_TIMEOUT_MS, retry = { max_attempts = 1 } })
  if body == nil then
    local cause = decode_cause(error_json)
    end_run(failure_code(cause), "take call " .. key .. " failed: " .. tostring(cause.message), { key = key, cause = cause })
  end
  return json.decode(body)
end

-- True when @p path is a UTF-8 string of 1 to 256 bytes without a control character that does not start with a slash.
-- The capability checks the rest (no empty, `.`, `..` or `.git` segment) and refuses what it does not accept.
local function valid_spec_path(path)
  return type(path) == "string" and #path >= 1 and #path <= SPEC_PATH_MAX_BYTES and utf8.len(path) ~= nil
    and string.byte(path, 1) ~= 47 and regex.find(path, [=[[\x00-\x1f\x7f]]=]) == nil
end

-- One call of centurion.store-document@1 under the key phase-N.document-M. It returns the decoded reply, or nil and the reply when the
-- reply names an error. An activity that failed ends the run.
local function call_spec(request, what)
  sequence = sequence + 1
  local key = "phase-" .. phase_index .. ".document-" .. sequence
  local body, error_json = workflow.try_activity(key, wf.DOCUMENT_ACTIVITY, json.encode(request),
    { attempt_timeout_ms = SPEC_TIMEOUT_MS, retry = { max_attempts = 1 } })
  if body == nil then
    local cause = decode_cause(error_json)
    end_run(failure_code(cause), what .. " call " .. key .. " failed: " .. tostring(cause.message), { key = key, cause = cause })
  end
  local reply = json.decode(body)
  if reply.error ~= nil then
    return nil, reply
  end
  return reply
end

-- The number of spec versions this evaluation has recorded: the next version''s number is one more.
local spec_revisions = 0

-- Records one version of a spec: it reads @p path, a relative path in the root run''s worktree,
-- through the `centurion.store-document@1` activity under the key phase-N.document-M, and the activity writes the version, with the answers
-- when given, to Centurion''s store in one transaction before it completes. It needs a `store.document` grant ({repository},
-- the same repository as `agent.run`) in the bundle''s manifest. It returns the version
--   {run_id, revision, path, blob, bytes, lines, text, created}
-- where `run_id` is the root run''s id (the one `centurion annotate` takes), `revision` counts the versions recorded in this run
-- from 1, `blob` is the git blob id of the file''s bytes in the repository''s object format (the id the spec commit holds), `text`
-- is the file (at most 64 KiB, UTF-8) and `created` is false when the identical version was already stored (a retry after the
-- commit). It returns `nil, reply` with `reply.error` = "no_worktree", "git_failed", "spec_unreadable" (missing, not a regular
-- file, a link, not UTF-8), "spec_too_large" (the encoded result would pass 64 KiB), "store_unavailable" (no store is configured
-- or it cannot be written) or "record_conflict" (this revision is stored with other content, as when the spec file changed
-- between a committed write and its retry), and the revision is not used. The text comes from an agent''s file: treat it as
-- untrusted. Sequential only: refused inside a parallel thunk.
-- @param path The spec file, relative to the worktree.
-- @param answered Optional {batch_id = 64 hex digits, answers = {{id, verdict = "applied"|"declined"|"answered", text}, ...}}:
--        the batch this version answers, and exactly one answer for each of its comments.
function wf.spec_version(path, answered)
  if collecting then
    refuse("spec_in_thunk", "spec_version() cannot run inside a parallel thunk: read the spec before it")
  end
  if not valid_spec_path(path) then
    refuse("invalid_spec", "spec path must be a relative UTF-8 path of 1 to 256 bytes without control characters")
  end
  local request = { op = "version", path = path, revision = spec_revisions + 1 }
  if answered ~= nil then
    if type(answered) ~= "table" or not batch_id_ok(answered.batch_id) or type(answered.answers) ~= "table"
      or #answered.answers < 1 then
      refuse("invalid_spec", "answered must be {batch_id, answers} with a 64-digit batch id and at least one answer")
    end
    local answers = {}
    for index, each in ipairs(answered.answers) do
      answers[index] = each
    end
    request.answered = { batch_id = answered.batch_id, answers = json.array(answers) }
  end
  local reply, failure = call_spec(request, "spec version")
  if reply == nil then
    return nil, failure
  end
  spec_revisions = spec_revisions + 1
  return reply
end

-- Reads the comment batch a person sent when they answered a gate `revise`: the batch the
-- `centurion.store-document@1` activity holds in Centurion''s store for this run''s root and this run (the conductor), under the id the
-- answer names, under the key phase-N.document-M. It is one activity call. The store checks that the batch hashes to its id, so
-- what comes back is the batch as `centurion annotate send` stored it, unvalidated: wf.validate_batch reads it against the
-- current version and the gate. It returns the batch, or `nil, reply` with `reply.error` = "batch_missing" (the store holds no
-- such batch for this run, or its rows no longer match their canonical form) or "store_unavailable". All of its text is untrusted.
-- Sequential only: refused inside a parallel thunk.
-- @param batch_id The `batch` of the revise answer: 64 lowercase hex digits.
function wf.spec_batch(batch_id)
  if collecting then
    refuse("spec_in_thunk", "spec_batch() cannot run inside a parallel thunk: read the comments before it")
  end
  if not batch_id_ok(batch_id) then
    refuse("invalid_spec", "spec_batch takes a batch id of 64 lowercase hex digits")
  end
  local reply, failure = call_spec({ op = "batch", batch_id = batch_id }, "spec batch")
  if reply == nil then
    return nil, failure
  end
  return reply
end

-- The body of a child run: one agent call whose request is the child''s input. It completes with
-- {outcome, value, cost_usd, reason}, and for version 2 the `vendor` too: any agent outcome is a value, and `value` is set
-- only when it completed. It fails only when the activity failed, with that failure''s code. The bundle named by
-- wf.CHILD_BUNDLE calls this from its main.lua with version 2, `centurion.agent@2`; without a version it calls
-- `centurion.agent@1`, as `centurion-agent-call@1` always has. wf.CHILD_BUNDLE_V3 calls it with version 3,
-- `centurion.agent@3`, and its completion adds the call''s workspace object (`reply.workspace`).
-- @param version Optional: 2 for `centurion.agent@2`, 3 for `centurion.agent@3`; nil for `centurion.agent@1`.
function wf.run_child(version)
  if version ~= nil and version ~= 2 and version ~= 3 then
    return workflow.fail(json.encode({ code = "invalid_options", message = "run_child takes no version, 2 or 3",
      retryable = false }))
  end
  local activity = wf.AGENT_ACTIVITY_V1
  if version == 2 then
    activity = wf.AGENT_ACTIVITY
  elseif version == 3 then
    activity = wf.AGENT_ACTIVITY_V3
  end
  local request = json.decode(workflow.input())
  local on_refusal = request.on_refusal
  request.on_refusal = nil
  local body, error_json = workflow.try_activity("call", activity, json.encode(request), call_options(request))
  if body == nil then
    local cause = decode_cause(error_json)
    return workflow.fail(json.encode({
      code = failure_code(cause),
      message = "agent call failed: " .. tostring(cause.message),
      retryable = false,
      cause = cause,
    }))
  end
  local reply = json.decode(body)
  local value = nil
  local returned = nil
  if on_refusal == "return" and returns_despite_refusal(reply, request) then
    returned = refusals_of(reply)
  end
  if reply.outcome == "completed" or returned ~= nil then
    value = reply.answer
    if request.schema ~= nil then
      value = reply.structured
    end
  end
  local vendor = nil
  if version ~= nil then
    vendor = reply.vendor
  end
  local workspace = nil
  if version == 3 then
    workspace = reply.workspace
  end
  return workflow.complete(json.encode({
    outcome = reply.outcome,
    value = value,
    cost_usd = reply.cost_usd,
    reason = reply.reason,
    vendor = vendor,
    workspace = workspace,
    refusals = returned,
  }))
end

-- Runs each thunk and returns their results, in order, once every call has finished. A thunk is a function that
-- returns the prompt and, optionally, the options of one agent call; it runs in this run and must not call wf.agent.
-- Each call is a child run of wf.CHILD_BUNDLE, with the grant narrowed to agent.run. The group
-- waits for all of them (collect_all).
--
-- Returns `results, failures, costs, workspaces`. `results.n` is the number of thunks and a slot is nil when that call''s outcome was not
-- `completed`, so read it with `for i = 1, results.n`. `failures` lists {index, outcome, reason} for those calls. `costs`
-- holds the recorded `cost_usd` of each call (0 when the call recorded none), `costs.n` and their sum `costs.total`, for
-- every outcome: a call that did not complete still cost. `workspaces[i]` is the `reply.workspace` of an item with
-- `isolation = "worktree"` (its path, and whether it was kept with its commit and ref), nil for any other. A child
-- that did not complete (failed, refused, cancelled, nondeterministic) is an infrastructure failure: the run ends with
-- parallel_child_failed, naming the item, its status and its error.
--
-- An item may name either vendor. Every child without `isolation` shares the root run''s one worktree, so those calls
-- are for read-only tools or for writes to disjoint paths, and an item with `isolation = "worktree"` writes in a worktree
-- of its own (a group with one such item runs every item through wf.CHILD_BUNDLE_V3, which sends version 2''s requests
-- to version 3 unchanged); an item with `commands`, or a Codex item with Edit or Write
-- (which runs in Codex''s workspace-write sandbox), can write as well, and two builds in one tree collide. A Codex call
-- reports no cost, so its slot in `costs` is 0. Each item is one attempt of the tree''s 16, across both vendors.
-- @param opts.concurrency Children running at once: 1 to 256, default 4.
function wf.parallel(thunks, opts)
  if type(thunks) ~= "table" then
    refuse("invalid_thunks", "parallel takes a list of functions")
  end
  opts = opts or {}
  local concurrency = opts.concurrency or DEFAULT_CONCURRENCY
  if math.type(concurrency) ~= "integer" or concurrency < 1 or concurrency > MAX_CONCURRENCY then
    refuse("invalid_options", "parallel concurrency must be an integer from 1 to 256")
  end
  local count = #thunks
  if count == 0 then
    return { n = 0 }, {}, { n = 0, total = 0 }
  end

  local items = {}
  local checked = {}
  local isolated = false
  collecting = true
  for index = 1, count do
    local thunk = thunks[index]
    if type(thunk) ~= "function" then
      collecting = false
      refuse("invalid_thunks", "parallel item " .. index .. " is not a function")
    end
    -- A thunk that raises must not leave the guard set: reset it, then raise the same error.
    local ok, prompt, options = pcall(thunk)
    if not ok then
      collecting = false
      error(prompt, 0)
    end
    local request, options_checked = request_for(prompt, options)
    if options_checked.uses ~= nil then
      collecting = false
      refuse("unsupported_option", "agent option uses is not supported on a parallel item: make the call with wf.agent")
    end
    isolated = isolated or request.isolation ~= nil
    -- The child reads on_refusal from its input and takes it out before the call: the activity never sees it.
    if options_checked.on_refusal == "return" then
      request.on_refusal = "return"
    end
    items[index] = { key = "item-" .. index, input = json.encode(request) }
    checked[index] = options_checked
  end
  collecting = false

  sequence = sequence + 1
  local group = "phase-" .. phase_index .. ".parallel-" .. sequence
  for index = 1, count do
    log_metadata(group .. ".item-" .. index, checked[index])
  end
  workflow.children(group, {
    workflow = isolated and wf.CHILD_BUNDLE_V3 or wf.CHILD_BUNDLE,
    items = items,
    concurrency = concurrency,
    on_failure = "collect_all",
    grants = { "agent.run" },
  })

  local results = { n = count }
  local failures = {}
  local costs = { n = count, total = 0 }
  local workspaces = { n = count }
  for index = 1, count do
    local status, body = workflow.child_result(group, "item-" .. index)
    if status ~= "completed" then
      local ok, decoded = pcall(json.decode, body)
      end_run("parallel_child_failed", "parallel item " .. index .. " ended as " .. tostring(status), {
        group = group,
        item = index,
        status = status,
        error = ok and decoded or body,
      })
    end
    local reply = json.decode(body)
    costs[index] = type(reply.cost_usd) == "number" and reply.cost_usd or 0
    costs.total = costs.total + costs[index]
    workspaces[index] = reply.workspace
    if type(reply.refusals) == "table" then
      note_refusals(group .. ".item-" .. index, reply.refusals)
    end
    if reply.outcome == "completed" or (reply.refusals ~= nil and reply.value ~= nil) then
      results[index] = reply.value
    else
      failures[#failures + 1] = { index = index, outcome = reply.outcome, reason = reply.reason }
    end
  end
  return results, failures, costs, workspaces
end

-- The values of a parallel''s results that are not nil, in order.
function wf.compact(results)
  local values = {}
  for index = 1, results.n or #results do
    if results[index] ~= nil then
      values[#values + 1] = results[index]
    end
  end
  return values
end

-- The value a bundle completes with: the result and the log, so the record shows what the run decided and why.
-- With any refusal a call returned its answer despite (`on_refusal = "return"`), the record lists them too, each
-- {call, tool, target}.
function wf.finish(value)
  local record = { result = value, logs = wf.logs(), phase = phase_title }
  if #refusals > 0 then
    record.refusals = wf.refusals()
  end
  return workflow.complete(json.encode(record))
end

-- The refusals so far, each {call, tool, target}, oldest first: the tool uses a vendor refused in calls made with
-- `on_refusal = "return"`, here and in the child runs that handed theirs over with wf.add_refusals.
function wf.refusals()
  local copy = {}
  for index, entry in ipairs(refusals) do
    copy[index] = { call = entry.call, tool = entry.tool, target = entry.target }
  end
  return copy
end

-- Adds the refusals a child run returned (wf.refusals() of the child) under @p prefix, the child''s name in this run:
-- each keeps its own call, after the prefix and a slash. Entries that are not {call, tool} tables are skipped.
function wf.add_refusals(prefix, list)
  if type(prefix) ~= "string" or type(list) ~= "table" then
    return
  end
  for _, entry in ipairs(list) do
    if type(entry) == "table" and type(entry.tool) == "string" then
      local target = type(entry.target) == "string" and entry.target or nil
      note_refusals(prefix .. "/" .. tostring(entry.call), { { tool = entry.tool, target = target } })
    end
  end
end

-- Model turns and Centurion''s tools. A model turn is one call of
-- `centurion.turn@1`: one turn of Claude Code or Codex with no tool of the vendor''s own, or of the Anthropic API (vendor
-- `anthropic`); the workflow holds the conversation in content blocks (`text`, `json`, `tool_use`,
-- `tool_result`, and `opaque` for an anthropic thinking block, kept in place and sent back as it came). A tool is a definition the turn carries to
-- the model and the activity that runs it. A bundle that makes turns holds a `turn.call` grant, and one that reads files a
-- `workspace.read` grant naming the repository.

-- The activity of a model turn, and the activity of the read tool.
wf.TURN_ACTIVITY = "centurion.turn@1"
wf.READ_FILE_ACTIVITY = "centurion.read_file@1"

-- The loop''s turn limit when the caller names none, and its greatest.
local DEFAULT_MAX_TURNS = 8
local MAX_TURNS = 32
-- Loops started by this run so far: each loop''s keys carry its number, so two loops in one phase never share a key.
local loops = 0

-- A tool definition: `name` ([a-z][a-z0-9_]*), `description`, `input_schema` (a JSON schema object; for a Codex turn in
-- the strict subset: every object lists all its properties in `required` and sets additionalProperties to false) and
-- `activity`, the `<namespace>.<name>@<version>` that runs it with the tool''s input. A member of the input that is
-- JSON null is dropped before the activity runs, so an optional member can be written as nullable. `uses`, optional, is
-- what each run of the tool takes of the host''s pools, as wf.agent''s.
function wf.tool(definition)
  if type(definition) ~= "table" or type(definition.name) ~= "string" or regex.find(definition.name, [[^[a-z][a-z0-9_]{0,63}$]]) == nil then
    refuse("invalid_tool", "a tool needs a name of [a-z][a-z0-9_]*")
  end
  if type(definition.description) ~= "string" or definition.description == "" then
    refuse("invalid_tool", "tool " .. definition.name .. " needs a description")
  end
  if type(definition.input_schema) ~= "table" then
    refuse("invalid_tool", "tool " .. definition.name .. " needs an input_schema table")
  end
  if type(definition.activity) ~= "string" or regex.find(definition.activity, [[^[a-z0-9_.-]+@[0-9]+$]]) == nil then
    refuse("invalid_tool", "tool " .. definition.name .. " needs an activity such as centurion.read_file@1")
  end
  return {
    name = definition.name,
    description = definition.description,
    input_schema = definition.input_schema,
    activity = definition.activity,
    uses = definition.uses,
  }
end

-- Centurion''s own tools. read_file reads one regular file of the repository the `workspace.read` grant names, never
-- following a symbolic link.
wf.tools = {
  read_file = wf.tool({
    name = "read_file",
    description = "Read one file of the repository by its path relative to the repository''s root, such as src/main.c. "
      .. "Returns the content (encoding utf8, or base64 for binary), the file''s size, and truncated = true when the file "
      .. "goes on past what was read; read a range with offset and length (bytes), or pass null for both.",
    input_schema = {
      type = "object",
      required = json.array({ "path", "offset", "length" }),
      additionalProperties = false,
      properties = {
        path = { type = "string" },
        offset = { anyOf = json.array({ { type = "integer" }, { type = "null" } }) },
        length = { anyOf = json.array({ { type = "integer" }, { type = "null" } }) },
      },
    },
    activity = wf.READ_FILE_ACTIVITY,
  }),
}

-- One model turn under @p key: the turn''s reply, decoded. An activity that failed, as a turn outside the grant does
-- (`turn_input_refused`), ends the run.
local function call_turn(key, request, uses)
  local body, error_json = workflow.try_activity(key, wf.TURN_ACTIVITY, json.encode(request), call_options(request, uses))
  if body == nil then
    local cause = decode_cause(error_json)
    end_run(failure_code(cause), "model turn " .. key .. " failed: " .. tostring(cause.message), { key = key, cause = cause })
  end
  return json.decode(body)
end

-- The request a turn sends: the caller''s fields, with each tool''s definition and without its activity.
local function turn_request(request, messages, tools, budget)
  local out = {
    vendor = request.vendor,
    model = request.model,
    effort = request.effort,
    system = request.system,
    messages = messages,
    response_schema = request.response_schema,
    max_budget_usd = budget,
    deadline_ms = request.deadline_ms,
  }
  if tools ~= nil and #tools > 0 then
    local definitions = {}
    for index, each in ipairs(tools) do
      definitions[index] = { name = each.name, description = each.description, input_schema = each.input_schema }
    end
    out.tools = json.array(definitions)
  end
  return out
end

local function check_turn_request(request, name)
  if collecting then
    refuse("turn_in_thunk", name .. "() cannot run inside a parallel thunk")
  end
  if type(request) ~= "table" or type(request.messages) ~= "table" or #request.messages == 0 then
    refuse("invalid_turn", name .. " takes a request table with messages")
  end
  if type(request.deadline_ms) ~= "number" then
    refuse("invalid_turn", name .. " needs deadline_ms")
  end
end

-- One model turn. @p request: vendor, model, effort, system, messages, tools (definitions from wf.tool or
-- wf.tools), response_schema, max_budget_usd (required for Claude, optional for anthropic, refused for Codex),
-- deadline_ms and, as wf.agent''s, uses. Returns the reply: `outcome`, `content`,
-- `stop_reason`, `structured` (the answer when a response_schema was given) and `model_calls` (usage, cost, latency).
-- An outcome that is not `completed` is a value; an activity failure ends the run.
function wf.model(request)
  check_turn_request(request, "model")
  sequence = sequence + 1
  local key = "phase-" .. phase_index .. ".turn-" .. sequence
  return call_turn(key, turn_request(request, request.messages, request.tools, request.max_budget_usd), request.uses)
end

-- Drops the members of a tool''s input that are JSON null.
local function without_nulls(input)
  local out = {}
  for name, value in pairs(input) do
    if value ~= json.null then
      out[name] = value
    end
  end
  return json.object(out)
end

-- True when a tool''s result reports a failure: a table whose `outcome` is set and is neither `read` nor `completed`.
local function tool_failed(result)
  return type(result) == "table" and result.outcome ~= nil and result.outcome ~= "read" and result.outcome ~= "completed"
end

-- The tool loop. Each turn is a `centurion.turn@1` activity; each tool call the model asks for is its own
-- activity, run one after another in the order asked, keyed by the turn''s key and the tool call''s id; the results go back
-- in one user message. An unknown tool, or a tool activity that failed, becomes an error result the model sees. The loop
-- stops at an answer (`completed`), at `opts.max_turns` turns (`turn_limit`, default 8, at most 32), when the loop''s
-- `max_budget_usd` is spent (`budget_exceeded`; Claude and anthropic turns report dollars), or at a turn that did not
-- complete (its outcome, such as an anthropic turn''s `rate_limited` or `budget_exceeded`).
-- Returns {outcome, reason, content, structured, messages, model_calls, tool_calls}: the final content, the parsed answer
-- when a response_schema was given, the whole conversation, every turn''s metrics, and each tool call''s name, id, key,
-- outcome (the tool''s own, such as `read` or `not_found`; `unknown_tool`; `activity_failed`) and whether it failed. Replay reads every turn and tool call from history.
-- @param opts max_turns; parallel is reserved and refused until it is built.
function wf.tool_loop(request, opts)
  check_turn_request(request, "tool_loop")
  opts = opts or {}
  if opts.parallel then
    refuse("unsupported_option", "tool_loop''s parallel option is not built yet: tool calls run one after another")
  end
  local max_turns = opts.max_turns or DEFAULT_MAX_TURNS
  if type(max_turns) ~= "number" or max_turns < 1 or max_turns > MAX_TURNS or max_turns ~= math.floor(max_turns) then
    refuse("invalid_turn", "max_turns must be a whole number from 1 to " .. MAX_TURNS)
  end
  local tools = request.tools or {}
  local by_name = {}
  for _, each in ipairs(tools) do
    by_name[each.name] = each
  end
  loops = loops + 1
  local prefix = "phase-" .. phase_index .. ".loop-" .. loops
  local messages = {}
  for index, message in ipairs(request.messages) do
    messages[index] = message
  end
  local model_calls = {}
  local tool_calls = {}
  local budget = request.max_budget_usd
  local function finish(outcome, extra)
    local out = {
      outcome = outcome,
      messages = json.array(messages),
      model_calls = json.array(model_calls),
      tool_calls = json.array(tool_calls),
    }
    for name, value in pairs(extra or {}) do
      out[name] = value
    end
    return out
  end

  for turn = 1, max_turns do
    if budget ~= nil and budget <= 0 then
      return finish("budget_exceeded")
    end
    local key = prefix .. ".turn-" .. turn
    local reply = call_turn(key, turn_request(request, json.array(messages), tools, budget), request.uses)
    for _, each in ipairs(reply.model_calls or {}) do
      model_calls[#model_calls + 1] = each
      if budget ~= nil and type(each.cost_usd) == "number" then
        budget = budget - each.cost_usd
      end
    end
    if reply.outcome ~= "completed" then
      return finish(reply.outcome, { reason = reply.reason })
    end
    messages[#messages + 1] = { role = "assistant", content = reply.content }
    if reply.stop_reason ~= "tool_use" then
      return finish("completed", { content = reply.content, structured = reply.structured })
    end
    local results = {}
    for _, block in ipairs(reply.content) do
      if block.type == "tool_use" then
        local definition = by_name[block.name]
        local call_key = key .. ".call-" .. block.id
        local content
        local failed
        local outcome
        if definition == nil then
          content = { { type = "text", text = "There is no tool named " .. tostring(block.name) .. "." } }
          failed = true
          outcome = "unknown_tool"
        else
          local body, error_json = workflow.try_activity(call_key, definition.activity, json.encode(without_nulls(block.input)), {
            retry = { max_attempts = 1 },
            uses = definition.uses,
          })
          if body == nil then
            local cause = decode_cause(error_json)
            content = { { type = "text", text = "The tool failed: " .. tostring(cause.code) .. ": " .. tostring(cause.message) } }
            failed = true
            outcome = "activity_failed"
          else
            local value = json.decode(body)
            content = { { type = "json", value = value } }
            failed = tool_failed(value)
            outcome = type(value) == "table" and type(value.outcome) == "string" and value.outcome or "completed"
          end
        end
        results[#results + 1] = { type = "tool_result", tool_use_id = block.id, content = json.array(content), is_error = failed }
        tool_calls[#tool_calls + 1] = { name = block.name, id = block.id, key = call_key, outcome = outcome, failed = failed }
      end
    end
    messages[#messages + 1] = { role = "user", content = json.array(results) }
  end
  return finish("turn_limit")
end

---------------------------------------------------------------------------------------------------------------------
-- A batch of a person''s comments on a document: the check of what wf.spec_batch read against the version it was written
-- on and the gate it answers. Pure: no call to the world, and it never raises for bad data.
---------------------------------------------------------------------------------------------------------------------

local function absent(value)
  return value == nil or value == json.null
end

-- A sequence: a table whose keys are exactly 1..n (the empty table counts).
local function is_list(value)
  if type(value) ~= "table" then
    return false
  end
  local count = 0
  for key in pairs(value) do
    if math.type(key) ~= "integer" then
      return false
    end
    count = count + 1
  end
  for index = 1, count do
    if value[index] == nil then
      return false
    end
  end
  return true
end

-- A table with string keys only (the empty table counts).
local function is_object(value)
  if type(value) ~= "table" then
    return false
  end
  for key in pairs(value) do
    if type(key) ~= "string" then
      return false
    end
  end
  return true
end

-- The smallest key of @p value that @p allowed (a set) does not name, or nil.
local function unknown_key(value, allowed)
  local extra = {}
  for key in pairs(value) do
    if type(key) ~= "string" or not allowed[key] then
      extra[#extra + 1] = tostring(key)
    end
  end
  if #extra == 0 then
    return nil
  end
  table.sort(extra)
  return extra[1]
end

local function set_of(names)
  local set = {}
  for _, name in ipairs(names) do
    set[name] = true
  end
  return set
end

-- Why @p value is not valid text of @p min to @p max bytes, or nil. Text is UTF-8 without control characters; a
-- multiline text may hold line feeds and tabs.
local function text_problem(value, min, max, multiline)
  if type(value) ~= "string" then
    return "must be a string"
  end
  if #value < min or #value > max then
    return "must be " .. min .. " to " .. max .. " bytes"
  end
  if utf8.len(value) == nil then
    return "must be UTF-8"
  end
  if multiline then
    if regex.find(value, [=[[\x00-\x08\x0b-\x1f\x7f]]=]) then
      return "must not hold a control character"
    end
  elseif regex.find(value, [=[[\x00-\x1f\x7f]]=]) then
    return "must be one line without control characters"
  end
  if min > 0 and regex.find(value, [[\S]]) == nil then
    return "must not be blank"
  end
  return nil
end

-- Why @p path is not a relative path inside a repository, or nil: no leading slash, no backslash, no empty, `.` or `..`
-- segment and no `.git` segment, in any case.
local function path_problem(path, max)
  local problem = text_problem(path, 1, max or 256, false)
  if problem then
    return problem
  end
  if string.byte(path, 1) == 47 then
    return "must be relative to the repository"
  end
  if regex.find(path, [[\\]]) then
    return "must not hold a backslash"
  end
  local start = 1
  while start <= #path + 1 do
    local stop = start
    while stop <= #path and string.byte(path, stop) ~= 47 do
      stop = stop + 1
    end
    local segment = string.sub(path, start, stop - 1)
    if segment == "" then
      return "must not hold an empty segment"
    end
    if segment == "." or segment == ".." then
      return "must not hold a . or .. segment"
    end
    if string.lower(segment) == ".git" then
      return "must not name .git"
    end
    start = stop + 1
  end
  return nil
end

local function integer_problem(value, min, max)
  if math.type(value) ~= "integer" or value < min or value > max then
    return "must be an integer from " .. min .. " to " .. max
  end
  return nil
end

-- The lines of @p text as a list, split on line feeds: a final line without one counts, and a text that ends in a line feed
-- has no empty last line. The empty text has none. One RE2 pass, linear in the text.
local function spec_lines(text)
  local lines = {}
  for terminated, rest in regex.gmatch(text, [=[([^\n]*)\n|([^\n]+)]=]) do
    lines[#lines + 1] = terminated or rest
  end
  return lines
end

local MAX_COMMENTS = 64

local MAX_BATCH_BYTES = 61440

local MAX_COMMENT_BYTES = 2048

local MAX_QUOTE_BYTES = 2048

local MAX_REPLACEMENT_BYTES = 4096

local BATCH_VERSION = 1

local BATCH_KEYS = set_of({
  "version", "batch_id", "gate_run_id", "gate_key", "spec_path", "blob", "actor_kind", "by_claimed", "comments",
})

local COMMENT_KEYS = set_of({ "id", "kind", "lines", "quote", "requirement_id", "text", "replacement" })

local LINES_KEYS = set_of({ "start", "end" })

local COMMENT_KINDS = set_of({ "delete", "insert", "replace", "remark" })

local ACTOR_KINDS = set_of({ "person", "workflow" })

local function invalid_batch(message)
  return nil, "invalid_batch", message
end

local function stale_batch(message)
  return nil, "stale_version", message
end

-- Validates the shape of one comment, and the replacement rules by kind. Returns nil, or a message.
local function comment_problem(comment, seen)
  if not is_object(comment) then
    return "must be an object"
  end
  local extra = unknown_key(comment, COMMENT_KEYS)
  if extra then
    return "unknown key " .. extra
  end
  if type(comment.id) ~= "string" or regex.find(comment.id, [[^[a-z0-9._-]{1,32}$]]) == nil then
    return "id must be 1 to 32 characters of a-z, 0-9, ''.'', ''_'' and ''-''"
  end
  if seen[comment.id] then
    return "id " .. comment.id .. " is used twice"
  end
  seen[comment.id] = true
  if type(comment.kind) ~= "string" or not COMMENT_KINDS[comment.kind] then
    return "kind must be delete, insert, replace or remark"
  end
  local lines = comment.lines
  if not is_object(lines) or unknown_key(lines, LINES_KEYS) or integer_problem(lines.start, 1, 10000000)
    or integer_problem(lines["end"], 1, 10000000) or lines.start > lines["end"] then
    return "lines must be {start, end} with 1 <= start <= end"
  end
  if type(comment.quote) ~= "string" or #comment.quote > MAX_QUOTE_BYTES or utf8.len(comment.quote) == nil then
    return "quote must be UTF-8 of at most " .. MAX_QUOTE_BYTES .. " bytes"
  end
  if not absent(comment.requirement_id) and (type(comment.requirement_id) ~= "string"
    or regex.find(comment.requirement_id, [[^[A-Za-z0-9._-]{1,64}$]]) == nil) then
    return "requirement_id must be 1 to 64 characters of letters, digits, ''.'', ''_'' and ''-''"
  end
  local problem
  if comment.kind == "delete" and comment.text == "" then
    problem = nil
  else
    problem = text_problem(comment.text, 1, MAX_COMMENT_BYTES, true)
  end
  if problem then
    return "text " .. problem
  end
  if comment.kind == "insert" or comment.kind == "replace" then
    problem = text_problem(comment.replacement, 1, MAX_REPLACEMENT_BYTES, true)
    if problem then
      return "replacement " .. problem .. " (required for " .. comment.kind .. ")"
    end
  elseif not absent(comment.replacement) then
    return "replacement is refused for " .. comment.kind
  end
  return nil
end

-- Validates a comment batch against the version it was written on and the gate it answers. It returns the
-- batch when every rule holds, and otherwise `nil, code, message`:
--   `invalid_batch`  the shape is wrong: a key it does not know, a kind, an id, a text or a size out of bounds, a replacement
--                    where it is required or refused, more than 64 comments or more than 60 KiB encoded;
--   `stale_version`  the shape is right but the batch is not about this version and round: another blob or spec path, another
--                    gate, a range past the version''s last line, or a quote that is not the text of its lines.
-- It does not check the batch id: the id is a digest, and the store recomputes it and returns only a batch that hashes to it (wf.spec_batch).
-- @param batch The decoded batch.
-- @param version The recorded version, as wf.spec_version returns it: {path, blob, lines, text}.
-- @param gate_key The key of the gate whose `revise` answer named the batch (`answer.key`, which wf.gate returns). The batch''s
--        `gate_run_id` is not compared here: wf.spec_batch reads only a batch whose gate the calling run opened.
function wf.validate_batch(batch, version, gate_key)
  if not is_object(batch) then
    return invalid_batch("batch must be an object")
  end
  local extra = unknown_key(batch, BATCH_KEYS)
  if extra then
    return invalid_batch("batch: unknown key " .. extra)
  end
  if batch.version ~= BATCH_VERSION or math.type(batch.version) ~= "integer" then
    return invalid_batch("batch: version must be 1")
  end
  if type(batch.batch_id) ~= "string" or regex.find(batch.batch_id, [[^[0-9a-f]{64}$]]) == nil then
    return invalid_batch("batch: batch_id must be 64 lowercase hex digits")
  end
  local problem = text_problem(batch.gate_run_id, 1, 128, false)
  if problem then
    return invalid_batch("batch: gate_run_id " .. problem)
  end
  problem = text_problem(batch.gate_key, 1, 64, false)
  if problem then
    return invalid_batch("batch: gate_key " .. problem)
  end
  problem = path_problem(batch.spec_path, 256)
  if problem then
    return invalid_batch("batch: spec_path " .. problem)
  end
  if type(batch.blob) ~= "string" or regex.find(batch.blob, [[^(?:[0-9a-f]{40}|[0-9a-f]{64})$]]) == nil then
    return invalid_batch("batch: blob must be a git object id")
  end
  if type(batch.actor_kind) ~= "string" or not ACTOR_KINDS[batch.actor_kind] then
    return invalid_batch("batch: actor_kind must be person or workflow")
  end
  problem = text_problem(batch.by_claimed, 1, 128, false)
  if problem then
    return invalid_batch("batch: by_claimed " .. problem)
  end
  if not is_list(batch.comments) or #batch.comments < 1 or #batch.comments > MAX_COMMENTS then
    return invalid_batch("batch: comments must be a list of 1 to " .. MAX_COMMENTS .. " comments")
  end
  if #json.encode(batch) > MAX_BATCH_BYTES then
    return invalid_batch("batch: more than " .. MAX_BATCH_BYTES .. " bytes encoded")
  end
  local seen = {}
  for index, comment in ipairs(batch.comments) do
    problem = comment_problem(comment, seen)
    if problem then
      return invalid_batch("comments[" .. index .. "] " .. problem)
    end
  end

  -- The shape is right: now read it against the version and the round.
  if not is_object(version) or type(version.blob) ~= "string" or type(version.path) ~= "string" or type(version.text) ~= "string"
    or math.type(version.lines) ~= "integer" then
    return stale_batch("there is no version to read the batch against")
  end
  if batch.blob ~= version.blob or batch.spec_path ~= version.path then
    return stale_batch("the batch is on another version of the spec")
  end
  if type(gate_key) ~= "string" or batch.gate_key ~= gate_key then
    return stale_batch("the batch answers another gate")
  end
  local lines = spec_lines(version.text)
  for index, comment in ipairs(batch.comments) do
    local first = comment.lines.start
    local last = comment.lines["end"]
    if last > #lines or last > version.lines then
      return stale_batch("comments[" .. index .. "] names lines past the end of the version")
    end
    -- A range longer than a quote may be is refused, not cut: add up its bytes line by line and stop at the bound.
    local size = last - first
    for line = first, last do
      size = size + #lines[line]
      if size > MAX_QUOTE_BYTES then
        return invalid_batch("comments[" .. index .. "] names more than " .. MAX_QUOTE_BYTES .. " bytes of lines")
      end
    end
    if comment.quote ~= table.concat(lines, "\n", first, last) then
      return stale_batch("comments[" .. index .. "] quotes text that is not on those lines")
    end
  end
  return batch
end

return wf
',1798664104833);
CREATE TABLE pool_request_slots (
  position integer not null references pool_requests (position) on delete cascade,
  pool text not null check (length(pool) between 1 and 64 and pool not glob '*[^a-z0-9_.-]*'),
  slots integer not null check (slots > 0),
  primary key (position, pool)
) without rowid;
CREATE TABLE pool_requests (
  position integer primary key autoincrement,
  activity_id text references activities (id) on delete restrict,
  attempt_id text references activity_attempts (id) on delete restrict,
  holder_id text,
  label text,
  state text not null check (state in ('waiting', 'held', 'released')),
  queued_at integer,
  -- While the request waits for a slot and could start but for it: since when.
  blocked_since integer,
  -- How long this request has waited for a slot, and how long the activity's
  -- earlier ones did.
  waited_ms integer not null default 0 check (waited_ms >= 0),
  earlier_waited_ms integer not null default 0 check (earlier_waited_ms >= 0),
  granted_at integer,
  released_at integer,
  lease_expires_at integer,
  check ((activity_id is null) = (holder_id is not null)),
  check ((activity_id is null) = (lease_expires_at is not null))
);
CREATE TABLE pool_workers (
  worker_id text primary key not null,
  served_json text not null check (json_valid(served_json)),
  room_json text not null check (json_valid(room_json)),
  contracts_json text not null check (json_valid(contracts_json)),
  result_bytes integer,
  evidence_bytes integer,
  expires_at integer not null
) without rowid;
CREATE TABLE resource_pools (
  name text primary key not null check (length(name) between 1 and 64 and name not glob '*[^a-z0-9_.-]*'),
  capacity integer not null check (capacity > 0)
) without rowid;
INSERT INTO "resource_pools" VALUES('heavy',1);
CREATE TABLE run_capability_grants (
  run_id text not null references workflow_runs (id) on delete restrict,
  capability text not null check (
    length(capability) between 1 and 64
    and capability not glob '*[^a-z0-9_.]*'
  ),
  limits_json text not null check (json_valid(limits_json) and json_type(limits_json) = 'object'),
  primary key (run_id, capability)
) without rowid;
INSERT INTO "run_capability_grants" VALUES('01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','store.read','{"records":["steering_note"]}');
CREATE TABLE "run_control_outcomes" (
  engine_request_id integer primary key references engine_requests (id) on delete restrict,
  run_id text not null references workflow_runs (id) on delete restrict,
  operation text not null check (operation in ('pause', 'resume', 'cancel')),
  definition_id text not null,
  parent_run_id text,
  root_run_id text not null,
  continued_from_run_id text,
  history_generation integer not null check (history_generation >= 0),
  parent_command_key text,
  run_status text not null check (run_status in (
    'pending', 'runnable', 'running', 'waiting_activity', 'waiting_children', 'waiting_timer', 'waiting_signal', 'waiting_retry',
    'waiting_user', 'paused', 'suspended', 'completed', 'failed', 'cancelled',
    'nondeterministic'
  )),
  input_json text not null,
  result_json text,
  error_json text,
  policy_snapshot_json text not null,
  budget_snapshot_json text not null,
  auto_resume integer not null check (auto_resume in (0, 1)),
  control_intent text check (control_intent is null or control_intent in ('pause', 'cancel')),
  control_generation integer not null check (control_generation >= 0),
  control_origin_run_id text references workflow_runs (id) on delete restrict,
  control_requested_at integer,
  cancellation_generation integer not null check (cancellation_generation >= 0),
  replay_count integer not null check (replay_count >= 0),
  resume_count integer not null check (resume_count >= 0),
  event_sequence integer not null check (event_sequence >= 0),
  started_at integer,
  suspended_at integer,
  completed_at integer,
  created_at integer not null,
  updated_at integer not null,
  achieved_state integer not null check (achieved_state in (0, 1)),
  quiesced integer not null check (quiesced in (0, 1)),
  check (
    (control_intent is null and control_origin_run_id is null and control_requested_at is null)
    or (
      control_intent is not null
      and control_origin_run_id is not null
      and control_requested_at is not null
    )
  )
);
CREATE TABLE run_effect_settings (
  run_id text primary key not null references workflow_runs (id) on delete restrict,
  capture text not null check (capture in ('full', 'metadata')),
  retention_ms integer check (retention_ms is null or retention_ms > 0),
  byte_ceiling integer not null check (byte_ceiling >= 0),
  bytes_recorded integer not null default 0 check (bytes_recorded >= 0),
  unclear text not null check (unclear in ('park', 'fail')),
  park_timeout_ms integer check (park_timeout_ms is null or park_timeout_ms > 0)
) without rowid;
INSERT INTO "run_effect_settings" VALUES('01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','full',NULL,67108864,0,'park',NULL);
CREATE TABLE run_owners (
  -- Who may control a run and answer its interactions (ADR-0003). A row with a
  -- lineage_ref is matched only by requests naming that ref (for example a
  -- console session); a row without one only by requests naming none (for
  -- example a bundle admission). A run's owners share one lineage_kind.
  id integer primary key,
  run_id text not null references workflow_runs (id) on delete restrict,
  principal text not null check (length(cast(principal as blob)) between 1 and 512),
  lineage_kind text not null check (length(cast(lineage_kind as blob)) between 1 and 64),
  lineage_ref text check (lineage_ref is null or length(cast(lineage_ref as blob)) between 1 and 256),
  created_at integer not null
);
INSERT INTO "run_owners" VALUES(1,'01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','local','bundle',NULL,1798664104915);
CREATE TABLE run_resource_budgets (
  run_id text primary key not null references workflow_runs (id) on delete restrict,
  policy_fingerprint text not null check (length(policy_fingerprint) > 0),
  legacy_unbounded integer not null check (legacy_unbounded in (0, 1)),
  input_bytes_ceiling integer check (input_bytes_ceiling is null or input_bytes_ceiling >= 0),
  result_bytes_ceiling integer check (result_bytes_ceiling is null or result_bytes_ceiling >= 0),
  evidence_bytes_ceiling integer check (evidence_bytes_ceiling is null or evidence_bytes_ceiling >= 0),
  activity_concurrency_ceiling integer check (activity_concurrency_ceiling is null or activity_concurrency_ceiling > 0),
  attempt_ceiling integer check (attempt_ceiling is null or attempt_ceiling > 0),
  run_deadline_at integer check (run_deadline_at is null or run_deadline_at > 0),
  input_bytes_used integer not null default 0 check (input_bytes_used >= 0),
  result_bytes_used integer not null default 0 check (result_bytes_used >= 0),
  evidence_bytes_used integer not null default 0 check (evidence_bytes_used >= 0),
  settled_attempts integer not null default 0 check (settled_attempts >= 0), child_ceiling integer
check (child_ceiling is null or child_ceiling between 1 and 65536), children_started integer not null default 0
check (children_started >= 0), pool_waiting_since integer,
  check (
    (
      legacy_unbounded = 1 and input_bytes_ceiling is null and result_bytes_ceiling is null
      and evidence_bytes_ceiling is null and activity_concurrency_ceiling is null and attempt_ceiling is null
      and run_deadline_at is null
    )
    or legacy_unbounded = 0
  )
);
INSERT INTO "run_resource_budgets" VALUES('01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496',0,1048576,1048576,1048576,4,16,1798665904915,0,0,0,0,64,0,NULL);
CREATE TABLE workflow_bundle_grants (
  bundle_id text not null references workflow_bundles (id) on delete restrict,
  capability text not null check (
    length(capability) between 1 and 64
    and capability not glob '*[^a-z0-9_.]*'
  ),
  limits_json text not null check (json_valid(limits_json) and json_type(limits_json) = 'object'),
  primary key (bundle_id, capability)
) without rowid;
INSERT INTO "workflow_bundle_grants" VALUES('01a2c8bc-2b84-7e51-ae84-37d6464eb315','store.read','{"records":["steering_note"]}');
CREATE TABLE workflow_bundle_lifecycle (
  bundle_id text primary key not null references workflow_bundles (id) on delete restrict,
  -- Denormalized from the immutable row so the single-published-version index can
  -- be a partial unique index on a real column rather than a correlated lookup.
  -- A trigger below keeps both columns equal to the row they name.
  bundle_name text not null check (length(bundle_name) > 0),
  bundle_version integer not null check (bundle_version > 0),
  -- installed: startable by name and version, but not the name's selection.
  -- published: the version a start selects when it names no version.
  -- retired: admits no new run under any selector, and stays readable forever.
  admission_state text not null check (
    admission_state in ('installed', 'published', 'retired')
  ),
  updated_at integer not null
);
INSERT INTO "workflow_bundle_lifecycle" VALUES('01a2c8bc-2b84-7e51-ae84-37d6464eb315','fan',1,'published',1798664104833);
CREATE TABLE workflow_bundle_pools (
  bundle_id text not null references workflow_bundles (id) on delete restrict,
  pool text not null check (length(pool) between 1 and 64 and pool not glob '*[^a-z0-9_.-]*'),
  slots integer not null check (slots > 0),
  primary key (bundle_id, pool)
) without rowid;
CREATE TABLE workflow_bundles (
  id text primary key not null check (
    length(id) = 36
    and id = lower(id)
    and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-'
    and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-'
    and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-'
    and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  bundle_name text not null check (length(bundle_name) > 0),
  bundle_version integer not null check (bundle_version > 0),
  qualified_name text not null check (
    qualified_name = bundle_name || '@' || bundle_version
  ),
  definition_id text not null references workflow_definitions (id) on delete restrict,
  -- The bounded declared input contract, not a general schema language: a
  -- canonical object naming required top-level fields, their JSON types, and
  -- whether further top-level fields are admitted.
  input_contract_json text not null check (
    json_valid(input_contract_json)
    and json_type(input_contract_json) = 'object'
  ),
  input_contract_sha256 text not null check (
    length(input_contract_sha256) = 64
    and input_contract_sha256 = lower(input_contract_sha256)
    and input_contract_sha256 not glob '*[^0-9a-f]*'
  ),
  -- Canonical sorted JSON array of exactly the principals allowed to start this
  -- bundle. An empty array authorizes nobody; there is no wildcard, so a bundle
  -- installed without principals is inert rather than open.
  authorized_principals_json text not null check (
    json_valid(authorized_principals_json)
    and json_type(authorized_principals_json) = 'array'
  ),
  installed_at integer not null,
  -- A caller selects a bundle by name and version, so that pair must resolve to
  -- exactly one row. Reinstalling an identical bundle is idempotent in the
  -- repository; reinstalling a changed one is a refused redefinition, never a
  -- second row that would make selection ambiguous.
  unique (bundle_name, bundle_version),
  unique (qualified_name)
);
INSERT INTO "workflow_bundles" VALUES('01a2c8bc-2b84-7e51-ae84-37d6464eb315','fan',1,'fan@1','01a2c8bc-2b84-7e51-ae84-37d78e07c7f9','{"schema_version":1,"additional_properties":true,"required":{}}','0693fbf753425f175144f7a3e7b5a45b5e091519b7cb14684ae334288080abc9','["local"]',1798664104833);
CREATE TABLE workflow_child_groups (
  parent_run_id text not null references workflow_runs (id) on delete restrict,
  command_key text not null check (length(cast(command_key as blob)) between 1 and 256),
  on_failure text not null check (on_failure in ('collect_all', 'fail_fast')),
  concurrency integer not null check (concurrency between 1 and 256),
  item_count integer not null check (item_count between 1 and 10000),
  group_digest text not null check (length(group_digest) = 64 and group_digest not glob '*[^0-9a-f]*'),
  status text not null check (status in ('open', 'resolved')),
  settled_through integer check (settled_through is null or settled_through >= 0),
  triggered_by text,
  created_at integer not null,
  resolved_at integer,
  primary key (parent_run_id, command_key),
  check ((status = 'open') = (settled_through is null and resolved_at is null))
);
CREATE TABLE workflow_child_items (
  parent_run_id text not null,
  command_key text not null,
  item_key text not null check (length(cast(item_key as blob)) between 1 and 128),
  ordinal integer not null check (ordinal >= 0),
  workflow_ref text not null check (length(cast(workflow_ref as blob)) between 1 and 256),
  definition_id text references workflow_definitions (id) on delete restrict,
  input_json text not null check (json_valid(input_json)),
  input_sha256 text not null check (length(input_sha256) = 64),
  child_run_id text unique references workflow_runs (id) on delete restrict,
  status text not null check (status in ('waiting', 'started', 'settled', 'skipped')),
  settle_ordinal integer check (settle_ordinal is null or settle_ordinal > 0),
  terminal_status text check (
    terminal_status is null
    or terminal_status in ('completed', 'failed', 'cancelled', 'nondeterministic', 'refused')
  ),
  refusal_json text check (refusal_json is null or json_valid(refusal_json)), grant_names_json text check (
  grant_names_json is null or (json_valid(grant_names_json) and json_type(grant_names_json) = 'array')
),
  primary key (parent_run_id, command_key, item_key),
  unique (parent_run_id, command_key, ordinal),
  unique (parent_run_id, command_key, settle_ordinal),
  foreign key (parent_run_id, command_key) references workflow_child_groups (parent_run_id, command_key)
    on delete restrict,
  check (
    (status = 'waiting' and child_run_id is null and settle_ordinal is null and terminal_status is null)
    or (status = 'started' and child_run_id is not null and settle_ordinal is null and terminal_status is null)
    or (status = 'settled' and settle_ordinal is not null and terminal_status is not null
        and (child_run_id is not null) = (terminal_status <> 'refused'))
    or (status = 'skipped' and settle_ordinal is null and terminal_status is null)
  ),
  check ((terminal_status = 'refused') = (refusal_json is not null)),
  check (definition_id is not null or terminal_status = 'refused')
);
CREATE TABLE workflow_definition_modules (
  definition_id text not null references workflow_definitions (id) on delete restrict,
  name text not null check (
    length(name) between 1 and 128
    and name not glob '*[^a-z0-9_.]*'
  ),
  source_sha256 text not null references lua_module_sources (source_sha256) on delete restrict,
  primary key (definition_id, name)
);
INSERT INTO "workflow_definition_modules" VALUES('01a2c8bc-2b84-7e51-ae84-37d78e07c7f9','centurion.workflow','f328b7c9d1f01d707f3616649e9fb37c7a70e3802e461bf623255c961861fa16');
CREATE TABLE workflow_definitions (
  id text primary key not null check (
    length(id) = 36
    and id = lower(id)
    and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-'
    and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-'
    and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-'
    and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  name text not null check (length(name) > 0),
  version integer not null check (version > 0),
  source text not null check (length(source) > 0),
  source_sha256 text not null check (
    length(source_sha256) = 64
    and source_sha256 = lower(source_sha256)
    and lower(source_sha256) not glob '*[^0-9a-f]*'
  ),
  lua_version text not null check (length(lua_version) > 0),
  engine_version text not null check (length(engine_version) > 0),
  capabilities_json text not null default '{}' check (json_valid(capabilities_json)),
  default_policy_json text not null default '{}' check (json_valid(default_policy_json)),
  origin text not null check (origin in ('builtin', 'file', 'generated', 'imported')),
  created_by_session_id text,
  created_at integer not null,
  unique (name, version)
);
INSERT INTO "workflow_definitions" VALUES('01a2c8bc-2b84-7e51-ae84-37d78e07c7f9','fan',1,'local wf = require("centurion.workflow")
workflow.receive("go", "go")
return wf.parallel({ function() return "p" end })
','b9bc20aeea8ab33b257d31649f584ee9e47e8825a258887d45ee3128e95747ea','5.5','lua-5.5-v11','{}','{}','file',NULL,1798664104833);
CREATE TABLE workflow_events (
  id text primary key not null check (
    length(id) = 36
    and id = lower(id)
    and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-'
    and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-'
    and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-'
    and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  run_id text not null references workflow_runs (id) on delete restrict,
  sequence integer not null check (sequence > 0),
  event_type text not null check (length(event_type) > 0),
  command_key text,
  activity_id text,
  causation_event_id text references workflow_events (id) on delete restrict,
  correlation_id text not null check (
    length(correlation_id) = 36
    and correlation_id = lower(correlation_id)
    and substr(correlation_id, 9, 1) = '-'
    and substr(correlation_id, 14, 1) = '-'
    and substr(correlation_id, 15, 1) = '7'
    and substr(correlation_id, 19, 1) = '-'
    and substr(correlation_id, 20, 1) glob '[89ab]'
    and substr(correlation_id, 24, 1) = '-'
    and length(replace(correlation_id, '-', '')) = 32
    and replace(correlation_id, '-', '') not glob '*[^0-9a-f]*'
  ),
  payload_json text not null check (json_valid(payload_json)),
  created_at integer not null, interaction_id text
references interactions (id) on delete restrict,
  unique (run_id, sequence)
);
INSERT INTO "workflow_events" VALUES('01a2c8bc-2bd3-77b9-88b2-7dc9a77b88bb','01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3',1,'workflow.started',NULL,NULL,NULL,'01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','{"schema_version":1,"workflow":{"id":"01a2c8bc-2b84-7e51-ae84-37d78e07c7f9","name":"fan","version":1,"engine_version":"lua-5.5-v11","source_sha256":"b9bc20aeea8ab33b257d31649f584ee9e47e8825a258887d45ee3128e95747ea"},"input":{}}',1798664104915,NULL);
INSERT INTO "workflow_events" VALUES('01a2c8bc-2bdf-7ce0-8dd1-1974957ba7ad','01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3',2,'workflow.status_changed',NULL,NULL,NULL,'01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','{}',1798664104927,NULL);
INSERT INTO "workflow_events" VALUES('01a2c8bc-2be1-715f-b58c-4aae5f509b14','01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3',3,'workflow.running',NULL,NULL,NULL,'01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','{"reason":"evaluator_dispatch","schema_version":1}',1798664104929,NULL);
INSERT INTO "workflow_events" VALUES('01a2c8bc-2beb-79bb-8343-86b2d665335d','01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3',4,'signal.requested','go',NULL,NULL,'01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','{"command_key":"go","name":"go","schema_version":1,"timeout_ms":null}',1798664104939,NULL);
CREATE TABLE "workflow_runs" (
  id text primary key not null check (
    length(id) = 36
    and id = lower(id)
    and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-'
    and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-'
    and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-'
    and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  definition_id text not null references workflow_definitions (id) on delete restrict,
  parent_run_id text references workflow_runs (id) on delete restrict,
  root_run_id text not null references workflow_runs (id) on delete restrict,
  continued_from_run_id text references workflow_runs (id) on delete restrict,
  history_generation integer not null default 0 check (history_generation >= 0),
  parent_command_key text,
  status text not null check (status in (
    'pending',
    'runnable',
    'running',
    'waiting_activity',
    'waiting_children', 'waiting_timer', 'waiting_signal',
    'waiting_retry',
    'waiting_user',
    'paused',
    'suspended',
    'completed',
    'failed',
    'cancelled',
    'nondeterministic'
  )),
  input_json text not null check (json_valid(input_json)),
  result_json text check (result_json is null or json_valid(result_json)),
  error_json text check (error_json is null or json_valid(error_json)),
  policy_snapshot_json text not null check (json_valid(policy_snapshot_json)),
  budget_snapshot_json text not null check (json_valid(budget_snapshot_json)),
  auto_resume integer not null check (auto_resume in (0, 1)),
  replay_count integer not null default 0 check (replay_count >= 0),
  resume_count integer not null default 0 check (resume_count >= 0),
  last_event_sequence integer not null default 0 check (last_event_sequence >= 0),
  started_at integer,
  suspended_at integer,
  completed_at integer,
  created_at integer not null,
  updated_at integer not null, control_intent text
check (control_intent is null or control_intent in ('pause', 'cancel')), control_generation integer not null default 0
check (control_generation >= 0), control_origin_run_id text
references workflow_runs (id) on delete restrict, control_requested_at integer, cancellation_generation integer not null default 0
check ((
  cancellation_generation >= 0
  and (
    (
      control_intent is null
      and control_origin_run_id is null
      and control_requested_at is null
      and status <> 'paused'
      and status <> 'cancelled'
    )
    or (
      control_intent = 'pause'
      and control_origin_run_id is not null
      and control_requested_at is not null
      and status <> 'cancelled'
    )
    or (
      control_intent = 'cancel'
      and control_origin_run_id is not null
      and control_requested_at is not null
      and status = 'cancelled'
    )
  )
  and (status <> 'paused' or control_intent = 'pause')
  and (status <> 'cancelled' or control_intent = 'cancel')
  and (
    status not in ('completed', 'failed', 'nondeterministic')
    or control_intent is null
  )
) is true),
  evaluation_owner text,
  evaluation_lease_expires_at integer,
  started_by_run_id text references workflow_runs (id) on delete restrict,
  started_by_command_key text check (
    started_by_command_key is null or length(cast(started_by_command_key as blob)) between 1 and 256
  ),
  check (parent_run_id is null or parent_run_id <> id),
  check (continued_from_run_id is null or continued_from_run_id <> id),
  check ((started_by_run_id is null) = (started_by_command_key is null)),
  check (started_by_run_id is null or parent_run_id is null)
);
INSERT INTO "workflow_runs" VALUES('01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','01a2c8bc-2b84-7e51-ae84-37d78e07c7f9',NULL,'01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3',NULL,0,NULL,'waiting_signal','{}',NULL,NULL,'{"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1}','{"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000}',1,1,0,4,1798664104929,NULL,NULL,1798664104915,1798664104939,NULL,0,NULL,NULL,0,NULL,NULL,NULL,NULL);
CREATE TABLE workflow_signal_waits (
  run_id text not null references workflow_runs (id) on delete restrict,
  command_key text not null check (length(cast(command_key as blob)) between 1 and 256),
  name text not null,
  timeout_ms integer check (timeout_ms is null or timeout_ms between 0 and 2592000000),
  timeout_at integer,
  status text not null check (status in ('open', 'received', 'timed_out', 'cancelled')),
  signal_id text references workflow_signals (id) on delete restrict,
  created_at integer not null,
  settled_at integer,
  primary key (run_id, command_key),
  check ((status = 'received') = (signal_id is not null)),
  check ((timeout_ms is null) = (timeout_at is null)),
  check ((status = 'open') = (settled_at is null))
);
INSERT INTO "workflow_signal_waits" VALUES('01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','go','go',NULL,NULL,'open',NULL,1798664104939,NULL);
CREATE TABLE workflow_signals (
  id text primary key not null check (
    length(id) = 36
    and id = lower(id)
    and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-'
    and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-'
    and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-'
    and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  run_id text not null references workflow_runs (id) on delete restrict,
  ordinal integer not null check (ordinal >= 1),
  name text not null check (
    length(cast(name as blob)) between 1 and 128 and name not glob '*[^A-Za-z0-9._:-]*'
  ),
  payload_json text not null check (json_valid(payload_json) and length(cast(payload_json as blob)) <= 65536),
  payload_sha256 text not null check (length(payload_sha256) = 64 and payload_sha256 not glob '*[^0-9a-f]*'),
  status text not null check (status in ('pending', 'consumed')),
  consumed_by_command_key text,
  sent_at integer not null,
  consumed_at integer,
  check ((status = 'consumed') = (consumed_by_command_key is not null and consumed_at is not null)),
  unique (run_id, ordinal)
);
CREATE INDEX workflow_events_run_created_at_idx
on workflow_events (run_id, created_at);
CREATE INDEX activities_ready_idx
on activities (status, next_attempt_at, created_at);
CREATE INDEX activities_expired_lease_idx
on activities (status, lease_expires_at)
where status = 'running';
CREATE INDEX activities_run_created_at_idx
on activities (run_id, created_at);
CREATE INDEX activities_run_control_idx
on activities (run_id, cancellation_generation, status, id);
CREATE INDEX activities_contract_idx
on activities (contract_id, status)
where contract_id is not null;
CREATE INDEX activity_attempts_activity_started_at_idx
on activity_attempts (activity_id, started_at);
CREATE UNIQUE INDEX interactions_one_pending_per_run_idx
on interactions (run_id)
where status = 'pending';
CREATE INDEX interactions_run_status_requested_idx
on interactions (run_id, status, requested_at, id);
CREATE INDEX interactions_pending_requested_idx
on interactions (status, requested_at, id, run_id);
CREATE INDEX interactions_pending_expiry_idx
on interactions (expires_at, id)
where status = 'pending' and expires_at is not null;
CREATE INDEX activity_attempt_resource_reservations_run_status_idx
on activity_attempt_resource_reservations (run_id, status);
CREATE INDEX activity_contracts_qualified_name_idx
on activity_contracts (qualified_name, recorded_at);
CREATE INDEX activity_effect_records_activity_idx
on activity_effect_records (activity_id, published_at, id);
CREATE INDEX activity_effect_records_attempt_kind_idx
on activity_effect_records (attempt_id, record_kind, disposition);
CREATE INDEX activity_effect_records_staged_object_idx
on activity_effect_records (staged_object_key)
where staged_object_key is not null;
CREATE INDEX workflow_bundles_definition_idx
on workflow_bundles (definition_id);
CREATE INDEX bundle_run_admissions_principal_idx
on bundle_run_admissions (principal, admitted_at, run_id);
CREATE INDEX bundle_run_admissions_bundle_idx
on bundle_run_admissions (bundle_id);
CREATE UNIQUE INDEX workflow_bundle_lifecycle_published_idx
on workflow_bundle_lifecycle (bundle_name)
where admission_state = 'published';
CREATE INDEX workflow_bundle_lifecycle_name_idx
on workflow_bundle_lifecycle (bundle_name, bundle_version);
CREATE UNIQUE INDEX run_owners_with_lineage_idx
on run_owners (run_id, principal, lineage_ref)
where lineage_ref is not null;
CREATE UNIQUE INDEX run_owners_without_lineage_idx
on run_owners (run_id, principal)
where lineage_ref is null;
CREATE INDEX run_owners_principal_idx
on run_owners (principal, run_id);
CREATE TRIGGER workflow_definitions_are_not_updated
before update on workflow_definitions
begin
  select raise(abort, 'workflow definitions are immutable');
end;
CREATE TRIGGER workflow_definitions_are_not_deleted
before delete on workflow_definitions
begin
  select raise(abort, 'workflow definitions are immutable');
end;
CREATE TRIGGER workflow_events_require_next_sequence
before insert on workflow_events
for each row
when
  new.sequence <> (
    select workflow_runs.last_event_sequence + 1
    from workflow_runs
    where workflow_runs.id = new.run_id
  )
begin
  select raise(abort, 'workflow event sequence is not next');
end;
CREATE TRIGGER workflow_events_advance_run_sequence
after insert on workflow_events
for each row
begin
  update workflow_runs
  set last_event_sequence = new.sequence
  where id = new.run_id;
end;
CREATE TRIGGER workflow_events_are_not_updated
before update on workflow_events
begin
  select raise(abort, 'workflow events are append-only');
end;
CREATE TRIGGER workflow_events_are_not_deleted
before delete on workflow_events
begin
  select raise(abort, 'workflow events are append-only');
end;
CREATE TRIGGER workflow_events_validate_interaction
before insert on workflow_events
when
  (
    new.event_type in (
      'interaction.requested', 'interaction.answered',
      'interaction.expired', 'interaction.cancelled'
    )
    and (
      new.interaction_id is null
      or not exists (
        select 1 from interactions
        where
          interactions.id = new.interaction_id
          and interactions.run_id = new.run_id
          and (
            (
              new.event_type = 'interaction.requested'
              and interactions.status = 'pending'
              and interactions.requested_event_sequence = new.sequence
            )
            or (
              new.event_type = 'interaction.answered'
              and interactions.status = 'answered'
              and interactions.terminal_event_sequence = new.sequence
            )
            or (
              new.event_type = 'interaction.expired'
              and interactions.status = 'expired'
              and interactions.terminal_event_sequence = new.sequence
            )
            or (
              new.event_type = 'interaction.cancelled'
              and interactions.status = 'cancelled'
              and interactions.terminal_event_sequence = new.sequence
            )
          )
      )
    )
  )
  or (
    new.event_type not in (
      'interaction.requested', 'interaction.answered',
      'interaction.expired', 'interaction.cancelled'
    )
    and new.interaction_id is not null
  )
begin
  select raise(abort, 'workflow event has invalid interaction lineage');
end;
CREATE TRIGGER completed_activities_are_immutable
before update on activities
when old.status = 'completed'
begin
  select raise(abort, 'completed activities are immutable');
end;
CREATE TRIGGER activities_contract_reference_is_consistent
before insert on activities
when
  new.contract_id is not null
  and not exists (
    select 1 from activity_contracts
    where
      activity_contracts.id = new.contract_id
      and activity_contracts.qualified_name = new.activity_type
      and activity_contracts.effect_class = new.effect_class
  )
begin
  select raise(abort, 'activity contract reference must match its activity type and effect class');
end;
CREATE TRIGGER activities_contract_reference_is_immutable
before update on activities
when old.contract_id is not new.contract_id
begin
  select raise(abort, 'activity contract reference is immutable');
end;
CREATE TRIGGER terminal_activity_attempts_are_immutable
before update on activity_attempts
when old.status <> 'running'
begin
  select raise(abort, 'terminal activity attempts are immutable');
end;
CREATE TRIGGER interactions_validate_lineage
before insert on interactions
when
  (
    new.activity_id is not null
    and not exists (
      select 1 from activities
      where activities.id = new.activity_id and activities.run_id = new.run_id
    )
  )
begin
  select raise(abort, 'interaction has invalid run or activity lineage');
end;
CREATE TRIGGER interactions_keep_command_identity
before update on interactions
when
  new.id is not old.id
  or new.run_id is not old.run_id
  or new.command_key is not old.command_key
  or new.activity_id is not old.activity_id
  or new.requester_ref is not old.requester_ref
  or new.interaction_version is not old.interaction_version
  or new.interaction_type is not old.interaction_type
  or new.prompt is not old.prompt
  or new.options_json is not old.options_json
  or new.spec_json is not old.spec_json
  or new.spec_sha256 is not old.spec_sha256
  or new.requested_event_sequence is not old.requested_event_sequence
  or new.requested_at is not old.requested_at
  or new.expires_at is not old.expires_at
begin
  select raise(abort, 'interaction command identity is immutable');
end;
CREATE TRIGGER terminal_interactions_are_immutable
before update on interactions
when old.status <> 'pending'
begin
  select raise(abort, 'terminal interactions are immutable');
end;
CREATE TRIGGER interactions_are_not_deleted
before delete on interactions
begin
  select raise(abort, 'interactions are durable command history');
end;
CREATE TRIGGER activity_attempt_resource_reservations_same_root
before insert on activity_attempt_resource_reservations
when
  not exists (
    select 1 from activity_attempts
    inner join activities on activity_attempts.activity_id = activities.id
    inner join workflow_runs on activities.run_id = workflow_runs.id
    where activity_attempts.id = new.attempt_id and workflow_runs.root_run_id = new.run_id
  )
begin
  select raise(abort, 'attempt resource reservation must use the activity root run');
end;
CREATE TRIGGER activity_attempt_resource_reservations_settlement_is_fenced
before update on activity_attempt_resource_reservations
when
  old.status = 'settled'
  or old.attempt_id <> new.attempt_id
  or old.run_id <> new.run_id
  or old.input_bytes_reserved <> new.input_bytes_reserved
  or old.result_bytes_reserved <> new.result_bytes_reserved
  or old.evidence_bytes_reserved <> new.evidence_bytes_reserved
  or (old.status = 'uncertain' and new.status = 'reserved')
begin
  select raise(abort, 'resource reservation transition is immutable or invalid');
end;
CREATE TRIGGER activity_contracts_are_immutable
before update on activity_contracts
begin
  select raise(abort, 'activity contracts are immutable');
end;
CREATE TRIGGER activity_effect_records_attempt_matches_activity
before insert on activity_effect_records
when
  not exists (
    select 1 from activity_attempts
    where
      activity_attempts.id = new.attempt_id
      and activity_attempts.activity_id = new.activity_id
  )
begin
  select raise(abort, 'an effect record attempt must belong to its activity');
end;
CREATE TRIGGER activity_effect_records_require_admitted_intent
before insert on activity_effect_records
when
  new.record_kind <> 'intent'
  and not exists (
    select 1 from activity_effect_records
    where
      activity_effect_records.attempt_id = new.attempt_id
      and activity_effect_records.record_kind = 'intent'
      and activity_effect_records.disposition = 'admitted'
  )
begin
  select raise(abort, 'an effect record requires an admitted intent for its attempt');
end;
CREATE TRIGGER activity_effect_records_are_immutable
before update on activity_effect_records
begin
  select raise(abort, 'activity effect records are immutable');
end;
CREATE TRIGGER activity_effect_records_are_not_deleted
before delete on activity_effect_records
begin
  select raise(abort, 'activity effect records are durable evidence and are not deleted');
end;
CREATE TRIGGER workflow_bundles_are_immutable
before update on workflow_bundles
begin
  select raise(abort, 'workflow bundles are immutable');
end;
CREATE TRIGGER workflow_bundles_are_not_deleted
before delete on workflow_bundles
begin
  select raise(abort, 'workflow bundles are immutable');
end;
CREATE TRIGGER bundle_run_admissions_validate_request_scope
before insert on bundle_run_admissions
when
  not exists (
    select 1 from engine_requests
    where
      engine_requests.id = new.engine_request_id
      and engine_requests.scope = new.principal
  )
begin
  select raise(abort, 'a bundle run admission must match its request scope');
end;
CREATE TRIGGER bundle_run_admissions_are_immutable
before update on bundle_run_admissions
begin
  select raise(abort, 'bundle run admissions are immutable');
end;
CREATE TRIGGER bundle_run_admissions_are_not_deleted
before delete on bundle_run_admissions
begin
  select raise(abort, 'bundle run admissions are durable admission evidence and are not deleted');
end;
CREATE TRIGGER bundle_run_admissions_validate_bundle_authorization
before insert on bundle_run_admissions
when
  not exists (
    select 1
    from workflow_bundles, json_each(workflow_bundles.authorized_principals_json)
    where
      workflow_bundles.id = new.bundle_id
      and json_each.value = new.principal
  )
begin
  select raise(abort, 'a bundle run admission must name a principal the bundle authorizes');
end;
CREATE TRIGGER bundle_run_admissions_reject_withdrawn_bundles
before insert on bundle_run_admissions
when
  not exists (
    select 1 from workflow_bundle_lifecycle
    where
      workflow_bundle_lifecycle.bundle_id = new.bundle_id
      and workflow_bundle_lifecycle.admission_state in ('installed', 'published')
  )
begin
  select raise(abort, 'a bundle run admission requires a bundle that still admits new runs');
end;
CREATE TRIGGER workflow_bundle_lifecycle_validate_insert_selector
before insert on workflow_bundle_lifecycle
when
  not exists (
    select 1 from workflow_bundles
    where
      workflow_bundles.id = new.bundle_id
      and workflow_bundles.bundle_name = new.bundle_name
      and workflow_bundles.bundle_version = new.bundle_version
  )
begin
  select raise(abort, 'a bundle lifecycle row must name its installed bundle');
end;
CREATE TRIGGER workflow_bundle_lifecycle_validate_update_selector
before update on workflow_bundle_lifecycle
when
  new.bundle_id <> old.bundle_id
  or new.bundle_name <> old.bundle_name
  or new.bundle_version <> old.bundle_version
begin
  select raise(abort, 'a bundle lifecycle row cannot be repointed at another bundle');
end;
CREATE TRIGGER workflow_bundle_lifecycle_retirement_is_terminal
before update on workflow_bundle_lifecycle
when old.admission_state = 'retired' and new.admission_state <> 'retired'
begin
  select raise(abort, 'a retired workflow bundle cannot admit new runs again');
end;
CREATE TRIGGER workflow_bundle_lifecycle_rows_are_not_deleted
before delete on workflow_bundle_lifecycle
begin
  select raise(abort, 'workflow bundle lifecycle rows are not deleted');
end;
CREATE TRIGGER run_owners_one_lineage_kind
before insert on run_owners
when exists (
  select 1 from run_owners
  where run_owners.run_id = new.run_id and run_owners.lineage_kind <> new.lineage_kind
)
begin
  select raise(abort, 'a run has owners of exactly one lineage kind');
end;
CREATE TRIGGER run_owners_are_immutable
before update on run_owners
begin
  select raise(abort, 'run owners are immutable');
end;
CREATE INDEX workflow_child_groups_open_idx
on workflow_child_groups (status, created_at)
where status = 'open';
CREATE INDEX workflow_child_items_status_idx
on workflow_child_items (parent_run_id, command_key, status, ordinal);
CREATE INDEX activities_timeout_idx
  ON activities (timeout_at)
  WHERE timeout_at IS NOT NULL AND status IN ('pending', 'waiting_retry');
CREATE INDEX durable_timers_due_idx
on durable_timers (status, fire_at)
where status = 'pending';
CREATE UNIQUE INDEX durable_timers_one_pending_per_activity_idx
on durable_timers (activity_id)
where status = 'pending';
CREATE TRIGGER terminal_durable_timers_are_immutable
before update on durable_timers
when old.status <> 'pending'
begin
  select raise(abort, 'terminal durable timers are immutable');
end;
CREATE UNIQUE INDEX durable_timers_sleep_key_idx
on durable_timers (run_id, command_key)
where timer_type = 'workflow_sleep';
CREATE INDEX durable_timers_sleep_due_idx
on durable_timers (fire_at)
where timer_type = 'workflow_sleep' and status = 'pending';
CREATE INDEX workflow_runs_control_recovery_idx
on workflow_runs (control_intent, root_run_id, parent_run_id, id)
where control_intent is not null;
CREATE INDEX workflow_runs_evaluation_lease_idx
on workflow_runs (evaluation_lease_expires_at)
where status = 'running';
CREATE INDEX workflow_runs_owned_tree_idx
on workflow_runs (root_run_id, parent_run_id, id);
CREATE INDEX workflow_runs_parent_created_at_idx
on workflow_runs (parent_run_id, created_at);
CREATE INDEX workflow_runs_root_created_at_idx
on workflow_runs (root_run_id, created_at);
CREATE UNIQUE INDEX workflow_runs_started_by_idx
on workflow_runs (started_by_run_id, started_by_command_key)
where started_by_run_id is not null;
CREATE INDEX workflow_runs_status_updated_at_idx
on workflow_runs (status, updated_at);
CREATE TRIGGER workflow_child_items_settle
after update of status on workflow_runs
for each row
when new.status in ('completed', 'failed', 'cancelled', 'nondeterministic')
  and old.status not in ('completed', 'failed', 'cancelled', 'nondeterministic')
  and new.parent_run_id is not null
begin
  update workflow_child_items
  set status = 'settled',
      terminal_status = new.status,
      settle_ordinal = (
        select coalesce(max(sibling.settle_ordinal), 0) + 1
        from workflow_child_items as sibling
        where sibling.parent_run_id = workflow_child_items.parent_run_id
          and sibling.command_key = workflow_child_items.command_key
      )
  where child_run_id = new.id and status = 'started';
end;
CREATE TRIGGER workflow_child_items_skip_on_parent_end
after update of status on workflow_runs
for each row
when new.status in ('completed', 'failed', 'cancelled', 'nondeterministic')
  and old.status not in ('completed', 'failed', 'cancelled', 'nondeterministic')
begin
  update workflow_child_items
  set status = 'skipped'
  where parent_run_id = new.id and status = 'waiting';
end;
CREATE TRIGGER workflow_runs_clear_evaluation_lease
after update of status on workflow_runs
for each row
when old.status = 'running' and new.status <> 'running'
begin
  update workflow_runs
  set evaluation_owner = null, evaluation_lease_expires_at = null
  where id = new.id;
end;
CREATE INDEX run_control_outcomes_run_idx
on run_control_outcomes (run_id, engine_request_id);
CREATE INDEX workflow_signals_pending_idx
on workflow_signals (run_id, name, ordinal)
where status = 'pending';
CREATE INDEX workflow_signal_waits_due_idx
on workflow_signal_waits (timeout_at)
where status = 'open' and timeout_at is not null;
CREATE INDEX workflow_signal_waits_open_idx
on workflow_signal_waits (run_id, name)
where status = 'open';
CREATE TRIGGER run_capability_grants_immutable
BEFORE UPDATE ON run_capability_grants
BEGIN
  SELECT RAISE(ABORT, 'a run''s capability grants are immutable');
END;
CREATE TRIGGER run_capability_grants_not_deleted
BEFORE DELETE ON run_capability_grants
BEGIN
  SELECT RAISE(ABORT, 'a run''s capability grants are never deleted');
END;
CREATE TRIGGER workflow_bundle_grants_immutable
BEFORE UPDATE ON workflow_bundle_grants
BEGIN
  SELECT RAISE(ABORT, 'a bundle''s capability grants are immutable');
END;
CREATE TRIGGER workflow_bundle_grants_not_deleted
BEFORE DELETE ON workflow_bundle_grants
BEGIN
  SELECT RAISE(ABORT, 'a bundle''s capability grants are never deleted');
END;
CREATE TRIGGER workflow_definition_modules_immutable
BEFORE UPDATE ON workflow_definition_modules
BEGIN
  SELECT RAISE(ABORT, 'a definition''s module map is immutable');
END;
CREATE TRIGGER lua_module_sources_immutable
BEFORE UPDATE ON lua_module_sources
BEGIN
  SELECT RAISE(ABORT, 'a stored module source is immutable');
END;
CREATE TRIGGER run_effect_settings_fixed
BEFORE UPDATE ON run_effect_settings
WHEN NEW.run_id <> OLD.run_id
  OR NEW.capture <> OLD.capture
  OR NEW.retention_ms IS NOT OLD.retention_ms
  OR NEW.byte_ceiling <> OLD.byte_ceiling
  OR NEW.bytes_recorded < OLD.bytes_recorded
  OR NEW.unclear <> OLD.unclear
  OR NEW.park_timeout_ms IS NOT OLD.park_timeout_ms
BEGIN
  SELECT RAISE(ABORT, 'a run''s effect settings are fixed at its start; only its recorded bytes grow');
END;
CREATE TRIGGER run_effect_settings_not_deleted
BEFORE DELETE ON run_effect_settings
BEGIN
  SELECT RAISE(ABORT, 'a run''s effect settings are never deleted');
END;
CREATE INDEX capability_calls_by_run ON capability_calls (run_id, id);
CREATE INDEX capability_calls_by_activity ON capability_calls (activity_id, position);
CREATE TRIGGER capability_calls_settle_once
BEFORE UPDATE ON capability_calls
WHEN NOT (
  NEW.id = OLD.id
  AND NEW.run_id = OLD.run_id
  AND NEW.activity_id = OLD.activity_id
  AND NEW.attempt_id = OLD.attempt_id
  AND NEW.position = OLD.position
  AND NEW.capability = OLD.capability
  AND NEW.capability_version = OLD.capability_version
  AND NEW.implementation = OLD.implementation
  AND NEW.rule = OLD.rule
  AND NEW.input_digest = OLD.input_digest
  AND NEW.reuses IS OLD.reuses
  AND NEW.started_at = OLD.started_at
  AND (
    (OLD.state = 'started' AND NEW.state IN ('finished', 'failed')
      AND (NEW.capture = OLD.capture OR NEW.capture = 'ceiling')
      AND (NEW.input_json IS OLD.input_json OR NEW.input_json IS NULL))
    OR (OLD.state <> 'started' AND NEW.state = OLD.state AND NEW.capture = 'pruned'
      AND NEW.input_json IS NULL AND NEW.output_json IS NULL AND NEW.output_is_value = OLD.output_is_value
      AND NEW.finished_at IS OLD.finished_at AND NEW.failure_json IS OLD.failure_json)
  )
)
BEGIN
  SELECT RAISE(ABORT, 'a capability call settles once, and afterwards only loses its payloads');
END;
CREATE TRIGGER capability_calls_not_deleted
BEFORE DELETE ON capability_calls
BEGIN
  SELECT RAISE(ABORT, 'capability calls are never deleted');
END;
CREATE TRIGGER activity_lua_sources_immutable
BEFORE UPDATE ON activity_lua_sources
BEGIN
  SELECT RAISE(ABORT, 'a Lua activity''s pinned source is immutable');
END;
CREATE TRIGGER activity_lua_sources_not_deleted
BEFORE DELETE ON activity_lua_sources
BEGIN
  SELECT RAISE(ABORT, 'a Lua activity''s pinned source is never deleted');
END;
CREATE TRIGGER activity_lua_modules_immutable
BEFORE UPDATE ON activity_lua_modules
BEGIN
  SELECT RAISE(ABORT, 'a Lua activity''s pinned modules are immutable');
END;
CREATE TRIGGER activity_lua_modules_not_deleted
BEFORE DELETE ON activity_lua_modules
BEGIN
  SELECT RAISE(ABORT, 'a Lua activity''s pinned modules are never deleted');
END;
CREATE INDEX activity_park_deadlines_by_time ON activity_park_deadlines (expires_at);
CREATE TRIGGER activity_park_deadlines_immutable
BEFORE UPDATE ON activity_park_deadlines
BEGIN
  SELECT RAISE(ABORT, 'a park deadline is immutable');
END;
CREATE TRIGGER activity_park_deadlines_not_deleted
BEFORE DELETE ON activity_park_deadlines
BEGIN
  SELECT RAISE(ABORT, 'a park deadline is never deleted');
END;
CREATE UNIQUE INDEX pool_requests_one_open_per_activity_idx
ON pool_requests (activity_id) WHERE activity_id IS NOT NULL AND state <> 'released';
CREATE UNIQUE INDEX pool_requests_holder_idx ON pool_requests (holder_id) WHERE holder_id IS NOT NULL;
CREATE INDEX pool_requests_state_idx ON pool_requests (state, position);
CREATE INDEX pool_requests_lease_idx ON pool_requests (lease_expires_at) WHERE lease_expires_at IS NOT NULL;
CREATE INDEX pool_requests_blocked_idx ON pool_requests (position) WHERE blocked_since IS NOT NULL;
CREATE INDEX pool_requests_attempt_idx ON pool_requests (attempt_id) WHERE state = 'held';
CREATE TRIGGER workflow_bundle_pools_immutable
BEFORE UPDATE ON workflow_bundle_pools
BEGIN
  SELECT RAISE(ABORT, 'a bundle''s pools are immutable');
END;
CREATE TRIGGER workflow_bundle_pools_not_deleted
BEFORE DELETE ON workflow_bundle_pools
BEGIN
  SELECT RAISE(ABORT, 'a bundle''s pools are never deleted');
END;
CREATE INDEX run_resource_budgets_pool_waiting_idx
ON run_resource_budgets (run_id) WHERE pool_waiting_since IS NOT NULL;
CREATE TRIGGER activities_pool_request_on_insert
AFTER INSERT ON activities
WHEN new.status = 'pending' AND json_type(new.retry_policy_json, '$.uses') = 'object'
BEGIN
  INSERT INTO pool_requests (activity_id, state, queued_at) VALUES (new.id, 'waiting', new.created_at);
  INSERT INTO pool_request_slots (position, pool, slots)
  SELECT request.position, uses.key, uses.value
  FROM pool_requests AS request, json_each(new.retry_policy_json, '$.uses') AS uses
  WHERE request.activity_id = new.id AND request.state = 'waiting';
END;
CREATE TRIGGER activities_pool_request_on_status
AFTER UPDATE OF status ON activities
WHEN new.status <> old.status AND new.status <> 'running' AND json_type(new.retry_policy_json, '$.uses') = 'object'
BEGIN
  UPDATE pool_requests SET state = 'released', released_at = new.completed_at
  WHERE activity_id = new.id AND state <> 'released';
  UPDATE pool_requests
  SET state = 'waiting', earlier_waited_ms = earlier_waited_ms + waited_ms, waited_ms = 0,
    attempt_id = NULL, queued_at = NULL, granted_at = NULL, released_at = NULL
  WHERE activity_id = new.id AND new.status = 'pending' AND old.status <> 'waiting_retry';
  INSERT INTO pool_requests (activity_id, state, earlier_waited_ms)
  SELECT activity_id, 'waiting', earlier_waited_ms + waited_ms
  FROM pool_requests
  WHERE activity_id = new.id AND new.status = 'pending' AND old.status = 'waiting_retry';
  INSERT INTO pool_request_slots (position, pool, slots)
  SELECT request.position, uses.key, uses.value
  FROM pool_requests AS request, json_each(new.retry_policy_json, '$.uses') AS uses
  WHERE request.activity_id = new.id AND request.state = 'waiting' AND new.status = 'pending'
    AND old.status = 'waiting_retry';
  DELETE FROM pool_requests WHERE activity_id = new.id AND state = 'released' AND new.status = 'pending';
END;
CREATE TRIGGER activity_attempts_release_pool_slots
AFTER UPDATE OF status ON activity_attempts
WHEN old.status = 'running' AND new.status <> 'running'
BEGIN
  UPDATE pool_requests SET state = 'released', released_at = new.completed_at
  WHERE attempt_id = new.id AND state = 'held';
END;
DELETE FROM "sqlite_sequence";
INSERT INTO "sqlite_sequence" VALUES('pool_requests',0);
COMMIT;
