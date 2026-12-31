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
INSERT INTO _engine_migrations VALUES(1,'engine core','2026-12-30 23:51:42',1,x'94fca926662c8410d27e718e28cd919f89daeb21c8825cce885b16ff9f0c4a165fcbbb9d1854d576c36e9bcdce125276',3540583);
INSERT INTO _engine_migrations VALUES(2,'evaluation leases','2026-12-30 23:51:42',1,x'bbadfc5f29d282c99c5af07f89bded46cc57b1f8f4367f9ca111e10e5b5a2d82cd950dbea24859f0ee08096d0ba411f6',4667084);
INSERT INTO _engine_migrations VALUES(3,'child workflows','2026-12-30 23:51:42',1,x'61e53fd3816f839bd73f31d3c8cfec6d603039eb3d3f2b13c38849fdbb41ea7263fd31182d59eeac2e5a4507f70fd9d8',7564708);
INSERT INTO _engine_migrations VALUES(4,'activity timeouts','2026-12-30 23:51:42',1,x'e3f1a77965d21374f9184801e441c5e859531f567d6da8414076a09befbc94fdbc039a5d2bab0261653d60bf39a53cb0',111750);
INSERT INTO _engine_migrations VALUES(5,'durable timers','2026-12-30 23:51:42',1,x'664c24b0be036c87a31224d94611824efc61b7186a3ac6175e49233a9bc9a8af0c6f12c9fe48cf12c0a87f0f73caeea5',10331125);
INSERT INTO _engine_migrations VALUES(6,'signals','2026-12-30 23:51:42',1,x'd80fb6a17b995aa4bb5fb158613ac2fc44ac29eb4eb9d753ac94b2aa731b7ce2474a398195f16d73fabc75440eb3a6cc',8691000);
INSERT INTO _engine_migrations VALUES(7,'resource reservation overruns','2026-12-30 23:51:42',1,x'936f0abdb53703c25bcd757ef5d615be1f4d082733d6e905d17281f22a095726ad6190552be8d116d4908332495198bc',999042);
INSERT INTO _engine_migrations VALUES(8,'capability grants','2026-12-30 23:51:42',1,x'44671fa35f596c3d2d5fc2a2644eb52805e114dfe65dda10c62a0bb792f2e1667d0107cd45d42a6f3b4de0b49e234ec8',257000);
INSERT INTO _engine_migrations VALUES(9,'lua modules','2026-12-30 23:51:42',1,x'4080f696e8e8f4b3f4e20dc51b6f6f48a993a030c37b61507bbccff84d0899623e231c3c9e8ac83340a0094e32bf59b4',254208);
INSERT INTO _engine_migrations VALUES(10,'effect log','2026-12-30 23:51:42',1,x'28e2c81cb9fb1344f470bbb0399aa2e985459a3c53d2a10a1f7e68e8260e867fc2ee023507eb96aa90ff1c2118935960',798000);
INSERT INTO _engine_migrations VALUES(11,'lua activities','2026-12-30 23:51:42',1,x'4ecd59779f5c59b0f3974629a5b08707cf3f3b5e13652a85a03287ab7bb904d6fdcae66434d99d14c1a38f53a94e3563',527125);
INSERT INTO _engine_migrations VALUES(12,'child grants','2026-12-30 23:51:42',1,x'681aa9b68779c38158e1a8d1c82d9465fd373c024cd9f22622718fb7c8509e40d419498b9dc2f3502ffb514caa49e182',1234667);
INSERT INTO _engine_migrations VALUES(13,'pools','2026-12-30 23:51:42',1,x'5a9858702917f90ec839479621ba413ef52436461c4d22d4053c370260a37318b024a32bde6520ddd8d53e3d069df17f',1989875);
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
INSERT INTO workflow_definitions VALUES('01a2c95d-df01-7b17-a6c5-37428281b6c7','script:done',1,unistr('workflow.complete(''{"ok":true}'')\u000a'),'888450010eb655baff8a2a368416c68dfa7301b622bbaad50df8c6ffb58a15f0','5.5','lua-5.5-v4','{}','{}','generated',NULL,1798674702081);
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
INSERT INTO workflow_events VALUES('01a2c95d-df01-7b17-a6c5-374412c11cac','01a2c95d-df01-7b17-a6c5-3743ef3b6544',1,'workflow.started',NULL,NULL,NULL,'01a2c95d-df01-7b17-a6c5-3743ef3b6544','{"schema_version":1,"workflow":{"id":"01a2c95d-df01-7b17-a6c5-37428281b6c7","name":"script:done","version":1,"engine_version":"lua-5.5-v4","source_sha256":"888450010eb655baff8a2a368416c68dfa7301b622bbaad50df8c6ffb58a15f0"},"input":{}}',1798674702081,NULL);
INSERT INTO workflow_events VALUES('01a2c95d-e2ee-7b25-af96-a7d069eb016e','01a2c95d-df01-7b17-a6c5-3743ef3b6544',2,'workflow.status_changed',NULL,NULL,NULL,'01a2c95d-df01-7b17-a6c5-3743ef3b6544','{"reason":"continuous_admission","schema_version":1}',1798674703086,NULL);
INSERT INTO workflow_events VALUES('01a2c95d-e2ee-7b25-af96-a7d14778f8ee','01a2c95d-df01-7b17-a6c5-3743ef3b6544',3,'workflow.running',NULL,NULL,NULL,'01a2c95d-df01-7b17-a6c5-3743ef3b6544','{"reason":"evaluator_dispatch","schema_version":1}',1798674703086,NULL);
INSERT INTO workflow_events VALUES('01a2c95d-e2f0-7510-8607-c1fade13c235','01a2c95d-df01-7b17-a6c5-3743ef3b6544',4,'workflow.completed',NULL,NULL,NULL,'01a2c95d-df01-7b17-a6c5-3743ef3b6544','{"result":{"ok":true},"schema_version":1}',1798674703088,NULL);
INSERT INTO workflow_events VALUES('01a2c95d-e306-778a-81b4-8e53745a52ab','01a2c95d-e306-778a-81b4-8e5281c23877',1,'workflow.started',NULL,NULL,NULL,'01a2c95d-e306-778a-81b4-8e5281c23877','{"schema_version":1,"workflow":{"id":"01a2c95d-df01-7b17-a6c5-37428281b6c7","name":"script:done","version":1,"engine_version":"lua-5.5-v4","source_sha256":"888450010eb655baff8a2a368416c68dfa7301b622bbaad50df8c6ffb58a15f0"},"input":{}}',1798674703110,NULL);
INSERT INTO workflow_events VALUES('01a2c95d-e6f0-76b0-be6f-c913381c5a31','01a2c95d-e306-778a-81b4-8e5281c23877',2,'workflow.status_changed',NULL,NULL,NULL,'01a2c95d-e306-778a-81b4-8e5281c23877','{"reason":"continuous_admission","schema_version":1}',1798674704112,NULL);
INSERT INTO workflow_events VALUES('01a2c95d-e6f1-7d96-96dc-cde012e31fda','01a2c95d-e306-778a-81b4-8e5281c23877',3,'workflow.running',NULL,NULL,NULL,'01a2c95d-e306-778a-81b4-8e5281c23877','{"reason":"evaluator_dispatch","schema_version":1}',1798674704113,NULL);
INSERT INTO workflow_events VALUES('01a2c95d-e6f3-713a-8493-3f09573c9306','01a2c95d-e306-778a-81b4-8e5281c23877',4,'workflow.completed',NULL,NULL,NULL,'01a2c95d-e306-778a-81b4-8e5281c23877','{"result":{"ok":true},"schema_version":1}',1798674704115,NULL);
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
INSERT INTO run_resource_budgets VALUES('01a2c95d-df01-7b17-a6c5-3743ef3b6544','d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496',0,1048576,1048576,1048576,4,16,1798676502081,0,0,0,0,64,0,NULL);
INSERT INTO run_resource_budgets VALUES('01a2c95d-e306-778a-81b4-8e5281c23877','d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496',0,1048576,1048576,1048576,4,16,1798676503110,0,0,0,0,64,0,NULL);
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
INSERT INTO activity_contracts VALUES('01a2c95d-def5-7776-b460-9ecee907d02e','centurion','read_file',1,'centurion.read_file@1','8040d731153f0532ad3199e20904e10cd68fcc107cdb9f60e0ce7e3b93899c1c','4b87ab8c8a1c22a66a95cf1ee26d1285009bb3fbf21d745df5f3713c2c0c85ae',0,'idempotent','["workspace.read"]',4,1798674702069);
INSERT INTO activity_contracts VALUES('01a2c95d-def5-7776-b460-9ecfaa9e41d4','centurion','publish',1,'centurion.publish@1','239a51dc2e75d8ce1f93adfc529d6f630f59ea53f26c236916d469e77cda3119','44588c8b72a5edd918e3f1cffff2953b34d9a9abc1c9242c964fdfce1eb9e947',0,'idempotent','["git.publish"]',2,1798674702069);
INSERT INTO activity_contracts VALUES('01a2c95d-def5-7776-b460-9ed0ac908fe4','centurion','store-document',1,'centurion.store-document@1','8a7cf85b390b301f6a3f4261a7455497ee46a6d5ddbb1234c0225bcf7f62a0f4','292420d1b642774546c1dfb6b6e46bcbf959f23acc7917026f085ae986f1a9b9',0,'idempotent','["store.document"]',2,1798674702069);
INSERT INTO activity_contracts VALUES('01a2c95d-def5-7776-b460-9ed132395bb7','centurion','publish-prepare',1,'centurion.publish-prepare@1','239a51dc2e75d8ce1f93adfc529d6f630f59ea53f26c236916d469e77cda3119','44588c8b72a5edd918e3f1cffff2953b34d9a9abc1c9242c964fdfce1eb9e947',0,'idempotent','["git.publish"]',2,1798674702069);
INSERT INTO activity_contracts VALUES('01a2c95d-def5-7776-b460-9ed2c325096d','centurion','store',1,'centurion.store@1','4360ecfb938c27a0fd3ed7162aa758d8aef8e3cb03baf9195a480f20db72dfc6','a54447d74b528ec574b256e13e29214b52cd6a7fa2a397ccf62e093b08485edc',0,'idempotent','["store.put"]',2,1798674702069);
INSERT INTO activity_contracts VALUES('01a2c95d-def5-7776-b460-9ed37f80d64b','centurion','store-read',1,'centurion.store-read@1','1fbf12d4f66db82604c36297b351925a7610ee537c570d1cce82abad24824502','228f319bc7fc7bf02d2b7df20cc1c980747cdb3ea4acd62eaaa6d04d04a6dc21',0,'idempotent','["store.read"]',2,1798674702069);
INSERT INTO activity_contracts VALUES('01a2c95d-def5-7776-b460-9ed405484bf7','centurion','check',1,'centurion.check@1','3188da7f182a280b29bbd3768566c6aaa573367d93551086810db8b12c6c5c4d','8f85bab3bc77b15a353081caee0acafe0540a7c8bb16232ccaf187bb4834c171',0,'idempotent','["process.exec"]',4,1798674702069);
INSERT INTO activity_contracts VALUES('01a2c95d-def5-7776-b460-9ed52bde3d1c','centurion','take',1,'centurion.take@1','dc24f86992c7a263c89a358db8ce311eb5ae44560ff2f0a4b7a1c7d5c511fdb3','6b46b1d893025bcc53136d3de1ab103eccb2ca47b61b4cc0cc54ec1e75b867e7',0,'idempotent','["workspace.take"]',2,1798674702069);
INSERT INTO activity_contracts VALUES('01a2c95d-def5-7776-b460-9ed67fc0ffdd','centurion','workspace',1,'centurion.workspace@1','6dd795b0de564cb3a3ebc5050373f3678e72bea80d9742b30cb4175c21c28719','3fbc94686c9b18b6245513ef080eeed9edaaf7382bc4b4ab4490a3e67e47192f',0,'idempotent','["workspace.changes"]',2,1798674702069);
INSERT INTO activity_contracts VALUES('01a2c95d-def5-7776-b460-9ed706cf9bb4','centurion','review',1,'centurion.review@1','83aa369d8bc1473c1f9ae8eed4a18123a96e414bddbeefa323001ba5ca120fe8','6f106bfe05480ecffff15004b7aefe590a50094e246a4945633aa2f3b6144957',0,'idempotent','["spec.review"]',2,1798674702069);
INSERT INTO activity_contracts VALUES('01a2c95d-def6-7e19-8179-e08f3694fbcc','centurion','commit',1,'centurion.commit@1','05cc9f7798961c54b2aeea3e0ed407ecbe863188c6a620844b8a86e263f0f089','4843d5a7da720bc5882c13554d0938c5fcb72630b33ea8d6740b7653c319913e',0,'idempotent','["process.exec"]',1,1798674702069);
INSERT INTO activity_contracts VALUES('01a2c95d-def6-7e19-8179-e0904c6f6aa2','centurion','agent',2,'centurion.agent@2','2e07f8632aab34cd1599a61943a0c4e5d06263d861956463c21b88b95420f480','82f85a5e173209e31766bd01745d771a57b198f0079337a6ecbfd7ae4431f3f0',0,'idempotent','["agent.run"]',4,1798674702069);
INSERT INTO activity_contracts VALUES('01a2c95d-def6-7e19-8179-e0913a1db1c8','centurion','agent',3,'centurion.agent@3','23dbe1e5bd2027046e90f95d5346a97cab5c9fce4ba9ff961a9389d543dfba24','e446ce5b963691ad8076a687edca9333ae3b91aa119f2c1ba38854760f532a7d',0,'idempotent','["agent.run"]',4,1798674702069);
INSERT INTO activity_contracts VALUES('01a2c95d-def6-7e19-8179-e09260215dfc','centurion','turn',1,'centurion.turn@1','0c2df6db73a7bbe008e78b75a41807e9471ccd59cd475f041e04a1dfe6bf46c8','57f660319909db618662a099427539b91a64d7c672a705a2eaa9336fab734396',0,'idempotent','["turn.call"]',4,1798674702069);
INSERT INTO activity_contracts VALUES('01a2c95d-def6-7e19-8179-e09379e64c48','centurion','agent',1,'centurion.agent@1','7130b72506291c86099f531f6b7d9559b009a5ebc00787a80e0b6147f741d670','4f965f5feb692ec5ec9042bbca5b4ab85750af4dab3031f78b8d2575bcb7b8a7',0,'idempotent','["agent.run"]',4,1798674702069);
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
CREATE TABLE bundle_run_admissions (
  run_id text primary key not null references workflow_runs (id) on delete restrict,
  bundle_id text not null references workflow_bundles (id) on delete restrict,
  principal text not null check (length(principal) > 0),
  engine_request_id integer not null references engine_requests (id) on delete restrict,
  admitted_at integer not null
);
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
INSERT INTO run_owners VALUES(1,'01a2c95d-df01-7b17-a6c5-3743ef3b6544','local','direct',NULL,1798674702081);
INSERT INTO run_owners VALUES(2,'01a2c95d-e306-778a-81b4-8e5281c23877','local','direct',NULL,1798674703110);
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
CREATE TABLE IF NOT EXISTS "durable_timers" (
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
CREATE TABLE IF NOT EXISTS "workflow_runs" (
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
INSERT INTO workflow_runs VALUES('01a2c95d-df01-7b17-a6c5-3743ef3b6544','01a2c95d-df01-7b17-a6c5-37428281b6c7',NULL,'01a2c95d-df01-7b17-a6c5-3743ef3b6544',NULL,0,NULL,'completed','{}','{"ok":true}',NULL,'{"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1}','{"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000}',1,1,0,4,1798674703086,NULL,1798674703088,1798674702081,1798674703088,NULL,0,NULL,NULL,0,NULL,NULL,NULL,NULL);
INSERT INTO workflow_runs VALUES('01a2c95d-e306-778a-81b4-8e5281c23877','01a2c95d-df01-7b17-a6c5-37428281b6c7',NULL,'01a2c95d-e306-778a-81b4-8e5281c23877',NULL,0,NULL,'completed','{}','{"ok":true}',NULL,'{"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1}','{"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000}',1,1,0,4,1798674704113,NULL,1798674704115,1798674703110,1798674704115,NULL,0,NULL,NULL,0,NULL,NULL,NULL,NULL);
CREATE TABLE IF NOT EXISTS "run_control_outcomes" (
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
CREATE TABLE IF NOT EXISTS "engine_requests" (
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
INSERT INTO engine_requests VALUES(1,'local','7a138bd1eb9fb6326a1cfd9266abcc26fdfa9e7aa61f68e5730e7400dd22f327','run.start','4cffed4c387514d8e0001d2bbcc6dd412acaa69a0f7e474d74557e1d134147e8','completed','01a2c95d-df01-7b17-a6c5-3743ef3b6544',NULL,NULL,NULL,1798674702081,1798674702081);
INSERT INTO engine_requests VALUES(2,'local','b00e8c652345d717e8c89ee9c97aa5ab4bad7f6e71cdb99983624ba3f785acaf','run.start','4cffed4c387514d8e0001d2bbcc6dd412acaa69a0f7e474d74557e1d134147e8','completed','01a2c95d-e306-778a-81b4-8e5281c23877',NULL,NULL,NULL,1798674703110,1798674703110);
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
CREATE TABLE run_capability_grants (
  run_id text not null references workflow_runs (id) on delete restrict,
  capability text not null check (
    length(capability) between 1 and 64
    and capability not glob '*[^a-z0-9_.]*'
  ),
  limits_json text not null check (json_valid(limits_json) and json_type(limits_json) = 'object'),
  primary key (run_id, capability)
) without rowid;
CREATE TABLE workflow_bundle_grants (
  bundle_id text not null references workflow_bundles (id) on delete restrict,
  capability text not null check (
    length(capability) between 1 and 64
    and capability not glob '*[^a-z0-9_.]*'
  ),
  limits_json text not null check (json_valid(limits_json) and json_type(limits_json) = 'object'),
  primary key (bundle_id, capability)
) without rowid;
CREATE TABLE lua_module_sources (
  source_sha256 text primary key not null check (
    length(source_sha256) = 64
    and source_sha256 = lower(source_sha256)
    and source_sha256 not glob '*[^0-9a-f]*'
  ),
  source text not null check (length(source) > 0),
  created_at integer not null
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
CREATE TABLE run_effect_settings (
  run_id text primary key not null references workflow_runs (id) on delete restrict,
  capture text not null check (capture in ('full', 'metadata')),
  retention_ms integer check (retention_ms is null or retention_ms > 0),
  byte_ceiling integer not null check (byte_ceiling >= 0),
  bytes_recorded integer not null default 0 check (bytes_recorded >= 0),
  unclear text not null check (unclear in ('park', 'fail')),
  park_timeout_ms integer check (park_timeout_ms is null or park_timeout_ms > 0)
) without rowid;
INSERT INTO run_effect_settings VALUES('01a2c95d-df01-7b17-a6c5-3743ef3b6544','full',NULL,67108864,0,'park',NULL);
INSERT INTO run_effect_settings VALUES('01a2c95d-e306-778a-81b4-8e5281c23877','full',NULL,67108864,0,'park',NULL);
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
CREATE TABLE activity_lua_sources (
  activity_id text primary key not null references activities (id) on delete restrict,
  surface text not null check (
    length(surface) between 1 and 64
    and surface glob 'lua-5.5-activity-v[1-9]*'
  ),
  source_sha256 text not null references lua_module_sources (source_sha256) on delete restrict,
  pinned_at integer not null
) without rowid;
CREATE TABLE activity_lua_modules (
  activity_id text not null references activity_lua_sources (activity_id) on delete restrict,
  name text not null check (
    length(name) between 1 and 128
    and name not glob '*[^a-z0-9_.]*'
  ),
  source_sha256 text not null references lua_module_sources (source_sha256) on delete restrict,
  primary key (activity_id, name)
) without rowid;
CREATE TABLE activity_park_deadlines (
  activity_id text not null references activities (id) on delete restrict,
  attempt_id text not null references activity_attempts (id) on delete restrict,
  expires_at integer not null,
  primary key (activity_id, attempt_id)
) without rowid;
CREATE TABLE resource_pools (
  name text primary key not null check (length(name) between 1 and 64 and name not glob '*[^a-z0-9_.-]*'),
  capacity integer not null check (capacity > 0)
) without rowid;
INSERT INTO resource_pools VALUES('heavy',1);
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
CREATE TABLE pool_request_slots (
  position integer not null references pool_requests (position) on delete cascade,
  pool text not null check (length(pool) between 1 and 64 and pool not glob '*[^a-z0-9_.-]*'),
  slots integer not null check (slots > 0),
  primary key (position, pool)
) without rowid;
CREATE TABLE pool_workers (
  worker_id text primary key not null,
  served_json text not null check (json_valid(served_json)),
  room_json text not null check (json_valid(room_json)),
  contracts_json text not null check (json_valid(contracts_json)),
  result_bytes integer,
  evidence_bytes integer,
  expires_at integer not null
) without rowid;
INSERT INTO pool_workers VALUES('centurion','[["centurion.agent@1","idempotent",4],["centurion.agent@2","idempotent",4],["centurion.agent@3","idempotent",4],["centurion.check@1","idempotent",4],["centurion.commit@1","idempotent",1],["centurion.publish-prepare@1","idempotent",2],["centurion.publish@1","idempotent",2],["centurion.read_file@1","idempotent",4],["centurion.review@1","idempotent",2],["centurion.store-document@1","idempotent",2],["centurion.store-read@1","idempotent",2],["centurion.store@1","idempotent",2],["centurion.take@1","idempotent",2],["centurion.turn@1","idempotent",4],["centurion.workspace@1","idempotent",2]]','[["centurion.agent@1","idempotent",4],["centurion.agent@2","idempotent",4],["centurion.agent@3","idempotent",4],["centurion.check@1","idempotent",4],["centurion.commit@1","idempotent",1],["centurion.publish-prepare@1","idempotent",2],["centurion.publish@1","idempotent",2],["centurion.read_file@1","idempotent",4],["centurion.review@1","idempotent",2],["centurion.store-document@1","idempotent",2],["centurion.store-read@1","idempotent",2],["centurion.store@1","idempotent",2],["centurion.take@1","idempotent",2],["centurion.turn@1","idempotent",4],["centurion.workspace@1","idempotent",2]]','["01a2c95d-def6-7e19-8179-e09379e64c48","01a2c95d-def6-7e19-8179-e09260215dfc","01a2c95d-def6-7e19-8179-e0913a1db1c8","01a2c95d-def6-7e19-8179-e0904c6f6aa2","01a2c95d-def6-7e19-8179-e08f3694fbcc","01a2c95d-def5-7776-b460-9ed706cf9bb4","01a2c95d-def5-7776-b460-9ed52bde3d1c","01a2c95d-def5-7776-b460-9ed405484bf7","01a2c95d-def5-7776-b460-9ed37f80d64b","01a2c95d-def5-7776-b460-9ed2c325096d","01a2c95d-def5-7776-b460-9ed67fc0ffdd","01a2c95d-def5-7776-b460-9ed132395bb7","01a2c95d-def5-7776-b460-9ed0ac908fe4","01a2c95d-def5-7776-b460-9ecfaa9e41d4","01a2c95d-def5-7776-b460-9ecee907d02e"]',NULL,NULL,1798674732073);
CREATE TABLE workflow_bundle_pools (
  bundle_id text not null references workflow_bundles (id) on delete restrict,
  pool text not null check (length(pool) between 1 and 64 and pool not glob '*[^a-z0-9_.-]*'),
  slots integer not null check (slots > 0),
  primary key (bundle_id, pool)
) without rowid;
PRAGMA writable_schema=ON;
CREATE TABLE IF NOT EXISTS sqlite_sequence(name,seq);
DELETE FROM sqlite_sequence;
INSERT INTO sqlite_sequence VALUES('pool_requests',0);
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
CREATE TRIGGER terminal_durable_timers_are_immutable
before update on durable_timers
when old.status <> 'pending'
begin
  select raise(abort, 'terminal durable timers are immutable');
end;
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
CREATE INDEX capability_calls_by_run ON capability_calls (run_id, id);
CREATE INDEX capability_calls_by_activity ON capability_calls (activity_id, position);
CREATE INDEX activity_park_deadlines_by_time ON activity_park_deadlines (expires_at);
CREATE UNIQUE INDEX pool_requests_one_open_per_activity_idx
ON pool_requests (activity_id) WHERE activity_id IS NOT NULL AND state <> 'released';
CREATE UNIQUE INDEX pool_requests_holder_idx ON pool_requests (holder_id) WHERE holder_id IS NOT NULL;
CREATE INDEX pool_requests_state_idx ON pool_requests (state, position);
CREATE INDEX pool_requests_lease_idx ON pool_requests (lease_expires_at) WHERE lease_expires_at IS NOT NULL;
CREATE INDEX pool_requests_blocked_idx ON pool_requests (position) WHERE blocked_since IS NOT NULL;
CREATE INDEX pool_requests_attempt_idx ON pool_requests (attempt_id) WHERE state = 'held';
CREATE INDEX run_resource_budgets_pool_waiting_idx
ON run_resource_budgets (run_id) WHERE pool_waiting_since IS NOT NULL;
PRAGMA writable_schema=OFF;
COMMIT;
