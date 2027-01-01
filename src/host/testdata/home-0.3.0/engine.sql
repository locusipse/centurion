-- What the released 0.3.0 program stored: a run at a gate, one that waits for a signal, one of another principal, one
-- with a child run, and a completed one. The library's text is cut down.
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
INSERT INTO _engine_migrations VALUES(1,'engine core','2027-01-01 01:10:50',1,x'94fca926662c8410d27e718e28cd919f89daeb21c8825cce885b16ff9f0c4a165fcbbb9d1854d576c36e9bcdce125276',7276583);
INSERT INTO _engine_migrations VALUES(2,'evaluation leases','2027-01-01 01:10:50',1,x'bbadfc5f29d282c99c5af07f89bded46cc57b1f8f4367f9ca111e10e5b5a2d82cd950dbea24859f0ee08096d0ba411f6',3268959);
INSERT INTO _engine_migrations VALUES(3,'child workflows','2027-01-01 01:10:50',1,x'61e53fd3816f839bd73f31d3c8cfec6d603039eb3d3f2b13c38849fdbb41ea7263fd31182d59eeac2e5a4507f70fd9d8',15348041);
INSERT INTO _engine_migrations VALUES(4,'activity timeouts','2027-01-01 01:10:50',1,x'e3f1a77965d21374f9184801e441c5e859531f567d6da8414076a09befbc94fdbc039a5d2bab0261653d60bf39a53cb0',188084);
INSERT INTO _engine_migrations VALUES(5,'durable timers','2027-01-01 01:10:50',1,x'664c24b0be036c87a31224d94611824efc61b7186a3ac6175e49233a9bc9a8af0c6f12c9fe48cf12c0a87f0f73caeea5',19024917);
INSERT INTO _engine_migrations VALUES(6,'signals','2027-01-01 01:10:50',1,x'd80fb6a17b995aa4bb5fb158613ac2fc44ac29eb4eb9d753ac94b2aa731b7ce2474a398195f16d73fabc75440eb3a6cc',18239417);
INSERT INTO _engine_migrations VALUES(7,'resource reservation overruns','2027-01-01 01:10:50',1,x'936f0abdb53703c25bcd757ef5d615be1f4d082733d6e905d17281f22a095726ad6190552be8d116d4908332495198bc',1976500);
INSERT INTO _engine_migrations VALUES(8,'capability grants','2027-01-01 01:10:50',1,x'44671fa35f596c3d2d5fc2a2644eb52805e114dfe65dda10c62a0bb792f2e1667d0107cd45d42a6f3b4de0b49e234ec8',484125);
INSERT INTO _engine_migrations VALUES(9,'lua modules','2027-01-01 01:10:50',1,x'4080f696e8e8f4b3f4e20dc51b6f6f48a993a030c37b61507bbccff84d0899623e231c3c9e8ac83340a0094e32bf59b4',441541);
INSERT INTO _engine_migrations VALUES(10,'effect log','2027-01-01 01:10:50',1,x'28e2c81cb9fb1344f470bbb0399aa2e985459a3c53d2a10a1f7e68e8260e867fc2ee023507eb96aa90ff1c2118935960',899958);
INSERT INTO _engine_migrations VALUES(11,'lua activities','2027-01-01 01:10:50',1,x'4ecd59779f5c59b0f3974629a5b08707cf3f3b5e13652a85a03287ab7bb904d6fdcae66434d99d14c1a38f53a94e3563',740042);
INSERT INTO _engine_migrations VALUES(12,'child grants','2027-01-01 01:10:50',1,x'681aa9b68779c38158e1a8d1c82d9465fd373c024cd9f22622718fb7c8509e40d419498b9dc2f3502ffb514caa49e182',2334916);
INSERT INTO _engine_migrations VALUES(13,'pools','2027-01-01 01:10:50',1,x'5a9858702917f90ec839479621ba413ef52436461c4d22d4053c370260a37318b024a32bde6520ddd8d53e3d069df17f',3831541);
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
INSERT INTO workflow_definitions VALUES('01a2cecc-b1c2-7d8a-b3d2-d1ecb3a5da10','script:gate',1,unistr('return workflow.complete(workflow.interact("approve", [[{"version":1,"prompt":"Go?","type":"approval"}]]))\u000a'),'b1f1802563a3a3c7a5863b33b8e18598f6e4f45c4be91d43e9b6914932574f69','5.5','lua-5.5-v12','{}','{}','generated',NULL,1798765851074);
INSERT INTO workflow_definitions VALUES('01a2cecc-b230-725e-81cf-ced805297807','script:sig',1,unistr('return workflow.complete(workflow.receive("go", "go"))\u000a'),'e57298a84beeeb1592bf1c5d95bac7846ed92ca1d0cbd677b31c8893a027a587','5.5','lua-5.5-v12','{}','{}','generated',NULL,1798765851184);
INSERT INTO workflow_definitions VALUES('01a2cecc-b313-727d-9a5f-4ac6ffa438bf','kid',1,unistr('return workflow.complete(workflow.receive("go", "go"))\u000a'),'e57298a84beeeb1592bf1c5d95bac7846ed92ca1d0cbd677b31c8893a027a587','5.5','lua-5.5-v12','{}','{}','file',NULL,1798765851407);
INSERT INTO workflow_definitions VALUES('01a2cecc-b377-7be9-a6df-c3c37677df7d','par',1,unistr('return workflow.complete(workflow.child("one","kid@1","{}"))\u000a'),'c277a2f88126a6c533585ca40c7bb21d62d3e9d482b1d02e60078595a271b227','5.5','lua-5.5-v12','{}','{}','file',NULL,1798765851507);
INSERT INTO workflow_definitions VALUES('01a2ced0-6be9-7741-9613-f43f0e2009b7','script:ok',1,unistr('return workflow.complete("{}")\u000a'),'3b422f8bb5f56b974d8bc5d885c5d1de00f984272b7b9e24292ebb9e13ccb033','5.5','lua-5.5-v12','{}','{}','generated',NULL,1798766095337);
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
INSERT INTO workflow_events VALUES('01a2cecc-b1c3-7483-a961-d1e7e8660a2b','01a2cecc-b1c3-7483-a961-d1e644c33a34',1,'workflow.started',NULL,NULL,NULL,'01a2cecc-b1c3-7483-a961-d1e644c33a34','{"schema_version":1,"workflow":{"id":"01a2cecc-b1c2-7d8a-b3d2-d1ecb3a5da10","name":"script:gate","version":1,"engine_version":"lua-5.5-v12","source_sha256":"b1f1802563a3a3c7a5863b33b8e18598f6e4f45c4be91d43e9b6914932574f69"},"input":{}}',1798765851074,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b1c5-79a9-b0eb-243f98174574','01a2cecc-b1c3-7483-a961-d1e644c33a34',2,'workflow.status_changed',NULL,NULL,NULL,'01a2cecc-b1c3-7483-a961-d1e644c33a34','{}',1798765851077,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b1c7-7e54-929e-2632e943650a','01a2cecc-b1c3-7483-a961-d1e644c33a34',3,'workflow.running',NULL,NULL,NULL,'01a2cecc-b1c3-7483-a961-d1e644c33a34','{"reason":"evaluator_dispatch","schema_version":1}',1798765851079,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b1cb-7d24-a3c7-491cdcd20e19','01a2cecc-b1c3-7483-a961-d1e644c33a34',4,'interaction.requested','approve',NULL,NULL,'01a2cecc-b1c3-7483-a961-d1e644c33a34','{"event_type":"interaction.requested","expires_at":null,"interaction_id":"01a2cecc-b1cb-7d24-a3c7-491b31a5e455","interaction_type":"approval","response_sha256":null,"schema_version":1,"spec_sha256":"6c8644ae89d3a6193af11fbdd1b2b386f5bae3698abbd239491d7770aa0197ae"}',1798765851083,'01a2cecc-b1cb-7d24-a3c7-491b31a5e455');
INSERT INTO workflow_events VALUES('01a2cecc-b231-766f-ad1c-386906774394','01a2cecc-b231-766f-ad1c-3868e101d201',1,'workflow.started',NULL,NULL,NULL,'01a2cecc-b231-766f-ad1c-3868e101d201','{"schema_version":1,"workflow":{"id":"01a2cecc-b230-725e-81cf-ced805297807","name":"script:sig","version":1,"engine_version":"lua-5.5-v12","source_sha256":"e57298a84beeeb1592bf1c5d95bac7846ed92ca1d0cbd677b31c8893a027a587"},"input":{}}',1798765851184,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b233-7e22-9b26-2b128aad0332','01a2cecc-b231-766f-ad1c-3868e101d201',2,'workflow.status_changed',NULL,NULL,NULL,'01a2cecc-b231-766f-ad1c-3868e101d201','{}',1798765851187,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b236-741d-9baa-4c2ad269ffe6','01a2cecc-b231-766f-ad1c-3868e101d201',3,'workflow.running',NULL,NULL,NULL,'01a2cecc-b231-766f-ad1c-3868e101d201','{"reason":"evaluator_dispatch","schema_version":1}',1798765851190,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b23a-7224-b782-bdbb81c8e2a2','01a2cecc-b231-766f-ad1c-3868e101d201',4,'signal.requested','go',NULL,NULL,'01a2cecc-b231-766f-ad1c-3868e101d201','{"command_key":"go","name":"go","schema_version":1,"timeout_ms":null}',1798765851194,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b2a3-7dcc-9837-121c12fa0b9a','01a2cecc-b2a3-7dcc-9837-121baab0e33f',1,'workflow.started',NULL,NULL,NULL,'01a2cecc-b2a3-7dcc-9837-121baab0e33f','{"schema_version":1,"workflow":{"id":"01a2cecc-b230-725e-81cf-ced805297807","name":"script:sig","version":1,"engine_version":"lua-5.5-v12","source_sha256":"e57298a84beeeb1592bf1c5d95bac7846ed92ca1d0cbd677b31c8893a027a587"},"input":{}}',1798765851299,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b2a5-786a-9590-956a2d1f3159','01a2cecc-b2a3-7dcc-9837-121baab0e33f',2,'workflow.status_changed',NULL,NULL,NULL,'01a2cecc-b2a3-7dcc-9837-121baab0e33f','{}',1798765851301,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b2a7-76cd-a957-f3d00639f5aa','01a2cecc-b2a3-7dcc-9837-121baab0e33f',3,'workflow.running',NULL,NULL,NULL,'01a2cecc-b2a3-7dcc-9837-121baab0e33f','{"reason":"evaluator_dispatch","schema_version":1}',1798765851303,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b2ab-7210-8da9-2d337f47b88e','01a2cecc-b2a3-7dcc-9837-121baab0e33f',4,'signal.requested','go',NULL,NULL,'01a2cecc-b2a3-7dcc-9837-121baab0e33f','{"command_key":"go","name":"go","schema_version":1,"timeout_ms":null}',1798765851307,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b3d8-7a21-9241-a2e2ef2faf99','01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8',1,'workflow.started',NULL,NULL,NULL,'01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8','{"schema_version":1,"workflow":{"id":"01a2cecc-b377-7be9-a6df-c3c37677df7d","name":"par","version":1,"engine_version":"lua-5.5-v12","source_sha256":"c277a2f88126a6c533585ca40c7bb21d62d3e9d482b1d02e60078595a271b227"},"input":{}}',1798765851608,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b3da-7a62-9dcf-e5210d04df98','01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8',2,'workflow.status_changed',NULL,NULL,NULL,'01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8','{}',1798765851610,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b3dd-732e-ae1c-e3f9663dac17','01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8',3,'workflow.running',NULL,NULL,NULL,'01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8','{"reason":"evaluator_dispatch","schema_version":1}',1798765851613,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b3e2-7b29-903f-fe1121e7b898','01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8',4,'children.requested','one',NULL,NULL,'01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8','{"command_key":"one","concurrency":1,"group_digest":"7dbff47d46f1eed6eebbcc1e8281776fe746f596adaea160987856f36070bae3","item_count":1,"on_failure":"fail_fast","schema_version":1}',1798765851618,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b3e4-752a-97e7-a553ad57b07d','01a2cecc-b3e4-752a-97e7-a5520a0f9031',1,'workflow.started',NULL,NULL,NULL,'01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8','{"command_key":"one","item_key":"child","parent_run_id":"01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8","schema_version":1}',1798765851620,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b3e7-74c0-97f4-b3b5e8056167','01a2cecc-b3e4-752a-97e7-a5520a0f9031',2,'workflow.status_changed',NULL,NULL,NULL,'01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8','{"reason":"continuous_admission","schema_version":1}',1798765851623,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b409-762f-a34b-f34b6f17579d','01a2cecc-b3e4-752a-97e7-a5520a0f9031',3,'workflow.running',NULL,NULL,NULL,'01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8','{"reason":"evaluator_dispatch","schema_version":1}',1798765851657,NULL);
INSERT INTO workflow_events VALUES('01a2cecc-b40d-756c-8f97-8d938d877055','01a2cecc-b3e4-752a-97e7-a5520a0f9031',4,'signal.requested','go',NULL,NULL,'01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8','{"command_key":"go","name":"go","schema_version":1,"timeout_ms":null}',1798765851661,NULL);
INSERT INTO workflow_events VALUES('01a2ced0-6beb-796a-bfb7-1fd6e0dc5f38','01a2ced0-6beb-796a-bfb7-1fd5cfde865e',1,'workflow.started',NULL,NULL,NULL,'01a2ced0-6beb-796a-bfb7-1fd5cfde865e','{"schema_version":1,"workflow":{"id":"01a2ced0-6be9-7741-9613-f43f0e2009b7","name":"script:ok","version":1,"engine_version":"lua-5.5-v12","source_sha256":"3b422f8bb5f56b974d8bc5d885c5d1de00f984272b7b9e24292ebb9e13ccb033"},"input":{}}',1798766095337,NULL);
INSERT INTO workflow_events VALUES('01a2ced0-6bee-7988-b009-159005aa8cc6','01a2ced0-6beb-796a-bfb7-1fd5cfde865e',2,'workflow.status_changed',NULL,NULL,NULL,'01a2ced0-6beb-796a-bfb7-1fd5cfde865e','{}',1798766095342,NULL);
INSERT INTO workflow_events VALUES('01a2ced0-6bf4-75d2-b540-553e938c2a47','01a2ced0-6beb-796a-bfb7-1fd5cfde865e',3,'workflow.running',NULL,NULL,NULL,'01a2ced0-6beb-796a-bfb7-1fd5cfde865e','{"reason":"evaluator_dispatch","schema_version":1}',1798766095348,NULL);
INSERT INTO workflow_events VALUES('01a2ced0-6bfa-7dff-8726-4306dccf5d00','01a2ced0-6beb-796a-bfb7-1fd5cfde865e',4,'workflow.completed',NULL,NULL,NULL,'01a2ced0-6beb-796a-bfb7-1fd5cfde865e','{"result":{},"schema_version":1}',1798766095354,NULL);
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
INSERT INTO interactions VALUES('01a2cecc-b1cb-7d24-a3c7-491b31a5e455','01a2cecc-b1c3-7483-a961-d1e644c33a34','approve',NULL,NULL,1,'approval','pending','Go?',NULL,'{"prompt":"Go?","type":"approval","version":1}','6c8644ae89d3a6193af11fbdd1b2b386f5bae3698abbd239491d7770aa0197ae',NULL,NULL,4,NULL,1798765851083,NULL,NULL);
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
INSERT INTO run_resource_budgets VALUES('01a2cecc-b1c3-7483-a961-d1e644c33a34','d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496',0,1048576,1048576,1048576,4,16,1798767651074,0,0,0,0,64,0,NULL);
INSERT INTO run_resource_budgets VALUES('01a2cecc-b231-766f-ad1c-3868e101d201','d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496',0,1048576,1048576,1048576,4,16,1798767651184,0,0,0,0,64,0,NULL);
INSERT INTO run_resource_budgets VALUES('01a2cecc-b2a3-7dcc-9837-121baab0e33f','d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496',0,1048576,1048576,1048576,4,16,1798767651299,0,0,0,0,64,0,NULL);
INSERT INTO run_resource_budgets VALUES('01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8','d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496',0,1048576,1048576,1048576,4,16,1798767651608,0,0,0,0,64,1,NULL);
INSERT INTO run_resource_budgets VALUES('01a2ced0-6beb-796a-bfb7-1fd5cfde865e','d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496',0,1048576,1048576,1048576,4,16,1798767895337,0,0,0,0,64,0,NULL);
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
INSERT INTO activity_contracts VALUES('01a2cecc-b1bc-7257-a9e2-cdb40846a169','centurion','read_file',1,'centurion.read_file@1','8040d731153f0532ad3199e20904e10cd68fcc107cdb9f60e0ce7e3b93899c1c','4b87ab8c8a1c22a66a95cf1ee26d1285009bb3fbf21d745df5f3713c2c0c85ae',0,'idempotent','["workspace.read"]',4,1798765851068);
INSERT INTO activity_contracts VALUES('01a2cecc-b1bc-7257-a9e2-cdb5eb5db516','centurion','publish',1,'centurion.publish@1','239a51dc2e75d8ce1f93adfc529d6f630f59ea53f26c236916d469e77cda3119','44588c8b72a5edd918e3f1cffff2953b34d9a9abc1c9242c964fdfce1eb9e947',0,'idempotent','["git.publish"]',2,1798765851068);
INSERT INTO activity_contracts VALUES('01a2cecc-b1bc-7257-a9e2-cdb619825eb2','centurion','store-document',1,'centurion.store-document@1','8a7cf85b390b301f6a3f4261a7455497ee46a6d5ddbb1234c0225bcf7f62a0f4','292420d1b642774546c1dfb6b6e46bcbf959f23acc7917026f085ae986f1a9b9',0,'idempotent','["store.document"]',2,1798765851068);
INSERT INTO activity_contracts VALUES('01a2cecc-b1bc-7257-a9e2-cdb77b23b210','centurion','publish-prepare',1,'centurion.publish-prepare@1','239a51dc2e75d8ce1f93adfc529d6f630f59ea53f26c236916d469e77cda3119','44588c8b72a5edd918e3f1cffff2953b34d9a9abc1c9242c964fdfce1eb9e947',0,'idempotent','["git.publish"]',2,1798765851068);
INSERT INTO activity_contracts VALUES('01a2cecc-b1bd-7ef3-81db-1a37408442a3','centurion','store',1,'centurion.store@1','4360ecfb938c27a0fd3ed7162aa758d8aef8e3cb03baf9195a480f20db72dfc6','a54447d74b528ec574b256e13e29214b52cd6a7fa2a397ccf62e093b08485edc',0,'idempotent','["store.put"]',2,1798765851068);
INSERT INTO activity_contracts VALUES('01a2cecc-b1bd-7ef3-81db-1a38536a9221','centurion','store-read',1,'centurion.store-read@1','1fbf12d4f66db82604c36297b351925a7610ee537c570d1cce82abad24824502','228f319bc7fc7bf02d2b7df20cc1c980747cdb3ea4acd62eaaa6d04d04a6dc21',0,'idempotent','["store.read"]',2,1798765851068);
INSERT INTO activity_contracts VALUES('01a2cecc-b1bd-7ef3-81db-1a39c99c18ff','centurion','check',1,'centurion.check@1','3188da7f182a280b29bbd3768566c6aaa573367d93551086810db8b12c6c5c4d','8f85bab3bc77b15a353081caee0acafe0540a7c8bb16232ccaf187bb4834c171',0,'idempotent','["process.exec"]',4,1798765851068);
INSERT INTO activity_contracts VALUES('01a2cecc-b1bd-7ef3-81db-1a3aff3ed133','centurion','take',1,'centurion.take@1','dc24f86992c7a263c89a358db8ce311eb5ae44560ff2f0a4b7a1c7d5c511fdb3','6b46b1d893025bcc53136d3de1ab103eccb2ca47b61b4cc0cc54ec1e75b867e7',0,'idempotent','["workspace.take"]',2,1798765851068);
INSERT INTO activity_contracts VALUES('01a2cecc-b1bd-7ef3-81db-1a3b46dc7570','centurion','workspace',1,'centurion.workspace@1','6dd795b0de564cb3a3ebc5050373f3678e72bea80d9742b30cb4175c21c28719','3fbc94686c9b18b6245513ef080eeed9edaaf7382bc4b4ab4490a3e67e47192f',0,'idempotent','["workspace.changes"]',2,1798765851068);
INSERT INTO activity_contracts VALUES('01a2cecc-b1bd-7ef3-81db-1a3cd5416e0a','centurion','review',1,'centurion.review@1','83aa369d8bc1473c1f9ae8eed4a18123a96e414bddbeefa323001ba5ca120fe8','6f106bfe05480ecffff15004b7aefe590a50094e246a4945633aa2f3b6144957',0,'idempotent','["spec.review"]',2,1798765851068);
INSERT INTO activity_contracts VALUES('01a2cecc-b1be-729e-a77c-8535ec26a6b7','centurion','commit',1,'centurion.commit@1','05cc9f7798961c54b2aeea3e0ed407ecbe863188c6a620844b8a86e263f0f089','4843d5a7da720bc5882c13554d0938c5fcb72630b33ea8d6740b7653c319913e',0,'idempotent','["process.exec"]',1,1798765851068);
INSERT INTO activity_contracts VALUES('01a2cecc-b1be-729e-a77c-8536f3115943','centurion','agent',2,'centurion.agent@2','2e07f8632aab34cd1599a61943a0c4e5d06263d861956463c21b88b95420f480','82f85a5e173209e31766bd01745d771a57b198f0079337a6ecbfd7ae4431f3f0',0,'idempotent','["agent.run"]',4,1798765851068);
INSERT INTO activity_contracts VALUES('01a2cecc-b1be-729e-a77c-853780237a1a','centurion','agent',3,'centurion.agent@3','23dbe1e5bd2027046e90f95d5346a97cab5c9fce4ba9ff961a9389d543dfba24','e446ce5b963691ad8076a687edca9333ae3b91aa119f2c1ba38854760f532a7d',0,'idempotent','["agent.run"]',4,1798765851068);
INSERT INTO activity_contracts VALUES('01a2cecc-b1be-729e-a77c-8538ddf82a61','centurion','turn',1,'centurion.turn@1','0c2df6db73a7bbe008e78b75a41807e9471ccd59cd475f041e04a1dfe6bf46c8','57f660319909db618662a099427539b91a64d7c672a705a2eaa9336fab734396',0,'idempotent','["turn.call"]',4,1798765851068);
INSERT INTO activity_contracts VALUES('01a2cecc-b1be-729e-a77c-85393915ec9b','centurion','agent',1,'centurion.agent@1','7130b72506291c86099f531f6b7d9559b009a5ebc00787a80e0b6147f741d670','4f965f5feb692ec5ec9042bbca5b4ab85750af4dab3031f78b8d2575bcb7b8a7',0,'idempotent','["agent.run"]',4,1798765851068);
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
INSERT INTO workflow_bundles VALUES('01a2cecc-b313-727d-9a5f-4ac560ee1cf9','kid',1,'kid@1','01a2cecc-b313-727d-9a5f-4ac6ffa438bf','{"schema_version":1,"additional_properties":true,"required":{}}','0693fbf753425f175144f7a3e7b5a45b5e091519b7cb14684ae334288080abc9','["local"]',1798765851407);
INSERT INTO workflow_bundles VALUES('01a2cecc-b377-7be9-a6df-c3c2fc488a5d','par',1,'par@1','01a2cecc-b377-7be9-a6df-c3c37677df7d','{"schema_version":1,"additional_properties":true,"required":{}}','0693fbf753425f175144f7a3e7b5a45b5e091519b7cb14684ae334288080abc9','["local"]',1798765851507);
CREATE TABLE bundle_run_admissions (
  run_id text primary key not null references workflow_runs (id) on delete restrict,
  bundle_id text not null references workflow_bundles (id) on delete restrict,
  principal text not null check (length(principal) > 0),
  engine_request_id integer not null references engine_requests (id) on delete restrict,
  admitted_at integer not null
);
INSERT INTO bundle_run_admissions VALUES('01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8','01a2cecc-b377-7be9-a6df-c3c2fc488a5d','local',1,1798765851608);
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
INSERT INTO workflow_bundle_lifecycle VALUES('01a2cecc-b313-727d-9a5f-4ac560ee1cf9','kid',1,'published',1798765851407);
INSERT INTO workflow_bundle_lifecycle VALUES('01a2cecc-b377-7be9-a6df-c3c2fc488a5d','par',1,'published',1798765851507);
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
INSERT INTO run_owners VALUES(1,'01a2cecc-b1c3-7483-a961-d1e644c33a34','local','direct',NULL,1798765851074);
INSERT INTO run_owners VALUES(2,'01a2cecc-b231-766f-ad1c-3868e101d201','local','direct',NULL,1798765851184);
INSERT INTO run_owners VALUES(3,'01a2cecc-b2a3-7dcc-9837-121baab0e33f','alice','direct',NULL,1798765851299);
INSERT INTO run_owners VALUES(4,'01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8','local','bundle',NULL,1798765851608);
INSERT INTO run_owners VALUES(5,'01a2cecc-b3e4-752a-97e7-a5520a0f9031','local','bundle',NULL,1798765851620);
INSERT INTO run_owners VALUES(6,'01a2ced0-6beb-796a-bfb7-1fd5cfde865e','local','direct',NULL,1798766095337);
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
INSERT INTO workflow_child_groups VALUES('01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8','one','fail_fast',1,1,'7dbff47d46f1eed6eebbcc1e8281776fe746f596adaea160987856f36070bae3','open',NULL,NULL,1798765851618,NULL);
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
INSERT INTO workflow_child_items VALUES('01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8','one','child',0,'kid@1','01a2cecc-b313-727d-9a5f-4ac6ffa438bf','{}','44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a','01a2cecc-b3e4-752a-97e7-a5520a0f9031','started',NULL,NULL,NULL,NULL);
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
INSERT INTO workflow_runs VALUES('01a2cecc-b1c3-7483-a961-d1e644c33a34','01a2cecc-b1c2-7d8a-b3d2-d1ecb3a5da10',NULL,'01a2cecc-b1c3-7483-a961-d1e644c33a34',NULL,0,NULL,'waiting_user','{}',NULL,NULL,'{"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1}','{"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000}',1,1,0,4,1798765851079,NULL,NULL,1798765851074,1798765851083,NULL,0,NULL,NULL,0,NULL,NULL,NULL,NULL);
INSERT INTO workflow_runs VALUES('01a2cecc-b231-766f-ad1c-3868e101d201','01a2cecc-b230-725e-81cf-ced805297807',NULL,'01a2cecc-b231-766f-ad1c-3868e101d201',NULL,0,NULL,'waiting_signal','{}',NULL,NULL,'{"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1}','{"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000}',1,1,0,4,1798765851190,NULL,NULL,1798765851184,1798765851194,NULL,0,NULL,NULL,0,NULL,NULL,NULL,NULL);
INSERT INTO workflow_runs VALUES('01a2cecc-b2a3-7dcc-9837-121baab0e33f','01a2cecc-b230-725e-81cf-ced805297807',NULL,'01a2cecc-b2a3-7dcc-9837-121baab0e33f',NULL,0,NULL,'waiting_signal','{}',NULL,NULL,'{"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1}','{"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000}',1,1,0,4,1798765851303,NULL,NULL,1798765851299,1798765851307,NULL,0,NULL,NULL,0,NULL,NULL,NULL,NULL);
INSERT INTO workflow_runs VALUES('01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8','01a2cecc-b377-7be9-a6df-c3c37677df7d',NULL,'01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8',NULL,0,NULL,'waiting_children','{}',NULL,NULL,'{"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1}','{"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000}',1,1,0,4,1798765851613,NULL,NULL,1798765851608,1798765851618,NULL,0,NULL,NULL,0,NULL,NULL,NULL,NULL);
INSERT INTO workflow_runs VALUES('01a2cecc-b3e4-752a-97e7-a5520a0f9031','01a2cecc-b313-727d-9a5f-4ac6ffa438bf','01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8','01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8',NULL,0,'one','waiting_signal','{}',NULL,NULL,'{"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1}','{"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000}',1,1,0,4,1798765851657,NULL,NULL,1798765851620,1798765851661,NULL,0,NULL,NULL,0,NULL,NULL,NULL,NULL);
INSERT INTO workflow_runs VALUES('01a2ced0-6beb-796a-bfb7-1fd5cfde865e','01a2ced0-6be9-7741-9613-f43f0e2009b7',NULL,'01a2ced0-6beb-796a-bfb7-1fd5cfde865e',NULL,0,NULL,'completed','{}','{}',NULL,'{"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1}','{"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000}',1,1,0,4,1798766095348,NULL,1798766095354,1798766095337,1798766095354,NULL,0,NULL,NULL,0,NULL,NULL,NULL,NULL);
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
INSERT INTO engine_requests VALUES(1,'local','01a2cecc-b3d8-7a21-9241-a2e07a1c1c4e','bundle.start','1d1393ce01e684312f4a5eb55d79845a94e60e8140ce02fbe81f74c392761d9e','completed','01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8',NULL,NULL,NULL,1798765851608,1798765851608);
INSERT INTO engine_requests VALUES(2,'local','gate-24b9d6423d30bf430e31fa4a','signal.send','6e03b5f9faae9b8aa7231f48c1ba992b4fbe13a7cdbdc530b57ef99b456eccf7','completed','01a2ced0-5213-7d75-8076-70d4b6f5c8c6','queued',NULL,NULL,1798766088723,1798766088723);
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
INSERT INTO workflow_signals VALUES('01a2ced0-5213-7d75-8076-70d4b6f5c8c6','01a2cecc-b231-766f-ad1c-3868e101d201',1,'centurion.steer','{"note_id":"01a2ced0-5213-7565-9036-685e30c07bac"}','41d0e9b3a80ec576ef24721a95666881c741843333f817616f4571366c2d93cc','pending',NULL,1798766088723,NULL);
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
INSERT INTO workflow_signal_waits VALUES('01a2cecc-b231-766f-ad1c-3868e101d201','go','go',NULL,NULL,'open',NULL,1798765851194,NULL);
INSERT INTO workflow_signal_waits VALUES('01a2cecc-b2a3-7dcc-9837-121baab0e33f','go','go',NULL,NULL,'open',NULL,1798765851307,NULL);
INSERT INTO workflow_signal_waits VALUES('01a2cecc-b3e4-752a-97e7-a5520a0f9031','go','go',NULL,NULL,'open',NULL,1798765851661,NULL);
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
INSERT INTO lua_module_sources VALUES('9f840021d003c41b94eaa0d3bb777a53f4e2fcb7bb83acc76b128c89ebd7bd11',unistr('-- centurion.eval: the eval workflow `centurion eval` installs for each eval file, and the loader it runs first.\u000a--\u000a--   local eval = require("centurion.eval")\u000a--   eval.describe()   -- the loader: reads the eval file (the module `eval_file`) and completes with what it declares\u000a--   eval.run()        -- the eval workflow: one child run for each case, the scorers, and the records of the eval''s store\u000a--\u000a-- `centurion eval` writes a bundle for each eval file whose entry is one of those two lines and whose module `eval_file` is\u000a-- the eval file itself, so the engine freezes the file with the run. The bundle''s grants are the eval''s: the target''s, or the\u000a-- ones the eval file names, and `store.put` and `store.read` for the records below.\u000a--\u000a-- An eval file returns a table with `target`, `cases` or `cases_from`, `checks`, `scorers` or both, and optionally\u000a-- `thresholds`, `grants` and `concurrency`. A check and a scorer are each a function of the case and the target''s output that\u000a-- may return a note after its result. A check returns a boolean: true holds. A scorer returns a number from 0 to 1, a score,\u000a-- and where a model judges, it is a scorer. A check that returns a number is refused with a message that sends the author to\u000a-- `scorers`, and a scorer that returns a boolean with one that sends the author to `checks`. Either may make a model turn\u000a-- through `wf.model` as a judge: that turn is a turn of this run, recorded and replayed like the target''s. A case passes when\u000a-- every check holds and every score meets the threshold its eval names for it (a score with no threshold is recorded and\u000a-- holds). `thresholds` name scorers only, and a name is used once across checks and scorers, since the record of a case holds\u000a-- one outcome for each name.\u000a--\u000a-- The workflow keeps no state outside one evaluation, and every key it uses is fixed by the case''s place, so replay makes the\u000a-- same keys.\u000a\u000alocal wf = require("centurion.workflow")\u000a\u000alocal eval = {}\u000a\u000a-- The activities the records and the spend go through.\u000aeval.STORE_ACTIVITY = "centurion.store@1"\u000aeval.STORE_READ_ACTIVITY = "centurion.store-read@1"\u000a\u000a-- The child bundle that runs an activity as a target (`target = {activity = ...}`): `centurion eval` installs it beside the eval.\u000aeval.ACTIVITY_CASE_BUNDLE = "centurion-eval-activity"\u000a\u000alocal MAX_CASES = 64\u000a-- The most checks and scorers together: the store records at most this many outcomes for a case.\u000alocal MAX_OUTCOMES = 32\u000alocal MAX_NOTE_BYTES = 512\u000alocal MAX_CONCURRENCY = 64\u000alocal DEFAULT_CONCURRENCY = 4\u000alocal STORE_ATTEMPT_TIMEOUT_MS = 60000\u000a\u000alocal DECLARED = {\u000a  target = true,\u000a  cases = true,\u000a  cases_from = true,\u000a  checks = true,\u000a  scorers = true,\u000a  thresholds = true,\u000a  grants = true,\u000a  concurrency = true,\u000a}\u000a\u000alocal function fail(code, message)\u000a  return workflow.fail(json.encode({ code = code, message = message, retryable = false }))\u000aend\u000a\u000alocal function invalid(message)\u000a  return fail("invalid_eval", message)\u000aend\u000a\u000a-- True when @p name is 1 to @p limit bytes of letters, digits, `_`, `.` and `-`.\u000alocal function plain_name(name, limit)\u000a  return type(name) == "string" and #name >= 1 and #name <= limit and regex.match(name, "^[A-Za-z0-9_.-]+$") ~= nil\u000aend\u000a\u000a-- A note the store takes: at most MAX_NOTE_BYTES of UTF-8, control characters but the line break and the tab replaced by\u000a-- spaces, and nil when nothing is left.\u000alocal function clean(text)\u000a  if type(text) ~= "string" then\u000a    return nil\u000a  end\u000a  local cut = string.sub(text, 1, MAX_NOTE_BYTES)\u000a  while #cut > 0 and utf8.len(cut) == nil do\u000a    cut = string.sub(cut, 1, #cut - 1)\u000a  end\u000a  local out = {}\u000a  local visible = false\u000a  for index = 1, #cut do\u000a    local byte = string.byte(cut, index)\u000a    if (byte < 32 and byte ~= 9 and byte ~= 10) or byte == 127 then\u000a      out[#out + 1] = " "\u000a    else\u000a      out[#out + 1] = string.sub(cut, index, index)\u000a      if byte ~= 9 and byte ~= 10 and byte ~= 32 then\u000a        visible = true\u000a      end\u000a    end\u000a  end\u000a  if not visible then\u000a    return nil\u000a  end\u000a  return table.concat(out)\u000aend\u000a\u000a-- The names of the members of @p map, in order (the sandbox''s `table.sort` is not relied on).\u000alocal function sorted_names(map)\u000a  local names = {}\u000a  for name in pairs(map) do\u000a    names[#names + 1] = name\u000a  end\u000a  for index = 2, #names do\u000a    local name = names[index]\u000a    local at = index - 1\u000a    while at >= 1 and names[at] > name do\u000a      names[at + 1] = names[at]\u000a      at = at - 1\u000a    end\u000a    names[at + 1] = name\u000a  end\u000a  return names\u000aend\u000a\u000alocal function is_list(value)\u000a  if type(value) ~= "table" then\u000a    return false\u000a  end\u000a  local count = 0\u000a  for _ in pairs(value) do\u000a    count = count + 1\u000a  end\u000a  return count == #value\u000aend\u000a\u000a-- The loader: reads the eval file, checks its shape and completes with what it declares as JSON. The functions stay in the\u000a-- file; the names of the checks and of the scorers, each in order, are what the workflow runs.\u000afunction eval.describe()\u000a  local declared = require("eval_file")\u000a  if type(declared) ~= "table" then\u000a    return invalid("the eval file must return a table")\u000a  end\u000a  for key in pairs(declared) do\u000a    if not DECLARED[key] then\u000a      return invalid("the eval file has an unknown key: " .. tostring(key))\u000a    end\u000a  end\u000a\u000a  local target = declared.target\u000a  if target ~= nil then\u000a    if type(target) ~= "table" then\u000a      return invalid("target must be a table naming an activity")\u000a    end\u000a    if target.bundle ~= nil then\u000a      return invalid("target.bundle is not supported: an eval tests the bundle beside it, or an activity named by target = {activity = \\"type@N\\"}")\u000a    end\u000a    if type(target.activity) ~= "string" then\u000a      return invalid("target must name an activity as a string")\u000a    end\u000a    for key in pairs(target) do\u000a      if key ~= "activity" then\u000a        return invalid("target has an unknown key: " .. tostring(key))\u000a      end\u000a    end\u000a  end\u000a\u000a  if declared.cases ~= nil and declared.cases_from ~= nil then\u000a    return invalid("an eval names cases or cases_from, not both")\u000a  end\u000a  local cases = declared.cases\u000a  if cases ~= nil then\u000a    if not is_list(cases) then\u000a      return invalid("cases must be a list")\u000a    end\u000a    local seen = {}\u000a    for index, each in ipairs(cases) do\u000a      if type(each) ~= "table" or not plain_name(each.name, 128) or type(each.input) ~= "table" then\u000a        return invalid("case " .. index .. " needs a name (letters, digits, _ . -, at most 128 bytes) and an input table")\u000a      end\u000a      if seen[each.name] then\u000a        return invalid("two cases are named " .. each.name)\u000a      end\u000a      seen[each.name] = true\u000a    end\u000a    if #cases > MAX_CASES then\u000a      return invalid("an eval has at most " .. MAX_CASES .. " cases")\u000a    end\u000a  end\u000a  local cases_from = declared.cases_from\u000a  if cases_from ~= nil then\u000a    if not is_list(cases_from) or #cases_from < 1 or #cases_from > MAX_CASES then\u000a      return invalid("cases_from must be a list of 1 to " .. MAX_CASES .. " files")\u000a    end\u000a    for _, file in ipairs(cases_from) do\u000a      if type(file) ~= "string" or #file < 1 or #file > 256 then\u000a        return invalid("cases_from must name files as strings")\u000a      end\u000a    end\u000a  end\u000a  if cases == nil and cases_from == nil then\u000a    return invalid("an eval names cases or cases_from")\u000a  end\u000a\u000a  local checks = declared.checks\u000a  local scorers = declared.scorers\u000a  local check_names = {}\u000a  local scorer_names = {}\u000a  for _, kind in ipairs({ { "check", "checks", checks, check_names }, { "scorer", "scorers", scorers, scorer_names } }) do\u000a    local label, key, functions, into = kind[1], kind[2], kind[3], kind[4]\u000a    if functions ~= nil then\u000a      if type(functions) ~= "table" or is_list(functions) and #functions > 0 then\u000a        return invalid(key .. " must be a table of functions by name")\u000a      end\u000a      for _, name in ipairs(sorted_names(functions)) do\u000a        if not plain_name(name, 64) or type(functions[name]) ~= "function" then\u000a          return invalid(label .. " " .. tostring(name) .. " must be a function with a name of letters, digits, _ . -")\u000a        end\u000a        into[#into + 1] = name\u000a      end\u000a    end\u000a  end\u000a  if #check_names + #scorer_names < 1 then\u000a    return invalid("an eval has at least one check or scorer")\u000a  end\u000a  if #check_names + #scorer_names > MAX_OUTCOMES then\u000a    return invalid("an eval has at most " .. MAX_OUTCOMES .. " checks and scorers together")\u000a  end\u000a  for _, name in ipairs(check_names) do\u000a    if scorers ~= nil and scorers[name] ~= nil then\u000a      return invalid(tostring(name) .. " is both a check and a scorer: a name is used once")\u000a    end\u000a  end\u000a  local thresholds = declared.thresholds\u000a  if thresholds ~= nil then\u000a    if type(thresholds) ~= "table" then\u000a      return invalid("thresholds must be a table of numbers by scorer")\u000a    end\u000a    for name, value in pairs(thresholds) do\u000a      if scorers == nil or scorers[name] == nil then\u000a        if checks ~= nil and checks[name] ~= nil then\u000a          return invalid("a threshold names the check " .. tostring(name) .. ": thresholds name scorers, and a check passes or fails")\u000a        end\u000a        return invalid("a threshold names no scorer: " .. tostring(name))\u000a      end\u000a      if type(value) ~= "number" or value ~= value or value < 0 or value > 1 then\u000a        return invalid("threshold " .. name .. " must be a number from 0 to 1")\u000a      end\u000a    end\u000a  end\u000a  local concurrency = declared.concurrency\u000a  if concurrency ~= nil and (math.type(concurrency) ~= "integer" or concurrency < 1 or concurrency > MAX_CONCURRENCY) then\u000a    return invalid("concurrency must be a whole number from 1 to " .. MAX_CONCURRENCY)\u000a  end\u000a  local grants = declared.grants\u000a  if grants ~= nil then\u000a    if not is_list(grants) then\u000a      return invalid("grants must be a list")\u000a    end\u000a    for index, grant in ipairs(grants) do\u000a      if type(grant) ~= "table" or type(grant.capability) ~= "string" or (grant.limits ~= nil and type(grant.limits) ~= "table") then\u000a        return invalid("grant " .. index .. " needs a capability and optionally limits")\u000a      end\u000a    end\u000a  end\u000a\u000a  local description = {\u000a    target = target,\u000a    cases = cases and json.array(cases) or nil,\u000a    cases_from = cases_from and json.array(cases_from) or nil,\u000a    checks = json.array(check_names),\u000a    scorers = json.array(scorer_names),\u000a    thresholds = thresholds,\u000a    grants = grants and json.array(grants) or nil,\u000a    concurrency = concurrency or DEFAULT_CONCURRENCY,\u000a  }\u000a  local ok, text = pcall(json.encode, description)\u000a  if not ok then\u000a    return invalid("the eval file declares something that is not JSON")\u000a  end\u000a  return workflow.complete(text)\u000aend\u000a\u000a-- One call to Centurion''s store under the activity key @p key. A failure ends the run.\u000alocal function store_call(activity, key, request)\u000a  local body, error_json = workflow.try_activity(key, activity, json.encode(request),\u000a    { attempt_timeout_ms = STORE_ATTEMPT_TIMEOUT_MS, retry = { max_attempts = 2 } })\u000a  if body == nil then\u000a    local ok, cause = pcall(json.decode, error_json)\u000a    local code = ok and type(cause) == "table" and type(cause.code) == "string" and cause.code or "store_call_failed"\u000a    return fail(code, "the eval''s store call " .. key .. " failed")\u000a  end\u000a  return json.decode(body)\u000aend\u000a\u000alocal function put(key, record, record_key, value)\u000a  return store_call(eval.STORE_ACTIVITY, key, { record = record, key = record_key, value = value })\u000aend\u000a\u000a-- What the root''s real model calls have cost so far, in dollars, from the store''s `model_calls` rows.\u000alocal function spent(key)\u000a  local result = store_call(eval.STORE_READ_ACTIVITY, key, { record = "model_calls", keys = json.array({ "total" }) })\u000a  local item = type(result) == "table" and type(result.items) == "table" and result.items[1] or nil\u000a  if type(item) ~= "table" or type(item.value) ~= "table" or type(item.value.cost_usd) ~= "number" then\u000a    return 0\u000a  end\u000a  return item.value.cost_usd\u000aend\u000a\u000a-- The code a child''s error carries, when it is a short name.\u000alocal function code_of(body)\u000a  if type(body) ~= "string" then\u000a    return nil\u000a  end\u000a  local ok, cause = pcall(json.decode, body)\u000a  if ok and type(cause) == "table" and plain_name(cause.code, 64) then\u000a    return cause.code\u000a  end\u000a  return nil\u000aend\u000a\u000a-- Runs the checks and then the scorers on one case''s output and returns its record: {name, verdict, scores, note}. A\u000a-- check that returns anything but a boolean, and a scorer that returns anything but a number from 0 to 1, ends the case as an\u000a-- error whose note names the other kind.\u000alocal function judge(case, output, input, declared)\u000a  local scores = {}\u000a  local verdict = "pass"\u000a  local function stop(note)\u000a    return { name = case.name, verdict = "error", scores = json.array(scores), note = note }\u000a  end\u000a  for _, name in ipairs(input.checks) do\u000a    local ok, result, said = pcall(declared.checks[name], case, output)\u000a    if not ok then\u000a      return stop(clean("check " .. name .. " raised: " .. tostring(result)) or ("check " .. name .. " raised an error"))\u000a    end\u000a    if type(result) == "number" then\u000a      return stop("check " .. name .. " returned a number: scores belong in `scorers`; a check returns true or false")\u000a    elseif type(result) ~= "boolean" then\u000a      return stop("check " .. name .. " returned neither true nor false")\u000a    end\u000a    scores[#scores + 1] = { name = name, kind = "pass", passed = result, met = result, note = clean(said) }\u000a    if not result then\u000a      verdict = "fail"\u000a    end\u000a  end\u000a  for _, name in ipairs(input.scorers) do\u000a    local ok, result, said = pcall(declared.scorers[name], case, output)\u000a    if not ok then\u000a      return stop(clean("scorer " .. name .. " raised: " .. tostring(result)) or ("scorer " .. name .. " raised an error"))\u000a    end\u000a    if type(result) == "boolean" then\u000a      return stop("scorer " .. name .. " returned a boolean: pass or fail belongs in `checks`; a scorer returns a number from 0 to 1")\u000a    elseif type(result) ~= "number" or result ~= result or result < 0 or result > 1 then\u000a      return stop("scorer " .. name .. " must return a number from 0 to 1")\u000a    end\u000a    local threshold = declared.thresholds and declared.thresholds[name] or nil\u000a    local met = threshold == nil or result >= threshold\u000a    scores[#scores + 1] = { name = name, kind = "score", score = result, threshold = threshold, met = met, note = clean(said) }\u000a    if not met then\u000a      verdict = "fail"\u000a    end\u000a  end\u000a  return { name = case.name, verdict = verdict, scores = json.array(scores) }\u000aend\u000a\u000a-- The eval workflow. Its input is what `centurion eval` builds (see src/cmds/centurion/eval.cpp): the mode, the model\u000a-- overrides, the ceiling, the target''s reference, the cases to run, the checks'' and scorers'' names, the child grants and the hashes.\u000afunction eval.run()\u000a  local input = json.decode(workflow.input())\u000a  local declared = require("eval_file")\u000a  local cases = input.cases\u000a  local total = #cases\u000a  local ceiling = input.ceiling_usd\u000a  -- A ceiling runs the cases in waves of `concurrency`, so the spend is read between them; without one, in one group.\u000a  local wave = ceiling ~= nil and input.concurrency or math.max(total, 1)\u000a  local verdicts = {}\u000a  -- The child group that ran each case: the host names the case''s own run from it, which the workflow cannot see.\u000a  local groups = {}\u000a  local counts = { pass = 0, fail = 0, error = 0, skipped = 0 }\u000a  local first = 1\u000a  local group = 0\u000a  local spend = 0\u000a  while first <= total do\u000a    local last = math.min(first + wave - 1, total)\u000a    if ceiling ~= nil and spend >= ceiling then\u000a      for index = first, total do\u000a        verdicts[index] = { name = cases[index].name, verdict = "skipped", scores = json.array({}),\u000a          note = "the cost ceiling was reached before this case started" }\u000a      end\u000a      break\u000a    end\u000a    group = group + 1\u000a    local name = "cases-" .. group\u000a    local items = {}\u000a    for index = first, last do\u000a      local item_input = cases[index].input\u000a      if input.target.activity ~= nil then\u000a        item_input = { activity = input.target.activity, input = cases[index].input }\u000a      end\u000a      items[#items + 1] = { key = "case-" .. index, input = json.encode(item_input) }\u000a    end\u000a    workflow.children(name, {\u000a      workflow = input.target.activity ~= nil and eval.ACTIVITY_CASE_BUNDLE or input.target.bundle,\u000a      items = items,\u000a      concurrency = input.concurrency,\u000a      on_failure = "collect_all",\u000a      grants = json.array(input.child_grants),\u000a    })\u000a    for index = first, last do\u000a      groups[index] = name\u000a      local status, body = workflow.child_result(name, "case-" .. index)\u000a      local record\u000a      if status ~= "completed" then\u000a        local code = code_of(body)\u000a        record = { name = cases[index].name, verdict = "error", scores = json.array({}),\u000a          note = "the case''s run ended " .. tostring(status) .. (code and (" (" .. code .. ")") or "") }\u000a      else\u000a        local ok, output = pcall(json.decode, body)\u000a        record = judge(cases[index], ok and output or body, input, declared)\u000a      end\u000a      verdicts[index] = record\u000a    end\u000a    if ceiling ~= nil then\u000a      spend = spent("eval.spend." .. group)\u000a    end\u000a    first = last + 1\u000a  end\u000a\u000a  for index = 1, total do\u000a    local record = verdicts[index]\u000a    counts[record.verdict] = counts[record.verdict] + 1\u000a    if groups[index] ~= nil then\u000a      record.child_group = groups[index]\u000a      record.child_item = "case-" .. index\u000a    end\u000a    put("eval.case-" .. index, "eval_case", tostring(index), record)\u000a  end\u000a  local final = spent("eval.spend.final")\u000a  local summary = {\u000a    mode = input.mode,\u000a    models = input.models,\u000a    spent_usd = final,\u000a    ceiling_usd = ceiling,\u000a    cases = total,\u000a    passed = counts.pass,\u000a    failed = counts.fail,\u000a    errors = counts.error,\u000a    skipped = counts.skipped,\u000a    eval_sha256 = input.eval_sha256,\u000a    case_files = input.case_files,\u000a    recordings_sha256 = input.recordings_sha256,\u000a  }\u000a  put("eval.summary", "eval_summary", "summary", summary)\u000a  return workflow.complete(json.encode({\u000a    cases = total,\u000a    passed = counts.pass,\u000a    failed = counts.fail,\u000a    errors = counts.error,\u000a    skipped = counts.skipped,\u000a    spent_usd = final,\u000a  }))\u000aend\u000a\u000areturn eval\u000a'),1798765851074);
INSERT INTO lua_module_sources VALUES('f328b7c9d1f01d707f3616649e9fb37c7a70e3802e461bf623255c961861fa16',unistr('-- centurion.workflow: Claude Code''s dynamic workflow calls over the agent activity and child runs.\u000a--\u000a--   local wf = require("centurion.workflow")\u000a--   local answer, reply = wf.agent("Summarise NOTES.md", { schema = { ... } })   -- reply.cost_usd is the recorded cost\u000a--   local review = wf.agent("Review the change", { vendor = "codex", model = "gpt-6.2-astra", schema = { ... } })\u000a--   wf.defaults({ vendor = "codex", model = "gpt-6.2-astra", effort = "high" })   -- once, before the first call\u000a--   local results = wf.parallel({ function() return "Review A", { schema = S } end, ... })\u000a--   wf.phase("Verify")\u000a--   wf.log("two reviewers returned")\u000a--   local approved, answer = wf.gate("review", "Review the change before the merge step")\u000a--   local notes = wf.steering()\u000a--   local snapshot = wf.changes("before the review")\u000a--\u000a-- The host embeds this module, so a bundle reads it with require("centurion.workflow") and no copy is needed. It\u000a-- needs `lua-5.5-v11` (require and child grants) and an `agent.run` grant in the bundle''s manifest. Every call that\u000a-- reaches the world is a `centurion.agent@2` activity or a child run, so each one is recorded and replays from history.\u000a-- A call runs on Claude Code (`vendor = "claude"`, the default) or on Codex (`vendor = "codex"`), and one run may mix them;\u000a-- a version 1 grant, which names Claude alone, admits the Claude calls.\u000a-- The module keeps no state outside one evaluation: its counters restart with the run, so replay makes the same keys.\u000a--\u000a-- An agent outcome that is not `completed` is a value: wf.agent returns nil and the reply, and wf.parallel leaves a nil\u000a-- slot and lists the item in its failures. An infrastructure failure (an activity that failed, a child that did not\u000a-- complete) and a refused call end the run through workflow.fail, with the code, the logs and the phase in its record.\u000a-- Bounds (16 attempts, 4 live, 30 minutes, 1 MiB of results and of inputs, 64 owned children) are the engine''s, tree\u000a-- wide; this module counts none of them.\u000a--\u000a-- A spec under review: wf.spec_version records a spec file of the root run''s worktree as a version, named by its\u000a-- git blob id, through the `centurion.store-document@1` activity, which writes the version (and the answers that produced it) to\u000a-- Centurion''s own store; wf.gate(name, summary, { revise = true }) lets a person answer `revise` and name a batch of comments;\u000a-- wf.spec_batch reads that batch from the same store and wf.validate_batch checks it against the version and the gate. The\u000a-- store is the record: the engine carries the call and its result only as a by-product.\u000a--\u000a-- A gate (wf.gate) is recorded in Centurion''s store, then asked as one engine `question` interaction whose prompt is a\u000a-- fixed reference, `centurion gate <key>`; a person answers it and the run waits in `waiting_user`, holding no worker and no\u000a-- lease. The store, not the engine, is the record of the gate''s name and summary, of each answer (its reason and the\u000a-- approver) and of the outcome. A bundle that gates holds `store.put` for the records gate and gate_settlement and\u000a-- `store.read` for gate_answer and steering_note, and is installed from a file. Steering (wf.steering) reads the\u000a-- `centurion.steer` signals sent to the run, each of which carries only the id of a note in the store, and reads the notes from\u000a-- the store. Both are sequential calls with keys from the same counter, refused inside a\u000a-- parallel thunk, and allowed in a child run.\u000a\u000alocal wf = {}\u000a\u000a-- The activity every agent call uses, and the bundle `parallel` runs once per item. It is installed beside the bundle\u000a-- that calls parallel: `plugins/centurion/skills/author-workflow/library/agent-call`.\u000awf.AGENT_ACTIVITY = "centurion.agent@2"\u000awf.CHILD_BUNDLE = "centurion-agent-call@2"\u000a\u000a-- The activity and child bundle of a call with `isolation = "worktree"`: version 3, which runs the call in a worktree of\u000a-- its own (`plugins/centurion/skills/author-workflow/library/agent-call-v3`). A call without it stays on version 2.\u000awf.AGENT_ACTIVITY_V3 = "centurion.agent@3"\u000awf.CHILD_BUNDLE_V3 = "centurion-agent-call@3"\u000a\u000a-- The version 1 activity, which wf.run_child() without a version still calls: `centurion-agent-call@1`, installed before\u000a-- version 2, keeps its meaning (`plugins/centurion/skills/author-workflow/library/agent-call-v1`).\u000awf.AGENT_ACTIVITY_V1 = "centurion.agent@1"\u000a\u000a-- The activity wf.changes uses: a read-only snapshot of the root run''s worktree.\u000awf.WORKSPACE_ACTIVITY = "centurion.workspace@1"\u000a\u000a-- The activity wf.take uses: the merge of an isolated call''s kept work into the root run''s shared worktree.\u000awf.TAKE_ACTIVITY = "centurion.take@1"\u000a\u000a-- The activity wf.spec_version and wf.spec_batch use: the record of a spec version and the read of a comment batch, both in\u000a-- Centurion''s store.\u000awf.DOCUMENT_ACTIVITY = "centurion.store-document@1"\u000a\u000a-- Defaults for an agent call. A bundle''s grant must allow them, or the call passes its own values, or wf.defaults sets the\u000a-- bundle''s own. The model and effort defaults are Claude''s: Codex has no default model.\u000awf.DEFAULT_VENDOR = "claude"\u000awf.DEFAULT_MODEL = "haiku"\u000awf.DEFAULT_EFFORT = "low"\u000awf.DEFAULT_BUDGET_USD = 1\u000awf.DEFAULT_DEADLINE_MS = 600000\u000a\u000a-- The attempt''s timeout is the call''s deadline plus this margin.\u000alocal ATTEMPT_MARGIN_MS = 60000\u000a\u000a-- The activities a gate records and reads through: the record is Centurion''s store, never the engine''s history.\u000awf.STORE_ACTIVITY = "centurion.store@1"\u000awf.STORE_READ_ACTIVITY = "centurion.store-read@1"\u000a-- The activities that prepare and publish a branch: `git.publish` behind two names, one for each step.\u000awf.PUBLISH_PREPARE_ACTIVITY = "centurion.publish-prepare@1"\u000awf.PUBLISH_ACTIVITY = "centurion.publish@1"\u000a\u000a-- Gates and steering.\u000alocal GATE_NAME_MAX_BYTES = 64\u000alocal GATE_SUMMARY_MAX_BYTES = 16 * 1024 -- the store''s bound on a gate''s summary\u000alocal PUBLISHING_GATE_SUMMARY_MAX_BYTES = 32 * 1024 -- the bound of a gate that shows a publication\u000alocal PUBLISH_ATTEMPT_TIMEOUT_MS = 10 * 60 * 1000\u000alocal PUBLISH_ATTEMPTS = 3\u000alocal GATE_ANSWER_ID_MAX_BYTES = 128 -- the store''s bound on an answer attempt''s identifier\u000alocal GATE_ANSWERS = { "approve", "reject" }\u000alocal GATE_REVISE_ANSWERS = { "approve", "reject", "revise" } -- a gate opened with { revise = true }\u000alocal QUESTION_MARKER = "answer" -- the first answer of a question gate, which marks its kind\u000alocal MAX_CHOICES = 7 -- the store''s bound of 8 answers, less the marker\u000alocal STORE_ATTEMPT_TIMEOUT_MS = 60000\u000a-- The prompt of a gate''s engine interaction: a fixed reference to the gate''s key, never its name or summary. A reader finds\u000a-- a gate by the run and by exact equality with the reference, not by parsing the prompt.\u000awf.GATE_REFERENCE_PREFIX = "centurion gate "\u000alocal STEER_SIGNAL = "centurion.steer"\u000awf.STEER_SIGNAL = STEER_SIGNAL\u000alocal STEER_NOTES_PER_DRAIN = 32\u000alocal STEER_NOTE_ID_MAX_BYTES = 128 -- the store''s bound on a note''s identifier\u000alocal STEER_READ_ATTEMPTS = 2 -- attempts of the one store read of a drain\u000a-- A ready verdict on a spec version: `centurion.spec.ready` records it in Centurion''s store and signals the run that\u000a-- records the versions (its conductor) with `{verdict_id, blob}`, which wf.ready() drains.\u000alocal READY_SIGNAL = "spec.ready"\u000awf.READY_SIGNAL = READY_SIGNAL\u000alocal READY_VERDICTS_PER_DRAIN = 32\u000alocal READY_VERDICT_ID_MAX_BYTES = 128 -- the store''s bound on a verdict''s identifier\u000alocal SPEC_TIMEOUT_MS = 120000 -- the version''s git read ends within a minute\u000alocal SPEC_PATH_MAX_BYTES = 256\u000alocal CHANGES_LABEL_MAX_BYTES = 128\u000alocal CHANGES_TIMEOUT_MS = 120000 -- the snapshot''s git read ends within a minute\u000alocal TAKE_TIMEOUT_MS = 120000 -- the merge''s git commands end within a minute\u000alocal MAX_CONCURRENCY = 256\u000alocal DEFAULT_CONCURRENCY = 4\u000a\u000a-- The vendors an agent call can name.\u000alocal VENDORS = { claude = true, codex = true }\u000a\u000a-- Options sent to the agent call.\u000alocal AGENT_OPTIONS = {\u000a  vendor = true,\u000a  commands = true,\u000a  isolation = true,\u000a  model = true,\u000a  effort = true,\u000a  tools = true,\u000a  system = true,\u000a  schema = true,\u000a  max_budget_usd = true,\u000a  deadline_ms = true,\u000a}\u000a\u000a-- Options past scripts pass that only describe the call: they are logged, never sent.\u000alocal METADATA_OPTIONS = {\u000a  label = true,\u000a  phase = true,\u000a}\u000a\u000a-- The option that says what a call takes of the host''s pools: an option of the activity call, never of its input. It needs\u000a-- `lua-5.5-v12`: on an older surface the run fails `invalid_argument`, "unknown option uses".\u000alocal CALL_OPTIONS = {\u000a  uses = true,\u000a}\u000a\u000a-- Options the library reads itself and never sends: `on_refusal` is "fail" (the default) or "return".\u000alocal LIBRARY_OPTIONS = {\u000a  on_refusal = true,\u000a}\u000alocal ON_REFUSAL = { fail = true, ["return"] = true }\u000a\u000a-- Options of Claude Code scripts this library cannot honour.\u000alocal UNSUPPORTED_OPTIONS = {\u000a  agentType = true,\u000a}\u000a\u000a-- The defaults wf.defaults may set, and the bundle''s own, set before the first call.\u000alocal DEFAULT_OPTIONS = { vendor = true, model = true, effort = true }\u000a\u000alocal phase_index = 0\u000alocal phase_title = "start"\u000alocal sequence = 0\u000alocal collecting = false\u000alocal log_lines = {}\u000alocal bundle_defaults = {}\u000alocal called = false\u000a-- The tool uses a vendor refused in calls that returned their answer anyway (`on_refusal = "return"`), each\u000a-- {call, tool, target}, in the order the calls ended; wf.finish puts them in the run''s result.\u000alocal refusals = {}\u000alocal MAX_REFUSALS = 256\u000a\u000alocal function logs_copy()\u000a  local copy = {}\u000a  for index, line in ipairs(log_lines) do\u000a    copy[index] = line\u000a  end\u000a  return copy\u000aend\u000a\u000a-- Ends the run as failed, with the code, the message, the log and the phase in the record. It never returns.\u000alocal function end_run(code, message, extra)\u000a  local failure = extra or {}\u000a  failure.code = code\u000a  failure.message = message\u000a  failure.retryable = false\u000a  failure.logs = logs_copy()\u000a  failure.phase = phase_title\u000a  return workflow.fail(json.encode(failure))\u000aend\u000a\u000alocal function refuse(code, message)\u000a  return end_run(code, message)\u000aend\u000a\u000alocal function check_options(opts)\u000a  if opts == nil then\u000a    return {}\u000a  end\u000a  if type(opts) ~= "table" then\u000a    refuse("invalid_options", "agent options must be a table")\u000a  end\u000a  for key in pairs(opts) do\u000a    if UNSUPPORTED_OPTIONS[key] then\u000a      refuse("unsupported_option", "agent option " .. tostring(key) .. " is not supported by the workflow library")\u000a    end\u000a    if not AGENT_OPTIONS[key] and not METADATA_OPTIONS[key] and not LIBRARY_OPTIONS[key] and not CALL_OPTIONS[key] then\u000a      refuse("invalid_options", "agent option " .. tostring(key) ..\u000a        " is not one of vendor, model, effort, tools, system, schema, max_budget_usd, deadline_ms, commands, isolation, " ..\u000a        "label, phase, on_refusal, uses")\u000a    end\u000a  end\u000a  for key in pairs(METADATA_OPTIONS) do\u000a    if opts[key] ~= nil and type(opts[key]) ~= "string" then\u000a      refuse("invalid_options", "agent option " .. key .. " must be a string")\u000a    end\u000a  end\u000a  if opts.vendor ~= nil and not VENDORS[opts.vendor] then\u000a    refuse("invalid_options", "agent option vendor must be \\"claude\\" or \\"codex\\"")\u000a  end\u000a  if opts.commands ~= nil and type(opts.commands) ~= "boolean" then\u000a    refuse("invalid_options", "agent option commands must be a boolean")\u000a  end\u000a  if opts.isolation ~= nil and opts.isolation ~= "worktree" then\u000a    refuse("invalid_options", "agent option isolation must be \\"worktree\\"")\u000a  end\u000a  if opts.on_refusal ~= nil and not ON_REFUSAL[opts.on_refusal] then\u000a    refuse("invalid_options", "agent option on_refusal must be \\"fail\\" or \\"return\\"")\u000a  end\u000a  return opts\u000aend\u000a\u000a-- The model and effort a call gets when it names none: the bundle''s defaults when they are for the call''s vendor, otherwise\u000a-- the library''s, which are Claude''s. A Codex call has no default model.\u000alocal function default_for(vendor, key, builtin)\u000a  if bundle_defaults[key] ~= nil and (bundle_defaults.vendor or wf.DEFAULT_VENDOR) == vendor then\u000a    return bundle_defaults[key]\u000a  end\u000a  if vendor == "claude" then\u000a    return builtin\u000a  end\u000a  return nil\u000aend\u000a\u000a-- The closed request of centurion.agent@2 for one prompt and its options. The vendor is the\u000a-- call''s, else the bundle''s default, else Claude. A Codex call needs a model and sends no budget: Codex has none.\u000alocal function request_for(prompt, opts)\u000a  if type(prompt) ~= "string" then\u000a    refuse("invalid_prompt", "agent prompt must be a string")\u000a  end\u000a  opts = check_options(opts)\u000a  local vendor = opts.vendor or bundle_defaults.vendor or wf.DEFAULT_VENDOR\u000a  local request = {\u000a    vendor = vendor,\u000a    prompt = prompt,\u000a    model = opts.model or default_for(vendor, "model", wf.DEFAULT_MODEL),\u000a    effort = opts.effort or default_for(vendor, "effort", wf.DEFAULT_EFFORT) or wf.DEFAULT_EFFORT,\u000a    deadline_ms = opts.deadline_ms or wf.DEFAULT_DEADLINE_MS,\u000a  }\u000a  if request.model == nil then\u000a    refuse("invalid_options", "a " .. vendor .. " call needs a model: pass model, or set one with wf.defaults")\u000a  end\u000a  if vendor == "codex" then\u000a    if opts.max_budget_usd ~= nil then\u000a      refuse("invalid_options", "agent option max_budget_usd is refused for codex, which has no budget")\u000a    end\u000a  else\u000a    request.max_budget_usd = opts.max_budget_usd or wf.DEFAULT_BUDGET_USD\u000a  end\u000a  request.tools = opts.tools\u000a  request.system = opts.system\u000a  request.schema = opts.schema\u000a  if opts.commands then\u000a    request.commands = true\u000a  end\u000a  request.isolation = opts.isolation\u000a  called = true\u000a  return request, opts\u000aend\u000a\u000a-- One attempt per call: the engine''s retry policy stays at a single attempt, and the attempt ends with the deadline.\u000a-- @p uses is what the call takes of the host''s pools, or nil.\u000alocal function call_options(request, uses)\u000a  return {\u000a    attempt_timeout_ms = request.deadline_ms + ATTEMPT_MARGIN_MS,\u000a    retry = { max_attempts = 1 },\u000a    uses = uses,\u000a  }\u000aend\u000a\u000a-- The error an activity failed with, as a table.\u000alocal function decode_cause(error_json)\u000a  local ok, cause = pcall(json.decode, error_json)\u000a  if ok and type(cause) == "table" then\u000a    return cause\u000a  end\u000a  return { code = "agent_call_failed", message = tostring(error_json) }\u000aend\u000a\u000alocal function failure_code(cause)\u000a  if type(cause.code) == "string" and cause.code ~= "" then\u000a    return cause.code\u000a  end\u000a  return "agent_call_failed"\u000aend\u000a\u000a-- Logs the label and phase an author gave a call, when it gave any.\u000alocal function log_metadata(key, opts)\u000a  if opts.label ~= nil or opts.phase ~= nil then\u000a    local line = "call " .. key\u000a    if opts.label ~= nil then\u000a      line = line .. ": " .. opts.label\u000a    end\u000a    if opts.phase ~= nil then\u000a      line = line .. " (" .. opts.phase .. ")"\u000a    end\u000a    wf.log(line)\u000a  end\u000aend\u000a\u000a-- True when @p reply is a call the vendor refused some tool uses in and that still ended in an answer: the host keeps\u000a-- the answer of a blocked call when the vendor gave one.\u000alocal function returns_despite_refusal(reply, request)\u000a  if reply.outcome ~= "blocked" then\u000a    return false\u000a  end\u000a  if request.schema ~= nil then\u000a    return reply.structured ~= nil\u000a  end\u000a  return reply.answer ~= nil\u000aend\u000a\u000a-- The refusals of a blocked reply, each {tool, target}: the tool and what it was refused on, a path or a command.\u000alocal function refusals_of(reply)\u000a  local list = {}\u000a  for _, denial in ipairs(reply.permission_denials or {}) do\u000a    list[#list + 1] = { tool = denial.tool_name, target = denial.target }\u000a  end\u000a  return list\u000aend\u000a\u000a-- Records @p list, the refusals a call or child under @p call met, for the run''s result, and logs each one.\u000alocal function note_refusals(call, list)\u000a  for _, entry in ipairs(list) do\u000a    if #refusals >= MAX_REFUSALS then\u000a      return\u000a    end\u000a    refusals[#refusals + 1] = { call = call, tool = entry.tool, target = entry.target }\u000a    wf.log("call " .. call .. " was refused " .. tostring(entry.tool) ..\u000a      (entry.target ~= nil and (" " .. tostring(entry.target)) or ""))\u000a  end\u000aend\u000a\u000a-- Makes one centurion.agent@2 call under @p key. It returns the answer (the structured object when the request had a\u000a-- schema, the text otherwise) and the reply when the outcome is `completed`, and nil and the reply for any other outcome. An activity\u000a-- that failed ends the run. The key must be unique in the run.\u000alocal function call_agent(key, request, on_refusal, uses)\u000a  local activity = request.isolation and wf.AGENT_ACTIVITY_V3 or wf.AGENT_ACTIVITY\u000a  local body, error_json = workflow.try_activity(key, activity, json.encode(request), call_options(request, uses))\u000a  if body == nil then\u000a    local cause = decode_cause(error_json)\u000a    end_run(failure_code(cause), "agent call " .. key .. " failed: " .. tostring(cause.message), { key = key, cause = cause })\u000a  end\u000a  local reply = json.decode(body)\u000a  if on_refusal == "return" and returns_despite_refusal(reply, request) then\u000a    reply.refusals = refusals_of(reply)\u000a    note_refusals(key, reply.refusals)\u000a  elseif reply.outcome ~= "completed" then\u000a    return nil, reply\u000a  end\u000a  if request.schema ~= nil then\u000a    return reply.structured, reply\u000a  end\u000a  return reply.answer, reply\u000aend\u000a\u000a-- Starts a new phase. Phases number the keys of the calls under them, so the history shows which phase made each call.\u000afunction wf.phase(title)\u000a  if type(title) ~= "string" or title == "" then\u000a    refuse("invalid_phase", "phase title must be a non-empty string")\u000a  end\u000a  phase_index = phase_index + 1\u000a  phase_title = title\u000a  wf.log("phase: " .. title)\u000aend\u000a\u000a-- Adds a line to the run''s log. The engine has no log sink yet: the lines return with wf.finish, or from wf.logs().\u000afunction wf.log(message)\u000a  if type(message) ~= "string" then\u000a    refuse("invalid_log", "log message must be a string")\u000a  end\u000a  log_lines[#log_lines + 1] = message\u000aend\u000a\u000a-- The log lines so far, oldest first.\u000afunction wf.logs()\u000a  return logs_copy()\u000aend\u000a\u000a-- Ends the run as failed with a code of the bundle''s own, and the message, the log and the phase in the record.\u000afunction wf.fail(code, message)\u000a  if type(code) ~= "string" or code == "" then\u000a    code = "workflow_failed"\u000a  end\u000a  return end_run(code, type(message) == "string" and message or code)\u000aend\u000a\u000a-- Sets the bundle''s own defaults for its agent calls: `vendor` ("claude" or "codex"), and the `model`\u000a-- and `effort` of that vendor''s calls. A call''s own option wins, and a call on the other vendor gets that vendor''s\u000a-- defaults (Claude''s are wf.DEFAULT_MODEL and wf.DEFAULT_EFFORT; Codex has no default model). Call it once, before the\u000a-- first agent call or parallel: later it is refused `invalid_defaults`, so every call of a run reads the same defaults.\u000a-- @param opts {vendor, model, effort}, each optional.\u000afunction wf.defaults(opts)\u000a  if collecting then\u000a    refuse("invalid_defaults", "defaults() cannot run inside a parallel thunk")\u000a  end\u000a  if called then\u000a    refuse("invalid_defaults", "defaults() must come before the first agent call")\u000a  end\u000a  if type(opts) ~= "table" then\u000a    refuse("invalid_defaults", "defaults takes a table of vendor, model and effort")\u000a  end\u000a  for key, value in pairs(opts) do\u000a    if not DEFAULT_OPTIONS[key] then\u000a      refuse("invalid_defaults", "default " .. tostring(key) .. " is not one of vendor, model, effort")\u000a    end\u000a    if type(value) ~= "string" then\u000a      refuse("invalid_defaults", "default " .. key .. " must be a string")\u000a    end\u000a  end\u000a  if opts.vendor ~= nil and not VENDORS[opts.vendor] then\u000a    refuse("invalid_defaults", "default vendor must be \\"claude\\" or \\"codex\\"")\u000a  end\u000a  bundle_defaults = { vendor = opts.vendor, model = opts.model, effort = opts.effort }\u000aend\u000a\u000a-- One agent call. Returns the answer, or the structured object when `opts.schema` is given, and the reply when the outcome\u000a-- is `completed`: the reply''s `cost_usd` is what the call cost, recorded, so a workflow that sums it replays the same\u000a-- spend (a Codex call reports no cost: its reply has none). For any other outcome it returns nil and the reply, whose\u000a-- `outcome` and `reason` say why; `reply.vendor` names the vendor that ran it and `reply.commands` the commands it ran.\u000a-- An activity that failed, as a call outside the grant does (`agent_input_refused`), ends the run. Not allowed inside a\u000a-- parallel thunk, which only describes its call.\u000a-- @param opts vendor ("claude", the default, or "codex"), model, effort, tools, system, schema, max_budget_usd (Claude\u000a-- only), deadline_ms, commands (true to run commands under the grant); label and phase are logged, not sent. `uses`,\u000a-- such as `{ heavy = 1 }`, says what the call takes of the host''s pools while it runs (the bundle''s manifest states it in\u000a-- `pools`, and it needs `lua-5.5-v12`).\u000afunction wf.agent(prompt, opts)\u000a  if collecting then\u000a    refuse("agent_in_thunk", "agent() cannot run inside a parallel thunk: return the prompt and options instead")\u000a  end\u000a  local request, checked = request_for(prompt, opts)\u000a  sequence = sequence + 1\u000a  local key = "phase-" .. phase_index .. ".agent-" .. sequence\u000a  log_metadata(key, checked)\u000a  return call_agent(key, request, checked.on_refusal, checked.uses)\u000aend\u000a\u000a-- True when @p name is 1 to 64 bytes of [a-z0-9._-]. The sandbox has no string patterns, so it reads the bytes.\u000a-- A publication''s id is 64 lowercase hexadecimal digits.\u000alocal function valid_publication_id(id)\u000a  if type(id) ~= "string" or #id ~= 64 then\u000a    return false\u000a  end\u000a  for index = 1, #id do\u000a    local byte = string.byte(id, index)\u000a    if not ((byte >= 48 and byte <= 57) or (byte >= 97 and byte <= 102)) then\u000a      return false\u000a    end\u000a  end\u000a  return true\u000aend\u000a\u000alocal function valid_gate_name(name)\u000a  if type(name) ~= "string" or #name < 1 or #name > GATE_NAME_MAX_BYTES then\u000a    return false\u000a  end\u000a  for index = 1, #name do\u000a    local byte = string.byte(name, index)\u000a    local lower = byte >= 97 and byte <= 122\u000a    local digit = byte >= 48 and byte <= 57\u000a    local mark = byte == 46 or byte == 95 or byte == 45\u000a    if not (lower or digit or mark) then\u000a      return false\u000a    end\u000a  end\u000a  return true\u000aend\u000a\u000a-- @p text without the spaces, tabs and line breaks around it.\u000alocal function trim(text)\u000a  local first = 1\u000a  local last = #text\u000a  local function blank(byte)\u000a    return byte == 32 or byte == 9 or byte == 10 or byte == 13\u000a  end\u000a  while first <= last and blank(string.byte(text, first)) do\u000a    first = first + 1\u000a  end\u000a  while last >= first and blank(string.byte(text, last)) do\u000a    last = last - 1\u000a  end\u000a  return string.sub(text, first, last)\u000aend\u000a\u000alocal function text_or_nil(value)\u000a  if type(value) == "string" and value ~= "" then\u000a    return value\u000a  end\u000a  return nil\u000aend\u000a\u000a-- True when @p text is 64 lowercase hex digits: a comment batch''s id.\u000alocal function batch_id_ok(text)\u000a  return type(text) == "string" and regex.find(text, [[^[0-9a-f]{64}$]]) ~= nil\u000aend\u000a\u000a-- The decision an engine answer''s text means, with the identifiers it carries. The engine''s answer is control data: the\u000a-- decision, and the ids that point at the record in Centurion''s store (`{decision, interaction_id, answer_id}`). It fails\u000a-- closed: only `approve` or a JSON object naming approve approves; `reject`, `reject: <why>`, a JSON reject, a malformed\u000a-- object and any other text reject. A typo can stop a run and cannot approve one. Text after `reject:` and in any other\u000a-- answer is not a reason: a reason comes from the store.\u000a-- When @p revise is true (the gate was opened with the option) a JSON object `{"decision":"revise",\u000a-- "batch": <64 hex digits>, "interaction_id", "answer_id"}` is a third answer; without the option, or with a batch that is not\u000a-- an id, it is a reject. The batch is an id: its comments are in the store.\u000alocal function parse_gate_answer(text, revise)\u000a  local trimmed = trim(text)\u000a  if string.sub(trimmed, 1, 1) == "{" then\u000a    local ok, document = pcall(json.decode, trimmed)\u000a    if ok and type(document) == "table" and (document.decision == "approve" or document.decision == "reject") then\u000a      return {\u000a        decision = document.decision,\u000a        interaction_id = text_or_nil(document.interaction_id),\u000a        answer_id = text_or_nil(document.answer_id),\u000a      }\u000a    end\u000a    if revise and ok and type(document) == "table" and document.decision == "revise" and batch_id_ok(document.batch) then\u000a      return {\u000a        decision = "revise",\u000a        batch = document.batch,\u000a        interaction_id = text_or_nil(document.interaction_id),\u000a        answer_id = text_or_nil(document.answer_id),\u000a      }\u000a    end\u000a    return { decision = "reject" }\u000a  end\u000a  if trimmed == "approve" then\u000a    return { decision = "approve" }\u000a  end\u000a  return { decision = "reject" }\u000aend\u000a\u000a-- The note id a steering signal carries: the payload is `{note_id}`, an identifier that points at a note in Centurion''s store.\u000a-- It is nil for any other payload (a raw text note, a payload with no id, an id that is not a plain\u000a-- identifier of at most 128 bytes), which the drain skips: the text of a note is read from the store and never from a signal.\u000alocal function steering_note_id(payload)\u000a  local ok, document = pcall(json.decode, payload)\u000a  if not ok or type(document) ~= "table" then\u000a    return nil\u000a  end\u000a  local id = document.note_id\u000a  if type(id) ~= "string" or #id < 1 or #id > STEER_NOTE_ID_MAX_BYTES or utf8.len(id) == nil then\u000a    return nil\u000a  end\u000a  for index = 1, #id do\u000a    local byte = string.byte(id, index)\u000a    if byte < 32 or byte == 127 then\u000a      return nil\u000a    end\u000a  end\u000a  return id\u000aend\u000a\u000a-- Ends the run for a call to Centurion''s store that failed, by the code of the failure: `record_conflict` (other content is\u000a-- already recorded under the key), `store_mismatch` (the store belongs to another engine database) or `store_unavailable`\u000a-- (anything else: no store, no grant, a file that cannot be opened or written, a workflow that was not installed from a file).\u000alocal function store_failed(key, what, error_json)\u000a  local cause = decode_cause(error_json)\u000a  local code = cause.code\u000a  if code ~= "record_conflict" and code ~= "store_mismatch" then\u000a    code = "store_unavailable"\u000a  end\u000a  return end_run(code, what .. " (" .. key .. ") failed: " .. tostring(cause.code) .. ": " .. tostring(cause.message),\u000a    { key = key, cause = cause })\u000aend\u000a\u000a-- One call to Centurion''s store under the activity key @p key, at most @p attempts attempts of 60 s each. It returns the\u000a-- activity''s result; a failure ends the run.\u000alocal function store_call(activity, key, request, attempts, what)\u000a  local body, error_json = workflow.try_activity(key, activity, json.encode(request),\u000a    { attempt_timeout_ms = STORE_ATTEMPT_TIMEOUT_MS, retry = { max_attempts = attempts } })\u000a  if body == nil then\u000a    return store_failed(key, what, error_json)\u000a  end\u000a  return json.decode(body)\u000aend\u000a\u000a-- The row of the answer attempt @p answer_id of the gate @p gate_key: its `value` {decision, reason, by, interaction_id},\u000a-- or nil when the store holds none.\u000alocal function stored_row(gate_key, answer_id)\u000a  if #answer_id > GATE_ANSWER_ID_MAX_BYTES then\u000a    return nil\u000a  end\u000a  local row_key = gate_key .. "/" .. answer_id\u000a  local result = store_call(wf.STORE_READ_ACTIVITY, gate_key .. ".answer", { record = "gate_answer", keys = { row_key } }, 2,\u000a    "reading the answer of gate " .. gate_key)\u000a  local item = type(result) == "table" and type(result.items) == "table" and result.items[1] or nil\u000a  if type(item) ~= "table" or item.key ~= row_key or type(item.value) ~= "table" then\u000a    return nil\u000a  end\u000a  return item.value\u000aend\u000a\u000a-- That row when it agrees with the engine''s answer (`decision`, `interaction_id`), so a row that does not belong to this\u000a-- answer is never used.\u000alocal function stored_answer(gate_key, answer)\u000a  if answer.interaction_id == nil then\u000a    return nil\u000a  end\u000a  local row = stored_row(gate_key, answer.answer_id)\u000a  if row == nil or row.decision ~= answer.decision or row.interaction_id ~= answer.interaction_id then\u000a    return nil\u000a  end\u000a  return row\u000aend\u000a\u000a-- Waits for a person to approve: an approval gate, which asks for authority (wf.ask asks for information). Only a person\u000a-- who is not delegated answers it, never a conversation or a workflow. It records the gate in Centurion''s store under the key phase-N.gate-M (the name, the summary\u000a-- and the decisions it accepts), then opens one engine `question` interaction under that key whose prompt is the reference\u000a-- `centurion gate <key>`, and the run waits in waiting_user, holding no worker and no lease. A person answers with\u000a-- `centurion gate approve|reject`, which records the answer attempt (its reason and the approver) in the store and answers\u000a-- the engine with the decision and the ids of the record. The decision is read from the engine''s answer and fails closed;\u000a-- the reason and the approver are read from the stored attempt, and used only when it agrees with the engine''s answer. The\u000a-- outcome is then recorded in the store. It returns `approved, answer` with `answer` = {decision = "approve" | "reject",\u000a-- key, reason, by_claimed, interaction_id}; `key` is the gate''s key in the store (`phase-N.gate-M`), the one the store''s rows\u000a-- name it by; `reason`, `by_claimed` and `interaction_id` are nil when there is none. The reason is the person''s text and\u000a-- belongs to Centurion''s store: a workflow that ends the run on a reject names the gate by its key and says where to read the\u000a-- reason (`centurion gate list`), and does not copy the reason into wf.fail or wf.log, which the engine stores in the run''s\u000a-- failure and completion record. An answer\u000a-- from the engine''s own `interaction answer` settles the decision and has no reason. `by_claimed` is the principal the\u000a-- answering command recorded: a copy, not an authority.\u000a--\u000a-- It makes up to four store calls (the record, the answer read, the settlement) and needs `store.put` for the records `gate`\u000a-- and `gate_settlement` and `store.read` for `gate_answer` in the bundle''s manifest, and a bundle installed from a file. A\u000a-- store that cannot be used ends the run `store_unavailable`, `record_conflict` or `store_mismatch`.\u000a--\u000a-- With `opts.revise = true` the gate is recorded with `revise` among the decisions it accepts; the\u000a-- summary is not changed, and no code reads a summary or a prompt as protocol: `centurion annotate send` finds such a gate by\u000a-- the decisions the store records. A third answer is read: `{"decision":"revise","batch":<id>,\u000a-- "interaction_id","answer_id"}` returns `false, answer` with `answer.decision` = "revise" and `answer.batch` the id of the\u000a-- comment batch the person sent; the attempt and the outcome are recorded in the store as for any answer. The answer carries no\u000a-- comments: wf.spec_batch reads them from the store, and the batch names this gate by `answer.key`. Without the option a\u000a-- `revise` answer is an unrecognised answer and rejects.\u000a--\u000a-- There is no expiry. The run deadline is absolute and is checked when an activity is claimed, so a run that waits at a\u000a-- gate needs a run_deadline_ms that covers the wait, or its next activity ends it with run_deadline_exceeded.\u000a-- Sequential only: refused inside a parallel thunk. Allowed in a child run.\u000a-- @param name 1 to 64 characters of a-z, 0-9, ''.'', ''_'' and ''-''.\u000a-- @param summary What the person is asked to decide, at most 16 KiB (32 KiB with `publication`). It may quote agent output,\u000a-- so a client treats it as untrusted text.\u000a-- @param opts Optional {revise = boolean, publication = id}. With `publication`, the id `wf.publish_prepare` returned, the gate\u000a-- shows that publication: its summary must hold the publication''s block byte for byte (the run ends `publication_not_shown`\u000a-- otherwise), only a person who holds the action `publish` can approve it, and `wf.publish` pushes after the approval. It\u000a-- cannot be combined with `revise`.\u000afunction wf.gate(name, summary, opts)\u000a  if collecting then\u000a    refuse("gate_in_thunk", "gate() cannot run inside a parallel thunk: gates are sequential")\u000a  end\u000a  if not valid_gate_name(name) then\u000a    refuse("invalid_gate", "gate name must be 1 to 64 characters of a-z, 0-9, ''.'', ''_'' and ''-''")\u000a  end\u000a  if type(summary) ~= "string" or summary == "" or utf8.len(summary) == nil then\u000a    refuse("invalid_gate", "gate summary must be a non-empty UTF-8 string")\u000a  end\u000a  local revise = false\u000a  local publication = nil\u000a  if opts ~= nil then\u000a    if type(opts) ~= "table" then\u000a      refuse("invalid_gate", "gate options must be a table")\u000a    end\u000a    for key in pairs(opts) do\u000a      if key ~= "revise" and key ~= "publication" then\u000a        refuse("invalid_gate", "gate option " .. tostring(key) .. " is not revise or publication")\u000a      end\u000a    end\u000a    if opts.revise ~= nil and type(opts.revise) ~= "boolean" then\u000a      refuse("invalid_gate", "gate option revise must be a boolean")\u000a    end\u000a    revise = opts.revise == true\u000a    if opts.publication ~= nil then\u000a      if not valid_publication_id(opts.publication) then\u000a        refuse("invalid_gate", "gate option publication must be the id wf.publish_prepare returned")\u000a      end\u000a      if revise then\u000a        refuse("invalid_gate", "a gate that shows a publication cannot also accept revise")\u000a      end\u000a      publication = opts.publication\u000a    end\u000a  end\u000a  local summary_limit = publication ~= nil and PUBLISHING_GATE_SUMMARY_MAX_BYTES or GATE_SUMMARY_MAX_BYTES\u000a  if #summary > summary_limit then\u000a    refuse("invalid_gate", "gate summary is longer than " .. summary_limit .. " bytes")\u000a  end\u000a  local answers = revise and GATE_REVISE_ANSWERS or GATE_ANSWERS\u000a  sequence = sequence + 1\u000a  local key = "phase-" .. phase_index .. ".gate-" .. sequence\u000a  store_call(wf.STORE_ACTIVITY, key .. ".record",\u000a    { record = "gate", key = key, value = { name = name, summary = summary, answers = answers, publication = publication } },\u000a    1, "recording gate " .. name)\u000a  local response = workflow.interact(key, json.encode({ version = 1, type = "question", prompt = wf.GATE_REFERENCE_PREFIX .. key }))\u000a  local ok, text = pcall(json.decode, response)\u000a  if not ok or type(text) ~= "string" then\u000a    text = response\u000a  end\u000a  local parsed = parse_gate_answer(text, revise)\u000a  local answer = { decision = parsed.decision, interaction_id = parsed.interaction_id, batch = parsed.batch, key = key }\u000a  local settled_by = nil\u000a  if parsed.answer_id ~= nil then\u000a    local row = stored_answer(key, parsed)\u000a    if row ~= nil then\u000a      settled_by = parsed.answer_id\u000a      answer.reason = text_or_nil(row.reason)\u000a      answer.by_claimed = text_or_nil(row.by)\u000a    else\u000a      wf.log("gate " .. name .. " (" .. key .. "): no stored answer agrees with the engine''s; its reason is not used")\u000a    end\u000a  end\u000a  store_call(wf.STORE_ACTIVITY, key .. ".settled",\u000a    { record = "gate_settlement", key = key, value = { decision = parsed.decision, answer_id = settled_by } }, 1,\u000a    "recording the outcome of gate " .. name)\u000a  wf.log("gate " .. name .. " (" .. key .. "): " .. answer.decision)\u000a  return answer.decision == "approve", answer\u000aend\u000a\u000a-- A choice of a question: 1 to 32 of a-z, 0-9, ''_'' and ''-''.\u000alocal function valid_choice(choice)\u000a  if type(choice) ~= "string" or #choice < 1 or #choice > 32 then\u000a    return false\u000a  end\u000a  for index = 1, #choice do\u000a    local byte = string.byte(choice, index)\u000a    local word = (byte >= 97 and byte <= 122) or (byte >= 48 and byte <= 57) or byte == 95 or byte == 45\u000a    if not word then\u000a      return false\u000a    end\u000a  end\u000a  return true\u000aend\u000a\u000a-- Asks a person for information, as a question gate. wf.gate asks for authority: a question''s answer approves nothing, so\u000a-- never act on one as an approval. It records the gate like wf.gate does, under the key phase-N.gate-M, opens one engine\u000a-- `question` interaction and waits. It is answered with `centurion gate answer TARGET ANSWER` or the daemon''s\u000a-- `centurion.gate.answer`, by a person or a delegated actor holding `question.answer`.\u000a--\u000a-- With `opts.choices` (1 to 7 distinct words of a-z, 0-9, ''_'' and ''-'', 1 to 32 characters, none of `approve`, `reject`,\u000a-- `revise` and `answer`) the answer is one of them; without, it is free text of 1 to 8192 bytes. It returns `value, answer`:\u000a-- the chosen word or the text, and `answer` = {key, reason, by_claimed, interaction_id}. The value is read from the answer\u000a-- Centurion''s store holds, so it is nil when the engine was answered some other way. It needs the same grants as wf.gate.\u000a-- Sequential only: refused inside a parallel thunk.\u000a-- @param name 1 to 64 characters of a-z, 0-9, ''.'', ''_'' and ''-''.\u000a-- @param summary The question, at most 16 KiB.\u000a-- @param opts Optional {choices = list}.\u000afunction wf.ask(name, summary, opts)\u000a  if collecting then\u000a    refuse("gate_in_thunk", "ask() cannot run inside a parallel thunk: gates are sequential")\u000a  end\u000a  if not valid_gate_name(name) then\u000a    refuse("invalid_gate", "gate name must be 1 to 64 characters of a-z, 0-9, ''.'', ''_'' and ''-''")\u000a  end\u000a  if type(summary) ~= "string" or summary == "" or utf8.len(summary) == nil or #summary > GATE_SUMMARY_MAX_BYTES then\u000a    refuse("invalid_gate", "a question must be a non-empty UTF-8 string of at most " .. GATE_SUMMARY_MAX_BYTES .. " bytes")\u000a  end\u000a  if opts ~= nil and type(opts) ~= "table" then\u000a    refuse("invalid_gate", "ask options must be a table")\u000a  end\u000a  local answers = { QUESTION_MARKER }\u000a  for key in pairs(opts or {}) do\u000a    if key ~= "choices" then\u000a      refuse("invalid_gate", "ask option " .. tostring(key) .. " is not choices")\u000a    end\u000a  end\u000a  if opts ~= nil and opts.choices ~= nil then\u000a    local choices = opts.choices\u000a    if type(choices) ~= "table" or #choices < 1 or #choices > MAX_CHOICES then\u000a      refuse("invalid_gate", "choices must be a list of 1 to " .. MAX_CHOICES .. " words")\u000a    end\u000a    local seen = { approve = true, reject = true, revise = true, [QUESTION_MARKER] = true }\u000a    for _, choice in ipairs(choices) do\u000a      if not valid_choice(choice) or seen[choice] then\u000a        refuse("invalid_gate", "a choice is a distinct word of a-z, 0-9, ''_'' and ''-'', not " .. tostring(choice))\u000a      end\u000a      seen[choice] = true\u000a      answers[#answers + 1] = choice\u000a    end\u000a  end\u000a  sequence = sequence + 1\u000a  local key = "phase-" .. phase_index .. ".gate-" .. sequence\u000a  store_call(wf.STORE_ACTIVITY, key .. ".record",\u000a    { record = "gate", key = key, value = { name = name, summary = summary, answers = answers } }, 1,\u000a    "recording question " .. name)\u000a  local response = workflow.interact(key, json.encode({ version = 1, type = "question", prompt = wf.GATE_REFERENCE_PREFIX .. key }))\u000a  local ok, text = pcall(json.decode, response)\u000a  if not ok or type(text) ~= "string" then\u000a    text = response\u000a  end\u000a  local decoded, document = pcall(json.decode, trim(text))\u000a  local answer = { key = key }\u000a  local value = nil\u000a  local settled_by = nil\u000a  if decoded and type(document) == "table" and document.decision == QUESTION_MARKER then\u000a    answer.interaction_id = text_or_nil(document.interaction_id)\u000a    local answer_id = text_or_nil(document.answer_id)\u000a    if answer_id ~= nil and answer.interaction_id ~= nil then\u000a      local row = stored_row(key, answer_id)\u000a      if row ~= nil and row.interaction_id == answer.interaction_id then\u000a        if row.decision == QUESTION_MARKER and #answers == 1 then\u000a          value = text_or_nil(row.reason)\u000a        else\u000a          for index = 2, #answers do\u000a            if row.decision == answers[index] then\u000a              value = row.decision\u000a              answer.reason = text_or_nil(row.reason)\u000a            end\u000a          end\u000a        end\u000a        if value ~= nil then\u000a          settled_by = answer_id\u000a          answer.by_claimed = text_or_nil(row.by)\u000a        end\u000a      end\u000a    end\u000a  end\u000a  local decision = "unanswered"\u000a  if value ~= nil then\u000a    decision = #answers == 1 and QUESTION_MARKER or value\u000a  else\u000a    wf.log("question " .. name .. " (" .. key .. "): no stored answer agrees with the engine''s; there is no value")\u000a  end\u000a  store_call(wf.STORE_ACTIVITY, key .. ".settled",\u000a    { record = "gate_settlement", key = key, value = { decision = decision, answer_id = settled_by } }, 1,\u000a    "recording the outcome of question " .. name)\u000a  return value, answer\u000aend\u000a\u000a-- The notes sent to this run with `centurion steer` since the last call, oldest first: a list of {note, by_claimed, note_id}.\u000a-- `centurion steer` records the note in Centurion''s store and sends this run a `centurion.steer` signal that carries only the\u000a-- note''s id. The drain reads the `centurion.steer` inbox with a receive that does not wait, under the keys\u000a-- phase-N.steer-M, until the inbox is empty or 32 signals were read, and then reads every id it got in one `store.read` call\u000a-- under the key of the first signal plus `.notes` (none when no id arrived). A signal that carries no id (a raw text payload), a\u000a-- repeated id, and an id the store does not have for this run (another run''s note, or no note) are logged and skipped. A note\u000a-- sent after the call returned waits for the next call, and so does the 33rd signal. `by_claimed` is the principal `centurion\u000a-- steer` recorded: a copy, not an authority. The root run calls this between its steps and passes the notes to its\u000a-- children as input; a child does not drain.\u000a-- The read takes up to two attempts and needs `store.read` for `steering_note` in the bundle''s manifest and a bundle installed\u000a-- from a file; a store that cannot be read ends the run `store_unavailable` or `store_mismatch`.\u000a-- Sequential only: refused inside a parallel thunk. Takes no argument.\u000afunction wf.steering(...)\u000a  if collecting then\u000a    refuse("steering_in_thunk", "steering() cannot run inside a parallel thunk: read the notes before it")\u000a  end\u000a  if select("#", ...) ~= 0 then\u000a    refuse("invalid_steering", "steering takes no arguments")\u000a  end\u000a  local ids = {}\u000a  local seen = {}\u000a  local first_key = nil\u000a  local received = 0\u000a  while received < STEER_NOTES_PER_DRAIN do\u000a    sequence = sequence + 1\u000a    local key = "phase-" .. phase_index .. ".steer-" .. sequence\u000a    local payload = workflow.receive(key, STEER_SIGNAL, { timeout_ms = 0 })\u000a    if payload == nil then\u000a      break\u000a    end\u000a    received = received + 1\u000a    first_key = first_key or key\u000a    local id = steering_note_id(payload)\u000a    if id == nil then\u000a      wf.log("steering: " .. key .. " carries no note id and is skipped")\u000a    elseif seen[id] then\u000a      wf.log("steering: " .. key .. " repeats note " .. id .. " and is skipped")\u000a    else\u000a      seen[id] = true\u000a      ids[#ids + 1] = id\u000a    end\u000a  end\u000a  local notes = {}\u000a  if #ids == 0 then\u000a    return notes\u000a  end\u000a  local result = store_call(wf.STORE_READ_ACTIVITY, first_key .. ".notes", { record = "steering_note", keys = ids },\u000a    STEER_READ_ATTEMPTS, "reading the steering notes")\u000a  local stored = {}\u000a  local items = type(result) == "table" and type(result.items) == "table" and result.items or {}\u000a  for _, item in ipairs(items) do\u000a    if type(item) == "table" and type(item.key) == "string" and type(item.value) == "table" then\u000a      stored[item.key] = item.value\u000a    end\u000a  end\u000a  for _, id in ipairs(ids) do\u000a    local value = stored[id]\u000a    if value ~= nil and type(value.note) == "string" then\u000a      notes[#notes + 1] = { note = value.note, by_claimed = text_or_nil(value.by), note_id = id }\u000a    else\u000a      wf.log("steering: note " .. id .. " is not in the store for this run and is skipped")\u000a    end\u000a  end\u000a  if #notes > 0 then\u000a    wf.log("steering: " .. #notes .. " note(s) read")\u000a  end\u000a  return notes\u000aend\u000a\u000a-- The verdict a ready signal carries: the payload is `{verdict_id, blob}`, the ids of a verdict in Centurion''s store and of the\u000a-- version it names. It is nil for any other payload, which the drain skips.\u000alocal function ready_verdict(payload)\u000a  local ok, document = pcall(json.decode, payload)\u000a  if not ok or type(document) ~= "table" then\u000a    return nil\u000a  end\u000a  local id, blob = document.verdict_id, document.blob\u000a  if type(id) ~= "string" or #id < 1 or #id > READY_VERDICT_ID_MAX_BYTES or utf8.len(id) == nil then\u000a    return nil\u000a  end\u000a  for index = 1, #id do\u000a    local byte = string.byte(id, index)\u000a    if byte < 32 or byte == 127 then\u000a      return nil\u000a    end\u000a  end\u000a  if type(blob) ~= "string" or (#blob ~= 40 and #blob ~= 64) or regex.find(blob, [[^[0-9a-f]+$]]) == nil then\u000a    return nil\u000a  end\u000a  return { verdict_id = id, blob = blob }\u000aend\u000a\u000a-- The ready verdicts sent to this run since the last call, oldest first: a list of {verdict_id, blob}. A\u000a-- person or a reviewer workflow marks a spec version ready with `centurion.spec.ready`, which records the verdict in Centurion''s\u000a-- store and, for the current version, signals the run that records the versions (its conductor) `spec.ready` with the\u000a-- verdict''s id and the version''s blob. The run waits at the spec gate, an interaction, so the signal waits in the inbox: ready is a verdict, not an answer, and\u000a-- the gate still waits for approve or reject. The drain reads the inbox with a receive that does not wait, under the keys\u000a-- phase-N.ready-M, until it is empty or 32 signals were read; a payload that is not a verdict is logged and skipped. It reads no\u000a-- store row. The caller compares each blob with its current version: a verdict on another version is history and changes\u000a-- nothing. A conductor drains before it asks the spec gate, so a version marked ready is asked again without `revise`.\u000a-- Sequential only: refused inside a parallel thunk. Takes no argument.\u000afunction wf.ready(...)\u000a  if collecting then\u000a    refuse("ready_in_thunk", "ready() cannot run inside a parallel thunk: read the verdicts before it")\u000a  end\u000a  if select("#", ...) ~= 0 then\u000a    refuse("invalid_ready", "ready takes no arguments")\u000a  end\u000a  local verdicts = {}\u000a  local received = 0\u000a  while received < READY_VERDICTS_PER_DRAIN do\u000a    sequence = sequence + 1\u000a    local key = "phase-" .. phase_index .. ".ready-" .. sequence\u000a    local payload = workflow.receive(key, READY_SIGNAL, { timeout_ms = 0 })\u000a    if payload == nil then\u000a      break\u000a    end\u000a    received = received + 1\u000a    local verdict = ready_verdict(payload)\u000a    if verdict == nil then\u000a      wf.log("ready: " .. key .. " carries no verdict and is skipped")\u000a    else\u000a      verdicts[#verdicts + 1] = verdict\u000a    end\u000a  end\u000a  return verdicts\u000aend\u000a\u000a-- True when @p label is a UTF-8 string of at most 128 bytes without control characters. The sandbox has no string\u000a-- patterns, so it reads the bytes.\u000alocal function valid_label(label)\u000a  if type(label) ~= "string" or #label > CHANGES_LABEL_MAX_BYTES or utf8.len(label) == nil then\u000a    return false\u000a  end\u000a  for index = 1, #label do\u000a    local byte = string.byte(label, index)\u000a    if byte < 32 or byte == 127 then\u000a      return false\u000a    end\u000a  end\u000a  return true\u000aend\u000a\u000a-- A snapshot of what the run''s agents changed in the shared worktree, read-only. It calls the\u000a-- `centurion.workspace@1` activity under the key phase-N.changes-M and passes that key as the snapshot''s key, and needs a\u000a-- `workspace.changes` grant in the bundle''s manifest ({repository}, the same repository as `agent.run`). The capability\u000a-- records a successful snapshot in Centurion''s store under the root run, this run and the key; the store is the record, and\u000a-- `centurion workspace history` reads it. The first snapshot under a key stays: a repeat of the call returns it. It returns\u000a-- the snapshot\u000a--   {base_commit, head, files = {{path, status, added, removed, path_truncated}, ...}, diff, truncated}\u000a-- or, when there is nothing to read, `nil, reply` with `reply.error` = "no_worktree" (no agent call made a worktree yet) or\u000a-- "git_failed"; those record nothing. A store that cannot record the snapshot ends the run `store_unavailable`. The file list\u000a-- holds at most 256 files and the diff at most 32 KiB, so `truncated` can be true: the diff may hide most of a large change.\u000a-- The snapshot covers the whole shared worktree, so parallel children''s writes are mixed in it. Call it before each gate so\u000a-- the person who answers sees what changed. Its text comes from the agent''s files: treat it as untrusted. Sequential only:\u000a-- refused inside a parallel thunk.\u000a-- @param label Optional text, at most 128 bytes, that names the call in the record; default empty.\u000afunction wf.changes(label)\u000a  if collecting then\u000a    refuse("changes_in_thunk", "changes() cannot run inside a parallel thunk: read the workspace before it")\u000a  end\u000a  if label == nil then\u000a    label = ""\u000a  end\u000a  if not valid_label(label) then\u000a    refuse("invalid_changes", "changes label must be a UTF-8 string of at most 128 bytes without control characters")\u000a  end\u000a  sequence = sequence + 1\u000a  local key = "phase-" .. phase_index .. ".changes-" .. sequence\u000a  local body, error_json = workflow.try_activity(key, wf.WORKSPACE_ACTIVITY, json.encode({ label = label, key = key }),\u000a    { attempt_timeout_ms = CHANGES_TIMEOUT_MS, retry = { max_attempts = 1 } })\u000a  if body == nil then\u000a    local cause = decode_cause(error_json)\u000a    end_run(failure_code(cause), "changes call " .. key .. " failed: " .. tostring(cause.message), { key = key, cause = cause })\u000a  end\u000a  local reply = json.decode(body)\u000a  if reply.error ~= nil then\u000a    return nil, reply\u000a  end\u000a  return reply\u000aend\u000a\u000a-- Prepares a branch of the granted repository for publication: it checks the branch, the title and the body, reads the base on\u000a-- the remote, and records a publication (the head commit, the commits and the changed paths) in Centurion''s store. Nothing is\u000a-- pushed. It returns `{publication_id, block, head}`: `block` is the text the host rendered (the repository, base, branch, head,\u000a-- commits, every changed path, the title and the body quoted line by line), which the gate that asks for approval must hold byte\u000a-- for byte, and `publication_id` goes to `wf.gate` as `{ publication = id }` and to `wf.publish`.\u000a-- The call needs a `git.publish` grant in the bundle''s manifest (see the Lua reference) and a bundle installed from a file. A\u000a-- refusal ends the run with its code (`branch_invalid`, `branch_not_prefixed`, `branch_is_base`, `title_invalid`,\u000a-- `body_too_large`, `text_invalid`, `mention_in_text`, `too_many_commits`, `too_many_paths`, `path_not_listable`,\u000a-- `path_dropped`, `head_missing`, `no_commits`, `base_unreadable`, `url_rewritten`, `repository_unreadable`, ...). Sequential\u000a-- only: refused inside a parallel thunk.\u000a-- @param opts {branch = string, title = string, body = string}: the branch to publish (under the granted prefix), a one-line\u000a-- title, and a body that may be empty. Text with an `@` that GitHub would read as a mention is refused: write it as `@` followed\u000a-- by a zero-width space.\u000afunction wf.publish_prepare(opts)\u000a  if collecting then\u000a    refuse("publish_in_thunk", "publish_prepare() cannot run inside a parallel thunk: prepare before it")\u000a  end\u000a  if type(opts) ~= "table" then\u000a    refuse("invalid_publish", "publish_prepare takes {branch, title, body}")\u000a  end\u000a  for key in pairs(opts) do\u000a    if key ~= "branch" and key ~= "title" and key ~= "body" then\u000a      refuse("invalid_publish", "publish_prepare option " .. tostring(key) .. " is not branch, title or body")\u000a    end\u000a  end\u000a  if type(opts.branch) ~= "string" or type(opts.title) ~= "string" or type(opts.body) ~= "string" then\u000a    refuse("invalid_publish", "publish_prepare needs the strings branch, title and body")\u000a  end\u000a  sequence = sequence + 1\u000a  local key = "phase-" .. phase_index .. ".publish-" .. sequence\u000a  local body, error_json = workflow.try_activity(key, wf.PUBLISH_PREPARE_ACTIVITY,\u000a    json.encode({ branch = opts.branch, title = opts.title, body = opts.body, step_key = key }),\u000a    { attempt_timeout_ms = PUBLISH_ATTEMPT_TIMEOUT_MS, retry = { max_attempts = PUBLISH_ATTEMPTS } })\u000a  if body == nil then\u000a    local cause = decode_cause(error_json)\u000a    end_run(failure_code(cause), "publish_prepare " .. key .. " failed: " .. tostring(cause.message), { key = key, cause = cause })\u000a  end\u000a  return json.decode(body)\u000aend\u000a\u000a-- Publishes a prepared branch after a person approved the gate that showed it: it pushes the approved head commit to the branch\u000a-- (which must not exist on the remote yet, or stand at that commit; it never forces) and opens a draft pull request, or adopts\u000a-- the one an earlier attempt opened. It returns `{publication_id, pr_number, node_id, url, head, branch, outcome}` with\u000a-- `outcome` "opened", "adopted" (found, not made) or "recorded" (an earlier call finished already). The host reads the store\u000a-- for the approval: a gate that is not this publication''s, or was not approved by a person under the action `publish`, ends\u000a-- the run `not_approved` or `publication_mismatch` with nothing pushed. A push or a pull request that GitHub did not answer\u000a-- clearly is tried again, and the retry reads the remote first. It needs the same `git.publish` grant as `wf.publish_prepare`.\u000a-- Sequential only: refused inside a parallel thunk.\u000a-- @param publication_id The id `wf.publish_prepare` returned.\u000a-- @param gate_key The key of the gate that showed it: the `key` of the answer `wf.gate` returned.\u000afunction wf.publish(publication_id, gate_key)\u000a  if collecting then\u000a    refuse("publish_in_thunk", "publish() cannot run inside a parallel thunk: publish after it")\u000a  end\u000a  if type(publication_id) ~= "string" or type(gate_key) ~= "string" then\u000a    refuse("invalid_publish", "publish takes the publication id and the gate''s key")\u000a  end\u000a  sequence = sequence + 1\u000a  local key = "phase-" .. phase_index .. ".publish-" .. sequence\u000a  local body, error_json = workflow.try_activity(key, wf.PUBLISH_ACTIVITY,\u000a    json.encode({ publication_id = publication_id, gate_key = gate_key }),\u000a    { attempt_timeout_ms = PUBLISH_ATTEMPT_TIMEOUT_MS, retry = { max_attempts = PUBLISH_ATTEMPTS } })\u000a  if body == nil then\u000a    local cause = decode_cause(error_json)\u000a    end_run(failure_code(cause), "publish " .. key .. " failed: " .. tostring(cause.message), { key = key, cause = cause })\u000a  end\u000a  return json.decode(body)\u000aend\u000a\u000a-- Takes the work an isolated call kept into the run''s shared worktree. @p workspace is the `workspace` of an isolated call''s\u000a-- reply. Work kept in a worktree of its own is otherwise out of every other call''s reach, and the host merges it, three ways\u000a-- against the state the isolated call began from, in the root run''s own store: the repository gains no object and no ref. The\u000a-- call needs a `workspace.take` grant ({repository}, the same repository as `agent.run`) in the bundle''s manifest, and runs\u000a-- the `centurion.take@1` activity under the key phase-N.take-M. It returns\u000a--   {outcome = "taken" | "unchanged", kept_commit, base_commit, state_commit, files}\u000a-- where `files` counts the paths the take changed in the worktree and `unchanged` says the worktree already held the work. When\u000a-- @p workspace is nil or the call kept nothing (it changed no file, or it was not isolated) it returns `{outcome =\u000a-- "nothing_kept"}` and makes no call. A merge that conflicts changes nothing and ends the run `take_conflict`, whose message\u000a-- names the call and the paths in conflict; `try` of a translated script, or a pcall, catches it. The same goes for\u000a-- `take_nothing_kept`, `take_worktree_busy`, `take_worktree_changed` and `take_failed`. The kept worktree stays where it is.\u000a-- Takes of several calls are made in the order they are written, one after the other: write the order. Sequential only:\u000a-- refused inside a parallel thunk, which only describes its call.\u000a-- @param workspace The `workspace` of an isolated call''s reply, or nil.\u000afunction wf.take(workspace)\u000a  if collecting then\u000a    refuse("take_in_thunk", "take() cannot run inside a parallel thunk: take after the parallel call")\u000a  end\u000a  if workspace == nil then\u000a    return { outcome = "nothing_kept" }\u000a  end\u000a  if type(workspace) ~= "table" then\u000a    refuse("invalid_take", "take takes the workspace of an isolated call''s reply")\u000a  end\u000a  if workspace.kept ~= true or type(workspace.ref) ~= "string" then\u000a    return { outcome = "nothing_kept" }\u000a  end\u000a  local prefix = "refs/centurion/calls/"\u000a  local id = string.sub(workspace.ref, #prefix + 1)\u000a  if string.sub(workspace.ref, 1, #prefix) ~= prefix\u000a    or regex.find(id, [[^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$]]) == nil then\u000a    refuse("invalid_take", "the workspace names no call that kept its work")\u000a  end\u000a  sequence = sequence + 1\u000a  local key = "phase-" .. phase_index .. ".take-" .. sequence\u000a  local body, error_json = workflow.try_activity(key, wf.TAKE_ACTIVITY, json.encode({ activity_id = id }),\u000a    { attempt_timeout_ms = TAKE_TIMEOUT_MS, retry = { max_attempts = 1 } })\u000a  if body == nil then\u000a    local cause = decode_cause(error_json)\u000a    end_run(failure_code(cause), "take call " .. key .. " failed: " .. tostring(cause.message), { key = key, cause = cause })\u000a  end\u000a  return json.decode(body)\u000aend\u000a\u000a-- True when @p path is a UTF-8 string of 1 to 256 bytes without a control character that does not start with a slash.\u000a-- The capability checks the rest (no empty, `.`, `..` or `.git` segment) and refuses what it does not accept.\u000alocal function valid_spec_path(path)\u000a  return type(path) == "string" and #path >= 1 and #path <= SPEC_PATH_MAX_BYTES and utf8.len(path) ~= nil\u000a    and string.byte(path, 1) ~= 47 and regex.find(path, [=[[\\x00-\\x1f\\x7f]]=]) == nil\u000aend\u000a\u000a-- One call of centurion.store-document@1 under the key phase-N.document-M. It returns the decoded reply, or nil and the reply when the\u000a-- reply names an error. An activity that failed ends the run.\u000alocal function call_spec(request, what)\u000a  sequence = sequence + 1\u000a  local key = "phase-" .. phase_index .. ".document-" .. sequence\u000a  local body, error_json = workflow.try_activity(key, wf.DOCUMENT_ACTIVITY, json.encode(request),\u000a    { attempt_timeout_ms = SPEC_TIMEOUT_MS, retry = { max_attempts = 1 } })\u000a  if body == nil then\u000a    local cause = decode_cause(error_json)\u000a    end_run(failure_code(cause), what .. " call " .. key .. " failed: " .. tostring(cause.message), { key = key, cause = cause })\u000a  end\u000a  local reply = json.decode(body)\u000a  if reply.error ~= nil then\u000a    return nil, reply\u000a  end\u000a  return reply\u000aend\u000a\u000a-- The number of spec versions this evaluation has recorded: the next version''s number is one more.\u000alocal spec_revisions = 0\u000a\u000a-- Records one version of a spec: it reads @p path, a relative path in the root run''s worktree,\u000a-- through the `centurion.store-document@1` activity under the key phase-N.document-M, and the activity writes the version, with the answers\u000a-- when given, to Centurion''s store in one transaction before it completes. It needs a `store.document` grant ({repository},\u000a-- the same repository as `agent.run`) in the bundle''s manifest. It returns the version\u000a--   {run_id, revision, path, blob, bytes, lines, text, created}\u000a-- where `run_id` is the root run''s id (the one `centurion annotate` takes), `revision` counts the versions recorded in this run\u000a-- from 1, `blob` is the git blob id of the file''s bytes in the repository''s object format (the id the spec commit holds), `text`\u000a-- is the file (at most 64 KiB, UTF-8) and `created` is false when the identical version was already stored (a retry after the\u000a-- commit). It returns `nil, reply` with `reply.error` = "no_worktree", "git_failed", "spec_unreadable" (missing, not a regular\u000a-- file, a link, not UTF-8), "spec_too_large" (the encoded result would pass 64 KiB), "store_unavailable" (no store is configured\u000a-- or it cannot be written) or "record_conflict" (this revision is stored with other content, as when the spec file changed\u000a-- between a committed write and its retry), and the revision is not used. The text comes from an agent''s file: treat it as\u000a-- untrusted. Sequential only: refused inside a parallel thunk.\u000a-- @param path The spec file, relative to the worktree.\u000a-- @param answered Optional {batch_id = 64 hex digits, answers = {{id, verdict = "applied"|"declined"|"answered", text}, ...}}:\u000a--        the batch this version answers, and exactly one answer for each of its comments.\u000afunction wf.spec_version(path, answered)\u000a  if collecting then\u000a    refuse("spec_in_thunk", "spec_version() cannot run inside a parallel thunk: read the spec before it")\u000a  end\u000a  if not valid_spec_path(path) then\u000a    refuse("invalid_spec", "spec path must be a relative UTF-8 path of 1 to 256 bytes without control characters")\u000a  end\u000a  local request = { op = "version", path = path, revision = spec_revisions + 1 }\u000a  if answered ~= nil then\u000a    if type(answered) ~= "table" or not batch_id_ok(answered.batch_id) or type(answered.answers) ~= "table"\u000a      or #answered.answers < 1 then\u000a      refuse("invalid_spec", "answered must be {batch_id, answers} with a 64-digit batch id and at least one answer")\u000a    end\u000a    local answers = {}\u000a    for index, each in ipairs(answered.answers) do\u000a      answers[index] = each\u000a    end\u000a    request.answered = { batch_id = answered.batch_id, answers = json.array(answers) }\u000a  end\u000a  local reply, failure = call_spec(request, "spec version")\u000a  if reply == nil then\u000a    return nil, failure\u000a  end\u000a  spec_revisions = spec_revisions + 1\u000a  return reply\u000aend\u000a\u000a-- Reads the comment batch a person sent when they answered a gate `revise`: the batch the\u000a-- `centurion.store-document@1` activity holds in Centurion''s store for this run''s root and this run (the conductor), under the id the\u000a-- answer names, under the key phase-N.document-M. It is one activity call. The store checks that the batch hashes to its id, so\u000a-- what comes back is the batch as `centurion annotate send` stored it, unvalidated: wf.validate_batch reads it against the\u000a-- current version and the gate. It returns the batch, or `nil, reply` with `reply.error` = "batch_missing" (the store holds no\u000a-- such batch for this run, or its rows no longer match their canonical form) or "store_unavailable". All of its text is untrusted.\u000a-- Sequential only: refused inside a parallel thunk.\u000a-- @param batch_id The `batch` of the revise answer: 64 lowercase hex digits.\u000afunction wf.spec_batch(batch_id)\u000a  if collecting then\u000a    refuse("spec_in_thunk", "spec_batch() cannot run inside a parallel thunk: read the comments before it")\u000a  end\u000a  if not batch_id_ok(batch_id) then\u000a    refuse("invalid_spec", "spec_batch takes a batch id of 64 lowercase hex digits")\u000a  end\u000a  local reply, failure = call_spec({ op = "batch", batch_id = batch_id }, "spec batch")\u000a  if reply == nil then\u000a    return nil, failure\u000a  end\u000a  return reply\u000aend\u000a\u000a-- The body of a child run: one agent call whose request is the child''s input. It completes with\u000a-- {outcome, value, cost_usd, reason}, and for version 2 the `vendor` too: any agent outcome is a value, and `value` is set\u000a-- only when it completed. It fails only when the activity failed, with that failure''s code. The bundle named by\u000a-- wf.CHILD_BUNDLE calls this from its main.lua with version 2, `centurion.agent@2`; without a version it calls\u000a-- `centurion.agent@1`, as `centurion-agent-call@1` always has. wf.CHILD_BUNDLE_V3 calls it with version 3,\u000a-- `centurion.agent@3`, and its completion adds the call''s workspace object (`reply.workspace`).\u000a-- @param version Optional: 2 for `centurion.agent@2`, 3 for `centurion.agent@3`; nil for `centurion.agent@1`.\u000afunction wf.run_child(version)\u000a  if version ~= nil and version ~= 2 and version ~= 3 then\u000a    return workflow.fail(json.encode({ code = "invalid_options", message = "run_child takes no version, 2 or 3",\u000a      retryable = false }))\u000a  end\u000a  local activity = wf.AGENT_ACTIVITY_V1\u000a  if version == 2 then\u000a    activity = wf.AGENT_ACTIVITY\u000a  elseif version == 3 then\u000a    activity = wf.AGENT_ACTIVITY_V3\u000a  end\u000a  local request = json.decode(workflow.input())\u000a  local on_refusal = request.on_refusal\u000a  request.on_refusal = nil\u000a  local body, error_json = workflow.try_activity("call", activity, json.encode(request), call_options(request))\u000a  if body == nil then\u000a    local cause = decode_cause(error_json)\u000a    return workflow.fail(json.encode({\u000a      code = failure_code(cause),\u000a      message = "agent call failed: " .. tostring(cause.message),\u000a      retryable = false,\u000a      cause = cause,\u000a    }))\u000a  end\u000a  local reply = json.decode(body)\u000a  local value = nil\u000a  local returned = nil\u000a  if on_refusal == "return" and returns_despite_refusal(reply, request) then\u000a    returned = refusals_of(reply)\u000a  end\u000a  if reply.outcome == "completed" or returned ~= nil then\u000a    value = reply.answer\u000a    if request.schema ~= nil then\u000a      value = reply.structured\u000a    end\u000a  end\u000a  local vendor = nil\u000a  if version ~= nil then\u000a    vendor = reply.vendor\u000a  end\u000a  local workspace = nil\u000a  if version == 3 then\u000a    workspace = reply.workspace\u000a  end\u000a  return workflow.complete(json.encode({\u000a    outcome = reply.outcome,\u000a    value = value,\u000a    cost_usd = reply.cost_usd,\u000a    reason = reply.reason,\u000a    vendor = vendor,\u000a    workspace = workspace,\u000a    refusals = returned,\u000a  }))\u000aend\u000a\u000a-- Runs each thunk and returns their results, in order, once every call has finished. A thunk is a function that\u000a-- returns the prompt and, optionally, the options of one agent call; it runs in this run and must not call wf.agent.\u000a-- Each call is a child run of wf.CHILD_BUNDLE, with the grant narrowed to agent.run. The group\u000a-- waits for all of them (collect_all).\u000a--\u000a-- Returns `results, failures, costs, workspaces`. `results.n` is the number of thunks and a slot is nil when that call''s outcome was not\u000a-- `completed`, so read it with `for i = 1, results.n`. `failures` lists {index, outcome, reason} for those calls. `costs`\u000a-- holds the recorded `cost_usd` of each call (0 when the call recorded none), `costs.n` and their sum `costs.total`, for\u000a-- every outcome: a call that did not complete still cost. `workspaces[i]` is the `reply.workspace` of an item with\u000a-- `isolation = "worktree"` (its path, and whether it was kept with its commit and ref), nil for any other. A child\u000a-- that did not complete (failed, refused, cancelled, nondeterministic) is an infrastructure failure: the run ends with\u000a-- parallel_child_failed, naming the item, its status and its error.\u000a--\u000a-- An item may name either vendor. Every child without `isolation` shares the root run''s one worktree, so those calls\u000a-- are for read-only tools or for writes to disjoint paths, and an item with `isolation = "worktree"` writes in a worktree\u000a-- of its own (a group with one such item runs every item through wf.CHILD_BUNDLE_V3, which sends version 2''s requests\u000a-- to version 3 unchanged); an item with `commands`, or a Codex item with Edit or Write\u000a-- (which runs in Codex''s workspace-write sandbox), can write as well, and two builds in one tree collide. A Codex call\u000a-- reports no cost, so its slot in `costs` is 0. Each item is one attempt of the tree''s 16, across both vendors.\u000a-- @param opts.concurrency Children running at once: 1 to 256, default 4.\u000afunction wf.parallel(thunks, opts)\u000a  if type(thunks) ~= "table" then\u000a    refuse("invalid_thunks", "parallel takes a list of functions")\u000a  end\u000a  opts = opts or {}\u000a  local concurrency = opts.concurrency or DEFAULT_CONCURRENCY\u000a  if math.type(concurrency) ~= "integer" or concurrency < 1 or concurrency > MAX_CONCURRENCY then\u000a    refuse("invalid_options", "parallel concurrency must be an integer from 1 to 256")\u000a  end\u000a  local count = #thunks\u000a  if count == 0 then\u000a    return { n = 0 }, {}, { n = 0, total = 0 }\u000a  end\u000a\u000a  local items = {}\u000a  local checked = {}\u000a  local isolated = false\u000a  collecting = true\u000a  for index = 1, count do\u000a    local thunk = thunks[index]\u000a    if type(thunk) ~= "function" then\u000a      collecting = false\u000a      refuse("invalid_thunks", "parallel item " .. index .. " is not a function")\u000a    end\u000a    -- A thunk that raises must not leave the guard set: reset it, then raise the same error.\u000a    local ok, prompt, options = pcall(thunk)\u000a    if not ok then\u000a      collecting = false\u000a      error(prompt, 0)\u000a    end\u000a    local request, options_checked = request_for(prompt, options)\u000a    if options_checked.uses ~= nil then\u000a      collecting = false\u000a      refuse("unsupported_option", "agent option uses is not supported on a parallel item: make the call with wf.agent")\u000a    end\u000a    isolated = isolated or request.isolation ~= nil\u000a    -- The child reads on_refusal from its input and takes it out before the call: the activity never sees it.\u000a    if options_checked.on_refusal == "return" then\u000a      request.on_refusal = "return"\u000a    end\u000a    items[index] = { key = "item-" .. index, input = json.encode(request) }\u000a    checked[index] = options_checked\u000a  end\u000a  collecting = false\u000a\u000a  sequence = sequence + 1\u000a  local group = "phase-" .. phase_index .. ".parallel-" .. sequence\u000a  for index = 1, count do\u000a    log_metadata(group .. ".item-" .. index, checked[index])\u000a  end\u000a  workflow.children(group, {\u000a    workflow = isolated and wf.CHILD_BUNDLE_V3 or wf.CHILD_BUNDLE,\u000a    items = items,\u000a    concurrency = concurrency,\u000a    on_failure = "collect_all",\u000a    grants = { "agent.run" },\u000a  })\u000a\u000a  local results = { n = count }\u000a  local failures = {}\u000a  local costs = { n = count, total = 0 }\u000a  local workspaces = { n = count }\u000a  for index = 1, count do\u000a    local status, body = workflow.child_result(group, "item-" .. index)\u000a    if status ~= "completed" then\u000a      local ok, decoded = pcall(json.decode, body)\u000a      end_run("parallel_child_failed", "parallel item " .. index .. " ended as " .. tostring(status), {\u000a        group = group,\u000a        item = index,\u000a        status = status,\u000a        error = ok and decoded or body,\u000a      })\u000a    end\u000a    local reply = json.decode(body)\u000a    costs[index] = type(reply.cost_usd) == "number" and reply.cost_usd or 0\u000a    costs.total = costs.total + costs[index]\u000a    workspaces[index] = reply.workspace\u000a    if type(reply.refusals) == "table" then\u000a      note_refusals(group .. ".item-" .. index, reply.refusals)\u000a    end\u000a    if reply.outcome == "completed" or (reply.refusals ~= nil and reply.value ~= nil) then\u000a      results[index] = reply.value\u000a    else\u000a      failures[#failures + 1] = { index = index, outcome = reply.outcome, reason = reply.reason }\u000a    end\u000a  end\u000a  return results, failures, costs, workspaces\u000aend\u000a\u000a-- The values of a parallel''s results that are not nil, in order.\u000afunction wf.compact(results)\u000a  local values = {}\u000a  for index = 1, results.n or #results do\u000a    if results[index] ~= nil then\u000a      values[#values + 1] = results[index]\u000a    end\u000a  end\u000a  return values\u000aend\u000a\u000a-- The value a bundle completes with: the result and the log, so the record shows what the run decided and why.\u000a-- With any refusal a call returned its answer despite (`on_refusal = "return"`), the record lists them too, each\u000a-- {call, tool, target}.\u000afunction wf.finish(value)\u000a  local record = { result = value, logs = wf.logs(), phase = phase_title }\u000a  if #refusals > 0 then\u000a    record.refusals = wf.refusals()\u000a  end\u000a  return workflow.complete(json.encode(record))\u000aend\u000a\u000a-- The refusals so far, each {call, tool, target}, oldest first: the tool uses a vendor refused in calls made with\u000a-- `on_refusal = "return"`, here and in the child runs that handed theirs over with wf.add_refusals.\u000afunction wf.refusals()\u000a  local copy = {}\u000a  for index, entry in ipairs(refusals) do\u000a    copy[index] = { call = entry.call, tool = entry.tool, target = entry.target }\u000a  end\u000a  return copy\u000aend\u000a\u000a-- Adds the refusals a child run returned (wf.refusals() of the child) under @p prefix, the child''s name in this run:\u000a-- each keeps its own call, after the prefix and a slash. Entries that are not {call, tool} tables are skipped.\u000afunction wf.add_refusals(prefix, list)\u000a  if type(prefix) ~= "string" or type(list) ~= "table" then\u000a    return\u000a  end\u000a  for _, entry in ipairs(list) do\u000a    if type(entry) == "table" and type(entry.tool) == "string" then\u000a      local target = type(entry.target) == "string" and entry.target or nil\u000a      note_refusals(prefix .. "/" .. tostring(entry.call), { { tool = entry.tool, target = target } })\u000a    end\u000a  end\u000aend\u000a\u000a-- Model turns and Centurion''s tools. A model turn is one call of\u000a-- `centurion.turn@1`: one turn of Claude Code or Codex with no tool of the vendor''s own, or of the Anthropic API (vendor\u000a-- `anthropic`); the workflow holds the conversation in content blocks (`text`, `json`, `tool_use`,\u000a-- `tool_result`, and `opaque` for an anthropic thinking block, kept in place and sent back as it came). A tool is a definition the turn carries to\u000a-- the model and the activity that runs it. A bundle that makes turns holds a `turn.call` grant, and one that reads files a\u000a-- `workspace.read` grant naming the repository.\u000a\u000a-- The activity of a model turn, and the activity of the read tool.\u000awf.TURN_ACTIVITY = "centurion.turn@1"\u000awf.READ_FILE_ACTIVITY = "centurion.read_file@1"\u000a\u000a-- The loop''s turn limit when the caller names none, and its greatest.\u000alocal DEFAULT_MAX_TURNS = 8\u000alocal MAX_TURNS = 32\u000a-- Loops started by this run so far: each loop''s keys carry its number, so two loops in one phase never share a key.\u000alocal loops = 0\u000a\u000a-- A tool definition: `name` ([a-z][a-z0-9_]*), `description`, `input_schema` (a JSON schema object; for a Codex turn in\u000a-- the strict subset: every object lists all its properties in `required` and sets additionalProperties to false) and\u000a-- `activity`, the `<namespace>.<name>@<version>` that runs it with the tool''s input. A member of the input that is\u000a-- JSON null is dropped before the activity runs, so an optional member can be written as nullable. `uses`, optional, is\u000a-- what each run of the tool takes of the host''s pools, as wf.agent''s.\u000afunction wf.tool(definition)\u000a  if type(definition) ~= "table" or type(definition.name) ~= "string" or regex.find(definition.name, [[^[a-z][a-z0-9_]{0,63}$]]) == nil then\u000a    refuse("invalid_tool", "a tool needs a name of [a-z][a-z0-9_]*")\u000a  end\u000a  if type(definition.description) ~= "string" or definition.description == "" then\u000a    refuse("invalid_tool", "tool " .. definition.name .. " needs a description")\u000a  end\u000a  if type(definition.input_schema) ~= "table" then\u000a    refuse("invalid_tool", "tool " .. definition.name .. " needs an input_schema table")\u000a  end\u000a  if type(definition.activity) ~= "string" or regex.find(definition.activity, [[^[a-z0-9_.-]+@[0-9]+$]]) == nil then\u000a    refuse("invalid_tool", "tool " .. definition.name .. " needs an activity such as centurion.read_file@1")\u000a  end\u000a  return {\u000a    name = definition.name,\u000a    description = definition.description,\u000a    input_schema = definition.input_schema,\u000a    activity = definition.activity,\u000a    uses = definition.uses,\u000a  }\u000aend\u000a\u000a-- Centurion''s own tools. read_file reads one regular file of the repository the `workspace.read` grant names, never\u000a-- following a symbolic link.\u000awf.tools = {\u000a  read_file = wf.tool({\u000a    name = "read_file",\u000a    description = "Read one file of the repository by its path relative to the repository''s root, such as src/main.c. "\u000a      .. "Returns the content (encoding utf8, or base64 for binary), the file''s size, and truncated = true when the file "\u000a      .. "goes on past what was read; read a range with offset and length (bytes), or pass null for both.",\u000a    input_schema = {\u000a      type = "object",\u000a      required = json.array({ "path", "offset", "length" }),\u000a      additionalProperties = false,\u000a      properties = {\u000a        path = { type = "string" },\u000a        offset = { anyOf = json.array({ { type = "integer" }, { type = "null" } }) },\u000a        length = { anyOf = json.array({ { type = "integer" }, { type = "null" } }) },\u000a      },\u000a    },\u000a    activity = wf.READ_FILE_ACTIVITY,\u000a  }),\u000a}\u000a\u000a-- One model turn under @p key: the turn''s reply, decoded. An activity that failed, as a turn outside the grant does\u000a-- (`turn_input_refused`), ends the run.\u000alocal function call_turn(key, request, uses)\u000a  local body, error_json = workflow.try_activity(key, wf.TURN_ACTIVITY, json.encode(request), call_options(request, uses))\u000a  if body == nil then\u000a    local cause = decode_cause(error_json)\u000a    end_run(failure_code(cause), "model turn " .. key .. " failed: " .. tostring(cause.message), { key = key, cause = cause })\u000a  end\u000a  return json.decode(body)\u000aend\u000a\u000a-- The request a turn sends: the caller''s fields, with each tool''s definition and without its activity.\u000alocal function turn_request(request, messages, tools, budget)\u000a  local out = {\u000a    vendor = request.vendor,\u000a    model = request.model,\u000a    effort = request.effort,\u000a    system = request.system,\u000a    messages = messages,\u000a    response_schema = request.response_schema,\u000a    max_budget_usd = budget,\u000a    deadline_ms = request.deadline_ms,\u000a  }\u000a  if tools ~= nil and #tools > 0 then\u000a    local definitions = {}\u000a    for index, each in ipairs(tools) do\u000a      definitions[index] = { name = each.name, description = each.description, input_schema = each.input_schema }\u000a    end\u000a    out.tools = json.array(definitions)\u000a  end\u000a  return out\u000aend\u000a\u000alocal function check_turn_request(request, name)\u000a  if collecting then\u000a    refuse("turn_in_thunk", name .. "() cannot run inside a parallel thunk")\u000a  end\u000a  if type(request) ~= "table" or type(request.messages) ~= "table" or #request.messages == 0 then\u000a    refuse("invalid_turn", name .. " takes a request table with messages")\u000a  end\u000a  if type(request.deadline_ms) ~= "number" then\u000a    refuse("invalid_turn", name .. " needs deadline_ms")\u000a  end\u000aend\u000a\u000a-- One model turn. @p request: vendor, model, effort, system, messages, tools (definitions from wf.tool or\u000a-- wf.tools), response_schema, max_budget_usd (required for Claude, optional for anthropic, refused for Codex),\u000a-- deadline_ms and, as wf.agent''s, uses. Returns the reply: `outcome`, `content`,\u000a-- `stop_reason`, `structured` (the answer when a response_schema was given) and `model_calls` (usage, cost, latency).\u000a-- An outcome that is not `completed` is a value; an activity failure ends the run.\u000afunction wf.model(request)\u000a  check_turn_request(request, "model")\u000a  sequence = sequence + 1\u000a  local key = "phase-" .. phase_index .. ".turn-" .. sequence\u000a  return call_turn(key, turn_request(request, request.messages, request.tools, request.max_budget_usd), request.uses)\u000aend\u000a\u000a-- Drops the members of a tool''s input that are JSON null.\u000alocal function without_nulls(input)\u000a  local out = {}\u000a  for name, value in pairs(input) do\u000a    if value ~= json.null then\u000a      out[name] = value\u000a    end\u000a  end\u000a  return json.object(out)\u000aend\u000a\u000a-- True when a tool''s result reports a failure: a table whose `outcome` is set and is neither `read` nor `completed`.\u000alocal function tool_failed(result)\u000a  return type(result) == "table" and result.outcome ~= nil and result.outcome ~= "read" and result.outcome ~= "completed"\u000aend\u000a\u000a-- The tool loop. Each turn is a `centurion.turn@1` activity; each tool call the model asks for is its own\u000a-- activity, run one after another in the order asked, keyed by the turn''s key and the tool call''s id; the results go back\u000a-- in one user message. An unknown tool, or a tool activity that failed, becomes an error result the model sees. The loop\u000a-- stops at an answer (`completed`), at `opts.max_turns` turns (`turn_limit`, default 8, at most 32), when the loop''s\u000a-- `max_budget_usd` is spent (`budget_exceeded`; Claude and anthropic turns report dollars), or at a turn that did not\u000a-- complete (its outcome, such as an anthropic turn''s `rate_limited` or `budget_exceeded`).\u000a-- Returns {outcome, reason, content, structured, messages, model_calls, tool_calls}: the final content, the parsed answer\u000a-- when a response_schema was given, the whole conversation, every turn''s metrics, and each tool call''s name, id, key,\u000a-- outcome (the tool''s own, such as `read` or `not_found`; `unknown_tool`; `activity_failed`) and whether it failed. Replay reads every turn and tool call from history.\u000a-- @param opts max_turns; parallel is reserved and refused until it is built.\u000afunction wf.tool_loop(request, opts)\u000a  check_turn_request(request, "tool_loop")\u000a  opts = opts or {}\u000a  if opts.parallel then\u000a    refuse("unsupported_option", "tool_loop''s parallel option is not built yet: tool calls run one after another")\u000a  end\u000a  local max_turns = opts.max_turns or DEFAULT_MAX_TURNS\u000a  if type(max_turns) ~= "number" or max_turns < 1 or max_turns > MAX_TURNS or max_turns ~= math.floor(max_turns) then\u000a    refuse("invalid_turn", "max_turns must be a whole number from 1 to " .. MAX_TURNS)\u000a  end\u000a  local tools = request.tools or {}\u000a  local by_name = {}\u000a  for _, each in ipairs(tools) do\u000a    by_name[each.name] = each\u000a  end\u000a  loops = loops + 1\u000a  local prefix = "phase-" .. phase_index .. ".loop-" .. loops\u000a  local messages = {}\u000a  for index, message in ipairs(request.messages) do\u000a    messages[index] = message\u000a  end\u000a  local model_calls = {}\u000a  local tool_calls = {}\u000a  local budget = request.max_budget_usd\u000a  local function finish(outcome, extra)\u000a    local out = {\u000a      outcome = outcome,\u000a      messages = json.array(messages),\u000a      model_calls = json.array(model_calls),\u000a      tool_calls = json.array(tool_calls),\u000a    }\u000a    for name, value in pairs(extra or {}) do\u000a      out[name] = value\u000a    end\u000a    return out\u000a  end\u000a\u000a  for turn = 1, max_turns do\u000a    if budget ~= nil and budget <= 0 then\u000a      return finish("budget_exceeded")\u000a    end\u000a    local key = prefix .. ".turn-" .. turn\u000a    local reply = call_turn(key, turn_request(request, json.array(messages), tools, budget), request.uses)\u000a    for _, each in ipairs(reply.model_calls or {}) do\u000a      model_calls[#model_calls + 1] = each\u000a      if budget ~= nil and type(each.cost_usd) == "number" then\u000a        budget = budget - each.cost_usd\u000a      end\u000a    end\u000a    if reply.outcome ~= "completed" then\u000a      return finish(reply.outcome, { reason = reply.reason })\u000a    end\u000a    messages[#messages + 1] = { role = "assistant", content = reply.content }\u000a    if reply.stop_reason ~= "tool_use" then\u000a      return finish("completed", { content = reply.content, structured = reply.structured })\u000a    end\u000a    local results = {}\u000a    for _, block in ipairs(reply.content) do\u000a      if block.type == "tool_use" then\u000a        local definition = by_name[block.name]\u000a        local call_key = key .. ".call-" .. block.id\u000a        local content\u000a        local failed\u000a        local outcome\u000a        if definition == nil then\u000a          content = { { type = "text", text = "There is no tool named " .. tostring(block.name) .. "." } }\u000a          failed = true\u000a          outcome = "unknown_tool"\u000a        else\u000a          local body, error_json = workflow.try_activity(call_key, definition.activity, json.encode(without_nulls(block.input)), {\u000a            retry = { max_attempts = 1 },\u000a            uses = definition.uses,\u000a          })\u000a          if body == nil then\u000a            local cause = decode_cause(error_json)\u000a            content = { { type = "text", text = "The tool failed: " .. tostring(cause.code) .. ": " .. tostring(cause.message) } }\u000a            failed = true\u000a            outcome = "activity_failed"\u000a          else\u000a            local value = json.decode(body)\u000a            content = { { type = "json", value = value } }\u000a            failed = tool_failed(value)\u000a            outcome = type(value) == "table" and type(value.outcome) == "string" and value.outcome or "completed"\u000a          end\u000a        end\u000a        results[#results + 1] = { type = "tool_result", tool_use_id = block.id, content = json.array(content), is_error = failed }\u000a        tool_calls[#tool_calls + 1] = { name = block.name, id = block.id, key = call_key, outcome = outcome, failed = failed }\u000a      end\u000a    end\u000a    messages[#messages + 1] = { role = "user", content = json.array(results) }\u000a  end\u000a  return finish("turn_limit")\u000aend\u000a\u000a---------------------------------------------------------------------------------------------------------------------\u000a-- A batch of a person''s comments on a document: the check of what wf.spec_batch read against the version it was written\u000a-- on and the gate it answers. Pure: no call to the world, and it never raises for bad data.\u000a---------------------------------------------------------------------------------------------------------------------\u000a\u000alocal function absent(value)\u000a  return value == nil or value == json.null\u000aend\u000a\u000a-- A sequence: a table whose keys are exactly 1..n (the empty table counts).\u000alocal function is_list(value)\u000a  if type(value) ~= "table" then\u000a    return false\u000a  end\u000a  local count = 0\u000a  for key in pairs(value) do\u000a    if math.type(key) ~= "integer" then\u000a      return false\u000a    end\u000a    count = count + 1\u000a  end\u000a  for index = 1, count do\u000a    if value[index] == nil then\u000a      return false\u000a    end\u000a  end\u000a  return true\u000aend\u000a\u000a-- A table with string keys only (the empty table counts).\u000alocal function is_object(value)\u000a  if type(value) ~= "table" then\u000a    return false\u000a  end\u000a  for key in pairs(value) do\u000a    if type(key) ~= "string" then\u000a      return false\u000a    end\u000a  end\u000a  return true\u000aend\u000a\u000a-- The smallest key of @p value that @p allowed (a set) does not name, or nil.\u000alocal function unknown_key(value, allowed)\u000a  local extra = {}\u000a  for key in pairs(value) do\u000a    if type(key) ~= "string" or not allowed[key] then\u000a      extra[#extra + 1] = tostring(key)\u000a    end\u000a  end\u000a  if #extra == 0 then\u000a    return nil\u000a  end\u000a  table.sort(extra)\u000a  return extra[1]\u000aend\u000a\u000alocal function set_of(names)\u000a  local set = {}\u000a  for _, name in ipairs(names) do\u000a    set[name] = true\u000a  end\u000a  return set\u000aend\u000a\u000a-- Why @p value is not valid text of @p min to @p max bytes, or nil. Text is UTF-8 without control characters; a\u000a-- multiline text may hold line feeds and tabs.\u000alocal function text_problem(value, min, max, multiline)\u000a  if type(value) ~= "string" then\u000a    return "must be a string"\u000a  end\u000a  if #value < min or #value > max then\u000a    return "must be " .. min .. " to " .. max .. " bytes"\u000a  end\u000a  if utf8.len(value) == nil then\u000a    return "must be UTF-8"\u000a  end\u000a  if multiline then\u000a    if regex.find(value, [=[[\\x00-\\x08\\x0b-\\x1f\\x7f]]=]) then\u000a      return "must not hold a control character"\u000a    end\u000a  elseif regex.find(value, [=[[\\x00-\\x1f\\x7f]]=]) then\u000a    return "must be one line without control characters"\u000a  end\u000a  if min > 0 and regex.find(value, [[\\S]]) == nil then\u000a    return "must not be blank"\u000a  end\u000a  return nil\u000aend\u000a\u000a-- Why @p path is not a relative path inside a repository, or nil: no leading slash, no backslash, no empty, `.` or `..`\u000a-- segment and no `.git` segment, in any case.\u000alocal function path_problem(path, max)\u000a  local problem = text_problem(path, 1, max or 256, false)\u000a  if problem then\u000a    return problem\u000a  end\u000a  if string.byte(path, 1) == 47 then\u000a    return "must be relative to the repository"\u000a  end\u000a  if regex.find(path, [[\\\\]]) then\u000a    return "must not hold a backslash"\u000a  end\u000a  local start = 1\u000a  while start <= #path + 1 do\u000a    local stop = start\u000a    while stop <= #path and string.byte(path, stop) ~= 47 do\u000a      stop = stop + 1\u000a    end\u000a    local segment = string.sub(path, start, stop - 1)\u000a    if segment == "" then\u000a      return "must not hold an empty segment"\u000a    end\u000a    if segment == "." or segment == ".." then\u000a      return "must not hold a . or .. segment"\u000a    end\u000a    if string.lower(segment) == ".git" then\u000a      return "must not name .git"\u000a    end\u000a    start = stop + 1\u000a  end\u000a  return nil\u000aend\u000a\u000alocal function integer_problem(value, min, max)\u000a  if math.type(value) ~= "integer" or value < min or value > max then\u000a    return "must be an integer from " .. min .. " to " .. max\u000a  end\u000a  return nil\u000aend\u000a\u000a-- The lines of @p text as a list, split on line feeds: a final line without one counts, and a text that ends in a line feed\u000a-- has no empty last line. The empty text has none. One RE2 pass, linear in the text.\u000alocal function spec_lines(text)\u000a  local lines = {}\u000a  for terminated, rest in regex.gmatch(text, [=[([^\\n]*)\\n|([^\\n]+)]=]) do\u000a    lines[#lines + 1] = terminated or rest\u000a  end\u000a  return lines\u000aend\u000a\u000alocal MAX_COMMENTS = 64\u000a\u000alocal MAX_BATCH_BYTES = 61440\u000a\u000alocal MAX_COMMENT_BYTES = 2048\u000a\u000alocal MAX_QUOTE_BYTES = 2048\u000a\u000alocal MAX_REPLACEMENT_BYTES = 4096\u000a\u000alocal BATCH_VERSION = 1\u000a\u000alocal BATCH_KEYS = set_of({\u000a  "version", "batch_id", "gate_run_id", "gate_key", "spec_path", "blob", "actor_kind", "by_claimed", "comments",\u000a})\u000a\u000alocal COMMENT_KEYS = set_of({ "id", "kind", "lines", "quote", "requirement_id", "text", "replacement" })\u000a\u000alocal LINES_KEYS = set_of({ "start", "end" })\u000a\u000alocal COMMENT_KINDS = set_of({ "delete", "insert", "replace", "remark" })\u000a\u000alocal ACTOR_KINDS = set_of({ "person", "workflow" })\u000a\u000alocal function invalid_batch(message)\u000a  return nil, "invalid_batch", message\u000aend\u000a\u000alocal function stale_batch(message)\u000a  return nil, "stale_version", message\u000aend\u000a\u000a-- Validates the shape of one comment, and the replacement rules by kind. Returns nil, or a message.\u000alocal function comment_problem(comment, seen)\u000a  if not is_object(comment) then\u000a    return "must be an object"\u000a  end\u000a  local extra = unknown_key(comment, COMMENT_KEYS)\u000a  if extra then\u000a    return "unknown key " .. extra\u000a  end\u000a  if type(comment.id) ~= "string" or regex.find(comment.id, [[^[a-z0-9._-]{1,32}$]]) == nil then\u000a    return "id must be 1 to 32 characters of a-z, 0-9, ''.'', ''_'' and ''-''"\u000a  end\u000a  if seen[comment.id] then\u000a    return "id " .. comment.id .. " is used twice"\u000a  end\u000a  seen[comment.id] = true\u000a  if type(comment.kind) ~= "string" or not COMMENT_KINDS[comment.kind] then\u000a    return "kind must be delete, insert, replace or remark"\u000a  end\u000a  local lines = comment.lines\u000a  if not is_object(lines) or unknown_key(lines, LINES_KEYS) or integer_problem(lines.start, 1, 10000000)\u000a    or integer_problem(lines["end"], 1, 10000000) or lines.start > lines["end"] then\u000a    return "lines must be {start, end} with 1 <= start <= end"\u000a  end\u000a  if type(comment.quote) ~= "string" or #comment.quote > MAX_QUOTE_BYTES or utf8.len(comment.quote) == nil then\u000a    return "quote must be UTF-8 of at most " .. MAX_QUOTE_BYTES .. " bytes"\u000a  end\u000a  if not absent(comment.requirement_id) and (type(comment.requirement_id) ~= "string"\u000a    or regex.find(comment.requirement_id, [[^[A-Za-z0-9._-]{1,64}$]]) == nil) then\u000a    return "requirement_id must be 1 to 64 characters of letters, digits, ''.'', ''_'' and ''-''"\u000a  end\u000a  local problem\u000a  if comment.kind == "delete" and comment.text == "" then\u000a    problem = nil\u000a  else\u000a    problem = text_problem(comment.text, 1, MAX_COMMENT_BYTES, true)\u000a  end\u000a  if problem then\u000a    return "text " .. problem\u000a  end\u000a  if comment.kind == "insert" or comment.kind == "replace" then\u000a    problem = text_problem(comment.replacement, 1, MAX_REPLACEMENT_BYTES, true)\u000a    if problem then\u000a      return "replacement " .. problem .. " (required for " .. comment.kind .. ")"\u000a    end\u000a  elseif not absent(comment.replacement) then\u000a    return "replacement is refused for " .. comment.kind\u000a  end\u000a  return nil\u000aend\u000a\u000a-- Validates a comment batch against the version it was written on and the gate it answers. It returns the\u000a-- batch when every rule holds, and otherwise `nil, code, message`:\u000a--   `invalid_batch`  the shape is wrong: a key it does not know, a kind, an id, a text or a size out of bounds, a replacement\u000a--                    where it is required or refused, more than 64 comments or more than 60 KiB encoded;\u000a--   `stale_version`  the shape is right but the batch is not about this version and round: another blob or spec path, another\u000a--                    gate, a range past the version''s last line, or a quote that is not the text of its lines.\u000a-- It does not check the batch id: the id is a digest, and the store recomputes it and returns only a batch that hashes to it (wf.spec_batch).\u000a-- @param batch The decoded batch.\u000a-- @param version The recorded version, as wf.spec_version returns it: {path, blob, lines, text}.\u000a-- @param gate_key The key of the gate whose `revise` answer named the batch (`answer.key`, which wf.gate returns). The batch''s\u000a--        `gate_run_id` is not compared here: wf.spec_batch reads only a batch whose gate the calling run opened.\u000afunction wf.validate_batch(batch, version, gate_key)\u000a  if not is_object(batch) then\u000a    return invalid_batch("batch must be an object")\u000a  end\u000a  local extra = unknown_key(batch, BATCH_KEYS)\u000a  if extra then\u000a    return invalid_batch("batch: unknown key " .. extra)\u000a  end\u000a  if batch.version ~= BATCH_VERSION or math.type(batch.version) ~= "integer" then\u000a    return invalid_batch("batch: version must be 1")\u000a  end\u000a  if type(batch.batch_id) ~= "string" or regex.find(batch.batch_id, [[^[0-9a-f]{64}$]]) == nil then\u000a    return invalid_batch("batch: batch_id must be 64 lowercase hex digits")\u000a  end\u000a  local problem = text_problem(batch.gate_run_id, 1, 128, false)\u000a  if problem then\u000a    return invalid_batch("batch: gate_run_id " .. problem)\u000a  end\u000a  problem = text_problem(batch.gate_key, 1, 64, false)\u000a  if problem then\u000a    return invalid_batch("batch: gate_key " .. problem)\u000a  end\u000a  problem = path_problem(batch.spec_path, 256)\u000a  if problem then\u000a    return invalid_batch("batch: spec_path " .. problem)\u000a  end\u000a  if type(batch.blob) ~= "string" or regex.find(batch.blob, [[^(?:[0-9a-f]{40}|[0-9a-f]{64})$]]) == nil then\u000a    return invalid_batch("batch: blob must be a git object id")\u000a  end\u000a  if type(batch.actor_kind) ~= "string" or not ACTOR_KINDS[batch.actor_kind] then\u000a    return invalid_batch("batch: actor_kind must be person or workflow")\u000a  end\u000a  problem = text_problem(batch.by_claimed, 1, 128, false)\u000a  if problem then\u000a    return invalid_batch("batch: by_claimed " .. problem)\u000a  end\u000a  if not is_list(batch.comments) or #batch.comments < 1 or #batch.comments > MAX_COMMENTS then\u000a    return invalid_batch("batch: comments must be a list of 1 to " .. MAX_COMMENTS .. " comments")\u000a  end\u000a  if #json.encode(batch) > MAX_BATCH_BYTES then\u000a    return invalid_batch("batch: more than " .. MAX_BATCH_BYTES .. " bytes encoded")\u000a  end\u000a  local seen = {}\u000a  for index, comment in ipairs(batch.comments) do\u000a    problem = comment_problem(comment, seen)\u000a    if problem then\u000a      return invalid_batch("comments[" .. index .. "] " .. problem)\u000a    end\u000a  end\u000a\u000a  -- The shape is right: now read it against the version and the round.\u000a  if not is_object(version) or type(version.blob) ~= "string" or type(version.path) ~= "string" or type(version.text) ~= "string"\u000a    or math.type(version.lines) ~= "integer" then\u000a    return stale_batch("there is no version to read the batch against")\u000a  end\u000a  if batch.blob ~= version.blob or batch.spec_path ~= version.path then\u000a    return stale_batch("the batch is on another version of the spec")\u000a  end\u000a  if type(gate_key) ~= "string" or batch.gate_key ~= gate_key then\u000a    return stale_batch("the batch answers another gate")\u000a  end\u000a  local lines = spec_lines(version.text)\u000a  for index, comment in ipairs(batch.comments) do\u000a    local first = comment.lines.start\u000a    local last = comment.lines["end"]\u000a    if last > #lines or last > version.lines then\u000a      return stale_batch("comments[" .. index .. "] names lines past the end of the version")\u000a    end\u000a    -- A range longer than a quote may be is refused, not cut: add up its bytes line by line and stop at the bound.\u000a    local size = last - first\u000a    for line = first, last do\u000a      size = size + #lines[line]\u000a      if size > MAX_QUOTE_BYTES then\u000a        return invalid_batch("comments[" .. index .. "] names more than " .. MAX_QUOTE_BYTES .. " bytes of lines")\u000a      end\u000a    end\u000a    if comment.quote ~= table.concat(lines, "\\n", first, last) then\u000a      return stale_batch("comments[" .. index .. "] quotes text that is not on those lines")\u000a    end\u000a  end\u000a  return batch\u000aend\u000a\u000areturn wf\u000a'),1798765851074);
CREATE TABLE workflow_definition_modules (
  definition_id text not null references workflow_definitions (id) on delete restrict,
  name text not null check (
    length(name) between 1 and 128
    and name not glob '*[^a-z0-9_.]*'
  ),
  source_sha256 text not null references lua_module_sources (source_sha256) on delete restrict,
  primary key (definition_id, name)
);
INSERT INTO workflow_definition_modules VALUES('01a2cecc-b1c2-7d8a-b3d2-d1ecb3a5da10','centurion.eval','9f840021d003c41b94eaa0d3bb777a53f4e2fcb7bb83acc76b128c89ebd7bd11');
INSERT INTO workflow_definition_modules VALUES('01a2cecc-b1c2-7d8a-b3d2-d1ecb3a5da10','centurion.workflow','f328b7c9d1f01d707f3616649e9fb37c7a70e3802e461bf623255c961861fa16');
INSERT INTO workflow_definition_modules VALUES('01a2cecc-b230-725e-81cf-ced805297807','centurion.eval','9f840021d003c41b94eaa0d3bb777a53f4e2fcb7bb83acc76b128c89ebd7bd11');
INSERT INTO workflow_definition_modules VALUES('01a2cecc-b230-725e-81cf-ced805297807','centurion.workflow','f328b7c9d1f01d707f3616649e9fb37c7a70e3802e461bf623255c961861fa16');
INSERT INTO workflow_definition_modules VALUES('01a2cecc-b313-727d-9a5f-4ac6ffa438bf','centurion.eval','9f840021d003c41b94eaa0d3bb777a53f4e2fcb7bb83acc76b128c89ebd7bd11');
INSERT INTO workflow_definition_modules VALUES('01a2cecc-b313-727d-9a5f-4ac6ffa438bf','centurion.workflow','f328b7c9d1f01d707f3616649e9fb37c7a70e3802e461bf623255c961861fa16');
INSERT INTO workflow_definition_modules VALUES('01a2cecc-b377-7be9-a6df-c3c37677df7d','centurion.eval','9f840021d003c41b94eaa0d3bb777a53f4e2fcb7bb83acc76b128c89ebd7bd11');
INSERT INTO workflow_definition_modules VALUES('01a2cecc-b377-7be9-a6df-c3c37677df7d','centurion.workflow','f328b7c9d1f01d707f3616649e9fb37c7a70e3802e461bf623255c961861fa16');
INSERT INTO workflow_definition_modules VALUES('01a2ced0-6be9-7741-9613-f43f0e2009b7','centurion.eval','9f840021d003c41b94eaa0d3bb777a53f4e2fcb7bb83acc76b128c89ebd7bd11');
INSERT INTO workflow_definition_modules VALUES('01a2ced0-6be9-7741-9613-f43f0e2009b7','centurion.workflow','f328b7c9d1f01d707f3616649e9fb37c7a70e3802e461bf623255c961861fa16');
CREATE TABLE run_effect_settings (
  run_id text primary key not null references workflow_runs (id) on delete restrict,
  capture text not null check (capture in ('full', 'metadata')),
  retention_ms integer check (retention_ms is null or retention_ms > 0),
  byte_ceiling integer not null check (byte_ceiling >= 0),
  bytes_recorded integer not null default 0 check (bytes_recorded >= 0),
  unclear text not null check (unclear in ('park', 'fail')),
  park_timeout_ms integer check (park_timeout_ms is null or park_timeout_ms > 0)
) without rowid;
INSERT INTO run_effect_settings VALUES('01a2cecc-b1c3-7483-a961-d1e644c33a34','full',NULL,67108864,0,'park',NULL);
INSERT INTO run_effect_settings VALUES('01a2cecc-b231-766f-ad1c-3868e101d201','full',NULL,67108864,0,'park',NULL);
INSERT INTO run_effect_settings VALUES('01a2cecc-b2a3-7dcc-9837-121baab0e33f','full',NULL,67108864,0,'park',NULL);
INSERT INTO run_effect_settings VALUES('01a2cecc-b3d8-7a21-9241-a2e1fe3c26a8','full',NULL,67108864,0,'park',NULL);
INSERT INTO run_effect_settings VALUES('01a2cecc-b3e4-752a-97e7-a5520a0f9031','full',NULL,67108864,0,'park',NULL);
INSERT INTO run_effect_settings VALUES('01a2ced0-6beb-796a-bfb7-1fd5cfde865e','full',NULL,67108864,0,'park',NULL);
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
