-- The store the released 0.3.0 program made beside engine.sql's database, with a steering note for one of its runs.
PRAGMA foreign_keys=OFF;
BEGIN TRANSACTION;
CREATE TABLE _centurion_migrations (
    version BIGINT PRIMARY KEY,
    description TEXT NOT NULL,
    installed_on TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
    success BOOLEAN NOT NULL,
    checksum BLOB NOT NULL,
    execution_time BIGINT NOT NULL
);
INSERT INTO _centurion_migrations VALUES(1,'plan','2027-01-01 01:14:48',1,x'24f77c058b99d07d398b24f796b51ced72237d2d751f3492f77c5b93e3f8226028e2dab1f69c7a9c97224522fa1c0834',519833);
INSERT INTO _centurion_migrations VALUES(2,'store identity','2027-01-01 01:14:48',1,x'f5c69b313fd46dbd80cb55a368a9c1f6ad4675adeb9d60b256a7f2a4b8ada2fb335250b6a3ce1f8726f60886cf83800a',181833);
INSERT INTO _centurion_migrations VALUES(3,'gates','2027-01-01 01:14:48',1,x'354f89af4ccb065e000201e83c075847d81a256c7253bf3a90c62bf4d6d4049d9a77501370b99ab23beaa3a033f49bae',369041);
INSERT INTO _centurion_migrations VALUES(4,'steering notes','2027-01-01 01:14:48',1,x'13d87f178a1158cd7bc3aea9164cff81432fa7e712676d415d4a6dc1aa1fd5ed49b70d8e7f71ceebc01d0a9ba3708bfe',1139458);
INSERT INTO _centurion_migrations VALUES(5,'workspace snapshots','2027-01-01 01:14:48',1,x'c3c554c096587b6074d8379eabc08bdf40bdba2cb0b8b2217a96ba3fc52a085fc071405da35b2ac61c48e283304b7645',210167);
INSERT INTO _centurion_migrations VALUES(6,'delivery records','2027-01-01 01:14:48',1,x'b387775ca717538996583de394e121432d7d12f1712014b73c8546f017da98fab12cdfffa792f823e926e0e602190927',2062375);
INSERT INTO _centurion_migrations VALUES(7,'delivery requests','2027-01-01 01:14:48',1,x'0685e1043d99d2a0289d7b5832276756b6bdd9f2d777fa34b94fd2c4814f7edc26329f1173578e4045936ac10ccf4173',551541);
INSERT INTO _centurion_migrations VALUES(8,'spec','2027-01-01 01:14:48',1,x'248561c2850f2b4883e6c1372cc7be591d339c34d48d1bbe09ad8d51164920eafcadca70ed245981188adee11dc25662',1506250);
INSERT INTO _centurion_migrations VALUES(9,'actors and grants','2027-01-01 01:14:48',1,x'64f518e1118e162cb9f3637fb42b8d81ddfa83d4e9fd641c7a77a642bf2abe9b21de77db5ea4d62a075fd5f86e58f010',563666);
INSERT INTO _centurion_migrations VALUES(10,'action records','2027-01-01 01:14:48',1,x'af10451f042225c4fa51303b34ba72304efd0921617d3962b7ef48e6b5733e600d5ba24a9643d4000e156d3ec8907cbf',579875);
INSERT INTO _centurion_migrations VALUES(11,'codex calls','2027-01-01 01:14:48',1,x'771d0845f418401c13ec772232c0ab573eace3f409b0d478be317d18973c7cc4bd74bd239419cbff71ac619e7bdc59be',187250);
INSERT INTO _centurion_migrations VALUES(12,'turn progress','2027-01-01 01:14:48',1,x'a852ec961125a6ec7006fa61c879729bb68338dc6740a9dce5a86210f284ce884556e70673911f2aa113c819b7189357',173959);
INSERT INTO _centurion_migrations VALUES(13,'turn progress content','2027-01-01 01:14:48',1,x'8f15ab99fa9fee61390239db70d56fc031182e7c9e4a4706b711d497175be26d60f818807f9bb96369d534b2a8df07ba',8721708);
INSERT INTO _centurion_migrations VALUES(14,'model calls','2027-01-01 01:14:48',1,x'73e2d8ed7ca0cb957e9779f69b71c948e503cd64de977e8b5e7004b819c4b419d648796c37c4fe8b44b2f8901b002c92',287209);
INSERT INTO _centurion_migrations VALUES(15,'eval records','2027-01-01 01:14:48',1,x'924f86f61cdec0350dd2a8bc7ae1ac06579c9013c7b0112e9b998d67895694c16949b577404bfb79fc5b3dbd84a43082',3021125);
INSERT INTO _centurion_migrations VALUES(16,'resume','2027-01-01 01:14:48',1,x'ee3440ce7076a2e42baa855c6f9ee28277aae696743fe7b8ac33e3dce0513f3d97799b00313af07170b39a51f6efce11',4676583);
INSERT INTO _centurion_migrations VALUES(17,'codex billing','2027-01-01 01:14:48',1,x'33e8276f443600a86729e24b5c693d31d464b1a9e52d39297f30ed398fea06a0c0d67f8a3892812ae26ecb9375a13fe5',3504834);
INSERT INTO _centurion_migrations VALUES(18,'call state sources','2027-01-01 01:14:48',1,x'65dc5075a3d8063b58a976b4be6acd195a47e33de87de5d60993feea21bba840a3135ba5f18945da10f8b8638adbb152',2447125);
INSERT INTO _centurion_migrations VALUES(19,'publications','2027-01-01 01:14:48',1,x'3f49b65acc906c759bbc314f7c358c334260e968a3cde26d89645de881c14f44955e49ea6f3cbd7754005eeabaf2df12',14520000);
INSERT INTO _centurion_migrations VALUES(20,'gate kinds','2027-01-01 01:14:48',1,x'97ddc12bfc2576940d0121b61e3f59d6a73740d910bda2442aa1928396a7cd17fef4133651985304df8aac7a7f51343a',12414375);
CREATE TABLE plans (
    run_id text not null check (length(run_id) between 1 and 128),
    revision integer not null check (revision >= 1),
    writer_run_id text not null check (length(writer_run_id) between 1 and 128),
    summary text not null,
    step_count integer not null check (step_count >= 1),
    plan_sha256 text not null check (length(plan_sha256) = 64),
    recorded_at_ms integer not null,
    primary key (run_id, revision)
) without rowid;
CREATE TABLE plan_steps (
    run_id text not null,
    revision integer not null,
    position integer not null check (position >= 1),
    step_id text not null,
    title text not null,
    commit_message text not null,
    paths_json text not null,
    checks_json text not null,
    instructions text not null,
    primary key (run_id, revision, position),
    unique (run_id, revision, step_id),
    foreign key (run_id, revision) references plans (run_id, revision) on delete cascade
) without rowid;
CREATE TABLE store_identity (
    id integer not null primary key check (id = 1),
    engine_database text not null check (length(engine_database) between 1 and 4096)
);
INSERT INTO store_identity VALUES(1,'@DATABASE@');
CREATE TABLE steering_notes (
    run_id text not null check (length(run_id) between 1 and 128),
    note_id text not null check (length(note_id) between 1 and 128),
    target_run_id text not null check (length(target_run_id) between 1 and 128),
    request_key text not null check (length(request_key) between 1 and 128),
    by_principal text not null check (length(by_principal) between 1 and 128),
    note text not null check (length(cast(note as blob)) between 1 and 8192),
    sent_at_ms integer not null,
    sha256 text not null check (length(sha256) = 64),
    primary key (run_id, note_id),
    unique (run_id, by_principal, request_key)
) without rowid;
INSERT INTO steering_notes VALUES('01a2cecc-b231-766f-ad1c-3868e101d201','01a2ced0-5213-7565-9036-685e30c07bac','01a2cecc-b231-766f-ad1c-3868e101d201','gate-24b9d6423d30bf430e31fa4a','local','a note',1798766088723,'4fbb1bdfe4f7ac33fd655c6a4714c1f3eb3777000ca9ca1bb9ef920e4e5150a4');
CREATE TABLE workspace_snapshots (
    run_id text not null check (length(run_id) between 1 and 128),
    writer_run_id text not null check (length(writer_run_id) between 1 and 128),
    call_key text not null check (length(call_key) between 1 and 64),
    label text not null check (length(cast(label as blob)) <= 128),
    base_commit text not null check (length(base_commit) = 40),
    head text not null check (length(head) = 40),
    files_json text not null,
    diff text not null check (length(cast(diff as blob)) <= 32768),
    truncated integer not null check (truncated in (0, 1)),
    sha256 text not null check (length(sha256) = 64),
    recorded_at_ms integer not null,
    primary key (run_id, writer_run_id, call_key)
) without rowid;
CREATE TABLE pull_requests (
    run_id text not null check (length(run_id) between 1 and 128),
    writer_run_id text not null check (length(writer_run_id) between 1 and 128),
    verdict text not null check (verdict in ('done', 'escalated')),
    reason text not null check (length(cast(reason as blob)) <= 2048),
    title text not null check (length(cast(title as blob)) between 1 and 200),
    body text not null check (length(cast(body as blob)) between 1 and 16384),
    branch text not null check (length(cast(branch as blob)) between 1 and 255),
    head text check (head is null or length(head) = 40),
    sha256 text not null check (length(sha256) = 64),
    recorded_at_ms integer not null,
    primary key (run_id, writer_run_id)
) without rowid;
CREATE TABLE reviews (
    run_id text not null,
    writer_run_id text not null,
    round integer not null check (round between 1 and 99),
    actor text not null check (length(cast(actor as blob)) between 3 and 96),
    summary text not null check (length(cast(summary as blob)) between 1 and 2000),
    lenses_json text not null,
    truncated integer not null check (truncated in (0, 1)),
    files_changed integer check (files_changed is null or files_changed >= 0),
    sha256 text not null check (length(sha256) = 64),
    recorded_at_ms integer not null,
    primary key (run_id, writer_run_id, round)
) without rowid;
CREATE TABLE review_findings (
    run_id text not null,
    writer_run_id text not null,
    round integer not null,
    position integer not null check (position >= 1),
    severity text not null check (severity in ('blocking', 'major', 'minor', 'nit')),
    scope text not null check (scope in ('build', 'plan')),
    title text not null check (length(cast(title as blob)) between 1 and 200),
    detail text not null check (length(cast(detail as blob)) between 1 and 2000),
    path text check (path is null or length(cast(path as blob)) between 1 and 256),
    line integer check (line is null or line between 1 and 10000000),
    lens text check (lens is null or length(cast(lens as blob)) between 1 and 32),
    primary key (run_id, writer_run_id, round, position),
    foreign key (run_id, writer_run_id, round)
    references reviews (run_id, writer_run_id, round) on delete cascade
) without rowid;
CREATE TABLE decisions (
    run_id text not null,
    writer_run_id text not null,
    round integer not null check (round between 1 and 99),
    action text not null  -- noqa: RF04
    check (action in ('done', 'rework_build', 'rework_plan', 'escalate')),
    reason text not null check (length(cast(reason as blob)) between 1 and 2048),
    blocking integer not null check (blocking between 0 and 64),
    acceptance_json text not null,
    steps_json text not null,
    rework_json text,
    sha256 text not null check (length(sha256) = 64),
    recorded_at_ms integer not null,
    primary key (run_id, writer_run_id, round)
) without rowid;
CREATE TABLE delivery_requests (
    run_id text not null check (length(run_id) between 1 and 128),
    writer_run_id text not null check (length(writer_run_id) between 1 and 128),
    prompt text not null check (length(cast(prompt as blob)) between 1 and 40960),
    spec_path text not null check (length(cast(spec_path as blob)) between 1 and 256),
    branch text not null check (length(cast(branch as blob)) between 1 and 255),
    shape_name text not null check (length(cast(shape_name as blob)) between 1 and 64),
    max_rounds integer not null check (max_rounds between 1 and 5),
    fix_rounds integer not null check (fix_rounds between 0 and 3),
    attempt_budget integer not null check (attempt_budget between 1 and 4096),
    budget_micro_usd integer not null check (budget_micro_usd between 1 and 100000000),
    max_call_micro_usd integer not null check (max_call_micro_usd between 1 and 20000000),
    lenses_json text not null,
    block_on_major integer not null check (block_on_major in (0, 1)),
    sha256 text not null check (length(sha256) = 64),
    recorded_at_ms integer not null, max_revisions integer not null default 3 check (
    max_revisions between 0 and 8
),
    primary key (run_id, writer_run_id)
) without rowid;
CREATE TABLE spec_versions (
    run_id text not null check (length(run_id) between 1 and 128),
    conductor_run_id text not null check (length(conductor_run_id) between 1 and 128),
    revision integer not null check (revision >= 1),
    path text not null check (length(path) between 1 and 256),
    blob text not null check (length(blob) in (40, 64)),  -- noqa: RF04
    bytes integer not null check (bytes between 0 and 65536),
    line_count integer not null check (line_count >= 0),
    text text not null check (length(cast(text as blob)) = bytes),  -- noqa: RF04
    batch_id text check (batch_id is null or length(batch_id) = 64),
    recorded_at_ms integer not null,
    primary key (run_id, conductor_run_id, revision)
) without rowid;
CREATE TABLE spec_batches (
    run_id text not null check (length(run_id) between 1 and 128),
    batch_id text not null check (length(batch_id) = 64),
    conductor_run_id text not null check (length(conductor_run_id) between 1 and 128),
    gate_run_id text not null check (length(gate_run_id) between 1 and 128),
    gate_key text not null check (length(gate_key) between 1 and 64),
    spec_path text not null check (length(spec_path) between 1 and 256),
    blob text not null check (length(blob) in (40, 64)),  -- noqa: RF04
    actor_kind text not null check (actor_kind in ('person', 'workflow')),
    by_claimed text not null check (length(by_claimed) between 1 and 128),
    comment_count integer not null check (comment_count between 1 and 64),
    canonical text not null check (length(cast(canonical as blob)) <= 61440),
    sent_at_ms integer not null,
    primary key (run_id, batch_id),
    foreign key (run_id, gate_run_id, gate_key)
    references gates (run_id, gate_run_id, gate_key)
) without rowid;
CREATE TABLE spec_comments (
    run_id text not null,
    batch_id text not null,
    position integer not null check (position between 1 and 64),
    comment_id text not null check (length(comment_id) between 1 and 32),
    kind text not null check (kind in ('delete', 'insert', 'replace', 'remark')),
    line_start integer not null check (line_start >= 1),
    line_end integer not null check (line_end >= line_start and line_end <= 10000000),
    quote text not null check (length(cast(quote as blob)) <= 2048),
    requirement_id text check (requirement_id is null or length(requirement_id) between 1 and 64),
    text text not null check (  -- noqa: RF04
        length(cast(text as blob)) <= 2048 and (kind = 'delete' or length(text) >= 1)
    ),
    replacement text check (
        (kind in ('insert', 'replace')) = (replacement is not null)
        and (replacement is null or length(cast(replacement as blob)) between 1 and 4096)
    ),
    primary key (run_id, batch_id, position),
    unique (run_id, batch_id, comment_id),
    foreign key (run_id, batch_id) references spec_batches (run_id, batch_id) on delete cascade
) without rowid;
CREATE TABLE spec_answers (
    run_id text not null,
    conductor_run_id text not null,
    revision integer not null,
    batch_id text not null,
    comment_id text not null,
    verdict text not null check (verdict in ('applied', 'declined', 'answered')),
    text text not null check (length(cast(text as blob)) between 1 and 1024),  -- noqa: RF04
    primary key (run_id, batch_id, comment_id),
    foreign key (run_id, batch_id, comment_id)
    references spec_comments (run_id, batch_id, comment_id),
    foreign key (run_id, conductor_run_id, revision)
    references spec_versions (run_id, conductor_run_id, revision)
) without rowid;
CREATE TABLE actors (
    actor_id text not null check (length(actor_id) = 36),
    kind text not null check (kind in ('person', 'workflow')),
    name text not null check (
        length(name) between 1 and 64 and name not glob '*[^a-z0-9._-]*'
    ),
    principal text check (principal is null or length(principal) between 1 and 64),
    bundle text check (bundle is null or length(bundle) between 1 and 128),
    created_at_ms integer not null, acts_for text check (
    acts_for is null or (kind = 'person' and length(acts_for) between 1 and 64)
),
    primary key (actor_id),
    unique (kind, name),
    unique (principal),
    unique (bundle),
    check ((kind = 'person') = (principal is not null)),
    check ((kind = 'workflow') = (bundle is not null))
) without rowid;
INSERT INTO actors VALUES('873429e8-a022-455c-bf9d-652c8dd5d3e9','workflow','centurion-delivery-conductor',NULL,'centurion-delivery-conductor',1798766088651,NULL);
INSERT INTO actors VALUES('bd0cbfaa-e999-4d74-9a3f-0566bdc03b94','person','owner','local',NULL,1798766088651,NULL);
CREATE TABLE spec_ready (
    run_id text not null check (length(run_id) between 1 and 128),
    verdict_id text not null check (length(verdict_id) between 1 and 128),
    conductor_run_id text not null check (length(conductor_run_id) between 1 and 128),
    revision integer not null check (revision >= 1),
    blob text not null check (length(blob) in (40, 64)),  -- noqa: RF04
    actor_id text not null,
    recorded_at_ms integer not null,
    primary key (run_id, verdict_id),
    foreign key (actor_id) references actors (actor_id)
) without rowid;
CREATE TABLE codex_calls (
    run_id text not null check (length(run_id) between 1 and 128),
    caller_run_id text not null check (length(caller_run_id) between 1 and 128),
    activity_id text not null check (length(activity_id) between 1 and 128),
    attempt_id text not null check (length(attempt_id) between 1 and 128),
    input_tokens integer check (input_tokens is null or input_tokens >= 0),
    output_tokens integer check (output_tokens is null or output_tokens >= 0),
    launched_at_ms integer not null,
    finished_at_ms integer,
    check ((finished_at_ms is null) = (input_tokens is null)),
    check ((finished_at_ms is null) = (output_tokens is null)),
    primary key (run_id, caller_run_id, activity_id, attempt_id)
) without rowid;
CREATE TABLE turn_progress (
    run_id text not null check (length(run_id) between 1 and 128),
    caller_run_id text not null check (length(caller_run_id) between 1 and 128),
    activity_id text not null check (length(activity_id) between 1 and 128),
    attempt_id text not null check (length(attempt_id) between 1 and 128),
    model text not null check (length(model) between 1 and 64),
    output_tokens integer not null check (output_tokens >= 0),
    block_type text not null check (
        block_type in ('', 'text', 'thinking', 'redacted_thinking', 'tool_use')
    ),
    started_at_ms integer not null,
    last_event_at_ms integer not null, vendor text not null default 'anthropic' check (
    vendor in ('anthropic', 'claude', 'codex')
), text_tail text not null default '' check (
    length(cast(text_tail as blob)) <= 4096
), tools text not null default '[]' check (
    json_valid(tools) and json_type(tools) = 'array' and json_array_length(tools) <= 64
), tools_truncated integer not null default 0 check (
    tools_truncated in (0, 1)
), input_tokens integer check (
    input_tokens is null or input_tokens >= 0
), cache_read_tokens integer check (
    cache_read_tokens is null or cache_read_tokens >= 0
), cache_write_tokens integer check (
    cache_write_tokens is null or cache_write_tokens >= 0
),
    primary key (run_id, caller_run_id, activity_id, attempt_id)
) without rowid;
CREATE TABLE eval_cases (
    run_id text not null check (length(run_id) between 1 and 128),
    writer_run_id text not null check (length(writer_run_id) between 1 and 128),
    position integer not null check (position between 1 and 64),
    name text not null check (length(cast(name as blob)) between 1 and 128),
    verdict text not null check (verdict in ('pass', 'fail', 'error', 'skipped')),
    scores_json text not null check (length(cast(scores_json as blob)) <= 65536),
    note text check (note is null or length(cast(note as blob)) between 1 and 512),
    case_run_id text check (case_run_id is null or length(case_run_id) between 1 and 128),
    sha256 text not null check (length(sha256) = 64),
    recorded_at_ms integer not null,
    primary key (run_id, writer_run_id, position)
) without rowid;
CREATE TABLE eval_summaries (
    run_id text not null check (length(run_id) between 1 and 128),
    writer_run_id text not null check (length(writer_run_id) between 1 and 128),
    mode text not null check (mode in ('replay', 'live')),
    models_json text not null check (length(cast(models_json as blob)) <= 4096),
    spent_usd real not null check (spent_usd >= 0),
    ceiling_usd real check (ceiling_usd is null or ceiling_usd >= 0),
    cases integer not null check (cases between 0 and 64),
    passed integer not null check (passed between 0 and 64),
    failed integer not null check (failed between 0 and 64),
    errors integer not null check (errors between 0 and 64),
    skipped integer not null check (skipped between 0 and 64),
    eval_sha256 text not null check (length(eval_sha256) = 64),
    case_files_json text not null check (length(cast(case_files_json as blob)) <= 65536),
    recordings_sha256 text check (recordings_sha256 is null or length(recordings_sha256) = 64),
    sha256 text not null check (length(sha256) = 64),
    recorded_at_ms integer not null,
    primary key (run_id, writer_run_id)
) without rowid;
CREATE TABLE start_choices (
    principal text not null check (length(principal) between 1 and 128),
    request_key text not null check (length(request_key) between 1 and 256),
    resume_run_id text check (resume_run_id is null or length(resume_run_id) between 1 and 128),
    models_json text not null check (length(cast(models_json as blob)) <= 4096),
    created_at_ms integer not null,
    primary key (principal, request_key)
) without rowid;
CREATE TABLE call_states (
    root_run_id text not null check (length(root_run_id) between 1 and 128),
    run_id text not null check (length(run_id) between 1 and 128),
    activity_id text not null check (length(activity_id) between 1 and 128),
    base_commit text not null check (length(base_commit) = 40),
    state_commit text not null check (length(state_commit) = 40),
    store_path text not null check (length(cast(store_path as blob)) between 1 and 4096),
    sequence integer not null check (sequence >= 1),
    recorded_at_ms integer not null, source_run_id text check (
    source_run_id is null or length(source_run_id) between 1 and 128
), source_activity_id text check (
    source_activity_id is null or length(source_activity_id) between 1 and 128
),
    primary key (root_run_id, run_id, activity_id)
) without rowid;
CREATE TABLE resume_notes (
    root_run_id text not null check (length(root_run_id) between 1 and 128),
    run_id text not null check (length(run_id) between 1 and 128),
    activity_id text not null check (length(activity_id) between 1 and 128),
    kind text not null check (kind in ('miss', 'mixed_state')),
    reason text not null check (length(reason) between 1 and 64),
    detail text not null check (length(cast(detail as blob)) <= 512),
    position text check (position is null or length(cast(position as blob)) <= 16384),
    recorded_at_ms integer not null,
    primary key (root_run_id, run_id, activity_id, kind)
) without rowid;
CREATE TABLE IF NOT EXISTS "model_calls" (
    run_id text not null check (length(run_id) between 1 and 128),
    caller_run_id text not null check (length(caller_run_id) between 1 and 128),
    activity_id text not null check (length(activity_id) between 1 and 128),
    attempt_id text not null check (length(attempt_id) between 1 and 128),
    kind text not null check (kind in ('model', 'agent')),
    vendor text not null check (vendor in ('anthropic', 'claude', 'codex')),
    model text not null check (length(model) between 1 and 128),
    outcome text not null check (length(outcome) between 1 and 64),
    input_tokens integer check (input_tokens is null or input_tokens >= 0),
    output_tokens integer check (output_tokens is null or output_tokens >= 0),
    cache_read_tokens integer check (cache_read_tokens is null or cache_read_tokens >= 0),
    cache_write_tokens integer check (cache_write_tokens is null or cache_write_tokens >= 0),
    cost_usd real check (cost_usd is null or cost_usd >= 0),
    billing text check (
        billing is null
        or billing in (
            'cli_reported',
            'tokens_only',
            'api_list_price',
            'api_unpriced',
            'codex_list_price_estimate',
            'codex_unpriced',
            'subscription'
        )
    ),
    latency_ms integer not null check (latency_ms >= 0),
    implementation text not null check (implementation in ('real', 'replay', 'reuse')),
    ended_at_ms integer not null,
    source_run_id text check (source_run_id is null or length(source_run_id) between 1 and 128),
    source_activity_id text check (
        source_activity_id is null or length(source_activity_id) between 1 and 128
    ),
    primary key (run_id, caller_run_id, activity_id, attempt_id)
) without rowid;
CREATE TABLE IF NOT EXISTS "gates" (
    run_id text not null check (length(run_id) between 1 and 128),
    gate_run_id text not null check (length(gate_run_id) between 1 and 128),
    gate_key text not null check (length(gate_key) between 1 and 64),
    name text not null check (length(name) between 1 and 64),
    summary text not null check (length(cast(summary as blob)) between 1 and 32768),
    answers_json text not null,
    opened_at_ms integer not null,
    sha256 text not null check (length(sha256) = 64),
    primary key (run_id, gate_run_id, gate_key)
) without rowid;
CREATE TABLE gate_answers (
    run_id text not null,
    gate_run_id text not null,
    gate_key text not null,
    answer_id text not null check (length(answer_id) between 1 and 128),
    interaction_id text not null check (length(interaction_id) between 1 and 128),
    decision text not null check (length(decision) between 1 and 32),
    reason text not null check (length(cast(reason as blob)) <= 8192),
    by_principal text not null check (length(by_principal) between 1 and 128),
    answered_at_ms integer not null,
    sha256 text not null check (length(sha256) = 64),
    primary key (run_id, gate_run_id, gate_key, answer_id),
    foreign key (run_id, gate_run_id, gate_key)
    references gates (run_id, gate_run_id, gate_key) on delete cascade
) without rowid;
CREATE TABLE gate_settlements (
    run_id text not null,
    gate_run_id text not null,
    gate_key text not null,
    answer_id text check (answer_id is null or length(answer_id) between 1 and 128),
    decision text not null check (length(decision) between 1 and 32),
    settled_at_ms integer not null,
    sha256 text not null check (length(sha256) = 64),
    primary key (run_id, gate_run_id, gate_key),
    foreign key (run_id, gate_run_id, gate_key)
    references gates (run_id, gate_run_id, gate_key) on delete cascade
) without rowid;
CREATE TABLE publications (
    run_id text not null check (length(run_id) between 1 and 128),
    publication_id text not null check (length(publication_id) = 64),
    step_key text not null check (length(step_key) between 1 and 160),
    owner text not null check (length(owner) between 1 and 100),
    repo text not null check (length(repo) between 1 and 100),
    base text not null check (length(base) between 1 and 128),
    merge_base text not null check (length(merge_base) in (40, 64)),
    branch text not null check (length(branch) between 1 and 128),
    head text not null check (length(head) in (40, 64)),
    commit_count integer not null check (commit_count between 1 and 64),
    title text not null check (length(cast(title as blob)) between 1 and 256),
    body text not null check (length(cast(body as blob)) <= 16384),
    block text not null check (length(cast(block as blob)) between 1 and 30000),
    created_at_ms integer not null,
    primary key (run_id, publication_id)
) without rowid;
CREATE TABLE gate_publications (
    run_id text not null,
    gate_run_id text not null,
    gate_key text not null,
    publication_id text not null check (length(publication_id) = 64),
    primary key (run_id, gate_run_id, gate_key),
    foreign key (run_id, gate_run_id, gate_key)
    references gates (run_id, gate_run_id, gate_key) on delete cascade,
    foreign key (run_id, publication_id)
    references publications (run_id, publication_id)
) without rowid;
CREATE TABLE publication_results (
    run_id text not null,
    publication_id text not null check (length(publication_id) = 64),
    pr_number integer not null check (pr_number >= 1),
    node_id text not null check (length(node_id) between 1 and 128),
    url text not null check (length(url) between 1 and 512),
    head text not null check (length(head) in (40, 64)),
    branch text not null check (length(branch) between 1 and 128),
    outcome text not null check (outcome in ('opened', 'adopted')),
    recorded_at_ms integer not null,
    primary key (run_id, publication_id),
    foreign key (run_id, publication_id)
    references publications (run_id, publication_id)
) without rowid;
CREATE TABLE IF NOT EXISTS "action_grants" (
    actor_id text not null,
    action text not null check (  -- noqa: RF04
        action in (
            'comment', 'ready', 'begin', 'gate.answer', 'steer', 'manage', 'publish',
            'question.answer'
        )
    ),
    granted_at_ms integer not null,
    granted_by_actor_id text not null check (length(granted_by_actor_id) = 36),
    primary key (actor_id, action),
    foreign key (actor_id) references actors (actor_id) on delete cascade
) without rowid;
INSERT INTO action_grants VALUES('bd0cbfaa-e999-4d74-9a3f-0566bdc03b94','begin',1798766088651,'bd0cbfaa-e999-4d74-9a3f-0566bdc03b94');
INSERT INTO action_grants VALUES('bd0cbfaa-e999-4d74-9a3f-0566bdc03b94','comment',1798766088651,'bd0cbfaa-e999-4d74-9a3f-0566bdc03b94');
INSERT INTO action_grants VALUES('bd0cbfaa-e999-4d74-9a3f-0566bdc03b94','gate.answer',1798766088651,'bd0cbfaa-e999-4d74-9a3f-0566bdc03b94');
INSERT INTO action_grants VALUES('bd0cbfaa-e999-4d74-9a3f-0566bdc03b94','manage',1798766088651,'bd0cbfaa-e999-4d74-9a3f-0566bdc03b94');
INSERT INTO action_grants VALUES('bd0cbfaa-e999-4d74-9a3f-0566bdc03b94','publish',1798766088686,'bd0cbfaa-e999-4d74-9a3f-0566bdc03b94');
INSERT INTO action_grants VALUES('bd0cbfaa-e999-4d74-9a3f-0566bdc03b94','question.answer',1798766088651,'bd0cbfaa-e999-4d74-9a3f-0566bdc03b94');
INSERT INTO action_grants VALUES('bd0cbfaa-e999-4d74-9a3f-0566bdc03b94','ready',1798766088651,'bd0cbfaa-e999-4d74-9a3f-0566bdc03b94');
INSERT INTO action_grants VALUES('bd0cbfaa-e999-4d74-9a3f-0566bdc03b94','steer',1798766088651,'bd0cbfaa-e999-4d74-9a3f-0566bdc03b94');
CREATE TABLE IF NOT EXISTS "action_records" (
    run_id text not null check (length(run_id) between 1 and 128),
    record text not null check (
        record in (
            'gate_answer', 'steering_note', 'spec_batch', 'spec_ready', 'spec_version'
        )
    ),
    record_key text not null check (length(record_key) between 1 and 512),
    actor_id text not null,
    action text not null check (  -- noqa: RF04
        action in (
            'comment', 'ready', 'begin', 'gate.answer', 'steer', 'publish', 'question.answer',
            'revise_loop'
        )
    ),
    principal text check (principal is null or length(principal) between 1 and 64),
    request_key text check (request_key is null or length(request_key) between 1 and 128),
    state text not null check (state in ('pending', 'delivered', 'failed', 'recorded')),
    error text check (error is null or length(error) between 1 and 64),
    acted_at_ms integer not null,
    source text check (source is null or source in ('daemon', 'local', 'workflow')),
    primary key (run_id, record, record_key),
    foreign key (actor_id) references actors (actor_id)
) without rowid;
INSERT INTO action_records VALUES('01a2cecc-b231-766f-ad1c-3868e101d201','steering_note','01a2ced0-5213-7565-9036-685e30c07bac','bd0cbfaa-e999-4d74-9a3f-0566bdc03b94','steer','local','gate-24b9d6423d30bf430e31fa4a','delivered',NULL,1798766088723,'local');
CREATE INDEX action_records_by_request on action_records (principal, request_key);
COMMIT;
