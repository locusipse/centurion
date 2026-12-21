#!/usr/bin/env python3
"""Negative controls for scripts/check-boundary.py: a clean fixture passes, each planted violation is found."""
from pathlib import Path
import importlib.util
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

sys.dont_write_bytecode = True
SCRIPT = Path(__file__).with_name("check-boundary.py")
spec = importlib.util.spec_from_file_location("check_boundary", SCRIPT)
boundary = importlib.util.module_from_spec(spec)
spec.loader.exec_module(boundary)

HOST = '''constexpr auto workflow_module = std::string_view{"centurion.workflow"};
constexpr auto store_source = std::string_view{R"lua(return capability.call("store.put", input))lua"};
auto add() { activity_descriptor{.namespace_ = "centurion", .name_ = "store"}; }
if (grant.capability_ == "store.read") {}
'''
WORKFLOW = '''-- A gate asks a plan question, a comment about a tool, in a comment only.
wf.WORKSPACE_ACTIVITY = "centurion.workspace@1"
wf.GATE_REFERENCE_PREFIX = "centurion gate "
local STEER_SIGNAL = "centurion.steer"
local response = workflow.interact(key, json.encode({ version = 1, type = "question", prompt = wf.GATE_REFERENCE_PREFIX .. key })) -- a plan
'''
CMDS = '''auto sent = signal_send{.name_ = "centurion.steer", .payload_json_ = *payload};
'''
DELIVERY_LIBRARY = '''-- A plan is data, a tool a plan names is a word in a comment only.
local delivery = {}
delivery.PLAN_BUNDLE = "centurion-delivery-plan@1"
delivery.REVIEW_ACTOR = "centurion-delivery-review@1"
return delivery
'''
CONDUCTOR = '''-- A spec gate, a plan gate and a comment about a tool, in comments only.
local COMMIT_ACTIVITY = "centurion.commit@1"
local function run_stage(name, bundle, request)
  local group = "stage-" .. stage_number
  workflow.children(group, { workflow = bundle })
end
local function commit_document() return call("commit.document", COMMIT_ACTIVITY, {}, 3) end
local function record_plan(revision, plan) return record("record-r" .. revision .. ".store", "plan", tostring(revision), plan, "the plan", "") end
local spec = stage("spec", "centurion-delivery-spec@1", {}, {})
local made = stage("plan", "centurion-delivery-plan@1", {}, {})
call("acceptance.r" .. round .. "." .. index, CHECK_ACTIVITY, { name = check.name }, 1)
'''
STORE = '''/// Nothing here attaches the engine's file or calls the engine's migrator.
import centurion.engine.store.sqlite;
'''
SQL = "create table gates (run_id text not null);\n"


def write(root: Path, name: str, text: str) -> None:
    path = root / name
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


def fixture(root: Path) -> None:
    write(root, "src/host/host.cpp", HOST)
    write(root, "lua/workflow.lua", WORKFLOW)
    write(root, "src/cmds/centurion/gates.cpp", CMDS)
    write(root, "lua/delivery.lua", DELIVERY_LIBRARY)
    write(root, "plugins/centurion/delivery/conductor/main.lua", CONDUCTOR)
    write(root, "src/store/store.cpp", STORE)
    write(root, "migrations/0001_gates.up.sql", SQL)


class BoundaryTest(unittest.TestCase):
    def check(self, mutate=None) -> list[str]:
        with TemporaryDirectory() as directory:
            root = Path(directory)
            fixture(root)
            if mutate:
                mutate(root)
            return boundary.check(root)

    def codes(self, mutate) -> set[str]:
        return {line.split("\t")[0] for line in self.check(mutate)}

    def test_clean_fixture_passes(self):
        self.assertEqual(self.check(), [])

    def test_the_checkout_passes(self):
        self.assertEqual(boundary.check(SCRIPT.parent.parent), [])

    def test_store_names_attach(self):
        found = self.check(lambda r: write(r, "migrations/0002_x.up.sql", "attach database 'engine.db' as e;\n"))
        self.assertEqual(len(found), 1)
        self.assertIn("ATTACH", found[0])

    def test_store_names_the_engines_migrator(self):
        found = self.check(lambda r: write(r, "src/store/store.cpp", "auto x = engine::store::migrate(db);\n"))
        self.assertEqual([line.split("\t")[0] for line in found], ["store"])

    def test_store_imports_the_engine_store(self):
        found = self.check(lambda r: write(r, "src/store/store.cpp", "import centurion.engine.store;\n"))
        self.assertEqual([line.split("\t")[0] for line in found], ["store"])

    def test_store_names_an_engine_table(self):
        found = self.check(lambda r: write(r, "migrations/0002_x.up.sql", "select * from workflow_runs;\n"))
        self.assertIn("workflow_runs", found[0])

    def test_activity_name_with_a_forbidden_word(self):
        for word in ("plan", "spec", "comment", "annotation", "model", "prompt", "token", "tool"):
            host = HOST + f'auto x() {{ activity_descriptor{{.namespace_ = "centurion", .name_ = "{word}-reads"}}; }}\n'
            found = self.check(lambda r, host=host: write(r, "src/host/host.cpp", host))
            self.assertEqual(len(found), 1, word)
            self.assertIn(f'contains "{word}"', found[0])

    def test_capability_in_a_lua_source_with_a_forbidden_word(self):
        host = HOST + 'constexpr auto s = std::string_view{R"lua(return capability.call("spec.annotations", input))lua"};\n'
        found = self.check(lambda r: write(r, "src/host/host.cpp", host))
        self.assertEqual({line.split("\t")[0] for line in found}, {"vocabulary"})
        self.assertEqual(len(found), 2)

    def test_a_capability_file_is_scanned(self):
        text = 'export inline constexpr std::string_view capability_name = "tool.run";\n'
        found = self.check(lambda r: write(r, "src/capabilities/extra_capability.cppm", text))
        self.assertIn('"tool"', found[0])
        found = self.check(lambda r: write(r, "src/host/extra_capability.cppm", text))
        self.assertIn('"tool"', found[0])

    def test_the_daemons_capability_files_are_scanned(self):
        text = 'export inline constexpr std::string_view review_capability_name = "comment.review";\n'
        found = self.check(lambda r: write(r, "src/daemon/daemon.cppm", text))
        self.assertIn('"comment"', found[0])
        accepted = 'export inline constexpr std::string_view review_capability_name = "spec.review";\n'
        self.assertEqual(self.check(lambda r: write(r, "src/daemon/daemon.cppm", accepted)), [])

    def test_signal_and_interaction_literals(self):
        workflow = WORKFLOW + 'local s = workflow.receive(key, "centurion.comment", { timeout_ms = 0 })\n'
        found = self.check(lambda r: write(r, "lua/workflow.lua", workflow))
        self.assertIn('"comment"', found[0])
        workflow = WORKFLOW + 'workflow.interact(key, json.encode({ type = "question" }), "plan")\n'
        self.assertIn('"plan"', self.check(lambda r: write(r, "lua/workflow.lua", workflow))[0])

    def test_activity_key_template_with_a_forbidden_word(self):
        for word in ("plan", "spec", "comment", "annotation", "model", "prompt", "token", "tool"):
            template = f'local key = "phase-" .. phase_index .. ".{word}-" .. sequence\n'
            found = self.check(lambda r, template=template: write(r, "lua/workflow.lua", WORKFLOW + template))
            self.assertEqual(len(found), 1, word)
            self.assertIn(f'contains "{word}"', found[0])
        found = self.check(lambda r: write(r, "lua/other.lua", 'local key = "phase-" .. phase_index .. ".spec-" .. sequence\n'))
        self.assertEqual(len(found), 1)
        self.assertIn("lua/other.lua:1", found[0])

    def test_neutral_activity_key_templates_pass(self):
        template = 'local key = "phase-" .. phase_index .. ".document-" .. sequence\n'
        self.assertEqual(self.check(lambda r: write(r, "lua/workflow.lua", WORKFLOW + template)), [])
        comment = '-- the key phase-N.spec-M is a comment\n'
        self.assertEqual(self.check(lambda r: write(r, "lua/workflow.lua", WORKFLOW + comment)), [])

    def test_gate_prefix_constant(self):
        workflow = WORKFLOW + 'wf.OTHER_PREFIX = "[gate token] "\n'
        self.assertIn('"token"', self.check(lambda r: write(r, "lua/workflow.lua", workflow))[0])

    def test_words_in_comments_and_field_names_are_not_registrations(self):
        self.assertEqual(self.check(), [])

    def test_cmds_parses_the_gate_marker(self):
        found = self.check(lambda r: write(r, "src/cmds/centurion/gates.cpp", CMDS + 'auto p = "[gate ";\n'))
        self.assertEqual([line.split("\t")[0] for line in found], ["cmds"])

    def test_cmds_reads_a_signal_payload(self):
        for text in ('auto n = row.payload_json_;\n', 'auto n = field(row, "payload");\n',
                     'if (row.payload_json_ == "{}") {}\n'):
            found = self.check(lambda r, text=text: write(r, "src/cmds/centurion/gates.cpp", CMDS + text))
            self.assertEqual([line.split("\t")[0] for line in found], ["cmds"], text)

    def delivery(self, text: str, path: str = "plugins/centurion/delivery/conductor/main.lua") -> list[str]:
        return self.check(lambda r: write(r, path, text))

    def test_delivery_activity_key_with_a_forbidden_word(self):
        for key in ('"commit.spec"', '"plan-r" .. revision .. ".store"', '"tool." .. n', '"token-" .. n .. ".record"'):
            found = self.delivery(CONDUCTOR + f"local x = call({key}, COMMIT_ACTIVITY, {{}}, 3)\n")
            self.assertEqual(len(found), 1, key)
            self.assertEqual(found[0].split("\t")[0], "delivery", key)

    def test_delivery_record_key_and_try_activity_key(self):
        found = self.delivery(CONDUCTOR + 'local x = record("spec-r" .. n .. ".store", "plan", "1", {}, "x", "")\n')
        self.assertIn('"spec"', found[0])
        found = self.delivery(CONDUCTOR + 'local y = workflow.try_activity("plan.store", STORE_ACTIVITY, "{}", {})\n')
        self.assertIn('"plan"', found[0])

    def test_delivery_child_group_name_with_a_forbidden_word(self):
        found = self.delivery(CONDUCTOR + 'local group = "stage-" .. stage_number .. "-" .. name .. "-plan"\n')
        self.assertIn('"plan"', found[0])
        found = self.delivery(CONDUCTOR + 'workflow.children("stage-spec", { workflow = bundle })\n')
        self.assertIn('"spec"', found[0])

    def test_delivery_bundle_constant_and_bundle_names(self):
        found = self.delivery(DELIVERY_LIBRARY + 'delivery.REVIEW_BUNDLE = "centurion-delivery-comment@1"\n',
                              "lua/delivery.lua")
        self.assertEqual(len(found), 1)
        self.assertIn('"comment"', found[0])
        found = self.delivery(CONDUCTOR + 'local x = stage("tool", "centurion-delivery-tool@1", {}, {})\n')
        self.assertIn('"tool"', found[0])

    def test_the_two_bundle_names_the_owner_has_not_ruled_on_are_accepted(self):
        self.assertEqual(self.check(), [])
        self.assertEqual(self.delivery(CONDUCTOR + 'local s = stage("spec", "centurion-delivery-spec@2", {}, {})\n'), [])

    def test_a_delivery_bundle_manifest_name_is_checked(self):
        found = self.check(lambda r: write(r, "plugins/centurion/delivery/token/bundle.json",
                                           '{"name": "centurion-delivery-token", "version": 1}\n'))
        self.assertIn('"token"', found[0])
        self.assertEqual(self.check(lambda r: write(r, "plugins/centurion/delivery/plan/bundle.json",
                                                    '{"name": "centurion-delivery-plan", "version": 1}\n')), [])

    def test_words_in_a_delivery_comment_or_in_a_record_kind_are_not_keys(self):
        self.assertEqual(self.delivery(CONDUCTOR + '-- call("commit.spec", x)\nlocal k = record("record-r1.store", "plan", "1", {})\n'), [])

    def test_main_exit_codes(self):
        with TemporaryDirectory() as directory:
            root = Path(directory)
            fixture(root)
            run = lambda: subprocess.run([sys.executable, str(SCRIPT), "--root", str(root)], capture_output=True, text=True)
            self.assertEqual(run().returncode, 0)
            write(root, "src/cmds/centurion/gates.cpp", CMDS + 'auto p = "[gate ";\n')
            result = run()
            self.assertEqual(result.returncode, 1)
            self.assertIn("gates.cpp:2", result.stdout)


if __name__ == "__main__":
    unittest.main()
