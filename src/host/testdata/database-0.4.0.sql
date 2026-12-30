-- What the released 0.4.0 program stored: its rows, on the engine's migrations 1 to 13, which the test applies first.
-- One bundle, installed and published, and a run of it that waits for a signal. The library's text is cut down, and
-- the rows a check does not read, such as the run's events, are left out.
PRAGMA foreign_keys=OFF;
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
INSERT INTO "lua_module_sources" VALUES('2dfa1551aab5aa17b5e6aef3054beb3482b40bc2c2502f313a9c2f219eb4d966','-- A stand-in for that release''s library: what the check reads of it.
local wf = {}
wf.CHILD_BUNDLE = "centurion-agent-call@2"
wf.CHILD_BUNDLE_V3 = "centurion-agent-call@3"
function wf.parallel(t) return workflow.children("p", { workflow = t.isolated and wf.CHILD_BUNDLE_V3 or wf.CHILD_BUNDLE, items = t }) end
return wf
',321);
INSERT INTO "workflow_definitions" VALUES('01a2c8bc-2b84-7e51-ae84-37d78e07c7f9','fan',1,'local wf = require("centurion.workflow")
workflow.receive("go", "go")
return wf.parallel({ function() return "p" end })
','b9bc20aeea8ab33b257d31649f584ee9e47e8825a258887d45ee3128e95747ea','5.5','lua-5.5-v11','{}','{}','file',NULL,1798664104833);
INSERT INTO "workflow_definition_modules" VALUES('01a2c8bc-2b84-7e51-ae84-37d78e07c7f9','centurion.workflow','2dfa1551aab5aa17b5e6aef3054beb3482b40bc2c2502f313a9c2f219eb4d966');
INSERT INTO "workflow_bundles" VALUES('01a2c8bc-2b84-7e51-ae84-37d6464eb315','fan',1,'fan@1','01a2c8bc-2b84-7e51-ae84-37d78e07c7f9','{"schema_version":1,"additional_properties":true,"required":{}}','0693fbf753425f175144f7a3e7b5a45b5e091519b7cb14684ae334288080abc9','["local"]',1798664104833);
INSERT INTO "workflow_bundle_grants" VALUES('01a2c8bc-2b84-7e51-ae84-37d6464eb315','store.read','{"records":["steering_note"]}');
INSERT INTO "workflow_bundle_lifecycle" VALUES('01a2c8bc-2b84-7e51-ae84-37d6464eb315','fan',1,'published',1798664104833);
INSERT INTO "engine_requests" VALUES(1,'local','01a2c8bc-2bd3-77b9-88b2-7dc779360f30','bundle.start','5f307a6023cbd25109edb6dfc14226f79221c2939fa52902dfb9a1ac6ec6a21c','completed','01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3',NULL,NULL,NULL,1798664104915,1798664104915);
INSERT INTO "workflow_runs" VALUES('01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','01a2c8bc-2b84-7e51-ae84-37d78e07c7f9',NULL,'01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3',NULL,0,NULL,'waiting_signal','{}',NULL,NULL,'{"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1}','{"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000}',1,1,0,4,1798664104929,NULL,NULL,1798664104915,1798664104939,NULL,0,NULL,NULL,0,NULL,NULL,NULL,NULL);
INSERT INTO "run_owners" VALUES(1,'01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','local','bundle',NULL,1798664104915);
INSERT INTO "bundle_run_admissions" VALUES('01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','01a2c8bc-2b84-7e51-ae84-37d6464eb315','local',1,1798664104915);
INSERT INTO "resource_pools" VALUES('heavy',1);
INSERT INTO "run_capability_grants" VALUES('01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','store.read','{"records":["steering_note"]}');
INSERT INTO "run_effect_settings" VALUES('01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','full',NULL,67108864,0,'park',NULL);
INSERT INTO "run_resource_budgets" VALUES('01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496',0,1048576,1048576,1048576,4,16,1798665904915,0,0,0,0,64,0,NULL);
INSERT INTO "workflow_signal_waits" VALUES('01a2c8bc-2bd3-77b9-88b2-7dc8c8495cf3','go','go',NULL,NULL,'open',NULL,1798664104939,NULL);
