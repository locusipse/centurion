"""Check the workflow script translator (ADR-0090): the translated Lua for the fixtures, the named list of unsupported
constructs, and, when the centurion binary exists, that translated bundles install and run to completion with the fake
claude. Run with `python3 plugins/centurion/skills/author-workflow/translate/test_js2lua.py`."""
from pathlib import Path
import json
import os
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import js2lua  # noqa: E402

REPO = HERE.parents[4]
LIBRARY = HERE.parent / "library" / "agent-call"
FAKE_CLAUDE = REPO / "src" / "host" / "testdata" / "fake-claude"
CENTURION = Path(os.environ.get("CENTURION_BIN", REPO / "build" / "debug" / "bin" / "centurion"))


def fixture(name):
    return (HERE / "fixtures" / (name + ".js")).read_text(encoding="utf-8")


class TranslationTest(unittest.TestCase):
    def test_review_uses_thunks_and_the_verify_call(self):
        result = js2lua.translate(fixture("review"), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        main = result["files"]["main.lua"]
        self.assertIn('require("centurion.workflow")', main)
        self.assertIn("js_parallel(js_map(concerns, function(c)", main)
        self.assertIn('wf.agent(("Check findings ok-verdict: "', main)
        self.assertIn('wf.phase("Review")', main)
        self.assertIn("local args = json.decode(workflow.input())", main)
        self.assertNotIn("setmetatable", main)  # not available in a bundle
        manifest = json.loads(result["files"]["bundle.json"])
        self.assertEqual(manifest["name"], "example-review-js")
        limits = manifest["grants"][0]["limits"]
        self.assertEqual(sorted(limits), ["efforts", "max_budget_usd", "max_deadline_ms", "models", "repository",
                                          "tools", "vendors"])
        self.assertEqual(limits["models"], ["haiku"])
        self.assertEqual(limits["tools"], ["Glob", "Grep", "Read"])
        self.assertEqual(limits["max_budget_usd"], 1)  # the default covers the calls that name none

    def test_then_becomes_a_post_function_run_on_every_slot(self):
        result = js2lua.translate(fixture("then-parallel"), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        main = result["files"]["main.lua"]
        self.assertIn("function(r)", main)
        self.assertIn("js_or(r, function() return {status = \"incomplete\"} end)", main)

    def test_sequence_loops_and_logs(self):
        result = js2lua.translate(fixture("sequence"), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        main = result["files"]["main.lua"]
        self.assertIn("for _i", main)
        self.assertIn("wf.log(", main)
        manifest = json.loads(result["files"]["bundle.json"])
        self.assertEqual(manifest["grants"][0]["limits"]["tools"], ["Glob", "Grep", "Read"])

    def test_unsupported_constructs_are_named_and_no_bundle_is_written(self):
        result = js2lua.translate(fixture("unsupported"), "unsupported-js", 1, "/abs/repo")
        self.assertFalse(result["ok"])
        constructs = sorted({c for c, _ in result["problems"]})
        for expected in ("unsupported_option:agentType", "global_call:Promise.all", "pipeline", "try_catch",
                         "global_call:Date.now"):
            self.assertIn(expected, constructs)
        self.assertNotIn("files", result)

    def test_unreadable_script_is_an_error_not_a_list(self):
        result = js2lua.translate("const = ;", "x", 1, "/abs/repo")
        self.assertFalse(result["ok"])
        self.assertIn("cannot read the script", result["error"])

    def test_grant_needs_a_repository_when_agents_run(self):
        result = js2lua.translate(fixture("review"), None, 1, None)
        self.assertFalse(result["ok"])
        self.assertIn("--repository", result["error"])

    def test_lua_strings_are_quoted_safely(self):
        self.assertEqual(js2lua.lua_quote('a"b\\c\nd'), '"a\\"b\\\\c\\nd"')
        self.assertEqual(js2lua.lua_name("end"), "u_end")
        self.assertEqual(js2lua.lua_name("wf"), "u_wf")

    def test_the_fixtures_translate_to_the_same_text_each_time(self):
        first = js2lua.translate(fixture("review"), None, 1, "/abs/repo")["files"]["main.lua"]
        second = js2lua.translate(fixture("review"), None, 1, "/abs/repo")["files"]["main.lua"]
        self.assertEqual(first, second)


def names_of(items):
    """The construct names of a `(name, line)` list: `problems` and `meaning_changes` have the same shape."""
    return {name for name, _ in items}


def call_source(options, prompt="Look at the repository."):
    """A one-call script whose only variable is the options object of the call."""
    return ("export const meta = { name: 'probe-js', description: 'probe' }\n"
            f"const note = await agent({prompt!r}, {options})\n"
            "if (!note) throw new Error('no note')\n"
            "return { note }\n")


class ReviewFindingsTest(unittest.TestCase):
    """Bugs found in review of the translator (ADR-0090, sections 3 to 5): recorded as failing tests first, fixed since."""

    def test_a_description_with_a_newline_stays_one_comment_line(self):
        result = js2lua.translate(fixture("inject"), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        lines = result["files"]["main.lua"].split("\n")
        header = lines[:lines.index('local wf = require("centurion.workflow")')]
        self.assertTrue(all(line.startswith("--") for line in header), header)
        self.assertEqual(sum("Harmless text" in line for line in header), 1)
        for line in lines:
            if "os.execute" in line:
                self.assertTrue(line.startswith("--"), line)  # a statement from the description would run

    def test_a_missing_run_binary_fails_the_run_test_when_it_is_required(self):
        environ = dict(os.environ, CENTURION_REQUIRE_RUN="1", CENTURION_BIN=str(HERE / "no-such-centurion"))
        run = subprocess.run([sys.executable, "-m", "unittest", "test_js2lua.RunTest"], cwd=HERE, env=environ,
                             capture_output=True, text=True, check=False)
        self.assertNotEqual(run.returncode, 0, "the run test skipped instead of failing: " + run.stderr)
        self.assertNotIn("skipped", run.stderr)

    def test_a_call_without_a_model_or_an_effort_is_unsupported_without_defaults(self):
        result = js2lua.translate(call_source("{ tools: ['Read'] }"), None, 1, "/abs/repo")
        self.assertFalse(result["ok"], result)
        self.assertLessEqual({"implicit_model", "implicit_effort"}, names_of(result["problems"]))
        self.assertNotIn("files", result)

    def test_a_tool_the_host_refuses_is_unsupported(self):
        result = js2lua.translate(call_source("{ model: 'haiku', effort: 'low', tools: ['Read', 'Bash'] }"), None, 1,
                                  "/abs/repo")
        self.assertFalse(result["ok"], result)
        self.assertIn("unsupported_tool:Bash", names_of(result["problems"]))

    def test_a_call_without_tools_is_a_meaning_change(self):
        result = js2lua.translate(fixture("meaning"), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        self.assertIn("implicit_tools", names_of(result.get("meaning_changes", [])))

    def test_a_prompt_that_asks_for_a_shell_is_a_meaning_change(self):
        result = js2lua.translate(fixture("meaning"), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        self.assertIn("prompt_needs_shell", names_of(result.get("meaning_changes", [])))

    def test_a_prompt_that_names_a_path_outside_the_repository_is_a_meaning_change(self):
        result = js2lua.translate(fixture("meaning"), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        self.assertIn("path_outside_repository", names_of(result.get("meaning_changes", [])))

    def test_another_agents_output_in_a_writing_call_is_a_meaning_change(self):
        result = js2lua.translate(fixture("meaning"), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        self.assertIn("untrusted_input_with_write", names_of(result.get("meaning_changes", [])))

    def test_a_read_agent_result_without_a_check_ends_the_run_through_wf_fail(self):
        source = ("export const meta = { name: 'probe-js', description: 'probe' }\n"
                  "const note = await agent('Summarise.', { model: 'haiku', effort: 'low', tools: ['Read'],\n"
                  "  schema: { type: 'object', required: ['items'], properties: { items: { type: 'array' } } } })\n"
                  "return { count: note.items.length }\n")
        result = js2lua.translate(source, None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        self.assertRegex(result["files"]["main.lua"], r'if note == nil then\s+wf\.fail\("agent_failed"')

    def test_the_review_fixtures_translate(self):
        for name in ("inject", "meaning"):
            result = js2lua.translate(fixture(name), None, 1, "/abs/repo")
            self.assertTrue(result["ok"], (name, result))


def probe(body, options="{ model: 'haiku', effort: 'low', tools: ['Read'] }", head=""):
    """A script with one call of the given options and a body that follows it."""
    return ("export const meta = { name: 'probe-js', description: 'probe' }\n" + head +
            f"const note = await agent('Look at the repository.', {options})\n" + body)


def translate_probe(source, **kwargs):
    return js2lua.translate(source, None, 1, "/abs/repo", **kwargs)


def with_prompt(source, prompt):
    return source.replace("'Look at the repository.'", repr(prompt))


class SafetyTest(unittest.TestCase):
    """Text from the script never enters main.lua unsanitised (ADR-0090 section 3)."""

    def test_construct_names_use_only_the_safe_characters(self):
        hostile = "x\"\n--[[ \u2028 \u00e9 " + "y" * 200
        source = probe("return { note }\n", options="{ model: 'haiku', effort: 'low', tools: ['Read'], " +
                       json.dumps(hostile) + ": 1 }")
        result = translate_probe(source)
        self.assertFalse(result["ok"])
        names = names_of(result["problems"])
        self.assertTrue(any(name.startswith("agent_option:") for name in names), names)
        for name in names:
            self.assertRegex(name, r"^[A-Za-z0-9_:.-]{1,80}$")

    def test_safe_name_replaces_everything_outside_the_set_and_cuts_at_80(self):
        self.assertEqual(js2lua.safe_name("a b\n\"c\u00e9.d-e_f:g"), "a_b__c_.d-e_f:g")
        self.assertEqual(len(js2lua.safe_name("z" * 500)), 80)

    def test_operator_names_are_words(self):
        result = js2lua.translate("const a = 1 | 2\nconst b = a == 1\nreturn { a, b }\n", "x", 1, None)
        self.assertEqual(sorted(names_of(result["problems"])), ["loose_equality", "operator:or"])

    def test_the_header_carries_script_text_as_one_ascii_comment_line(self):
        source = ("export const meta = { name: 'inject-js', description: 'a\\u2028b\\u0085c\\r\\n-- d " + "q" * 300 +
                  "' }\n" + "const note = await agent('x', { model: 'haiku', effort: 'low', tools: ['Read'] })\n"
                  "if (!note) throw new Error('none')\nreturn { note }\n")
        main = translate_probe(source)["files"]["main.lua"]
        lines = main.split("\n")
        header = lines[:lines.index('local wf = require("centurion.workflow")')]
        self.assertTrue(all(line.startswith("--") and line.isascii() and len(line) < 200 for line in header), header)
        self.assertIn("-- workflow script: a b c -- d q", main)

    def test_no_path_enters_main_lua(self):
        result = js2lua.translate(fixture("review"), None, 1, "/abs/repo")
        self.assertNotIn("/abs/repo", result["files"]["main.lua"])
        self.assertIn("/abs/repo", result["files"]["bundle.json"])

    def test_lua_strings_escape_every_byte_outside_printable_ascii(self):
        self.assertEqual(js2lua.lua_quote("caf\u00e9"), '"caf\\195\\169"')
        self.assertEqual(js2lua.lua_quote("\x011"), '"\\0011"')  # a digit after the escape cannot join it
        self.assertEqual(js2lua.lua_quote("a\u2028b"), '"a\\226\\128\\168b"')
        self.assertTrue(js2lua.lua_quote("\x00\x7f\u0085\ud800").isascii())

    def test_a_script_that_cannot_be_read_is_an_error_not_a_crash(self):
        for source in ("const \u00e9 = 1\n", "const a = \u00b2\n", "const a = '\\xZZ'\n", "const a = '\\u12'\n"):
            result = js2lua.translate(source, "x", 1, None)
            self.assertFalse(result["ok"], source)
            self.assertIn("cannot read the script", result["error"])

    def test_a_bundle_name_outside_the_rule_is_an_unsupported_construct(self):
        for bad in ("Has Space", "1starts", "x" * 65, "a\nb", "under_score"):
            result = js2lua.translate(fixture("inject"), bad, 1, "/abs/repo")
            self.assertFalse(result["ok"], bad)
            self.assertIn("invalid_bundle_name", names_of(result["problems"]))
        self.assertTrue(js2lua.translate(fixture("inject"), "a" + "b" * 63, 1, "/abs/repo")["ok"])

    def test_an_odd_number_option_is_reported_not_a_crash(self):
        for number in ("1e999", "0x10"):
            options = f"{{ model: 'haiku', effort: 'low', tools: ['Read'], deadline_ms: {number} }}"
            result = translate_probe(probe("return { note }\n", options=options))
            self.assertFalse(result["ok"], number)


class MeaningTest(unittest.TestCase):
    """The differences of meaning that a translation reports (ADR-0090 section 8)."""

    def test_a_model_or_effort_outside_the_host_rules_is_an_unsupported_construct(self):
        options = "{ model: 'bad model', effort: 'extreme', tools: ['Read'] }"
        result = translate_probe(probe("return { note }\n", options=options))
        self.assertFalse(result["ok"])
        self.assertLessEqual({"invalid_option_value:model", "invalid_option_value:effort"},
                             names_of(result["problems"]))

    def test_a_default_model_and_effort_stand_in_and_are_recorded(self):
        source = probe("if (!note) throw new Error('none')\nreturn { note }\n", options="{ tools: ['Read'] }")
        result = translate_probe(source, default_model="sonnet", default_effort="medium")
        self.assertTrue(result["ok"], result)
        self.assertLessEqual({"default_model:sonnet", "default_effort:medium"}, names_of(result["meaning_changes"]))
        main = result["files"]["main.lua"]
        self.assertIn('model = "sonnet"', main)
        self.assertIn('effort = "medium"', main)
        self.assertIn("default_model:sonnet", main.split("local wf = ")[0])
        limits = json.loads(result["files"]["bundle.json"])["grants"][0]["limits"]
        self.assertEqual((limits["models"], limits["efforts"]), (["sonnet"], ["medium"]))

    def test_a_call_with_no_options_takes_the_defaults_too(self):
        source = ("export const meta = { name: 'probe-js', description: 'probe' }\n"
                  "const note = await agent('Look.')\nif (!note) throw new Error('none')\nreturn { note }\n")
        result = translate_probe(source, default_model="haiku", default_effort="low")
        self.assertTrue(result["ok"], result)
        self.assertIn('wf.agent("Look.", {model = "haiku", effort = "low"})', result["files"]["main.lua"])

    def test_the_command_line_validates_the_defaults(self):
        script = str(HERE / "fixtures" / "meaning.js")
        for flag, value in (("--default-model", "bad model"), ("--default-model", "x" * 65),
                            ("--default-effort", "extreme")):
            self.assertEqual(js2lua.main([script, flag, value, "--repository", "/abs/repo"]), 1, (flag, value))
        with TemporaryDirectory() as out:
            self.assertEqual(js2lua.main([script, "--default-model", "haiku", "--default-effort", "low",
                                          "--repository", "/abs/repo", "--out", out]), 0)

    def test_strict_makes_a_meaning_change_block(self):
        source = probe("if (!note) throw new Error('none')\nreturn { note }\n",
                       options="{ model: 'haiku', effort: 'low' }")
        loose = translate_probe(source)
        self.assertTrue(loose["ok"])
        self.assertIn("implicit_tools", names_of(loose["meaning_changes"]))
        strict = translate_probe(source, strict=True)
        self.assertFalse(strict["ok"])
        self.assertTrue(strict["blocked_by_strict"])
        self.assertNotIn("files", strict)

    def test_the_command_line_reports_meaning_changes_in_text_and_json(self):
        script = str(HERE / "fixtures" / "meaning.js")
        with TemporaryDirectory() as root:
            out = Path(root) / "out"
            self.assertEqual(js2lua.main([script, "--out", str(out), "--repository", "/abs/repo"]), 0)
            self.assertTrue((out / "main.lua").exists())
            strict = Path(root) / "strict"
            self.assertEqual(js2lua.main([script, "--out", str(strict), "--repository", "/abs/repo", "--strict"]), 2)
            self.assertFalse(strict.exists())
            run = subprocess.run([sys.executable, str(HERE / "js2lua.py"), script, "--repository", "/abs/repo",
                                  "--json"], capture_output=True, text=True, check=False)
        self.assertEqual(run.returncode, 0, run.stderr)
        report = json.loads(run.stdout)
        names = {item["construct"] for item in report["meaning_changes"]}
        self.assertLessEqual({"implicit_tools", "prompt_needs_shell", "path_outside_repository",
                              "untrusted_input_with_write"}, names)
        self.assertEqual(report["unsupported"], [])

    def test_the_meaning_names_are_in_the_header_as_comments(self):
        main = translate_probe(fixture("meaning"))["files"]["main.lua"]
        header = main.split("local wf = ")[0]
        for name in ("implicit_tools", "prompt_needs_shell", "path_outside_repository", "untrusted_input_with_write"):
            self.assertIn(name, header)
        self.assertTrue(all(line.startswith("--") for line in header.strip().split("\n")))

    def test_shell_prompts_are_found_and_plain_ones_are_not(self):
        shell = ("Run the tests with npm test", "execute the build script", "Use git diff to see the change",
                 "run `make test`", "$ ls -la", "Use the command line")
        plain = ("Review the correctness of the code.", "Summarise the repository layout.", "Make sure the docs agree.",
                 "Check the tests directory for gaps.", "Describe how git is used here.")
        for prompt in shell:
            result = translate_probe(with_prompt(probe("return { note }\n"), prompt))
            self.assertIn("prompt_needs_shell", names_of(result["meaning_changes"]), prompt)
        for prompt in plain:
            result = translate_probe(with_prompt(probe("return { note }\n"), prompt))
            self.assertNotIn("prompt_needs_shell", names_of(result["meaning_changes"]), prompt)

    def test_paths_outside_the_repository_are_found_and_inside_ones_are_not(self):
        outside = ("Read /etc/hosts", "Read ../secrets/notes.txt", "Read ~/notes", "Read /tmp", "Look in /opt/data/x")
        inside = ("Read /abs/repo/src/main.c", "Read src/main.c", "see https://example.com/a/b/c", "a/b or and/or",
                  "Read ./notes")
        for prompt in outside:
            result = translate_probe(with_prompt(probe("return { note }\n"), prompt))
            self.assertIn("path_outside_repository", names_of(result["meaning_changes"]), prompt)
        for prompt in inside:
            result = translate_probe(with_prompt(probe("return { note }\n"), prompt))
            self.assertNotIn("path_outside_repository", names_of(result["meaning_changes"]), prompt)

    def test_a_prompt_held_in_a_constant_is_read_too(self):
        source = probe("return { note }\n", head="const PROMPT = 'Run the test suite'\n").replace(
            "agent('Look at the repository.'", "agent(PROMPT")
        self.assertIn("prompt_needs_shell", names_of(translate_probe(source)["meaning_changes"]))

    def test_untrusted_output_reaches_a_writing_call_only_when_the_call_can_write(self):
        writer = ("const found = await agent('List.', { model: 'haiku', effort: 'low', tools: ['Read'] })\n"
                  "if (!found) throw new Error('none')\n")
        forms = ["`Apply ${found}`", "'Apply ' + found.items", "'Apply ' + JSON.stringify(found)", "String(found)",
                 "found"]
        for form in forms:
            write = f"await agent({form}, {{ model: 'haiku', effort: 'low', tools: ['Write'] }})\n"
            result = translate_probe(probe(writer + write))
            self.assertIn("untrusted_input_with_write", names_of(result["meaning_changes"]), form)
        near = [("`Apply ${args.x}`", "['Write']"), ("`Apply ${found}`", "['Read']"), ("'Apply the change'", "['Edit']")]
        for form, tools in near:
            call = f"await agent({form}, {{ model: 'haiku', effort: 'low', tools: {tools} }})\n"
            result = translate_probe(probe(writer + call))
            self.assertNotIn("untrusted_input_with_write", names_of(result["meaning_changes"]), (form, tools))

    def test_untrusted_output_is_followed_through_loops_names_and_callbacks(self):
        source = probe(
            "if (!note) throw new Error('none')\nconst parts = []\nfor (const p of note.items) parts.push(p)\n"
            "const joined = parts.join(', ')\nconst items = note.items.map(i => i.name)\n"
            "await agent(`Fix ${joined}`, { model: 'haiku', effort: 'low', tools: ['Edit'] })\n"
            "await parallel(items.map(i => () => agent(`Fix ${i}`, { model: 'haiku', effort: 'low', tools: ['Write'] })))\n"
            "return { note }\n")
        result = translate_probe(source)
        self.assertTrue(result["ok"], result)
        lines = [line for name, line in result["meaning_changes"] if name == "untrusted_input_with_write"]
        self.assertEqual(len(lines), 2, result["meaning_changes"])

    def test_a_writing_call_inside_parallel_is_a_meaning_change(self):
        source = ("export const meta = { name: 'probe-js', description: 'probe' }\n"
                  "const done = await parallel(['a', 'b'].map(x => () => agent(`Edit ${x}`, "
                  "{ model: 'haiku', effort: 'low', tools: ['Edit'] })))\nreturn { done }\n")
        result = translate_probe(source)
        self.assertTrue(result["ok"], result)
        self.assertIn("parallel_write", names_of(result["meaning_changes"]))
        self.assertNotIn("untrusted_input_with_write", names_of(result["meaning_changes"]))

    def test_an_agent_result_the_script_checks_gets_no_added_check(self):
        for check in ("if (!note) throw new Error('none')", "if (note === null) { log('none') }",
                      "const v = note || 'x'", "const v = note ? note.a : 'x'", "if (!(note)) log('none')"):
            result = translate_probe(probe(check + "\nreturn { note }\n"))
            self.assertTrue(result["ok"], (check, result))
            self.assertNotIn("agent_failed", result["files"]["main.lua"], check)
            self.assertNotIn("unchecked_agent_result", names_of(result["meaning_changes"]), check)

    def test_an_unchecked_agent_result_ends_the_run_through_wf_fail(self):
        for body in ("return { count: note.items.length }\n", "return { note }\n", "log(`got ${note}`)\nreturn {}\n",
                     "return {}\n"):
            result = translate_probe(probe(body))
            self.assertTrue(result["ok"], (body, result))
            self.assertRegex(result["files"]["main.lua"], r'if note == nil then\s+wf\.fail\("agent_failed"', body)
            self.assertNotIn("unchecked_agent_result", names_of(result["meaning_changes"]), body)

    def test_a_dropped_or_returned_agent_result_is_checked_on_a_temporary(self):
        for statement in ("await agent('x', { model: 'haiku', effort: 'low', tools: ['Read'] })",
                          "return await agent('x', { model: 'haiku', effort: 'low', tools: ['Read'] })"):
            source = "export const meta = { name: 'probe-js', description: 'probe' }\n" + statement + "\n"
            result = translate_probe(source)
            self.assertTrue(result["ok"], result)
            self.assertRegex(result["files"]["main.lua"], r'if _v\d+ == nil then\s+wf\.fail\("agent_failed"')

    def test_an_agent_result_the_translator_cannot_follow_is_recorded(self):
        source = ("export const meta = { name: 'probe-js', description: 'probe' }\n"
                  "const out = { a: await agent('x', { model: 'haiku', effort: 'low', tools: ['Read'] }) }\n"
                  "const f = () => agent('y', { model: 'haiku', effort: 'low', tools: ['Read'] })\n"
                  "return { out, f }\n")
        result = translate_probe(source)
        self.assertTrue(result["ok"], result)
        self.assertEqual([name for name, _ in result["meaning_changes"]].count("unchecked_agent_result"), 2)

    def test_the_check_is_emitted_for_a_call_in_a_helper_too(self):
        source = ("export const meta = { name: 'probe-js', description: 'probe' }\n"
                  "async function ask(q) {\n"
                  "  const r = await agent(q, { model: 'haiku', effort: 'low', tools: ['Read'] })\n"
                  "  return r.text\n}\nreturn { a: await ask('x') }\n")
        result = translate_probe(source)
        self.assertTrue(result["ok"], result)
        self.assertRegex(result["files"]["main.lua"], r'if r == nil then\s+wf\.fail\("agent_failed"')


class RunTest(unittest.TestCase):
    """Install the translated bundles and run them to completion with the fake claude (ADR-0085 test double).

    Without the built binary the test is skipped, unless CENTURION_REQUIRE_RUN=1: the gate (`make test-all`) sets it, and
    then a missing binary or a missing fake claude is a failure (ADR-0090 section 12)."""

    @classmethod
    def setUpClass(cls):
        missing = [str(path) for path in (CENTURION, FAKE_CLAUDE) if not path.exists()]
        if not missing:
            return
        if os.environ.get("CENTURION_REQUIRE_RUN") == "1":
            raise AssertionError("CENTURION_REQUIRE_RUN=1 and these are missing: " + ", ".join(missing))
        raise unittest.SkipTest("needs the centurion binary and the fake claude: " + ", ".join(missing))

    def centurion(self, database, *args, **env):
        environ = dict(os.environ, CENTURION_CLAUDE=str(FAKE_CLAUDE), **env)
        return subprocess.run([str(CENTURION), "--database", database, *args], capture_output=True, text=True,
                              env=environ, check=False)

    def test_three_translated_bundles_complete(self):
        cases = [("review", '{"focus":"ok-findings"}', "completed"),
                 ("sequence", '{"repos":["alpha","beta"]}', "completed"),
                 ("then-parallel", '{"repos":["alpha","beta"]}', "completed")]
        with TemporaryDirectory() as root:
            root = Path(root)
            repo = (root / "repo")
            repo.mkdir()
            repo = repo.resolve()
            subprocess.run(["git", "-C", str(repo), "init", "-q"], check=True)
            subprocess.run(["git", "-C", str(repo), "commit", "-q", "--allow-empty", "-m", "init"], check=True)
            worktrees = root / "worktrees"
            worktrees.mkdir()
            database = str(root / "centurion.db")
            env = {"CENTURION_WORKTREES": str(worktrees)}
            self.assertEqual(self.centurion(database, "db", "migrate", **env).returncode, 0)
            self.assertEqual(self.centurion(database, "bundle", "install", str(LIBRARY), **env).returncode, 0)
            for name, payload, outcome in cases:
                out = root / ("bundle-" + name)
                result = js2lua.main([str(HERE / "fixtures" / (name + ".js")), "--out", str(out),
                                      "--repository", str(repo), "--name", "fixture-" + name])
                self.assertEqual(result, 0, name)
                installed = self.centurion(database, "bundle", "install", str(out), **env)
                self.assertEqual(installed.returncode, 0, installed.stderr)
                bundle = json.loads((out / "bundle.json").read_text())
                run = self.centurion(database, "run", "start", f"{bundle['name']}@1", "--input", payload, "--wait",
                                     "--timeout", "60", "--local", **env)
                self.assertIn(outcome, run.stdout, name + ": " + run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
