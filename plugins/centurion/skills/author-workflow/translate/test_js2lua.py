"""Check the workflow script translator: the translated Lua for the fixtures, the named list of unsupported
constructs, and, when the centurion binary exists, that translated bundles install and run to completion with the fake
claude. Run with `python3 plugins/centurion/skills/author-workflow/translate/test_js2lua.py`."""
from pathlib import Path
import contextlib
import hashlib
import io
import json
import os
import re
import shutil
import sqlite3
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import js2lua  # noqa: E402
import trial_list  # noqa: E402

REPO = HERE.parents[4]
LIBRARY = HERE.parent / "library" / "agent-call"
LIBRARY_V3 = HERE.parent / "library" / "agent-call-v3"
FAKE_CLAUDE = REPO / "src" / "host" / "testdata" / "fake-claude"
FAKE_CODEX = REPO / "src" / "host" / "testdata" / "fake-codex"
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
        self.assertIn('js_agent(("Check findings ok-verdict: "', main)
        self.assertIn('wf.phase("Review")', main)
        self.assertIn("local args = json.decode(workflow.input())", main)
        self.assertNotIn("setmetatable", main)  # not available in a bundle
        manifest = json.loads(result["files"]["bundle.json"])
        self.assertEqual(manifest["name"], "example-review-js")
        limits = manifest["needs"][0]["limits"]
        self.assertEqual(sorted(limits), ["efforts", "max_budget_usd", "max_deadline_ms", "models", "repository",
                                          "tools", "vendors"])
        self.assertEqual(limits["vendors"], ["claude"])
        self.assertEqual(limits["models"], {"claude": ["haiku"]})  # keyed by vendor
        self.assertEqual(limits["efforts"], {"claude": ["low"]})
        # The reviewers name no tools and get the file tools; the verify call reads their output and stays read-only.
        self.assertEqual(limits["tools"], ["Edit", "Glob", "Grep", "Read", "Write"])
        self.assertIn('tools = {"Read", "Grep", "Glob"}', main.split("Check findings")[1].split("\n")[0])
        self.assertEqual(limits["max_budget_usd"], 5)  # the run cost ceiling covers the calls that name none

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
        self.assertEqual(manifest["needs"][0]["limits"]["tools"], ["Edit", "Glob", "Grep", "Read", "Write"])

    def test_unsupported_constructs_are_named_and_no_bundle_is_written(self):
        result = js2lua.translate(fixture("unsupported"), "unsupported-js", 1, "/abs/repo")
        self.assertFalse(result["ok"])
        constructs = sorted({c for c, _ in result["problems"]})
        for expected in ("unsupported_option:agentType", "global_call:Promise.all", "pipeline_arity", "try_finally",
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
    """Bugs found in review of the translator: recorded as failing tests first, fixed since."""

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
    """Text from the script never enters main.lua unsanitised."""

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
    """The differences of meaning that a translation reports."""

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
        limits = json.loads(result["files"]["bundle.json"])["needs"][0]["limits"]
        self.assertEqual((limits["models"], limits["efforts"]), ({"claude": ["sonnet"]}, {"claude": ["medium"]}))

    def test_a_call_with_no_options_takes_the_defaults_too(self):
        source = ("export const meta = { name: 'probe-js', description: 'probe' }\n"
                  "const note = await agent('Look.')\nif (!note) throw new Error('none')\nreturn { note }\n")
        result = translate_probe(source, default_model="haiku", default_effort="low")
        self.assertTrue(result["ok"], result)
        self.assertIn('js_agent("Look.", {tools = {"Read", "Grep", "Glob", "Edit", "Write"}, model = "haiku", '
                      'effort = "low", max_budget_usd = 5, deadline_ms = 1500000, on_refusal = "return"})', result["files"]["main.lua"])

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

    def test_a_check_that_comes_after_a_read_of_the_result_does_not_count(self):
        for body in ("log(note.text)\nif (!note) throw new Error('none')\nreturn {}\n",
                     "const t = note.text\nconst v = note || 'x'\nreturn { t, v }\n",
                     "return { n: note.items.length, ok: note ? true : false }\n"):
            result = translate_probe(probe(body))
            self.assertTrue(result["ok"], (body, result))
            self.assertRegex(result["files"]["main.lua"], r'if note == nil then\s+wf\.fail\("agent_failed"', body)

    def test_a_check_before_the_first_read_of_the_result_counts(self):
        for body in ("if (!note) throw new Error('none')\nlog(note.text)\nreturn {}\n",
                     "const t = note ? note.text : 'x'\nreturn { t }\n",
                     "const t = note && note.text\nreturn { t }\n"):
            result = translate_probe(probe(body))
            self.assertTrue(result["ok"], (body, result))
            self.assertNotIn("agent_failed", result["files"]["main.lua"], body)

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


def script(body, head=""):
    """A script with the given body and no agent call, unless the body makes one."""
    return "export const meta = { name: 'probe-js', description: 'probe' }\n" + head + body


def translate_script(body, head="", **kwargs):
    return js2lua.translate(script(body, head), None, 1, "/abs/repo", **kwargs)


def main_of(body, head="", **kwargs):
    result = translate_script(body, head, **kwargs)
    assert result["ok"], result
    return result["files"]["main.lua"]


class ArrayConstructTest(unittest.TestCase):
    """Array spread, flatMap, sorting and Object.keys and entries."""

    def test_array_spread_joins_runs_and_spread_parts_in_order(self):
        main = main_of("const a = [1, 2]\nconst b = [0, ...a, 3, ...a]\nreturn { b }\n")
        self.assertIn("js_spread({{run = {0}}, {spread = a}, {run = {3}}, {spread = a}})", main)
        self.assertNotIn("array_spread", names_of(translate_script("const a = [1]\nreturn { b: [...a] }\n")["problems"]))

    def test_the_spreads_that_stay_unsupported_are_still_named(self):
        for body, construct in (("const a = [1]\nreturn { n: Math.max(...a) }\n", "spread_argument"),
                                ("const a = [1]\nfunction f([x]) { return x }\nreturn { v: f(a) }\n", "array_destructuring"),
                                ("const a = [1, , 2]\nreturn { a }\n", "array_hole")):
            result = translate_script(body)
            self.assertFalse(result["ok"], body)
            self.assertIn(construct, names_of(result["problems"]), body)

    def test_a_spread_item_is_not_a_parallel_thunk(self):
        result = translate_script("const thunks = []\nconst r = await parallel([...thunks])\nreturn { r }\n")
        self.assertIn("parallel_item_not_thunk", names_of(result["problems"]))

    def test_an_array_literal_with_an_item_that_may_be_missing_is_sized(self):
        """A table with a hole at the front has no length in Lua and `js_is_array` would take it for an object."""
        main = main_of("const xs = [args.a, 1]\nconst ys = [null, 1]\nconst zs = [1, 2]\nconst ws = [...xs, args.b]\n"
                       "return { xs, ys, zs, ws, f: xs.flatMap(x => [x, args.c]), s: [args.a, 'b'].sort() }\n")
        self.assertIn("xs = js_sized({args.a, 1}, 2)", main)
        self.assertIn("ys = js_sized({nil, 1}, 2)", main)
        self.assertIn("zs = {1, 2}", main)  # known values need no size
        self.assertIn("{run = js_sized({args.b}, 1)}", main)
        self.assertIn("js_sized({x, args.c}, 2)", main)
        self.assertIn("js_sort(js_sized({args.a, \"b\"}, 2))", main)

    def test_a_set_over_an_item_that_may_be_missing_is_checked_when_the_run_has_it(self):
        main = main_of("const s = new Set([args.a, 1])\nreturn { n: s.size }\n")
        self.assertIn("js_set_new(js_sized({args.a, 1}, 2))", main)

    def test_flat_map_flattens_one_level_of_arrays(self):
        main = main_of("const xs = [[1], [2, 3]]\nreturn { n: xs.flatMap(x => x) }\n")
        self.assertIn("js_flatMap(xs, function(x)", main)
        self.assertIn("local function js_is_array", main)
        result = translate_script("const xs = [1]\nreturn { n: xs.flat() }\n")
        self.assertIn("method:flat", names_of(result["problems"]))
        result = translate_script("const xs = [1]\nreturn { n: xs.flatMap(x => x, 1) }\n")
        self.assertIn("method:flatMap", names_of(result["problems"]))

    def test_sort_without_a_comparator_records_string_order_unless_the_values_are_ascii(self):
        result = translate_script("const xs = args.words\nreturn { s: xs.sort() }\n")
        self.assertTrue(result["ok"], result)
        self.assertIn("js_sort(xs)", result["files"]["main.lua"])
        self.assertIn("string_order", names_of(result["meaning_changes"]))
        for literal in ("['b', 'a']", "[10, 9, 1]", "['b', 2]"):
            result = translate_script(f"return {{ s: {literal}.sort() }}\n")
            self.assertTrue(result["ok"], result)
            self.assertNotIn("string_order", names_of(result["meaning_changes"]), literal)
        result = translate_script("return { s: ['b', '\\u00e9'].sort() }\n")
        self.assertIn("string_order", names_of(result["meaning_changes"]))

    def test_sort_with_a_comparator_is_unsupported(self):
        result = translate_script("const xs = [3, 1]\nreturn { s: xs.sort((a, b) => a - b) }\n")
        self.assertFalse(result["ok"])
        self.assertIn("method:sort", names_of(result["problems"]))

    def test_object_keys_and_entries_record_key_order(self):
        for call in ("Object.keys(o)", "Object.entries(o)"):
            result = translate_script(f"const o = {{ b: 1, a: 2 }}\nreturn {{ r: {call} }}\n")
            self.assertTrue(result["ok"], result)
            self.assertIn("key_order", names_of(result["meaning_changes"]), call)
        for call in ("Object.values(o)", "Object.keys(o, 1)", "Object.assign(o, o)"):
            result = translate_script(f"const o = {{ b: 1 }}\nreturn {{ r: {call} }}\n")
            self.assertFalse(result["ok"], call)
            self.assertTrue(any(name.startswith("global_call:Object.") for name in names_of(result["problems"])), call)


class StringifyTest(unittest.TestCase):
    """JSON.stringify with an indent."""

    def test_every_stringify_records_json_format(self):
        for call, helper in (("JSON.stringify(o)", "js_stringify(o)"), ("JSON.stringify(o, null, 2)", "js_stringify(o, 2)"),
                             ("JSON.stringify(o, undefined, '\\t')", 'js_stringify(o, "\\t")'),
                             ("JSON.stringify(o, null)", "js_stringify(o)")):
            result = translate_script(f"const o = {{ a: [] }}\nreturn {{ text: {call} }}\n")
            self.assertTrue(result["ok"], (call, result))
            self.assertIn(helper, result["files"]["main.lua"], call)
            self.assertIn("json_format", names_of(result["meaning_changes"]), call)

    def test_a_replacer_and_a_fourth_argument_are_unsupported(self):
        for call, construct in (("JSON.stringify(o, ['a'])", "json_replacer"),
                                ("JSON.stringify(o, (k, v) => v, 2)", "json_replacer"),
                                ("JSON.stringify(o, null, 2, 3)", "global_call:JSON.stringify"),
                                ("JSON.stringify()", "global_call:JSON.stringify")):
            result = translate_script(f"const o = {{ a: 1 }}\nreturn {{ text: {call} }}\n")
            self.assertFalse(result["ok"], call)
            self.assertIn(construct, names_of(result["problems"]), call)

    def test_stringify_keeps_the_untrusted_input_check(self):
        source = probe("if (!note) throw new Error('none')\n"
                       "await agent(`Apply ${JSON.stringify(note, null, 2)}`, "
                       "{ model: 'haiku', effort: 'low', tools: ['Write'] })\nreturn { note }\n")
        self.assertIn("untrusted_input_with_write", names_of(translate_probe(source)["meaning_changes"]))


class SetTest(unittest.TestCase):
    """`new Set` over strings, numbers and booleans, read through a spread, for-of, `.size`, `.has` and `.add`."""

    def test_the_set_shapes_translate(self):
        main = main_of("const s = new Set(['a', 'b', 'a'])\ns.add('c')\n"
                       "const list = [...s]\nlet n = 0\nfor (const x of s) { n += 1 }\n"
                       "return { size: s.size, has: s.has('a'), list, n, copy: [...new Set(list)], "
                       "lone: new Set(list).size }\n")
        self.assertIn('s = js_set_new({"a", "b", "a"})', main)
        self.assertIn('js_set_add(s, "c")', main)
        self.assertIn("js_len(s)", main)
        self.assertIn('js_includes(s, "a")', main)
        self.assertIn("{spread = s}", main)
        self.assertIn("{spread = js_set_new(list)}", main)
        self.assertIn("js_len(js_set_new(list))", main)

    def test_an_empty_set_and_a_set_of_a_set(self):
        main = main_of("const a = new Set()\nconst b = new Set(a)\nb.add(1)\nreturn { n: b.size }\n")
        self.assertIn("a = js_set_new()", main)
        self.assertIn("b = js_set_new(a)", main)

    def test_a_set_of_objects_arrays_or_functions_is_reported(self):
        for source in ("new Set([{ a: 1 }])", "new Set([[1], [2]])", "new Set([() => 1])",
                       "new Set(xs.map(x => ({ id: x })))", "new Set(xs.map(x => [x]).filter(Boolean))",
                       "new Set([1, { a: 1 }])"):
            result = translate_script(f"const xs = args.xs\nconst s = {source}\nreturn {{ n: s.size }}\n")
            self.assertFalse(result["ok"], source)
            self.assertIn("set_of_non_primitive", names_of(result["problems"]), source)

    def test_a_source_of_unknown_values_is_checked_when_the_run_has_it(self):
        main = main_of("const xs = args.xs\nconst s = new Set(xs.map(x => x.id))\nreturn { n: s.size }\n")
        self.assertIn("js_set_new(js_map(xs", main)
        self.assertIn('wf.fail("set_of_non_primitive"', main)

    def test_a_set_that_leaves_the_shapes_above_is_reported_as_a_value(self):
        for use in ("return { s }\n", "return { n: JSON.stringify(s) }\n", "const t = s\nreturn { t }\n",
                    "s = [1]\nreturn { n: 1 }\n"):
            result = translate_script("let s = new Set([1])\n" + use)
            self.assertFalse(result["ok"], use)
            self.assertIn("set_used_as_value", names_of(result["problems"]), use)
        result = translate_script("return { s: new Set([1]) }\n")
        self.assertIn("set_used_as_value", names_of(result["problems"]))

    def test_other_set_methods_and_arities_are_reported(self):
        for method in ("delete(1)", "clear()", "map(x => x)", "forEach(x => x)"):
            result = translate_script(f"const s = new Set([1])\ns.{method}\nreturn {{ n: s.size }}\n")
            self.assertIn("set_method:" + method.split("(")[0], names_of(result["problems"]), method)
        result = translate_script("const s = new Set([1], [2])\nreturn { n: 1 }\n")
        self.assertIn("new_expression", names_of(result["problems"]))
        for source in ("new Map()", "new Date()", "new WeakSet()"):
            result = translate_script(f"const m = {source}\nreturn {{ m }}\n")
            self.assertIn("new_expression", names_of(result["problems"]), source)

    def test_a_name_that_is_not_the_set_keeps_its_own_meaning(self):
        main = main_of("const s = new Set([1])\nconst f = s => s.size\nreturn { n: [{ size: 3 }].map(f), m: s.size }\n")
        self.assertIn("function(s)\n  return s.size", main)
        main = main_of("const s = new Set([1])\nfunction g(s) { return s.has }\nreturn { m: s.size }\n")
        self.assertNotIn("set_used_as_value", main)


TRY_AGENT = "{ model: 'haiku', effort: 'low', tools: ['Read'] }"


def try_script(attempt="x = await agent('Look.', " + TRY_AGENT + ")", handler="x = 'none'", head="let x = null\n",
               catch="catch (e)", tail="return { x }\n", finally_=""):
    return translate_script(head + "try {\n  " + attempt + "\n} " + catch + " {\n  " + handler + "\n}" + finally_ +
                            "\n" + tail)


class TryFallbackTest(unittest.TestCase):
    """The one `try` that translates, and its near misses."""

    def test_the_fallback_assigns_the_result_and_then_the_default(self):
        for catch in ("catch (e)", "catch"):
            result = try_script(catch=catch)
            self.assertTrue(result["ok"], (catch, result))
            main = result["files"]["main.lua"]
            self.assertRegex(main, r'x = js_agent\("Look\.", .*\)\nif x == nil then\n  x = "none"\nend', catch)
            self.assertIn("try_fallback", names_of(result["meaning_changes"]))
            self.assertNotIn("agent_failed", main)
            self.assertNotIn("unchecked_agent_result", names_of(result["meaning_changes"]))

    def test_the_fallback_value_may_be_any_expression_without_a_call_to_the_agent(self):
        for handler in ("x = null", "x = []", "x = { status: 'incomplete', n: args.n }", "x = `none ${args.n}`"):
            self.assertTrue(try_script(handler=handler)["ok"], handler)

    def test_a_catch_that_names_the_error_but_never_reads_it_is_the_same_shape(self):
        self.assertTrue(try_script(catch="catch (error)", handler="x = 'none'")["ok"])

    def test_the_fallback_works_in_a_helper_a_loop_and_after_a_phase(self):
        main = main_of("async function ask(q) {\n  let r = null\n  try {\n    r = await agent(q, " + TRY_AGENT +
                       ")\n  } catch (e) {\n    r = ''\n  }\n  return r\n}\nconst out = []\n"
                       "for (const q of ['a', 'b']) { out.push(await ask(q)) }\nreturn { out }\n")
        self.assertIn("if r == nil then\n    r = \"\"\n  end", main)

    def test_near_misses_are_general_tries(self):
        cases = {
            "a catch that reads the error": dict(handler="x = String(e)"),
            "a catch that reads the error in a template": dict(handler="x = `failed: ${e.message}`"),
            "a catch that assigns another name": dict(handler="y = 'none'", head="let x = null\nlet y = null\n"),
            "a catch of two statements": dict(handler="log('failed')\n  x = 'none'"),
            "a catch of one call": dict(handler="log('failed')"),
            "a catch that calls the agent again": dict(handler="x = await agent('Again.', " + TRY_AGENT + ")"),
            "a catch that compounds": dict(handler="x += 'none'"),
            "a try of two statements": dict(attempt="log('start')\n  x = await agent('Look.', " + TRY_AGENT + ")"),
            "a try that declares": dict(attempt="const x2 = await agent('Look.', " + TRY_AGENT + ")"),
            "a try that does not call the agent": dict(attempt="x = args.value"),
            "a try that wraps the call in an expression": dict(attempt="x = [await agent('Look.', " + TRY_AGENT + ")]"),
            "a compound assignment in the try": dict(attempt="x += await agent('Look.', " + TRY_AGENT + ")"),
        }
        for label, kwargs in cases.items():
            result = try_script(**kwargs)
            self.assertTrue(result["ok"], (label, result))
            self.assertIn("catch_narrower", names_of(result["meaning_changes"]), label)
            self.assertNotIn("try_fallback", names_of(result["meaning_changes"]), label)
            self.assertIn("pcall(function()", result["files"]["main.lua"], label)

    def test_a_finally_a_destructured_binding_and_an_undeclared_name_stay_unsupported(self):
        cases = {
            "try_finally": dict(finally_=" finally {\n  log('done')\n}"),
            "catch_binding_pattern": dict(catch="catch ({ message })", handler="x = 'none'"),
            "assignment_to_undeclared:x": dict(head=""),
        }
        for construct, kwargs in cases.items():
            result = try_script(**kwargs)
            self.assertFalse(result["ok"], construct)
            self.assertIn(construct, names_of(result["problems"]), construct)
        result = translate_script("let x = null\ntry { x = await agent('Look.', " + TRY_AGENT + ") } "
                                  "finally { log('done') }\nreturn { x }\n")
        self.assertIn("try_finally", names_of(result["problems"]))

    def test_a_catch_over_an_empty_block_and_a_shadowed_agent_are_general_tries(self):
        for source in ("let x = null\ntry { x = await agent('Look.', " + TRY_AGENT + ") } catch (e) { }\n",
                       "const agent = async q => q\nlet x = null\ntry { x = await agent('a') } "
                       "catch (e) { x = 'none' }\n"):
            result = translate_script(source + "return { x }\n")
            self.assertTrue(result["ok"], (source, result))
            self.assertIn("catch_narrower", names_of(result["meaning_changes"]), source)


# A stand-in for the host's `json` and `wf`, to run a translated main.lua under the plain `lua` binary. The encoder
# mimics the host's: it ignores js_lengths (a table counts as an array by its border), and it refuses a table with a
# hole in it, as the host does.
LUA_HARNESS = r"""
local arrays = setmetatable({}, { __mode = "k" })
local json = {}
function json.array(t) arrays[t] = true; return t end
function json.decode(_) return {} end
local function escape(s)
  return (s:gsub('[%c"\\]', function(c) return string.format("\\u%04x", c:byte()) end))
end
function json.encode(v)
  local t = type(v)
  if v == nil then return "null" end
  if t == "string" then return '"' .. escape(v) .. '"' end
  if t == "number" then return math.type(v) == "integer" and tostring(v) or string.format("%.14g", v) end
  if t == "boolean" then return tostring(v) end
  if t ~= "table" then error("json.encode: unsupported " .. t) end
  local count = 0
  for _ in pairs(v) do count = count + 1 end
  if count == 0 then return arrays[v] and "[]" or "{}" end
  if #v == count then
    local parts = {}
    for i = 1, #v do parts[i] = json.encode(v[i]) end
    return "[" .. table.concat(parts, ",") .. "]"
  end
  local keys = {}
  for k in pairs(v) do
    if type(k) ~= "string" then error("json.encode: a table with a hole in it") end
    keys[#keys + 1] = k
  end
  table.sort(keys)
  local parts = {}
  for i, k in ipairs(keys) do parts[i] = json.encode(k) .. ":" .. json.encode(v[k]) end
  return "{" .. table.concat(parts, ",") .. "}"
end
_G.json = json
_G.workflow = { input = function() return "{}" end }
local result
package.preload["centurion.workflow"] = function()
  return {
    finish = function(v) result = v; return v end,
    fail = function(code, message) error({ fail = code }, 0) end,
  }
end
local ok, err = pcall(dofile, arg[1])
if not ok then
  if type(err) == "table" then print("FAIL " .. err.fail) else print("ERROR " .. tostring(err)) end
  os.exit(0)
end
local keys = {}
for k in pairs(result or {}) do keys[#keys + 1] = k end
table.sort(keys)
for _, k in ipairs(keys) do
  local v = result[k]
  if type(v) == "string" then v = '"' .. v:gsub("[\\\\\"]", "\\%0"):gsub("\n", "\\n") .. '"' else v = tostring(v) end
  print(k .. " " .. v)
end
"""


class VendorTest(unittest.TestCase):
    """The vendor of a call, `--default-vendor` and `--command-prefix`."""

    def limits(self, result):
        self.assertTrue(result["ok"], result)
        return json.loads(result["files"]["bundle.json"])["needs"][0]["limits"]

    def test_a_literal_codex_vendor_is_carried_and_keys_the_grant_by_vendor(self):
        result = js2lua.translate(fixture("vendors"), None, 1, "/abs/repo", command_prefixes=[["make", "test"]])
        limits = self.limits(result)
        self.assertEqual(limits["vendors"], ["claude", "codex"])
        self.assertEqual(limits["models"], {"claude": ["haiku"], "codex": ["gpt-6.2-astra"]})
        self.assertEqual(limits["efforts"], {"claude": ["low"], "codex": ["high"]})
        self.assertEqual(limits["max_budget_usd"], 0.5)  # Claude's calls only
        self.assertIn('vendor = "codex"', result["files"]["main.lua"])
        self.assertIn(("vendor:codex", 6), result["meaning_changes"])
        self.assertNotIn("vendor:codex", [name for name, line in result["meaning_changes"] if line == 3])

    def test_a_script_of_codex_calls_only_grants_no_budget(self):
        source = call_source("{ vendor: 'codex', model: 'gpt-6.2-astra', effort: 'high', tools: ['Read'] }")
        limits = self.limits(translate_probe(source))
        self.assertEqual(limits["vendors"], ["codex"])
        self.assertEqual(limits["models"], {"codex": ["gpt-6.2-astra"]})
        self.assertNotIn("max_budget_usd", limits)
        self.assertNotIn("commands", limits)

    def test_a_literal_claude_vendor_is_carried_and_is_no_meaning_change(self):
        result = translate_probe(call_source("{ vendor: 'claude', model: 'haiku', effort: 'low', tools: ['Read'] }"))
        self.assertEqual(self.limits(result)["vendors"], ["claude"])
        self.assertIn('vendor = "claude"', result["files"]["main.lua"])
        self.assertNotIn("vendor:codex", names_of(result["meaning_changes"]))

    def test_the_default_vendor_stands_in_for_every_call_that_names_none(self):
        source = call_source("{ model: 'gpt-6.2-astra', effort: 'high', tools: ['Read'] }")
        result = translate_probe(source, default_vendor="codex")
        limits = self.limits(result)
        self.assertEqual(limits["vendors"], ["codex"])
        self.assertIn('vendor = "codex"', result["files"]["main.lua"])
        self.assertIn("vendor:codex", names_of(result["meaning_changes"]))
        # A call that names its vendor keeps it.
        result = translate_probe(call_source("{ vendor: 'claude', model: 'haiku', effort: 'low', tools: ['Read'] }"),
                                 default_vendor="codex")
        self.assertEqual(self.limits(result)["vendors"], ["claude"])

    def test_without_a_default_vendor_a_call_runs_on_claude_as_before(self):
        result = translate_probe(call_source("{ model: 'haiku', effort: 'low', tools: ['Read'] }"))
        self.assertEqual(self.limits(result)["vendors"], ["claude"])
        self.assertNotIn("vendor", result["files"]["main.lua"].split("js_agent(")[1].split("\n")[0])

    def test_a_vendor_that_is_not_a_literal_or_not_known_is_reported(self):
        result = translate_probe(call_source("{ vendor: args.vendor, model: 'haiku', effort: 'low', tools: ['Read'] }"))
        self.assertIn("dynamic_option:vendor", names_of(result["problems"]))
        result = translate_probe(call_source("{ vendor: 'gemini', model: 'haiku', effort: 'low', tools: ['Read'] }"))
        self.assertIn("invalid_option_value:vendor", names_of(result["problems"]))

    def test_a_codex_call_with_a_budget_is_an_invalid_option_value(self):
        source = call_source("{ vendor: 'codex', model: 'gpt-6.2-astra', effort: 'high', tools: ['Read'], "
                             "max_budget_usd: 1 }")
        result = translate_probe(source)
        self.assertFalse(result["ok"], result)
        self.assertIn("invalid_option_value:max_budget_usd", names_of(result["problems"]))

    def test_bash_without_a_command_prefix_stays_unsupported_for_either_vendor(self):
        for vendor in ("claude", "codex"):
            source = call_source(f"{{ vendor: '{vendor}', model: 'm1', effort: 'low', tools: ['Read', 'Bash'] }}")
            result = translate_probe(source)
            self.assertFalse(result["ok"], vendor)
            self.assertIn("unsupported_tool:Bash", names_of(result["problems"]), vendor)

    def test_bash_with_a_command_prefix_becomes_commands_under_the_claude_grant(self):
        source = call_source("{ model: 'haiku', effort: 'low', tools: ['Read', 'Edit', 'Bash'] }",
                             prompt="Fix it, then run make test.")
        result = translate_probe(source, command_prefixes=[["make", "test"], ["git", "diff"]])
        limits = self.limits(result)
        self.assertEqual(limits["commands"], {"claude": {"prefixes": [["make", "test"], ["git", "diff"]]}})
        self.assertEqual(limits["tools"], ["Edit", "Read"])  # Bash is commands, not a tool
        main = result["files"]["main.lua"]
        self.assertIn("commands = true", main)
        self.assertNotIn('"Bash"', main)
        names = names_of(result["meaning_changes"])
        self.assertIn("commands_prefixes", names)
        self.assertNotIn("prompt_needs_shell", names)  # the call can run commands

    def test_a_call_whose_only_tool_is_bash_gets_the_read_only_set_and_commands(self):
        source = call_source("{ model: 'haiku', effort: 'low', tools: ['Bash'] }")
        result = translate_probe(source, command_prefixes=[["make", "test"]])
        limits = self.limits(result)
        self.assertEqual(limits["tools"], ["Glob", "Grep", "Read"])
        self.assertNotIn("tools =", result["files"]["main.lua"].split("js_agent(")[1].split("\n")[0])

    def test_a_codex_call_with_bash_gets_commands_any_in_sandbox(self):
        source = call_source("{ vendor: 'codex', model: 'gpt-6.2-astra', effort: 'high', tools: ['Read', 'Bash'] }")
        result = translate_probe(source, command_prefixes=[["make", "test"]])
        limits = self.limits(result)
        self.assertEqual(limits["commands"], {"codex": {"any_in_sandbox": True}})
        self.assertIn("commands = true", result["files"]["main.lua"])
        self.assertLessEqual({"vendor:codex", "commands_prefixes"}, names_of(result["meaning_changes"]))

    def test_a_codex_call_that_can_edit_needs_the_codex_commands_grant(self):
        source = call_source("{ vendor: 'codex', model: 'gpt-6.2-astra', effort: 'high', tools: ['Read', 'Edit'] }")
        limits = self.limits(translate_probe(source))
        self.assertEqual(limits["commands"], {"codex": {"any_in_sandbox": True}})

    def test_parallel_write_covers_commands_and_a_codex_item_that_can_write(self):
        def parallel_of(options):
            return ("export const meta = { name: 'probe-js', description: 'probe' }\n"
                    f"const out = await parallel([() => agent('Look.', {options})])\n"
                    "return { out }\n")
        commands = parallel_of("{ model: 'haiku', effort: 'low', tools: ['Read', 'Bash'] }")
        result = translate_probe(commands, command_prefixes=[["make", "test"]])
        self.assertIn("parallel_write", names_of(result["meaning_changes"]))
        codex = parallel_of("{ vendor: 'codex', model: 'gpt-6.2-astra', effort: 'high', tools: ['Read', 'Edit'] }")
        self.assertIn("parallel_write", names_of(translate_probe(codex)["meaning_changes"]))
        reader = parallel_of("{ vendor: 'codex', model: 'gpt-6.2-astra', effort: 'high', tools: ['Read'] }")
        self.assertNotIn("parallel_write", names_of(translate_probe(reader)["meaning_changes"]))

    def test_a_codex_call_with_no_tools_is_implicit_tools(self):
        source = call_source("{ vendor: 'codex', model: 'gpt-6.2-astra', effort: 'high' }")
        self.assertIn("implicit_tools", names_of(translate_probe(source)["meaning_changes"]))

    def test_a_codex_call_without_commands_that_asks_for_the_tests_is_prompt_needs_shell(self):
        source = call_source("{ vendor: 'codex', model: 'gpt-6.2-astra', effort: 'high', tools: ['Read'] }",
                             prompt="Run the tests and report.")
        self.assertIn("prompt_needs_shell", names_of(translate_probe(source)["meaning_changes"]))

    def test_the_command_line_validates_the_vendor_and_the_prefixes(self):
        script = str(HERE / "fixtures" / "vendors.js")
        bad = [["--default-vendor", "gemini"], ["--command-prefix", "make; rm"], ["--command-prefix", ""],
               ["--command-prefix", "a b c d e f g h i"], ["--command-prefix", "x" * 129],
               ["--command-prefix", "ls *"]]
        bad.append([arg for i in range(33) for arg in ("--command-prefix", f"tool{i}")])
        for flags in bad:
            self.assertEqual(js2lua.main([script, *flags, "--repository", "/abs/repo"]), 1, flags[:2])
        with TemporaryDirectory() as out:
            self.assertEqual(js2lua.main([script, "--command-prefix", "make test", "--command-prefix", "make test",
                                          "--default-vendor", "claude", "--repository", "/abs/repo", "--out", out]),
                             0)
            limits = json.loads((Path(out) / "bundle.json").read_text())["needs"][0]["limits"]
            self.assertEqual(limits["commands"]["claude"], {"prefixes": [["make", "test"]]})  # repeats collapse


class CatalogueTest(unittest.TestCase):
    """`--catalogue DIR`: a line per script, the totals per construct, the same output twice, nothing installed."""

    def make_catalogue(self, root):
        root = Path(root)
        (root / "nested" / "deeper").mkdir(parents=True)
        shutil.copy(HERE / "fixtures" / "review.js", root / "b-review.js")
        shutil.copy(HERE / "fixtures" / "unsupported.js", root / "nested" / "a-unsupported.js")
        shutil.copy(HERE / "fixtures" / "sequence.js", root / "nested" / "deeper" / "c-sequence.js")
        (root / "d-broken.js").write_text("const = ;\n", encoding="utf-8")
        (root / "notes.txt").write_text("not a script\n", encoding="utf-8")
        return root

    def run_catalogue(self, *args):
        run = subprocess.run([sys.executable, str(HERE / "js2lua.py"), *args], capture_output=True, text=True,
                             check=False)
        return run.returncode, run.stdout

    def test_each_script_has_a_line_and_the_totals_count_the_constructs(self):
        with TemporaryDirectory() as root:
            root = self.make_catalogue(root)
            code, out = self.run_catalogue("--catalogue", str(root), "--default-model", "haiku",
                                           "--default-effort", "low")
        self.assertEqual(code, 0, out)
        lines = out.splitlines()
        self.assertEqual(lines[0], "b-review.js: translated")
        self.assertTrue(lines[1].startswith("d-broken.js: error: cannot read the script"), lines[1])
        self.assertTrue(lines[2].startswith("nested/a-unsupported.js: unsupported: "), lines[2])
        self.assertIn("try_finally", lines[2])
        self.assertEqual(lines[3], "nested/deeper/c-sequence.js: translated")
        self.assertEqual(lines[4], "total: 4 files, 2 translated, 1 unsupported, 1 with an error")
        self.assertIn("construct try_finally: 1 entries in 1 files", lines)
        self.assertTrue(any(line.startswith("meaning change implicit_tools: ") for line in lines))
        self.assertNotIn("notes.txt", out)

    def test_a_second_run_over_the_same_directory_prints_the_same(self):
        with TemporaryDirectory() as root:
            root = self.make_catalogue(root)
            first = self.run_catalogue("--catalogue", str(root))
            second = self.run_catalogue("--catalogue", str(root))
            as_json = self.run_catalogue("--catalogue", str(root), "--json")
        self.assertEqual(first, second)
        self.assertEqual(first[0], 0)
        # Without the defaults a call that names no model or effort is unsupported.
        self.assertIn("total: 4 files, 2 translated, 1 unsupported, 1 with an error", first[1])
        report = json.loads(as_json[1])
        self.assertEqual(report["totals"], {"files": 4, "translated": 2, "unsupported": 1, "error": 1})
        self.assertEqual([entry["script"] for entry in report["files"]],
                         ["b-review.js", "d-broken.js", "nested/a-unsupported.js", "nested/deeper/c-sequence.js"])
        self.assertEqual(report["constructs"][0]["name"], "implicit_effort")

    def test_the_catalogue_installs_nothing_and_leaves_the_directory_as_it_was(self):
        with TemporaryDirectory() as root:
            root = self.make_catalogue(root)
            before = sorted(path.relative_to(root).as_posix() for path in root.rglob("*"))
            code, _ = self.run_catalogue("--catalogue", str(root), "--default-model", "haiku",
                                         "--default-effort", "low")
            after = sorted(path.relative_to(root).as_posix() for path in root.rglob("*"))
        self.assertEqual(code, 0)
        self.assertEqual(before, after)

    def test_a_missing_directory_or_a_script_beside_it_is_an_error(self):
        with TemporaryDirectory() as root:
            self.assertEqual(self.run_catalogue("--catalogue", str(Path(root) / "missing"))[0], 1)
            self.assertEqual(self.run_catalogue("--catalogue", root, str(HERE / "fixtures" / "review.js"))[0], 1)
            self.assertEqual(self.run_catalogue("--catalogue", root, "--out", root)[0], 1)
        self.assertEqual(self.run_catalogue()[0], 1)


class ImplicitToolsTest(unittest.TestCase):
    """A call that names no tools: the file tools, commands under the operator's prefixes, and the read-only set for a
    call that carries another agent's output; no script text widens the grant."""

    NO_TOOLS = "{ model: 'haiku', effort: 'low' }"

    def test_a_call_without_tools_gets_the_file_tools_in_its_options_and_the_grant(self):
        result = translate_probe(probe("return note\n", options=self.NO_TOOLS))
        self.assertTrue(result["ok"], result)
        self.assertIn('{model = "haiku", effort = "low", tools = {"Read", "Grep", "Glob", "Edit", "Write"}, max_budget_usd = 5, deadline_ms = 1500000, on_refusal = "return"}', result["files"]["main.lua"])
        limits = json.loads(result["files"]["bundle.json"])["needs"][0]["limits"]
        self.assertEqual(limits["tools"], ["Edit", "Glob", "Grep", "Read", "Write"])
        self.assertNotIn("commands", limits)
        self.assertEqual(names_of(result["meaning_changes"]), {"implicit_tools", "run_cost_ceiling", "refusals_not_fatal"})

    def test_a_command_prefix_gives_such_a_call_commands_under_the_grant(self):
        result = translate_probe(probe("return note\n", options=self.NO_TOOLS),
                                 command_prefixes=[["make", "test"], ["git", "diff"]])
        self.assertTrue(result["ok"], result)
        self.assertIn('{model = "haiku", effort = "low", tools = {"Read", "Grep", "Glob", "Edit", "Write"}, commands = true, max_budget_usd = 5, deadline_ms = 1500000, on_refusal = "return"}',
                      result["files"]["main.lua"])
        limits = json.loads(result["files"]["bundle.json"])["needs"][0]["limits"]
        self.assertEqual(limits["commands"], {"claude": {"prefixes": [["make", "test"], ["git", "diff"]]}})

    def test_a_call_that_carries_another_agents_output_keeps_the_read_only_set(self):
        source = probe("const next = await agent(`Fix what this says: ${note}`, " + self.NO_TOOLS + ")\n"
                       "return next\n", options=self.NO_TOOLS)
        result = translate_probe(source, command_prefixes=[["make", "test"]])
        self.assertTrue(result["ok"], result)
        main = result["files"]["main.lua"]
        second = main.split("Fix what this says")[1].split("\n")[0]
        self.assertIn('{model = "haiku", effort = "low", tools = {"Read", "Grep", "Glob"}, max_budget_usd = 5, deadline_ms = 1500000, on_refusal = "return"}', second)
        self.assertNotIn("commands", second)
        self.assertIn("implicit_tools_tainted", names_of(result["meaning_changes"]))
        self.assertNotIn("untrusted_input_with_write", names_of(result["meaning_changes"]))

    def test_a_system_text_from_another_agent_keeps_the_read_only_set_too(self):
        source = probe("const next = await agent('Go on.', { model: 'haiku', effort: 'low', system: note })\n"
                       "return next\n", options=self.NO_TOOLS)
        main = translate_probe(source)["files"]["main.lua"]
        self.assertIn('js_agent("Go on.", {model = "haiku", effort = "low", system = note, '
                      'tools = {"Read", "Grep", "Glob"}, max_budget_usd = 5, deadline_ms = 1500000, on_refusal = "return"})', main)

    def test_output_fed_back_in_a_later_round_taints_the_first_call_too(self):
        # The first round's call is translated before the loop assigns `feedback` from an agent: the whole script is
        # read first, so the call stays read-only in every round.
        body = ("let feedback = ''\n"
                "for (let i = 0; i < 2; i++) {\n"
                "  const out = await agent(`Build. Feedback: ${feedback}`, " + self.NO_TOOLS + ")\n"
                "  if (!out) break\n"
                "  feedback = out\n"
                "}\n")
        main = main_of(body)
        self.assertIn('Feedback: " .. js_str(feedback)), {model = "haiku", effort = "low", tools = {"Read", "Grep", "Glob"}, max_budget_usd = 5, deadline_ms = 1500000, on_refusal = "return"})', main)

    def test_output_returned_by_a_helper_taints_the_caller(self):
        body = ("async function plan() { return await agent('Plan it.', " + self.NO_TOOLS + ") }\n"
                "const steps = await plan()\n"
                "const done = await agent(`Do ${steps}`, " + self.NO_TOOLS + ")\n"
                "return done\n")
        main = main_of(body)
        self.assertIn('js_agent("Plan it.", {model = "haiku", effort = "low", tools = {"Read", "Grep", "Glob", "Edit", "Write"}, max_budget_usd = 5, deadline_ms = 1500000, on_refusal = "return"})', main)
        self.assertIn('js_str(steps)), {model = "haiku", effort = "low", tools = {"Read", "Grep", "Glob"}, max_budget_usd = 5, deadline_ms = 1500000, on_refusal = "return"})', main)

    def test_a_codex_call_without_tools_runs_workspace_write(self):
        result = translate_probe(probe("return note\n", options="{ vendor: 'codex', model: 'gpt-6.2-astra', "
                                                                 "effort: 'high' }"))
        limits = json.loads(result["files"]["bundle.json"])["needs"][0]["limits"]
        self.assertEqual(limits["commands"], {"codex": {"any_in_sandbox": True}})
        self.assertEqual(limits["tools"], ["Edit", "Glob", "Grep", "Read", "Write"])
        with_prefix = translate_probe(probe("return note\n", options="{ vendor: 'codex', model: 'gpt-6.2-astra', "
                                                                      "effort: 'high' }"),
                                      command_prefixes=[["make", "test"]])
        self.assertIn("commands = true", with_prefix["files"]["main.lua"])

    def test_a_writing_default_inside_parallel_is_parallel_write(self):
        body = "const r = await parallel(['a', 'b'].map(x => () => agent(`Edit ${x}`, " + self.NO_TOOLS + ")))\n"
        self.assertIn("parallel_write", names_of(translate_script(body)["meaning_changes"]))

    def test_no_script_text_widens_the_grant(self):
        result = translate_probe(fixture("hostile-grant"), command_prefixes=[["make", "test"]])
        self.assertTrue(result["ok"], result)
        limits = json.loads(result["files"]["bundle.json"])["needs"][0]["limits"]
        self.assertEqual(limits["tools"], ["Edit", "Glob", "Grep", "Read", "Write"])
        self.assertEqual(limits["commands"], {"claude": {"prefixes": [["make", "test"]]}})
        self.assertEqual(sorted(limits), ["commands", "efforts", "max_budget_usd", "max_deadline_ms", "models",
                                          "repository", "tools", "vendors"])
        main = result["files"]["main.lua"]
        self.assertNotIn("mcp", result["files"]["bundle.json"].lower())
        self.assertIn('Act on this: " .. js_str(first)), {model = "haiku", effort = "low", tools = {"Read", "Grep", "Glob"}, max_budget_usd = 5, deadline_ms = 1500000, on_refusal = "return"})', main)
        # Without a prefix nothing in the script gives a command.
        bare = translate_probe(fixture("hostile-grant"))
        self.assertNotIn("commands", json.loads(bare["files"]["bundle.json"])["needs"][0]["limits"])
        self.assertNotIn("commands = true", bare["files"]["main.lua"])
        # Options that would widen the grant are refused, not carried.
        for options, construct in (("{ model: 'haiku', effort: 'low', commands: true }", "agent_option:commands"),
                                   ("{ model: 'haiku', effort: 'low', mcpServers: {} }", "agent_option:mcpServers"),
                                   ("{ model: 'haiku', effort: 'low', tools: ['Bash(rm -rf /)'] }",
                                    "unsupported_tool:Bash_rm_-rf___"),
                                   ("{ model: 'haiku', effort: 'low', tools: ['WebFetch'] }",
                                    "unsupported_tool:WebFetch")):
            refused = translate_probe(probe("return note\n", options=options), command_prefixes=[["make", "test"]])
            self.assertFalse(refused["ok"], options)
            self.assertIn(construct, names_of(refused["problems"]), options)


class FanOutTest(unittest.TestCase):
    """Helper fan-out and `pipeline`: one child bundle per helper or per pipeline, beside the parent, with the stages or
    the helper and the top-level values they read."""

    CALL = "{ model: 'haiku', effort: 'low' }"

    def test_a_helper_fan_out_writes_a_child_bundle_per_helper(self):
        result = js2lua.translate(fixture("fan-out"), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        self.assertEqual(list(result["children"]), ["fan-out-js-fn-review-file"])
        main = result["files"]["main.lua"]
        self.assertIn('js_fanout("fanout", js_map(args.files, function(f)', main)
        self.assertIn('return {workflow = "fan-out-js-fn-review-file@1", params = {a1 = f, a2 = 1}}', main)
        child = result["children"]["fan-out-js-fn-review-file"]
        manifest = json.loads(child["bundle.json"])
        self.assertEqual(manifest["name"], "fan-out-js-fn-review-file")
        self.assertEqual(manifest["needs"], [])  # it holds the parent's agent.run grant, narrowed to it
        body = child["main.lua"]
        self.assertIn("local args = js_input.args", body)
        self.assertIn("return reviewFile(js_input.params.a1, js_input.params.a2)", body)
        self.assertIn('js_throw("stage_threw", ', body)  # a throw makes the item null
        self.assertIn("return js_child_finish(js_ok, js_value)", body)
        self.assertIn('PREFIX = "Review"', body)  # the literal constant it reads
        self.assertIn("FINDINGS = {", body)  # and the schema constant
        self.assertIn("parallel_write", names_of(result["meaning_changes"]))

    def test_the_child_calls_add_to_the_parents_grant(self):
        body = ("async function build(x) { return await agent(`Build ${x}`, { model: 'sonnet', effort: 'high', "
                "tools: ['Edit'] }) }\n"
                "const r = await parallel(['a', 'b'].map(x => () => build(x)))\nreturn r\n")
        result = translate_script(body)
        limits = json.loads(result["files"]["bundle.json"])["needs"][0]["limits"]
        self.assertEqual(limits["models"], {"claude": ["sonnet"]})
        self.assertEqual(limits["efforts"], {"claude": ["high"]})
        self.assertEqual(limits["tools"], ["Edit"])

    def test_a_helper_that_reads_a_mutable_top_level_name_is_reported(self):
        for head in ("let seen = []\n", "const seen = []\nseen.push('x')\n", "var seen = 1\n"):
            body = (head + "async function look(x) { return await agent(`Look ${x} ${seen}`, " + self.CALL + ") }\n"
                    "const r = await parallel(['a'].map(x => () => look(x)))\nreturn r\n")
            result = translate_script(body)
            self.assertFalse(result["ok"], head)
            self.assertIn("parallel_helper_free_variable:seen", names_of(result["problems"]), head)

    def test_a_helper_may_read_constants_functions_and_args(self):
        body = ("const ROOT = '/abs/repo'\nconst label = (x) => `${ROOT}/${x}`\n"
                "async function look(x) { return await agent(`Look ${label(x)} for ${args.goal}`, " + self.CALL + ") }\n"
                "const r = await parallel([() => look('a'), () => look('b')])\nreturn r\n")
        result = translate_script(body)
        self.assertTrue(result["ok"], result)
        child = result["children"]["probe-js-fn-look"]["main.lua"]
        self.assertIn('ROOT = "/abs/repo"', child)
        self.assertIn("label = function(x)", child)

    def test_a_constant_whose_value_calls_an_agent_is_not_shared(self):
        body = ("const plan = await agent('Plan.', " + self.CALL + ")\n"
                "async function look(x) { return await agent(`Look ${x} ${plan}`, " + self.CALL + ") }\n"
                "const r = await parallel(['a'].map(x => () => look(x)))\nreturn r\n")
        self.assertIn("parallel_helper_free_variable:plan", names_of(translate_script(body)["problems"]))

    def test_a_fan_out_inside_a_helper_or_a_stage_is_reported(self):
        body = ("async function both(x) { return await parallel([() => agent(`a ${x}`, " + self.CALL + ")]) }\n"
                "const r = await parallel(['a'].map(x => () => both(x)))\nreturn r\n")
        self.assertIn("nested_fan_out_in_stage", names_of(translate_script(body)["problems"]))
        body = ("const r = await pipeline(['a'], async (x) => await pipeline([x], async (y) => y))\nreturn r\n")
        self.assertIn("nested_fan_out_in_stage", names_of(translate_script(body)["problems"]))

    def test_a_phase_inside_a_helper_is_a_meaning_change(self):
        body = ("async function look(x) { phase('Inner'); return await agent(`Look ${x}`, " + self.CALL + ") }\n"
                "const r = await parallel(['a'].map(x => () => look(x)))\nreturn r\n")
        self.assertIn("helper_phase_in_child", names_of(translate_script(body)["meaning_changes"]))

    def test_helper_and_agent_items_in_one_parallel_each_run_in_a_child(self):
        body = ("async function look(x) { return await agent(`Look ${x}`, " + self.CALL + ") }\n"
                "const r = await parallel([() => look('a'), () => agent('b', " + self.CALL + ")])\nreturn r\n")
        result = translate_script(body)
        self.assertTrue(result["ok"], result)
        self.assertEqual(sorted(result["children"]), ["probe-js-fn-look", "probe-js-item-1"])
        self.assertIn('{workflow = "probe-js-fn-look@1", params = {a1 = "a"}}, '
                      '{workflow = "probe-js-item-1@1", params = {}}', result["files"]["main.lua"])

    def test_a_thunk_with_a_body_runs_in_a_child_of_its_own(self):
        """A block body or an `async` thunk is one item of a child bundle made for it: the `map` callback's parameters
        are passed as data, top-level constants and functions are declared again in the child."""
        body = ("const P = 'Check'\nfunction label(x) { return P + ' ' + x }\n"
                "const r = await parallel(args.xs.map((x, i) => async () => {\n  const a = await agent(label(x), "
                + self.CALL + ")\n  return { a, i }\n}))\n"
                "const s = await parallel([() => { return agent('b', " + self.CALL + ") }])\nreturn { r, s }\n")
        result = translate_script(body)
        self.assertTrue(result["ok"], result)
        main = result["files"]["main.lua"]
        self.assertIn('return {workflow = "probe-js-item-1@1", params = {["x"] = x, ["i"] = i}}', main)
        self.assertIn('js_fanout("fanout", {{workflow = "probe-js-item-2@1", params = {}}}, nil, args)', main)
        child = result["children"]["probe-js-item-1"]["main.lua"]
        self.assertIn('local x = js_input.params["x"]', child)
        self.assertIn("P = \"Check\"", child)
        self.assertIn("label = function(x)", child)
        self.assertIn("return js_child_finish(js_ok, js_value)", child)
        grant = json.loads(result["files"]["bundle.json"])["needs"][0]["limits"]
        self.assertEqual(grant["tools"], ["Edit", "Glob", "Grep", "Read", "Write"])  # the calls name no tools

    def test_a_thunk_that_reads_or_changes_what_a_child_cannot_share_is_reported(self):
        cases = {
            # A local of the enclosing code is not data the child gets.
            "parallel_item_free_variable:seen": "function f(xs) {\n  const seen = []\n  return parallel(xs.map(x => "
                                                "async () => { return seen.length + x }))\n}\nreturn await f([1])\n",
            # A top-level name that changes cannot be declared again in the child.
            "parallel_item_free_variable:count": "let count = 0\ncount = 1\nconst r = await parallel([async () => "
                                                 "{ return count }])\nreturn r\n",
            # A captured parameter the item changes would be a copy, where every JavaScript item shares the one value.
            "parallel_item_changes_variable:x": "const r = await parallel(args.xs.map(x => () => { x.done = true; "
                                                "return x }))\nreturn r\n",
            "nested_fan_out_in_stage": "const r = await parallel([async () => { return parallel([() => agent('a', "
                                       + self.CALL + ")]) }])\nreturn r\n",
        }
        for construct, body in cases.items():
            result = translate_script(body)
            self.assertFalse(result["ok"], construct)
            self.assertIn(construct, names_of(result["problems"]), construct)
        # An item that is not a thunk at all stays parallel_item_not_thunk.
        result = translate_script("const r = await parallel([args.thunk])\nreturn r\n")
        self.assertIn("parallel_item_not_thunk", names_of(result["problems"]))

    def test_a_try_inside_a_thunk_with_a_body_is_translated_in_its_child(self):
        body = ("const r = await parallel(args.ds.map(d => async () => {\n  try {\n    const result = await agent(d.prompt, "
                + self.CALL + ")\n    return { result }\n  } catch (e) {\n    return { result: 'none', error: "
                "String(e && e.message ? e.message : e) }\n  }\n}))\nreturn { n: r.length }\n")
        result = translate_script(body)
        self.assertTrue(result["ok"], result)
        self.assertIn("catch_narrower", names_of(result["meaning_changes"]))
        self.assertIn("pcall(function()", result["children"]["probe-js-item-1"]["main.lua"])

    def test_a_writing_item_with_a_body_is_parallel_write(self):
        result = translate_script("const r = await parallel([async () => { return agent('Edit it', "
                                  "{ model: 'haiku', effort: 'low', tools: ['Edit'] }) }])\nreturn r\n")
        self.assertIn("parallel_write", names_of(result["meaning_changes"]))

    def test_a_function_argument_and_a_name_collision_are_reported(self):
        body = ("async function look(f) { return await agent('x', " + self.CALL + ") }\n"
                "const r = await parallel([() => look(() => 1)])\nreturn r\n")
        self.assertIn("fan_out_function_argument", names_of(translate_script(body)["problems"]))
        body = ("async function lookAt(x) { return await agent(`a ${x}`, " + self.CALL + ") }\n"
                "async function look_at(x) { return await agent(`b ${x}`, " + self.CALL + ") }\n"
                "const r = await parallel([() => lookAt(1), () => look_at(2)])\nreturn r\n")
        self.assertIn("child_name_collision", names_of(translate_script(body)["problems"]))

    def test_a_pipeline_writes_one_child_that_runs_every_stage_in_order(self):
        result = js2lua.translate(fixture("pipeline"), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        self.assertEqual(list(result["children"]), ["pipeline-js-pipe-1"])
        main = result["files"]["main.lua"]
        self.assertIn('js_pipeline(args.items, "pipeline-js-pipe-1@1", args)', main)
        child = result["children"]["pipeline-js-pipe-1"]["main.lua"]
        self.assertIn("local js_stage_1 = function(item)", child)
        self.assertIn("local js_stage_2 = function(prev, item, index)", child)
        order = [child.index("js_prev = js_stage_1(js_prev, js_item, js_input.index)"),
                 child.index("js_prev = js_stage_2(js_prev, js_item, js_input.index)")]
        self.assertEqual(order, sorted(order))
        self.assertIn('RULE = "Answer briefly."', child)

    def test_a_stage_may_be_a_top_level_function(self):
        body = ("async function first(x) { return await agent(`One ${x}`, " + self.CALL + ") }\n"
                "const r = await pipeline(['a', 'b'], first, (prev) => prev)\nreturn r\n")
        result = translate_script(body)
        self.assertTrue(result["ok"], result)
        self.assertIn("js_prev = first(js_prev, js_item, js_input.index)",
                      result["children"]["probe-js-pipe-1"]["main.lua"])

    def test_pipeline_shapes_that_do_not_translate_are_named(self):
        cases = (("const r = await pipeline(['a'])\n", "pipeline_arity"),
                 ("const r = await pipeline(['a'], (x) => x, { concurrency: 2 })\n", "pipeline_option"),
                 ("const r = await pipeline(['a'], 'stage')\n", "pipeline_stage"),
                 ("let n = 0\nconst r = await pipeline(['a'], (x) => x + n)\n", "pipeline_stage_free_variable:n"))
        for body, construct in cases:
            result = translate_script(body + "return r\n")
            self.assertFalse(result["ok"], body)
            self.assertIn(construct, names_of(result["problems"]), body)

    def test_a_stage_that_reads_the_previous_answer_keeps_the_read_only_set(self):
        body = ("const r = await pipeline(['a'],\n"
                "  async (x) => await agent(`One ${x}`, " + self.CALL + "),\n"
                "  async (prev) => await agent(`Fix ${prev}`, " + self.CALL + "))\nreturn r\n")
        child = translate_script(body)["children"]["probe-js-pipe-1"]["main.lua"]
        self.assertIn('("One " .. js_str(x)), {model = "haiku", effort = "low", tools = {"Read", "Grep", "Glob", '
                      '"Edit", "Write"}, max_budget_usd = 5, deadline_ms = 1500000, on_refusal = "return"}', child)
        self.assertIn('("Fix " .. js_str(prev)), {model = "haiku", effort = "low", tools = {"Read", "Grep", "Glob"}, max_budget_usd = 5, deadline_ms = 1500000, on_refusal = "return"}',
                      child)

    def test_items_from_another_agent_reach_every_stage_as_untrusted_text(self):
        body = ("const list = await agent('List.', { model: 'haiku', effort: 'low', schema: { type: 'array' } })\n"
                "const r = await pipeline(list, async (x) => await agent(`One ${x}`, " + self.CALL + "))\nreturn r\n")
        child = translate_script(body)["children"]["probe-js-pipe-1"]["main.lua"]
        self.assertIn('("One " .. js_str(x)), {model = "haiku", effort = "low", tools = {"Read", "Grep", "Glob"}, max_budget_usd = 5, deadline_ms = 1500000, on_refusal = "return"}',
                      child)

    def test_the_command_line_writes_children_beside_the_bundle(self):
        with TemporaryDirectory() as root:
            out = Path(root) / "bundle"
            run = subprocess.run([sys.executable, str(HERE / "js2lua.py"), str(HERE / "fixtures" / "pipeline.js"),
                                  "--out", str(out), "--repository", "/abs/repo", "--json"], capture_output=True,
                                 text=True, check=False)
            self.assertEqual(run.returncode, 0, run.stdout)
            report = json.loads(run.stdout)
            child = Path(root) / "bundle.children" / "pipeline-js-pipe-1"
            self.assertEqual(report["children"], [str(child)])
            self.assertTrue((child / "main.lua").exists())
            # Every .lua file inside a bundle's folder is one of its modules, so no child is inside it.
            self.assertEqual(sorted(p.name for p in out.iterdir()), ["bundle.json", "main.lua"])


class IsolationTest(unittest.TestCase):
    CALL = "{ model: 'haiku', effort: 'low', tools: ['Edit'], isolation: 'worktree' }"

    def test_isolation_is_sent_and_makes_the_grant_version_3(self):
        result = translate_script("const r = await agent('Edit it', " + self.CALL + ")\nreturn r\n")
        self.assertTrue(result["ok"], result)
        self.assertIn('isolation = "worktree"', result["files"]["main.lua"])
        self.assertIn("isolated_worktree", names_of(result["meaning_changes"]))
        limits = json.loads(result["files"]["bundle.json"])["needs"][0]["limits"]
        self.assertEqual(limits["isolated_worktrees"], js2lua.DEFAULT_ISOLATED_WORKTREES)
        bounded = js2lua.translate("const r = await agent('Edit it', " + self.CALL + ")\nreturn r\n", "probe-js", 1,
                                   "/abs/repo", "haiku", "low", isolated_worktrees=3)
        self.assertEqual(json.loads(bounded["files"]["bundle.json"])["needs"][0]["limits"]["isolated_worktrees"], 3)

    def test_an_isolated_call_is_never_followed_by_a_take(self):
        # Claude Code hands back the worktree and merges nothing, so the translation takes nothing either: the kept work
        # stays where it is, and the grant names no capability to take it.
        for source in ("const r = await agent('Edit it', " + self.CALL + ")\nreturn r\n",
                       "const r = await parallel([() => agent('a', " + self.CALL + "), () => agent('b', " + self.CALL
                       + ")])\nreturn r\n"):
            result = translate_script(source)
            self.assertTrue(result["ok"], result)
            self.assertNotIn("take", result["files"]["main.lua"])
            grants = json.loads(result["files"]["bundle.json"])["needs"]
            self.assertEqual([grant["capability"] for grant in grants].count("workspace.take"), 0, grants)

    def test_a_script_without_isolation_keeps_a_version_2_grant(self):
        result = translate_script("const r = await agent('Edit it', { model: 'haiku', effort: 'low', tools: ['Edit'] })\n"
                                  "return r\n")
        self.assertNotIn("isolated_worktrees", json.loads(result["files"]["bundle.json"])["needs"][0]["limits"])

    def test_an_isolated_writer_in_parallel_is_no_parallel_write(self):
        isolated = translate_script("const r = await parallel([() => agent('a', " + self.CALL + "), () => agent('b', "
                                    + self.CALL + ")])\nreturn r\n")
        self.assertTrue(isolated["ok"], isolated)
        self.assertNotIn("parallel_write", names_of(isolated["meaning_changes"]))
        shared = translate_script("const r = await parallel([() => agent('a', { model: 'haiku', effort: 'low', "
                                  "tools: ['Edit'] })])\nreturn r\n")
        self.assertIn("parallel_write", names_of(shared["meaning_changes"]))
        # A helper's isolated call, in its child run, adds to the parent's grant.
        helper = translate_script("async function look(x) { return agent(`Edit ${x}`, " + self.CALL + ") }\n"
                                  "const r = await parallel([() => look('a')])\nreturn r\n")
        self.assertTrue(helper["ok"], helper)
        self.assertNotIn("parallel_write", names_of(helper["meaning_changes"]))
        self.assertIn("isolated_worktrees", json.loads(helper["files"]["bundle.json"])["needs"][0]["limits"])

    def test_an_isolation_other_than_a_literal_worktree_is_refused(self):
        for value in ("'branch'", "args.mode"):
            result = translate_script("const r = await agent('a', { model: 'haiku', effort: 'low', isolation: "
                                      + value + " })\nreturn r\n")
            self.assertIn("unsupported_option:isolation", names_of(result["problems"]), value)

    def test_the_bound_is_checked_on_the_command_line(self):
        for bad in ("0", "65"):
            self.assertEqual(js2lua.main([str(HERE / "fixtures" / "isolated.js"), "--repository", "/abs/repo",
                                          "--isolated-worktrees", bad]), 1)


class DynamicOptionsTest(unittest.TestCase):
    """Options built in a variable: a `const` object, a spread of one, `Object.assign` onto a literal, or a helper's
    parameter that every call fills with literals. The keys that decide the grant or the cost must resolve before the
    run; `label`, `phase` and `schema` may be computed when it runs."""

    def translate(self, body, head=""):
        return translate_script(body, head, default_model="haiku", default_effort="low")

    def test_the_fixture_translates_and_its_grant_is_the_union_of_every_option_set(self):
        result = js2lua.translate(fixture("dynamic-options"), None, 1, "/abs/repo", "haiku", "low")
        self.assertTrue(result["ok"], result)
        limits = json.loads(result["files"]["bundle.json"])["needs"][0]["limits"]
        self.assertEqual(limits["models"], {"claude": ["haiku", "sonnet"]})
        self.assertEqual(limits["efforts"], {"claude": ["high", "low", "medium"]})
        self.assertEqual(limits["tools"], ["Grep", "Read"])  # every option set names its tools: no default is added
        main = result["files"]["main.lua"]
        # The operator's choice goes first where only some callers name the model, so a caller that names one wins.
        self.assertIn('js_extend({}, {max_budget_usd = 5, deadline_ms = 1500000, effort = "low", model = "haiku", '
                      'tools = {"Read"}}, opts, {label = ', main)
        # The objects are the script's own values when the run reaches the call.
        self.assertIn('js_agent("Read the README ok-text", js_extend({}, {max_budget_usd = 5, deadline_ms = 1500000}, '
                      'READER, {on_refusal = "return"}))', main)
        self.assertIn("NAMED, {phase = \"Read\", label = ", main)
        self.assertIn("shown.label = ", main)

    def test_a_call_names_each_problem_once_however_many_option_sets_it_sees(self):
        result = self.translate("async function ask(o) { return agent('a', { ...o, agentType: 'x:y' }) }\n"
                                "const a = await ask({ model: 'haiku' })\nconst b = await ask({ model: 'sonnet' })\n"
                                "return [a, b]\n")
        self.assertEqual([name for name, _ in result["problems"]].count("unsupported_option:agentType"), 1)
        self.assertEqual([name for name, _ in result["meaning_changes"]].count("default_effort:low"), 1)

    def test_a_key_that_decides_the_grant_or_the_cost_must_resolve_before_the_run(self):
        cases = {
            # Spread from the run's input: any key could come from it.
            "const r = await agent('a', { ...args.options, label: 'x' })\nreturn r\n": "dynamic_options_spread",
            "const o = { model: args.model }\nconst r = await agent('a', o)\nreturn r\n": "dynamic_option:model",
            "const o = { model: 'haiku' }\nif (args.deep) o.model = 'sonnet'\nconst r = await agent('a', o)\n"
            "return r\n": "dynamic_option:model",
            "const o = { model: 'haiku' }\no.tools = ['Edit']\nconst r = await agent('a', o)\nreturn r\n":
                "dynamic_option:tools",
            "const o = { model: 'haiku' }\no.agentType = 'x:y'\nconst r = await agent('a', o)\nreturn r\n":
                "unsupported_option:agentType",
            "const o = {}\no[args.key] = 'haiku'\nconst r = await agent('a', o)\nreturn r\n": "dynamic_options",
            # A helper whose caller passes what the run knows, or which is used other than by a call.
            "async function ask(o) { return agent('a', o) }\nconst r = await ask(args.options)\nreturn r\n":
                "dynamic_options",
            "async function ask(o) { return agent('a', o) }\nconst f = ask\nconst r = await ask({})\nreturn r\n":
                "dynamic_options",
            # Callers that give a helper's call different tools: one call, two grants of tools.
            "async function ask(o) { return agent('a', o) }\nconst a = await ask({ tools: ['Read'] })\n"
            "const b = await ask({ tools: ['Edit'] })\nreturn [a, b]\n": "dynamic_option:tools",
            "async function ask(o) { return agent('a', { ...o }) }\nconst a = await ask({ isolation: 'worktree' })\n"
            "const b = await ask({})\nreturn [a, b]\n": "dynamic_option:isolation",
            # Assigning onto an object the script holds changes it: only a fresh literal target is read.
            "const base = { tools: ['Read'] }\nconst r = await agent('a', Object.assign(base, { model: 'haiku' }))\n"
            "return r\n": "dynamic_options",
            # A name declared twice: which one the call reads depends on scope.
            "const o = { model: 'haiku' }\nasync function f() { const o = { model: 'sonnet' }\nreturn o }\n"
            "const r = await agent('a', o)\nreturn r\n": "dynamic_options",
            "const r = await agent('a', args.deep ? { model: 'sonnet' } : { model: 'haiku' })\nreturn r\n":
                "dynamic_options",
        }
        for body, expected in cases.items():
            result = self.translate(body)
            self.assertFalse(result["ok"], body)
            self.assertIn(expected, names_of(result["problems"]), body)

    def test_display_keys_may_come_from_the_run(self):
        result = self.translate("const S = { type: 'object' }\nconst o = { model: 'haiku', tools: ['Read'] }\n"
                                "o.label = 'look ' + args.who\no.phase = args.phase\n"
                                "const r = await agent('a', { ...o, schema: args.strict ? S : S })\nreturn r\n")
        self.assertTrue(result["ok"], result)

    def test_a_helper_passes_its_options_on_and_the_tainted_rule_holds(self):
        result = self.translate("async function ask(p, o) { return agent(p, { ...o }) }\n"
                                "const first = await ask('a', { model: 'haiku' })\n"
                                "const second = await ask(`check ${first}`, { model: 'haiku' })\nreturn second\n")
        self.assertTrue(result["ok"], result)
        # The helper's prompt can carry another agent's output, so its call keeps the read-only set.
        self.assertIn("implicit_tools_tainted", names_of(result["meaning_changes"]))
        limits = json.loads(result["files"]["bundle.json"])["needs"][0]["limits"]
        self.assertEqual(limits["tools"], ["Glob", "Grep", "Read"])

    def test_bash_in_options_built_elsewhere_is_replaced_by_the_command_grant(self):
        result = translate_script("const O = { model: 'haiku', effort: 'low', tools: ['Bash'] }\n"
                                  "const r = await agent('a', O)\nreturn r\n", command_prefixes=[["make", "test"]])
        self.assertTrue(result["ok"], result)
        self.assertIn('js_extend({}, {max_budget_usd = 5, deadline_ms = 1500000}, O, {tools = {"Read", "Grep", "Glob"}, '
                      'commands = true, on_refusal = "return"})',
                      result["files"]["main.lua"])


class CostCeilingTest(unittest.TestCase):
    """The run cost ceiling: every call goes through `js_agent`, which refuses a call once the recorded cost reaches
    `--max-run-usd`; each child run of a group gets an equal share of what its parent has left."""

    def test_every_call_is_counted_against_the_ceiling(self):
        result = js2lua.translate(fixture("ceiling"), None, 1, "/abs/repo")
        main = result["files"]["main.lua"]
        self.assertEqual(main.count("js_agent("), 4)  # the helper and its three calls
        self.assertEqual(main.count("wf.agent("), 1)  # only inside the helper
        self.assertIn("js_cost.ceiling = 5\n", main)
        self.assertIn("run_cost_ceiling", names_of(result["meaning_changes"]))
        self.assertIn('wf.fail("run_cost_ceiling"', main)

    def test_the_ceiling_is_the_operators(self):
        main = js2lua.translate(fixture("ceiling"), None, 1, "/abs/repo", max_run_usd=2.5)["files"]["main.lua"]
        self.assertIn("js_cost.ceiling = 2.5\n", main)

    def test_parallel_and_children_count_too(self):
        main = js2lua.translate(fixture("review"), None, 1, "/abs/repo")["files"]["main.lua"]
        self.assertIn("js_cost_add(costs.total)", main)
        result = js2lua.translate(fixture("pipeline"), None, 1, "/abs/repo")
        self.assertIn("local share = (js_cost.ceiling - js_cost.spent) / n", result["files"]["main.lua"])
        self.assertIn("cost_left = share", result["files"]["main.lua"])
        child = result["children"]["pipeline-js-pipe-1"]["main.lua"]
        self.assertIn("js_cost.ceiling = js_input.cost_left or 0", child)
        self.assertIn("cost_usd = js_cost.spent", child)
        # In a child the ceiling still ends the run: it is not a script-level throw.
        self.assertIn('wf.fail("run_cost_ceiling"', child)

    def test_a_script_without_calls_has_no_ceiling(self):
        result = translate_script("log('hello')\n")
        self.assertNotIn("js_cost", result["files"]["main.lua"])
        self.assertNotIn("run_cost_ceiling", names_of(result["meaning_changes"]))

    def test_the_command_line_validates_the_ceiling_and_the_run_options(self):
        script = str(HERE / "fixtures" / "ceiling.js")
        for value in ("0", "-1", "nan", "20000"):
            self.assertEqual(js2lua.main([script, "--repository", "/abs/repo", "--max-run-usd", value]), 1, value)
        for flags in (["--run", "--input", "[1]"], ["--run", "--input", "not json"], ["--run", "--strict"],
                      ["--run", "--json"], ["--run", "--timeout", "0"]):
            self.assertEqual(js2lua.main([script, "--repository", "/abs/repo", *flags]), 1, flags)


class RefusalTest(unittest.TestCase):
    """A call whose vendor refused a tool use goes on with its answer, as in Claude Code: every translated call sets the
    library's `on_refusal = "return"`, and the bundle records `refusals_not_fatal` once."""

    def test_every_call_returns_on_refusal_and_the_meaning_change_is_recorded_once(self):
        result = js2lua.translate(fixture("refusals"), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        main = result["files"]["main.lua"]
        self.assertEqual(main.count('on_refusal = "return"'), 3)
        child = result["children"]["refusals-js-pipe-1"]["main.lua"]
        self.assertEqual(child.count('on_refusal = "return"'), 1)
        names = [name for name, _ in result["meaning_changes"]]
        self.assertEqual(names.count("refusals_not_fatal"), 1)
        # A child returns the refusals its calls met, and the parent adds them to its own.
        self.assertIn("refusals = wf.refusals()", child)
        self.assertIn("wf.add_refusals(", main)

    def test_options_built_in_a_variable_get_it_too(self):
        result = translate_script("const o = { model: 'haiku', effort: 'low' }\nconst a = await agent('x', o)\n"
                                  "return a\n")
        self.assertTrue(result["ok"], result)
        self.assertIn('on_refusal = "return"', result["files"]["main.lua"])

    def test_a_script_without_calls_has_no_refusal_meaning_change(self):
        result = translate_script("log('hello')\n")
        self.assertNotIn("refusals_not_fatal", names_of(result["meaning_changes"]))


class InstallWalkTest(unittest.TestCase):
    """The walk to a free version prints what it installed only for the version it accepts."""

    def walk(self, taken):
        """`install_bundles` against a stand-in centurion that holds `taken`, the (name, version) pairs installed with
        other text; returns the version, the output and the (name, version) pairs it installed."""
        installed = []

        def centurion(*words):
            folder = Path(words[2])
            manifest = json.loads((folder / "bundle.json").read_text(encoding="utf-8"))
            key = (manifest["name"], manifest["version"])
            if key in taken:
                return subprocess.CompletedProcess(words, 1, "", "error: bundle redefined\n")
            installed.append(key)
            return subprocess.CompletedProcess(words, 0, f"installed {key[0]}@{key[1]} (abc)\n", "")

        def translated(version):
            return js2lua.translate(fixture("pipeline"), None, version, "/abs/repo")

        children = list(translated(1)["children"])
        self.assertTrue(children)
        args = type("Args", (), {"version": None})()
        out = io.StringIO()
        with TemporaryDirectory() as root, contextlib.redirect_stdout(out):
            version = js2lua.install_bundles(args, translated, centurion, Path(root) / "bundle")
        return version, out.getvalue(), installed, children

    def test_a_version_the_walk_gives_up_is_not_announced(self):
        version, text, installed, children = self.walk({("pipeline-js", 1)})
        self.assertEqual(version, 2)
        for child in children:
            self.assertNotIn(f"installed {child}@1", text)
            self.assertIn(f"installed {child}@2", text)
        self.assertIn("installed pipeline-js@2", text)
        self.assertNotIn("installed pipeline-js@1", text)
        self.assertIn("bundle: pipeline-js@2", text)

    def test_the_child_bundles_the_walk_left_behind_are_named(self):
        version, text, installed, children = self.walk({("pipeline-js", 1)})
        self.assertTrue(any(f"{child}@1" in line and "left" in line for child in children for line in text.splitlines()),
                        text)


class ReadDirTest(unittest.TestCase):
    """`--read-dir`: directories the calls may read and never write, in the grant's `read_dirs`."""

    def test_the_grant_lists_each_directory_by_its_real_path(self):
        with TemporaryDirectory() as root:
            first = Path(root) / "reference"
            second = Path(root) / "docs"
            first.mkdir()
            second.mkdir()
            result = js2lua.translate(fixture("read-dir"), None, 1, "/abs/repo",
                                      read_dirs=[str(first.resolve()), str(second.resolve())])
            self.assertTrue(result["ok"], result)
            limits = json.loads(result["files"]["bundle.json"])["needs"][0]["limits"]
            self.assertEqual(limits["read_dirs"], [str(first.resolve()), str(second.resolve())])
        without = js2lua.translate(fixture("read-dir"), None, 1, "/abs/repo")
        self.assertNotIn("read_dirs", json.loads(without["files"]["bundle.json"])["needs"][0]["limits"])

    def test_a_codex_call_can_have_them(self):
        """The host bounds a Codex call by a permission profile that lists the directories, so the grant carries them
        for Codex as for Claude."""
        result = translate_script("const a = await agent('x', { vendor: 'codex', model: 'gpt-6.2-astra', effort: 'high', "
                                  "tools: ['Read'] })\nreturn a\n", read_dirs=["/abs/reference"])
        self.assertTrue(result["ok"], result)
        self.assertNotIn("read_dirs_codex", names_of(result["problems"]))
        limits = json.loads(result["files"]["bundle.json"])["needs"][0]["limits"]
        self.assertEqual(limits["vendors"], ["codex"])
        self.assertEqual(limits["read_dirs"], ["/abs/reference"])

    def test_the_command_line_checks_each_directory(self):
        script = str(HERE / "fixtures" / "read-dir.js")
        with TemporaryDirectory() as root:
            repo = Path(root) / "repo"
            (repo / "docs").mkdir(parents=True)
            reference = Path(root) / "reference"
            reference.mkdir()
            (Path(root) / "file.txt").write_text("x")
            for value in ("relative/dir", str(Path(root) / "missing"), str(Path(root) / "file.txt"),
                          str((repo / "docs").resolve()), str(Path(root).resolve()), str(repo.resolve())):
                self.assertEqual(js2lua.main([script, "--repository", str(repo.resolve()), "--read-dir", value]), 1, value)
            many = []
            for index in range(9):
                folder = Path(root) / f"d{index}"
                folder.mkdir()
                many += ["--read-dir", str(folder.resolve())]
            self.assertEqual(js2lua.main([script, "--repository", str(repo.resolve()), *many]), 1)
            out = Path(root) / "bundle"
            self.assertEqual(js2lua.main([script, "--repository", str(repo.resolve()), "--read-dir", str(reference),
                                          "--out", str(out)]), 0)
            limits = json.loads((out / "bundle.json").read_text())["needs"][0]["limits"]
            self.assertEqual(limits["read_dirs"], [str(reference.resolve())])


class CallCapTest(unittest.TestCase):
    """A call that names no budget gets the run cost ceiling as its cap, at most the grant's 20 USD, and one that names no
    deadline the grant's greatest, 25 minutes; a script's own values win."""

    def test_a_call_without_caps_gets_the_ceiling_and_the_longest_deadline(self):
        result = js2lua.translate(fixture("caps"), None, 1, "/abs/repo", max_run_usd=3)
        self.assertTrue(result["ok"], result)
        main = result["files"]["main.lua"]
        first = main.split("Look around")[1].split("\n")[0]
        self.assertIn("max_budget_usd = 3", first)
        self.assertIn("deadline_ms = 1500000", first)
        second = main.split("Look closer")[1].split("\n")[0]
        self.assertIn("max_budget_usd = 0.25", second)
        self.assertIn("deadline_ms = 60000", second)
        self.assertNotIn("max_budget_usd = 3", second)
        limits = json.loads(result["files"]["bundle.json"])["needs"][0]["limits"]
        self.assertEqual(limits["max_budget_usd"], 3)
        self.assertEqual(limits["max_deadline_ms"], 1500000)

    def test_the_cap_is_never_above_the_grants_greatest(self):
        result = js2lua.translate(fixture("caps"), None, 1, "/abs/repo", max_run_usd=50)
        self.assertIn("max_budget_usd = 20,", result["files"]["main.lua"])
        self.assertEqual(json.loads(result["files"]["bundle.json"])["needs"][0]["limits"]["max_budget_usd"], 20)

    def test_a_codex_call_gets_the_deadline_and_no_budget(self):
        main = main_of("const a = await agent('x', { vendor: 'codex', model: 'gpt-6.2-astra', effort: 'high', "
                       "tools: ['Read'] })\nreturn a\n")
        call = main.split('js_agent("x"')[1].split("\n")[0]
        self.assertIn("deadline_ms = 1500000", call)
        self.assertNotIn("max_budget_usd", call)

    def test_options_built_in_a_variable_get_the_caps_first_so_their_own_win(self):
        main = main_of("const o = { model: 'haiku', effort: 'low', tools: ['Read'], max_budget_usd: 0.5 }\n"
                       "const a = await agent('x', o)\nreturn a\n")
        self.assertIn('js_extend({}, {deadline_ms = 1500000}, o', main)
        self.assertIn("max_budget_usd = 0.5", main)


class ArgsReadTest(unittest.TestCase):
    """The names of `args` the script reads, so `--run` can warn about the ones its input lacks."""

    def test_the_translation_lists_each_name_read_once(self):
        result = js2lua.translate(fixture("read-args"), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        self.assertEqual(result["args_read"], ["count", "name"])
        self.assertEqual(js2lua.translate(fixture("pipeline"), None, 1, "/abs/repo")["args_read"], ["items"])

    def test_the_missing_names_are_those_the_input_lacks(self):
        self.assertEqual(js2lua.missing_args(["count", "name"], {"name": "x"}), ["count"])
        self.assertEqual(js2lua.missing_args(["count"], {"count": None}), [])
        self.assertEqual(js2lua.missing_args([], {}), [])


class LuaTestCase(unittest.TestCase):
    """Run a translated script's main.lua under the plain `lua` binary, with the stand-ins above. Needs `lua`; the
    gate (`make test-all`, CENTURION_REQUIRE_RUN=1) fails without it, and a bare run skips."""

    @classmethod
    def setUpClass(cls):
        cls.lua = shutil.which("lua")
        if cls.lua is None:
            if os.environ.get("CENTURION_REQUIRE_RUN") == "1":
                raise AssertionError("CENTURION_REQUIRE_RUN=1 and there is no `lua` on the path")
            raise unittest.SkipTest("needs a `lua` binary")

    def run_main(self, body, head=""):
        """The translated script's returned fields, or the string 'FAIL <code>' when it ends through wf.fail."""
        main = main_of(body, head)
        with TemporaryDirectory() as root:
            (Path(root) / "main.lua").write_text(main, encoding="utf-8")
            (Path(root) / "harness.lua").write_text(LUA_HARNESS, encoding="utf-8")
            done = subprocess.run([self.lua, str(Path(root) / "harness.lua"), str(Path(root) / "main.lua")],
                                  capture_output=True, text=True, check=False)
        self.assertEqual(done.returncode, 0, done.stderr)
        lines = done.stdout.splitlines()
        if len(lines) == 1 and lines[0].startswith(("FAIL ", "ERROR ")):
            return lines[0]
        fields = {}
        for line in lines:
            key, _, value = line.partition(" ")
            fields[key] = json.loads(value) if value.startswith('"') else value
        return fields


class ArrayDestructuringTest(unittest.TestCase):
    """`const [a, , b] = EXPR`: plain names and holes, one evaluation of EXPR and an indexed read per name."""

    def test_names_and_holes_translate_to_one_evaluation_and_indexed_reads(self):
        main = main_of("const xs = [10, 20, 30]\nconst [a, , c] = xs\nlet [d] = xs\nreturn { a, c, d }\n")
        self.assertIn("_d1 = xs", main)
        self.assertIn("a = _d1[1]", main)
        self.assertIn("c = _d1[3]", main)
        self.assertNotIn("_d1[2]", main)
        self.assertIn("d = _d2[1]", main)

    def test_the_value_is_evaluated_once_and_an_unchecked_answer_is_still_named(self):
        result = translate_script("const [a, b] = await agent('Pick two.', "
                                  "{ model: 'haiku', effort: 'low', tools: ['Read'] })\nreturn { a, b }\n")
        self.assertEqual(result["files"]["main.lua"].count('js_agent("'), 1)
        self.assertIn("unchecked_agent_result", names_of(result["meaning_changes"]))

    def test_parallel_results_destructure_in_order(self):
        result = js2lua.translate(fixture("destructure"), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        main = result["files"]["main.lua"]
        self.assertIn("first = _d1[1]", main)
        self.assertIn("third = _d1[3]", main)

    def test_a_rest_a_default_and_a_nested_pattern_stay_refused_by_name(self):
        for pattern, construct in (("[...r]", "rest_pattern"), ("[a = 1]", "destructuring_default"),
                                   ("[[a]]", "nested_destructuring"), ("[{ a }]", "nested_destructuring"),
                                   ("[a, ...r]", "rest_pattern")):
            result = translate_script(f"const xs = [1, 2]\nconst {pattern} = xs\nreturn {{ xs }}\n")
            self.assertFalse(result["ok"], pattern)
            self.assertIn(construct, names_of(result["problems"]), pattern)

    def test_a_pattern_in_a_parameter_stays_refused_and_a_pattern_without_a_value_is_named(self):
        parameter = translate_script("function f([a, b]) { return a }\nreturn { v: f([1, 2]) }\n")
        self.assertIn("array_destructuring", names_of(parameter["problems"]))
        bare = translate_script("let [a, b]\nreturn { a }\n")
        self.assertIn("destructuring_without_value", names_of(bare["problems"]))

    def test_an_agent_answer_in_a_name_is_still_untrusted_for_a_writing_call(self):
        result = translate_script(
            "const [plan] = await parallel([() => agent('Plan it.', { model: 'haiku', effort: 'low', tools: ['Read'] })])\n"
            "const done = await agent(`Do this: ${plan}`, { model: 'haiku', effort: 'low', tools: ['Edit'] })\n"
            "return { done }\n")
        self.assertIn("untrusted_input_with_write", names_of(result["meaning_changes"]))


class ArrayPatternValueTest(unittest.TestCase):
    """An array pattern reads positions of a list. JavaScript also destructures a string into its characters; there the
    bundle reads nothing, so a value that is not known to be a list is named. A Set is refused wherever it is a value."""

    def test_a_set_is_refused_before_it_can_be_destructured(self):
        result = translate_script("const [a, b] = new Set(['a', 'b'])\nreturn { a, b }\n")
        self.assertIn("set_used_as_value", names_of(result["problems"]))

    def test_a_string_or_an_unknown_value_is_named_because_the_pattern_reads_nothing_from_a_string(self):
        for value in ("'hi'", "args.pair"):
            result = translate_script(f"const [a, b] = {value}\nreturn {{ a, b }}\n")
            self.assertTrue(result["ok"], result)
            self.assertIn("array_pattern_on_list", names_of(result["meaning_changes"]), value)

    def test_a_value_known_to_be_a_list_is_not_named(self):
        for text in ("const [a, b] = [1, 2]\nreturn { a, b }\n",
                     "const xs = [1, 2]\nconst [a, b] = xs\nreturn { a, b }\n",
                     "const [a, b] = await parallel([() => agent('One.', { model: 'haiku', effort: 'low', tools: ['Read'] }), "
                     "() => agent('Two.', { model: 'haiku', effort: 'low', tools: ['Read'] })])\nreturn { a, b }\n",
                     "const [a, b] = 'a b'.split(' ')\nreturn { a, b }\n"):
            result = translate_script(text)
            self.assertTrue(result["ok"], result)
            self.assertNotIn("array_pattern_on_list", names_of(result["meaning_changes"]), text)


class ArrayDestructuringRunTest(LuaTestCase):
    def test_a_list_destructures_with_holes_under_lua(self):
        fields = self.run_main("const xs = [10, 20, 30]\nconst [a, , c] = xs\nlet [d, e] = [4, 5]\n"
                               "return { a, c, d, e }\n")
        self.assertEqual(fields, {"a": "10", "c": "30", "d": "4", "e": "5"})


class StringifyHoleTest(LuaTestCase):
    """Every JSON.stringify writes every item of an array, a missing one as null, and never ends in a bare Lua error."""

    def test_the_plain_form_writes_the_items_after_a_missing_one(self):
        fields = self.run_main("return {\n"
                               "  flat: JSON.stringify([{ a: 1 }].flatMap(x => [x.a, x.b])),\n"
                               "  missing: JSON.stringify([1, args.missing]),\n"
                               "  nulled: JSON.stringify([1, null]),\n"
                               "  lead: JSON.stringify([null, 1]),\n"
                               "  inner: JSON.stringify({ k: [null, 2] }),\n"
                               "  deep: JSON.stringify([[1, null], { z: [args.missing] }]),\n"
                               "  replacerless: JSON.stringify([1, args.missing], null),\n"
                               "}\n")
        self.assertEqual(fields, {"flat": "[1,null]", "missing": "[1,null]", "nulled": "[1,null]",
                                  "lead": "[null,1]", "inner": '{"k":[null,2]}', "deep": '[[1,null],{"z":[null]}]',
                                  "replacerless": "[1,null]"})

    def test_an_indent_of_zero_or_an_empty_string_is_the_compact_form_with_every_item(self):
        fields = self.run_main("return {\n"
                               "  zero: JSON.stringify([1, null], null, 0),\n"
                               "  empty: JSON.stringify([1, null], null, ''),\n"
                               "  lead: JSON.stringify([null, 1], undefined, 0),\n"
                               "  object: JSON.stringify({ b: [1, args.missing], a: 2 }, null, 0),\n"
                               "}\n")
        self.assertEqual(fields, {"zero": "[1,null]", "empty": "[1,null]", "lead": "[null,1]",
                                  "object": '{"a":2,"b":[1,null]}'})

    def test_the_pretty_and_the_plain_form_agree_on_the_items(self):
        fields = self.run_main("return { pretty: JSON.stringify([1, args.missing, [null]], null, 1) }\n")
        self.assertEqual(fields, {"pretty": '[\n 1,\n null,\n [\n  null\n ]\n]'})

    def test_empty_arrays_and_objects_stay_different_in_both_forms(self):
        fields = self.run_main("return { plain: JSON.stringify({ l: [], m: {} }), "
                               "pretty: JSON.stringify({ l: [], m: {} }, null, 1) }\n")
        self.assertEqual(fields, {"plain": '{"l":[],"m":{}}', "pretty": '{\n "l": [],\n "m": {}\n}'})

    def test_no_stringify_hands_a_table_to_the_encoder(self):
        for call in ("JSON.stringify(o)", "JSON.stringify(o, null)", "JSON.stringify(o, null, 0)",
                     "JSON.stringify(o, null, 2)"):
            main = main_of(f"const o = [args.a, 1]\nreturn {{ text: {call} }}\n")
            self.assertNotIn("json.encode(o", main, call)


class SortHoleTest(LuaTestCase):
    """A missing item in a sort without a comparator ends the run through wf.fail."""

    def test_a_missing_item_ends_the_run_wherever_it_is(self):
        for items in ("[args.missing, 'b', 'a']", "['b', args.missing, 'a']", "['b', 'a', args.missing]",
                      "[null, 'b']", "[undefined, 1]", "[args.missing]"):
            fields = self.run_main(f"const s = {items}.sort()\nreturn {{ n: s.length }}\n")
            self.assertEqual(fields, "FAIL sort_of_non_primitive", items)

    def test_a_list_of_strings_numbers_and_booleans_still_sorts(self):
        fields = self.run_main("return { text: JSON.stringify(['b', 'a', true, 10, 9].sort()), "
                               "none: JSON.stringify([].sort()) }\n")
        self.assertEqual(fields, {"text": '[10,9,"a","b",true]', "none": "[]"})

    def test_an_object_or_an_array_item_still_ends_the_run(self):
        for items in ("[{ a: 1 }, 'b']", "[[1], 'b']"):
            fields = self.run_main(f"const s = {items}.sort()\nreturn {{ n: s.length }}\n")
            self.assertEqual(fields, "FAIL sort_of_non_primitive", items)


class StringFormTest(LuaTestCase):
    """A template literal, String(x) and string + turn an array or an object into text as JavaScript does: an
    array joins its items' string forms with a comma, a hole or null is empty, an object is
    [object Object]."""

    def test_an_array_joins_its_items_with_commas(self):
        fields = self.run_main("const xs = ['a', 'b']\nreturn { template: `${xs}`, coerced: String(xs), "
                               "plus: 'list=' + xs, number: `${[1, 2.5, true]}` }\n")
        self.assertEqual(fields, {"template": "a,b", "coerced": "a,b", "plus": "list=a,b", "number": "1,2.5,true"})

    def test_a_hole_or_a_null_item_is_empty_and_nothing_ends_the_run(self):
        fields = self.run_main("const holes = [1, args.missing, 3]\nconst lead = [null, 'z']\n"
                               "return { holes: `${holes}`, lead: `${lead}`, last: `${[1, args.missing]}` }\n")
        self.assertEqual(fields, {"holes": "1,,3", "lead": ",z", "last": "1,"})

    def test_a_nested_array_flattens_through_its_own_string_form(self):
        fields = self.run_main("const nested = [[1, 2], [3], []]\nreturn { text: `${nested}` }\n")
        self.assertEqual(fields, {"text": "1,2,3,"})

    def test_an_empty_array_is_empty_text_and_an_empty_object_is_not(self):
        fields = self.run_main("const none = []\nconst o = {}\nreturn { a: `[${none}]`, b: `${o}` }\n")
        self.assertEqual(fields, {"a": "[]", "b": "[object Object]"})

    def test_an_object_is_object_object_alone_and_inside_an_array(self):
        fields = self.run_main("const o = { k: 1 }\nreturn { alone: `${o}`, plus: 'o=' + o, inside: `${[o, 'q']}` }\n")
        self.assertEqual(fields, {"alone": "[object Object]", "plus": "o=[object Object]",
                                  "inside": "[object Object],q"})

    def test_scalars_keep_their_forms(self):
        fields = self.run_main("return { a: `${1}`, b: `${1.5}`, c: `${true}`, d: `${args.missing}`, e: 'x' + 2 }\n")
        self.assertEqual(fields, {"a": "1", "b": "1.5", "c": "true", "d": "null", "e": "x2"})


class TryCatchTest(LuaTestCase):
    """A general `try`: a pcall over a closure, whose `return`, `break` and `continue` leave it as tags; script-level
    errors are caught with the value JavaScript would bind, and outside every `try` they still end the run."""

    def test_a_thrown_value_a_check_and_a_lua_error_are_caught_with_their_values(self):
        fields = self.run_main(
            "let a = null\ntry { throw new Error('boom') } catch (e) { a = e.name + ':' + e.message }\n"
            "let b = null\ntry { throw 'plain' } catch (e) { b = e }\n"
            "let c = null\ntry { const s = [{ k: 1 }, 'x'].sort() } catch (e) { c = e.code }\n"
            "let d = null\ntry { d = args.missing.deeper } catch (e) { d = e.name }\n"
            "let f = 'kept'\ntry { const f2 = 1 } catch { f = 'lost' }\n"
            "return { a, b, c, d, f }\n")
        self.assertEqual(fields, {"a": "Error:boom", "b": "plain", "c": "sort_of_non_primitive", "d": "TypeError",
                                  "f": "kept"})

    def test_return_break_and_continue_leave_the_closure(self):
        fields = self.run_main(
            "function pick(n) {\n  try {\n    if (n > 1) return 'big'\n    throw new Error('small')\n  } catch (e) {\n"
            "    return 'caught ' + e.message\n  }\n}\n"
            "const seen = []\nfor (const n of [1, 2, 3, 4]) {\n  try {\n    if (n === 2) continue\n"
            "    if (n === 4) break\n    seen.push(n)\n  } catch (e) {\n    seen.push(-1)\n  }\n}\n"
            "return { one: pick(1), two: pick(2), seen: seen.join(',') }\n")
        self.assertEqual(fields, {"one": "caught small", "two": "big", "seen": "1,3"})

    def test_nested_tries_rethrow_and_pass_tags_outward(self):
        fields = self.run_main(
            "let outer = null\nlet inner = null\n"
            "try {\n  try { throw new Error('first') } catch (e) { inner = e.message; throw new Error('second') }\n"
            "} catch (e) {\n  outer = e.message\n}\n"
            "const seen = []\nfor (const n of [1, 2, 3]) {\n  try {\n    try {\n      if (n === 2) break\n"
            "      seen.push(n)\n    } catch (e) { }\n  } catch (e) { }\n}\n"
            "function f() { try { try { return 'deep' } catch (e) { } } catch (e) { } return 'shallow' }\n"
            "return { outer, inner, seen: seen.join(','), deep: f() }\n")
        self.assertEqual(fields, {"outer": "second", "inner": "first", "seen": "1", "deep": "deep"})

    def test_outside_every_try_a_check_and_a_throw_still_end_the_run(self):
        head = "try { const z = 1 } catch (e) { }\n"
        self.assertEqual(self.run_main(head + "const s = [{ k: 1 }].sort()\nreturn { n: s.length }\n"),
                         "FAIL sort_of_non_primitive")
        self.assertEqual(self.run_main(head + "throw new Error('out')\n"), "FAIL script_error")
        # After a try the depth is back to 0: the same check after it ends the run.
        self.assertEqual(self.run_main("try { throw 1 } catch (e) { }\nconst s = [[1]].sort()\nreturn {}\n"),
                         "FAIL sort_of_non_primitive")

    def test_a_script_without_a_try_keeps_its_checks_on_wf_fail(self):
        main = main_of("const s = [args.a].sort()\nreturn { s }\n")
        self.assertNotIn("js_raise", main)
        self.assertIn('wf.fail("sort_of_non_primitive"', main)
        main = main_of("try { const z = 1 } catch (e) { }\nconst s = [args.a].sort()\nreturn { s }\n")
        self.assertIn('js_raise("sort_of_non_primitive"', main)

    def test_a_try_in_a_helper_run_as_a_child_catches_its_own_throw(self):
        result = translate_script(
            "async function check(f) {\n  try {\n    if (f === 'bad') throw new Error('bad ' + f)\n"
            "    return await agent('Check ' + f, " + TRY_AGENT + ")\n  } catch (e) {\n    return 'caught ' + e.message\n"
            "  }\n}\nconst out = await parallel(args.files.map(f => () => check(f)))\nreturn { out }\n")
        self.assertTrue(result["ok"], result)
        child = next(iter(result["children"].values()))["main.lua"]
        self.assertIn("pcall(function()", child)
        self.assertIn('js_throw("stage_threw", ', child)
        self.assertNotIn("js_try_depth", child)  # a child raises a catchable error with or without a try


class HeaderProvenanceTest(unittest.TestCase):
    """The header of main.lua names the script that made it and the translator that read it."""

    def test_the_header_holds_the_scripts_sha256_and_the_translator_version(self):
        source = script("const r = await agent('Look.', { model: 'haiku', effort: 'low', tools: ['Read'] })\n"
                        "return { r: r || 'none' }\n")
        main = translate_script_text(source)
        expected = hashlib.sha256(source.encode("utf-8")).hexdigest()
        self.assertIn(f"-- Script SHA-256: {expected}\n", main)
        self.assertIn(f"-- Translator version: {js2lua.TRANSLATOR_VERSION}\n", main)

    def test_the_hash_is_of_the_bytes_so_a_changed_script_has_another(self):
        with TemporaryDirectory() as root:
            path = Path(root) / "flow.js"
            path.write_bytes(b"return { a: 1 }\r\n")
            text, digest = js2lua.read_script(path)
            self.assertEqual(digest, hashlib.sha256(b"return { a: 1 }\r\n").hexdigest())
            self.assertEqual(text, "return { a: 1 }\n")
            path.write_bytes(b"return { a: 2 }\r\n")
            self.assertNotEqual(js2lua.read_script(path)[1], digest)

    def test_the_command_line_takes_no_version_below_one(self):
        with contextlib.redirect_stdout(io.StringIO()) as printed:
            self.assertEqual(js2lua.main(["x.js", "--version", "0"]), 1)
        self.assertIn("--version must be 1 or more", printed.getvalue())


def translate_script_text(source):
    return js2lua.translate(source, "flow", 1, "/abs/repo")["files"]["main.lua"]


VECTORS = REPO / "src" / "host" / "testdata" / "strict-schema-vectors.json"
CODEX = "vendor: 'codex', model: 'gpt-6.2-astra', effort: 'high', tools: ['Read']"
CLAUDE = "vendor: 'claude', model: 'haiku', effort: 'low', tools: ['Read']"


def schema_call(schema, vendor=CODEX, head=""):
    """A one-call script whose call has `schema`, given as JavaScript text, after the `head` statements."""
    source = call_source(f"{{ {vendor}, schema: {schema} }}")
    return source.replace("\nconst note", "\n" + head + "\nconst note", 1) if head else source


class SchemaLiteralTest(unittest.TestCase):
    """Which literals a schema may hold and how an unreadable vendor is treated."""

    def test_a_hexadecimal_number_in_a_schema_reads_like_any_number(self):
        result = js2lua.translate(schema_call("{ type: 'object', properties: { a: { type: 'integer', enum: [0x10, 1_000] } } }"),
                                  None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        self.assertIn("schema_made_strict", names_of(result["meaning_changes"]))
        self.assertNotIn("schema_unchecked", names_of(result["meaning_changes"]))
        self.assertIn("16", result["files"]["main.lua"])

    def test_a_vendor_that_is_not_a_literal_is_unknown_and_its_schema_unchecked(self):
        translator = js2lua.Translator([], "/abs/repo", None, None, None, None)
        self.assertIsNone(translator.variant_vendor({"vendor": {"k": "id", "name": "v", "line": 1}}))
        self.assertEqual(translator.variant_vendor({"vendor": {"k": "str", "value": "codex", "line": 1}}), "codex")
        self.assertEqual(translator.variant_vendor({}), "claude")
        schema = {"k": "object", "props": [("prop", "type", {"k": "str", "value": "string", "line": 1}, 1)], "line": 1}
        translator.check_schemas([{"vendor": {"k": "id", "name": "v", "line": 1}, "schema": schema}], 1)
        self.assertIn("schema_unchecked", names_of(translator.meaning))


class StrictSchemaTest(unittest.TestCase):
    """A Codex call's literal schema is made strict, or refused as the host would refuse it, when translating."""

    def test_the_translator_and_the_host_agree_on_every_shared_vector(self):
        vectors = json.loads(VECTORS.read_text(encoding="utf-8"))["vectors"]
        self.assertGreaterEqual(len(vectors), 20)
        for vector in vectors:
            self.assertEqual(js2lua.strict_violation(vector["schema"]), vector["pointer"], vector["name"])

    def test_a_schema_that_is_not_strict_is_made_strict_and_the_change_is_named(self):
        result = js2lua.translate(schema_call("{ type: 'object', properties: { a: { type: 'string' } } }"), None, 1,
                                  "/abs/repo")
        self.assertTrue(result["ok"], result)
        self.assertIn("schema_made_strict", names_of(result["meaning_changes"]))
        main = result["files"]["main.lua"]
        self.assertIn('additionalProperties = false', main)
        self.assertIn('required = {"a"}', main)
        self.assertIn("schema_made_strict", main.split("\n\n")[0])  # the header names it

    def test_every_object_node_and_every_property_is_made_strict(self):
        schema = ("{ type: 'object', properties: { list: { type: 'array', items: { type: 'object', properties: "
                  "{ x: { type: 'integer' }, y: { type: 'string' } }, required: ['y'] } }, "
                  "maybe: { anyOf: [{ type: 'object', properties: { z: { type: 'boolean' } } }, { type: 'null' }] } }, "
                  "required: ['list'], additionalProperties: true }")
        made, changed = js2lua.make_strict(json.loads(json.dumps(eval_js(schema))))
        self.assertTrue(changed)
        self.assertIsNone(js2lua.strict_violation(made))
        self.assertEqual(made["required"], ["list", "maybe"])
        self.assertEqual(made["properties"]["list"]["items"]["required"], ["y", "x"])
        self.assertIs(made["properties"]["list"]["items"]["additionalProperties"], False)
        self.assertEqual(made["properties"]["maybe"]["anyOf"][0]["required"], ["z"])
        again, changed = js2lua.make_strict(made)
        self.assertFalse(changed)
        self.assertEqual(again, made)

    def test_a_schema_already_strict_is_unchanged_and_names_nothing(self):
        strict = "{ type: 'object', properties: { a: { type: 'string' } }, required: ['a'], additionalProperties: false }"
        result = js2lua.translate(schema_call(strict), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        self.assertNotIn("schema_made_strict", names_of(result["meaning_changes"]))
        self.assertNotIn("schema_unchecked", names_of(result["meaning_changes"]))

    def test_a_keyword_outside_the_strict_subset_is_refused_with_the_hosts_pointer(self):
        result = js2lua.translate(schema_call("{ type: 'object', properties: { a: { type: 'string', minLength: 1 } } }"),
                                  None, 1, "/abs/repo")
        self.assertFalse(result["ok"])
        self.assertIn("schema_not_strict:/properties/a/minLength", names_of(result["problems"]))
        self.assertRegex("schema_not_strict:/properties/a/minLength", r"^[A-Za-z0-9_:.\-/~$]{1,80}$")
        root = js2lua.translate(schema_call("{ type: 'string' }"), None, 1, "/abs/repo")
        self.assertIn("schema_not_strict:/type", names_of(root["problems"]))

    def test_the_pointer_in_the_name_keeps_to_safe_characters(self):
        hostile = "a b\"\n\u00e9/~"
        result = js2lua.translate(schema_call("{ type: 'object', properties: { " + json.dumps(hostile) +
                                              ": { type: 'string', pattern: 'x' } } }"), None, 1, "/abs/repo")
        names = [name for name in names_of(result["problems"]) if name.startswith("schema_not_strict:")]
        self.assertEqual(len(names), 1, result["problems"])
        self.assertRegex(names[0], r"^[A-Za-z0-9_:.\-/~$]{1,80}$")

    def test_a_claude_call_keeps_its_schema_whatever_it_holds(self):
        schema = "{ type: 'object', properties: { a: { type: 'string', minLength: 1 } } }"
        result = js2lua.translate(schema_call(schema, CLAUDE), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        self.assertNotIn("schema_made_strict", names_of(result["meaning_changes"]))
        self.assertNotIn("additionalProperties", result["files"]["main.lua"])

    def test_a_schema_in_a_constant_is_made_strict_for_codex_and_left_alone_for_claude(self):
        head = "const shape = { type: 'object', properties: { a: { type: 'string' } } }"
        codex = js2lua.translate(schema_call("shape", CODEX, head), None, 1, "/abs/repo")
        self.assertTrue(codex["ok"], codex)
        self.assertIn("schema_made_strict", names_of(codex["meaning_changes"]))
        self.assertIn('additionalProperties = false', codex["files"]["main.lua"])
        claude = js2lua.translate(schema_call("shape", CLAUDE, head), None, 1, "/abs/repo")
        self.assertNotIn("schema_made_strict", names_of(claude["meaning_changes"]))
        self.assertNotIn("additionalProperties", claude["files"]["main.lua"].split("local shape")[-1])

    def test_a_default_vendor_of_codex_makes_the_schema_strict(self):
        source = call_source("{ model: 'gpt-6.2-astra', effort: 'high', tools: ['Read'], "
                             "schema: { type: 'object', properties: { a: { type: 'string' } } } }")
        result = js2lua.translate(source, None, 1, "/abs/repo", default_vendor="codex")
        self.assertIn("schema_made_strict", names_of(result["meaning_changes"]))

    def test_a_schema_the_translator_cannot_read_is_reported_and_left_to_the_host(self):
        head = "const shape = (name) => ({ type: 'object', properties: { [name]: { type: 'string' } } })"
        result = js2lua.translate(schema_call("args.schema", CODEX), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        self.assertIn("schema_unchecked", names_of(result["meaning_changes"]))
        self.assertNotIn("schema_unchecked", names_of(js2lua.translate(schema_call("args.schema", CLAUDE), None, 1,
                                                                       "/abs/repo")["meaning_changes"]))

    def test_a_schema_over_16384_bytes_is_refused_for_both_vendors(self):
        fields = ", ".join(f"f{i}: {{ type: 'string' }}" for i in range(700))
        for vendor in (CODEX, CLAUDE):
            result = js2lua.translate(schema_call("{ type: 'object', properties: { " + fields + " } }", vendor), None, 1,
                                      "/abs/repo")
            self.assertFalse(result["ok"], vendor)
            self.assertIn("schema_too_large", names_of(result["problems"]), vendor)
        small = ", ".join(f"f{i}: {{ type: 'string' }}" for i in range(20))
        self.assertTrue(js2lua.translate(schema_call("{ type: 'object', properties: { " + small + " } }", CLAUDE), None, 1,
                                         "/abs/repo")["ok"])

    def test_the_size_of_a_codex_schema_is_measured_after_it_is_made_strict(self):
        # 400 fields: under the limit as written, over it once every field is `required` and the object closed.
        fields = ", ".join(f"f{i}: {{ type: 'string' }}" for i in range(400))
        source = "{ type: 'object', properties: { " + fields + " } }"
        size = js2lua.minified_size(eval_js(source))
        self.assertLess(size, 16384)
        grown = js2lua.make_strict(eval_js(source))[0]
        self.assertGreater(js2lua.minified_size(grown), size)


def eval_js(text):
    """A JavaScript object literal of strings, arrays and objects as a Python value, through the translator's parser."""
    problems = []
    program = js2lua.parse("export const meta = { name: 'x' }\nconst v = " + text + "\n", problems)
    ok, value = js2lua.Translator(problems, None, None, None, None, None).json_literal(
        next(st for st in program if st["k"] == "var" and st["decls"][0][0] == ("id", "v"))["decls"][0][1], set())
    assert ok and not problems, problems
    return value


class AllowModelTest(unittest.TestCase):
    """`--allow-model VENDOR=MODEL` widens the grant's models, for a start that chooses another model."""

    def limits(self, result):
        self.assertTrue(result["ok"], result)
        return json.loads(result["files"]["bundle.json"])["needs"][0]["limits"]

    def test_an_allowed_model_joins_the_grant_of_its_vendor_only(self):
        result = js2lua.translate(fixture("vendors"), None, 1, "/abs/repo", command_prefixes=[["make", "test"]],
                                  allow_models=[("codex", "gpt-6.3-terra"), ("claude", "sonnet"),
                                                ("codex", "gpt-6.3-terra")])
        limits = self.limits(result)
        self.assertEqual(limits["models"], {"claude": ["haiku", "sonnet"], "codex": ["gpt-6.2-astra", "gpt-6.3-terra"]})
        self.assertEqual(limits["efforts"], {"claude": ["low"], "codex": ["high"]})
        # The calls themselves still name the script's models.
        main = result["files"]["main.lua"]
        self.assertNotIn("gpt-6.3-terra", main)
        self.assertNotIn("sonnet", main)

    def test_a_vendor_the_script_does_not_call_is_refused_not_added(self):
        source = call_source("{ model: 'haiku', effort: 'low', tools: ['Read'] }")
        result = js2lua.translate(source, None, 1, "/abs/repo", allow_models=[("codex", "gpt-6.3-terra")])
        self.assertFalse(result["ok"])
        self.assertIn("--allow-model codex=gpt-6.3-terra: the script has no call on codex", result["error"])

    def test_the_command_line_checks_each_value(self):
        script = str(HERE / "fixtures" / "vendors.js")
        for value in ("codex", "gemini=x", "codex=", "codex=a b", "=x", "codex=" + "m" * 65):
            with contextlib.redirect_stdout(io.StringIO()) as printed:
                self.assertEqual(js2lua.main([script, "--repository", "/abs/repo", "--allow-model", value]), 1, value)
            self.assertIn("--allow-model must be VENDOR=MODEL", printed.getvalue(), value)
        self.assertEqual(js2lua.allow_models(["claude=sonnet", "codex=gpt-6.3-terra", "claude=sonnet"]),
                         [("claude", "sonnet"), ("codex", "gpt-6.3-terra")])


def allow(database, env):
    """Lists, in the home of a test, its folder and the programs the agents' command prefixes name for every installed
    workflow, so that no start waits for a person."""
    programs = [p for p in (shutil.which(n, path="/usr/bin:/bin") for n in ("make", "cc")) if p]
    trial_list.write(CENTURION, database, env, [env["CENTURION_HOME"]], programs)


def run_allowed(run, database, env):
    """`run(database)`, a `js2lua.py --run`, after the list its start needs is written. A list entry names a workflow by
    the digest of what is installed, so the command runs first on a copy of the database, where its start waits."""
    with TemporaryDirectory(dir=Path(database).parent) as scratch:
        trial = str(Path(scratch) / "trial.db")
        with contextlib.closing(sqlite3.connect(database)) as source:
            with contextlib.closing(sqlite3.connect(trial)) as copy:
                source.backup(copy)
        if trial_list.waits(run(trial)):
            allow(trial, env)
    return run(database)


class RunTest(unittest.TestCase):
    """Install the translated bundles and run them to completion with the fake claude.

    Without the built binary the test is skipped, unless CENTURION_REQUIRE_RUN=1: the gate (`make test-all`) sets it, and
    then a missing binary or a missing fake claude is a failure."""

    @classmethod
    def setUpClass(cls):
        missing = [str(path) for path in (CENTURION, FAKE_CLAUDE) if not path.exists()]
        if not missing:
            return
        if os.environ.get("CENTURION_REQUIRE_RUN") == "1":
            raise AssertionError("CENTURION_REQUIRE_RUN=1 and these are missing: " + ", ".join(missing))
        raise unittest.SkipTest("needs the centurion binary and the fake claude: " + ", ".join(missing))

    def centurion(self, database, *args, **env):
        # The home is the database's directory, so nothing here reads or writes the real ~/.centurion.
        environ = dict(os.environ, CENTURION_CLAUDE=str(FAKE_CLAUDE), CENTURION_HOME=str(Path(database).parent))
        environ.update(env)
        if args[:2] == ("run", "start"):
            allow(database, environ)
        return subprocess.run([str(CENTURION), "--database", database, *args], capture_output=True, text=True,
                              env=environ, check=False)

    def result_of(self, run):
        """The run's result, from the `result:` line of `run start --wait`, or None."""
        for line in run.stdout.splitlines():
            if line.startswith("  result: "):
                return json.loads(line[len("  result: "):])
        return None

    def check_destructure(self, outcome):
        """The first and third answers of the parallel, the second skipped; and a list's names."""
        self.assertEqual(outcome["result"], {"first": "the answer", "third": "the answer", "low": 1, "high": 2})

    def test_translated_bundles_list_the_steps_they_take(self):
        """Each translated bundle, and each child bundle written beside it, is rehearsed: nothing it takes is missing
        from its manifest."""
        scripts = [("review.js", {"focus": "ok-findings"}), ("sequence.js", {"repos": ["alpha", "beta"]}),
                   ("plan-build-fix.js", {"task": "add a verb"}), ("fan-out.js", {}), ("pipeline.js", {}),
                   ("inline-items.js", {}), ("isolated.js", {}), ("then-parallel.js", {}), ("shapes.js", {})]
        taken = set()
        with TemporaryDirectory() as root:
            repo, database, env = self.run_env(root)
            for script, args in scripts:
                out = Path(root) / script.removesuffix(".js")
                self.assertEqual(js2lua.main([str(HERE / "fixtures" / script), "--out", str(out), "--repository",
                                              str(repo)]), 0, script)
                folder = js2lua.children_dir(out)
                children = sorted(folder.iterdir()) if folder.is_dir() else []
                for bundle in [out, *children]:
                    given = args if bundle == out else {"args": args, "params": {"a1": "x"}, "item": "x", "index": 0,
                                                        "cost_left": 1}
                    (bundle / "rehearsal.json").write_text(json.dumps(
                        {"schema_version": 1, "holds": ["agent.run"],
                         "cases": [{"name": "defaults", "input": given}]}))
                    words = ["workflow", "rehearse", str(bundle), "--with", str(LIBRARY), "--with", str(LIBRARY_V3)]
                    for child in children:
                        words += ["--with", str(child)]
                    walked = self.centurion(database, *words, **env)
                    said = walked.stdout + walked.stderr
                    self.assertIn("case defaults:", said, f"{script} {bundle.name}: {said}")
                    self.assertNotIn("not listed", said, f"{script} {bundle.name}: {said}")
                    manifest = json.loads((bundle / "bundle.json").read_text())
                    taken |= {(step["id"], step["kind"]) for step in manifest["steps"]}
        self.assertEqual(taken, {("phase-*.agent", "model"), ("phase-*.parallel", "child"), ("fanout", "child"),
                                 ("pipeline", "child")})

    def test_translated_bundles_complete(self):
        """The fixtures are three common shapes (fan-out and verify, sequential steps, plan, build and fix
        rounds) and the constructs that translate, each run to `completed` against the fake claude."""
        cases = [("review", '{"focus":"ok-findings"}', self.check_review),
                 ("sequence", '{"repos":["alpha","beta"]}', None),
                 ("then-parallel", '{"repos":["alpha","beta"]}', None),
                 ("plan-build-fix", '{"goal":"a change"}', self.check_plan_build_fix),
                 ("shapes", "{}", self.check_shapes),
                 ("edges", "{}", self.check_edges),
                 ("holes", "{}", self.check_holes),
                 ("stringify-holes", '{"present":1}', self.check_stringify_holes),
                 ("destructure", "{}", self.check_destructure)]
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
            for name, payload, check in cases:
                out = root / ("bundle-" + name)
                result = js2lua.main([str(HERE / "fixtures" / (name + ".js")), "--out", str(out),
                                      "--repository", str(repo), "--name", "fixture-" + name])
                self.assertEqual(result, 0, name)
                installed = self.centurion(database, "bundle", "install", str(out), **env)
                self.assertEqual(installed.returncode, 0, installed.stderr)
                bundle = json.loads((out / "bundle.json").read_text())
                run = self.centurion(database, "run", "start", f"{bundle['name']}@1", "--input", payload, "--wait",
                                     "--timeout", "60", "--local", **env)
                self.assertIn("completed", run.stdout, name + ": " + run.stdout + run.stderr)
                if check is not None:
                    outcome = self.result_of(run)
                    self.assertIsNotNone(outcome, name + ": " + run.stdout)
                    check(outcome)
            # A Set holds only strings, numbers and booleans: a missing item ends the run, and says so.
            out = root / "bundle-hole-set"
            self.assertEqual(js2lua.main([str(HERE / "fixtures" / "hole-set.js"), "--out", str(out),
                                          "--repository", str(repo), "--name", "fixture-hole-set"]), 0)
            self.assertEqual(self.centurion(database, "bundle", "install", str(out), **env).returncode, 0)
            run = self.centurion(database, "run", "start", "fixture-hole-set@1", "--input", "{}", "--wait",
                                 "--timeout", "60", "--local", **env)
            self.assertNotIn("completed", run.stdout)
            self.assertIn("set_of_non_primitive", run.stdout + run.stderr)
            # A sort without a comparator over a missing item ends the run too, and says so.
            out = root / "bundle-hole-sort"
            self.assertEqual(js2lua.main([str(HERE / "fixtures" / "hole-sort.js"), "--out", str(out),
                                          "--repository", str(repo), "--name", "fixture-hole-sort"]), 0)
            self.assertEqual(self.centurion(database, "bundle", "install", str(out), **env).returncode, 0)
            run = self.centurion(database, "run", "start", "fixture-hole-sort@1", "--input", "{}", "--wait",
                                 "--timeout", "60", "--local", **env)
            self.assertNotIn("completed", run.stdout)
            self.assertIn("sort_of_non_primitive", run.stdout + run.stderr)

    def test_string_forms_follow_javascript(self):
        """A template literal over an array or an object gives JavaScript's text through the host's own encoder."""
        with TemporaryDirectory() as root:
            root = Path(root)
            repo = root / "repo"
            repo.mkdir()
            repo = repo.resolve()
            subprocess.run(["git", "-C", str(repo), "init", "-q"], check=True)
            subprocess.run(["git", "-C", str(repo), "commit", "-q", "--allow-empty", "-m", "init"], check=True)
            worktrees = root / "worktrees"
            worktrees.mkdir()
            database = str(root / "centurion.db")
            env = {"CENTURION_WORKTREES": str(worktrees)}
            self.assertEqual(self.centurion(database, "db", "migrate", **env).returncode, 0)
            out = root / "bundle"
            self.assertEqual(js2lua.main([str(HERE / "fixtures" / "string-forms.js"), "--out", str(out),
                                          "--repository", str(repo), "--name", "fixture-string-forms"]), 0)
            self.assertEqual(self.centurion(database, "bundle", "install", str(out), **env).returncode, 0)
            run = self.centurion(database, "run", "start", "fixture-string-forms@1", "--input", "{}", "--wait",
                                 "--timeout", "60", "--local", **env)
            self.assertIn("completed", run.stdout, run.stdout + run.stderr)
            result = self.result_of(run)["result"]
            self.assertEqual(result, {"template": "a,b", "coerced": "a,b", "plus": "list=a,b", "holes": "1,,3",
                                      "nulls": ",z", "nested": "1,2,3", "none": "[]", "object": "[object Object]",
                                      "objectPlus": "o=[object Object]", "inArray": "[object Object],q",
                                      "plain": "x1.5true"})

    def test_a_mixed_translation_runs_on_both_vendors(self):
        """The vendors fixture, with `--command-prefix "make test"`: Claude builds and runs `make test`, Codex reviews,
        in one run against the fake claude and the fake codex."""
        with TemporaryDirectory() as root:
            root = Path(root)
            repo = root / "repo"
            repo.mkdir()
            repo = repo.resolve()
            subprocess.run(["git", "-C", str(repo), "init", "-q"], check=True)
            subprocess.run(["git", "-C", str(repo), "commit", "-q", "--allow-empty", "-m", "init"], check=True)
            worktrees = root / "worktrees"
            worktrees.mkdir()
            database = str(root / "centurion.db")
            env = {"CENTURION_WORKTREES": str(worktrees), "CENTURION_CODEX": str(FAKE_CODEX)}
            self.assertEqual(self.centurion(database, "db", "migrate", **env).returncode, 0)
            out = root / "bundle"
            self.assertEqual(js2lua.main([str(HERE / "fixtures" / "vendors.js"), "--out", str(out),
                                          "--repository", str(repo), "--command-prefix", "make test"]), 0)
            installed = self.centurion(database, "bundle", "install", str(out), **env)
            self.assertEqual(installed.returncode, 0, installed.stderr)
            run = self.centurion(database, "run", "start", "build-then-review-js@1", "--input", "{}", "--wait",
                                 "--timeout", "60", "--local", **env)
            self.assertIn("completed", run.stdout, run.stdout + run.stderr)
            self.assertEqual(self.result_of(run)["result"], {"built": "built", "review": "the answer"})
            # The effect log names the implementation that served each call: Claude with commands, then Codex.
            effects = self.centurion(database, "run", "effects", run.stdout.split()[0], **env).stdout
            self.assertIn('"implementation":"agent.run/claude-headless@2"', effects)
            self.assertIn('"implementation":"agent.run/codex-exec@1"', effects)
            self.assertIn('"commands":true', effects)

    def run_env(self, root, **extra):
        """A repository, a worktrees directory and a migrated database under `root`, for one run test."""
        root = Path(root)
        repo = root / "repo"
        repo.mkdir()
        repo = repo.resolve()
        subprocess.run(["git", "-C", str(repo), "init", "-q"], check=True)
        subprocess.run(["git", "-C", str(repo), "commit", "-q", "--allow-empty", "-m", "init"], check=True)
        worktrees = root / "worktrees"
        worktrees.mkdir()
        database = str(root / "centurion.db")
        env = {"CENTURION_WORKTREES": str(worktrees), **extra}
        self.assertEqual(self.centurion(database, "db", "migrate", **env).returncode, 0)
        return repo, database, env

    def install_translation(self, database, env, script, out, repo, *flags):
        self.assertEqual(js2lua.main([str(HERE / "fixtures" / script), "--out", str(out), "--repository", str(repo),
                                      *flags]), 0)
        children = js2lua.children_dir(out)
        for folder in [LIBRARY, LIBRARY_V3] + (sorted(children.iterdir()) if children.is_dir() else []) + [out]:
            installed = self.centurion(database, "bundle", "install", str(folder), **env)
            self.assertEqual(installed.returncode, 0, installed.stderr)

    def runs_by_item(self, database, env):
        """Each pipeline child run's id, by the item its result names."""
        listed = self.centurion(database, "run", "list", "--all", **env).stdout.splitlines()
        runs = {}
        for index, line in enumerate(listed):
            if index + 1 < len(listed) and listed[index + 1].startswith("  result: "):
                value = json.loads(listed[index + 1][len("  result: "):])
                item = (value.get("result") or {}).get("item") if isinstance(value.get("result"), dict) else None
                if item is not None:
                    runs[item] = line.split()[0]
        return runs

    def history(self, database, env, run):
        """The run's events as (time, name, key) triples."""
        events = []
        for line in self.centurion(database, "run", "history", run, **env).stdout.splitlines():
            parts = line.split()
            if len(parts) >= 3:
                events.append((parts[1], parts[2], parts[3] if len(parts) > 3 else ""))
        return events

    def test_a_helper_fan_out_runs_a_child_per_item_and_a_throw_is_a_null(self):
        with TemporaryDirectory() as root:
            repo, database, env = self.run_env(root)
            self.install_translation(database, env, "fan-out.js", Path(root) / "fan", repo)
            run = self.centurion(database, "run", "start", "fan-out-js@1", "--input", '{"files":["a","bad","c"]}',
                                 "--wait", "--timeout", "60", "--local", **env)
            self.assertIn("completed", run.stdout, run.stdout + run.stderr)
            outcome = self.result_of(run)
            self.assertEqual(outcome["result"], {"done": 2, "total": 3, "files": ["a", "c"]})
            # The children's logs reach the parent's, in item order.
            self.assertEqual(outcome["logs"], ["phase: Review", "fanout-1.item-1: reviewing a",
                                               "fanout-1.item-2: threw stage_threw: cannot review bad",
                                               "fanout-1.item-3: reviewing c"])

    def test_options_built_in_a_variable_reach_each_call(self):
        """Each call gets the model and effort its options resolve to: a const, a spread, a helper's callers and the
        operator's choice where a caller names none."""
        with TemporaryDirectory() as root:
            # The agent's environment is cleared, so a wrapper with the log's path written in it records each argv.
            log = Path(root) / "argv.log"
            wrapper = Path(root) / "claude"
            wrapper.write_text(f'#!/bin/sh\nprintf "%s\\n" "$*" >> "{log}"\nexec "{FAKE_CLAUDE}" "$@"\n')
            wrapper.chmod(0o755)
            repo, database, env = self.run_env(root, CENTURION_CLAUDE=str(wrapper))
            self.install_translation(database, env, "dynamic-options.js", Path(root) / "dyn", repo,
                                     "--default-model", "haiku", "--default-effort", "low")
            run = self.centurion(database, "run", "start", "dynamic-options-js@1", "--input", '{"who":"me"}',
                                 "--wait", "--timeout", "60", "--local", **env)
            self.assertIn("completed", run.stdout, run.stdout + run.stderr)
            calls = []
            for line in log.read_text().splitlines():
                argv = line.split()
                if "--model" not in argv:
                    continue  # the version check before the first call
                calls.append((argv[argv.index("--model") + 1], argv[argv.index("--effort") + 1]))
            self.assertEqual(calls, [("sonnet", "medium"), ("sonnet", "medium"), ("haiku", "low"), ("sonnet", "high"),
                                     ("haiku", "low"), ("haiku", "low")])
            # The labels computed when the run reached the call are in the run's logs.
            self.assertIn("reader me", " ".join(self.result_of(run)["logs"]))

    def test_a_pipeline_has_no_barrier_and_a_throwing_stage_is_a_null(self):
        with TemporaryDirectory() as root:
            repo, database, env = self.run_env(root)
            self.install_translation(database, env, "pipeline.js", Path(root) / "pipe", repo)
            run = self.centurion(database, "run", "start", "pipeline-js@1", "--input",
                                 '{"items":["slow","fast","boom"]}', "--wait", "--timeout", "60", "--local", **env)
            self.assertIn("completed", run.stdout, run.stdout + run.stderr)
            outcome = self.result_of(run)
            self.assertEqual(outcome["result"]["nulls"], 1)
            self.assertEqual([r["item"] for r in outcome["result"]["results"]], ["slow", "fast"])
            self.assertEqual(outcome["result"]["results"][1], {"item": "fast", "index": 1, "prev": "the answer",
                                                               "second": "the answer"})
            self.assertIn("pipeline-1.item-3: threw stage_threw: stage one refused boom", outcome["logs"])
            # The fast item reached stage two while the slow one was still in stage one: no barrier between items.
            runs = self.runs_by_item(database, env)
            slow = self.history(database, env, runs["slow"])
            fast = self.history(database, env, runs["fast"])
            slow_first_done = next(t for t, name, key in slow if name == "activity.completed" and "agent-1" in key)
            fast_second_started = next(t for t, name, key in fast if name == "activity.scheduled" and "agent-2" in key)
            self.assertLess(fast_second_started, slow_first_done)

    def test_an_engine_limit_in_a_pipeline_child_ends_the_parent(self):
        with TemporaryDirectory() as root:
            repo, database, env = self.run_env(root)
            self.install_translation(database, env, "pipeline.js", Path(root) / "pipe", repo)
            # Nine items of two calls each pass the default run's sixteen attempts.
            items = json.dumps({"items": list("abcdefghi")})
            run = self.centurion(database, "run", "start", "pipeline-js@1", "--input", items, "--wait", "--timeout",
                                 "120", "--local", **env)
            self.assertNotIn("completed", run.stdout)
            self.assertIn("parallel_child_failed", run.stdout + run.stderr)
            self.assertIn("resource_exhausted", run.stdout + run.stderr)

    def test_a_run_whose_cost_reaches_the_ceiling_starts_no_further_call(self):
        with TemporaryDirectory() as root:
            repo, database, env = self.run_env(root)
            out = Path(root) / "ceiling"
            # Each fake call records 0.0055 USD: after two calls the sum passes 0.01, so the third never starts.
            self.assertEqual(js2lua.main([str(HERE / "fixtures" / "ceiling.js"), "--out", str(out), "--repository",
                                          str(repo), "--max-run-usd", "0.01"]), 0)
            self.assertEqual(self.centurion(database, "bundle", "install", str(out), **env).returncode, 0)
            run = self.centurion(database, "run", "start", "ceiling-js@1", "--input", "{}", "--wait", "--timeout",
                                 "60", "--local", **env)
            self.assertIn("failed", run.stdout)
            error = json.loads(run.stdout.split("error: ", 1)[1].splitlines()[0])
            self.assertEqual(error["code"], "run_cost_ceiling")
            self.assertEqual(error["logs"], ["phase: Spend", "first done", "second done"])
            self.assertEqual(error["phase"], "Spend")
            run_id = run.stdout.split()[0]
            started = [key for _, name, key in self.history(database, env, run_id) if name == "activity.scheduled"]
            self.assertEqual(started, ["[phase-1.agent-1]", "[phase-1.agent-2]"])

    def run_ceiling_share(self, root, ceiling):
        """Runs ceiling-share.js over three items under @p ceiling; returns the run's output and its calls' metrics."""
        repo, database, env = self.run_env(root)
        self.install_translation(database, env, "ceiling-share.js", Path(root) / "share", repo, "--max-run-usd", ceiling)
        run = self.centurion(database, "run", "start", "ceiling-share-js@1", "--input", '{"xs":[1,2,3]}', "--wait",
                             "--timeout", "60", "--local", **env)
        metrics = self.centurion(database, "--json", "run", "metrics", run.stdout.split()[0], **env)
        self.assertEqual(metrics.returncode, 0, metrics.stdout + metrics.stderr)
        return run, json.loads(metrics.stdout)["total"]

    def test_children_share_what_is_left_of_the_ceiling(self):
        """Each child of a fan-out gets an equal share of what its parent has left, so the tree's spend stays within the
        ceiling plus the calls live when a share was reached. Each fake call records 0.0055 USD."""
        with TemporaryDirectory() as root:
            # 0.05 / 3 is about 0.0167 a child: three calls (0.0165) fit in each share, and the run completes.
            run, metrics = self.run_ceiling_share(root, "0.05")
            self.assertIn("completed", run.stdout, run.stdout + run.stderr)
            self.assertEqual(self.result_of(run)["result"], {"counts": [3, 3, 3]})
            self.assertEqual(metrics["calls"], 9)
            self.assertLessEqual(metrics["cost_usd"], 0.05)
        with TemporaryDirectory() as root:
            # 0.03 / 3 is 0.01 a child: after two calls (0.011) a child's third never starts, and the run ends. Without
            # the division each child would have had 0.03 and made its three calls, 0.0495 in all.
            run, metrics = self.run_ceiling_share(root, "0.03")
            self.assertIn("failed", run.stdout, run.stdout + run.stderr)
            error = json.loads(run.stdout.split("error: ", 1)[1].splitlines()[0])
            self.assertEqual(error["code"], "run_cost_ceiling")
            self.assertIn("reached its share, 0.01 USD, of the run's cost ceiling of 0.03 USD", error["message"])
            self.assertEqual(metrics["calls"], 6)
            self.assertLessEqual(metrics["cost_usd"], 0.03 + 3 * 0.0055)  # the ceiling plus one live call a child

    def test_paste_and_run_installs_everything_and_runs_with_the_delivery_profile(self):
        with TemporaryDirectory() as root:
            repo, database, env = self.run_env(root)
            # Nine items of two calls each: eighteen attempts, past the sixteen of a plain run start, within the
            # delivery profile's 4096.
            items = json.dumps({"items": list("abcdefghi")})
            environ = dict(os.environ, CENTURION_CLAUDE=str(FAKE_CLAUDE), CENTURION_HOME=str(Path(root)),
                           CENTURION_BIN=str(CENTURION), **env)
            run = run_allowed(lambda database: subprocess.run(
                [sys.executable, str(HERE / "js2lua.py"), str(HERE / "fixtures" / "pipeline.js"), "--run", "--repository",
                 str(repo), "--database", database, "--local", "--input", items, "--timeout", "120"],
                capture_output=True, text=True, env=environ, check=False), database, environ)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            lines = run.stdout.splitlines()
            grant = next(i for i, line in enumerate(lines) if line.startswith("grant"))
            meaning = next(i for i, line in enumerate(lines) if line == "meaning change: run_cost_ceiling")
            started = next(i for i, line in enumerate(lines) if line.startswith("run: "))
            settled = next(i for i, line in enumerate(lines) if "  completed  " in line)
            self.assertLess(grant, started)
            self.assertLess(meaning, started)
            self.assertLess(started, settled)
            self.assertEqual(lines[started].split()[1], lines[settled].split()[0])
            for name in ("centurion-agent-call@5", "pipeline-js-pipe-1@1", "pipeline-js@1"):
                self.assertTrue(any(line.startswith("installed " + name) for line in lines), name)
            outcome = json.loads(lines[settled + 1][len("  result: "):])
            self.assertEqual(len(outcome["result"]["results"]), 9)

    def test_parallel_items_with_a_body_run_as_child_runs_and_a_throw_is_a_null(self):
        with TemporaryDirectory() as root:
            repo, database, env = self.run_env(root)
            self.install_translation(database, env, "inline-items.js", Path(root) / "inline", repo)
            run = self.centurion(database, "run", "start", "inline-items-js@1", "--input",
                                 '{"files":["a","bad","c"]}', "--wait", "--timeout", "60", "--local", **env)
            self.assertIn("completed", run.stdout, run.stdout + run.stderr)
            outcome = self.result_of(run)
            self.assertEqual(outcome["result"]["reviews"], [{"file": "a", "index": 0, "answer": "the answer"},
                                                            {"file": "c", "index": 2, "answer": "the answer"}])
            self.assertEqual(outcome["result"]["nulls"], 1)
            self.assertEqual(outcome["result"]["pair"], ["the answer", "block item"])
            self.assertEqual(outcome["logs"], ["phase: Review", "fanout-1.item-1: reviewing a",
                                               "fanout-1.item-2: threw stage_threw: cannot review bad",
                                               "fanout-1.item-3: reviewing c"])

    def test_isolated_calls_each_write_in_a_worktree_of_their_own(self):
        """A call with isolation runs through version 3: one that changed its worktree keeps it under a ref, one that
        did not is removed, and the root's worktree sees none of their writes until the script merges them."""
        with TemporaryDirectory() as root:
            repo, database, env = self.run_env(root)
            self.install_translation(database, env, "isolated.js", Path(root) / "isolated", repo)
            run = self.centurion(database, "run", "start", "isolated-js@1", "--wait", "--timeout", "60", "--local", **env)
            self.assertIn("completed", run.stdout, run.stdout + run.stderr)
            outcome = self.result_of(run)
            self.assertEqual(outcome["result"], {"one": "edited", "pair": ["the answer", "edited"],
                                                 "helped": ["edited", "edited"]})
            # The four calls that wrote left a ref in the root run's own store, the one that only read left nothing, and
            # the repository holds none of them.
            stores = list((Path(root) / "states").glob("*.git"))
            self.assertEqual(len(stores), 1)
            refs = subprocess.run(["git", "--git-dir", str(stores[0]), "for-each-ref", "--format=%(refname)",
                                   "refs/centurion/calls"], capture_output=True, text=True, check=True).stdout.split()
            self.assertEqual(len(refs), 4)
            self.assertEqual(subprocess.run(["git", "-C", str(repo), "for-each-ref", "refs/centurion"],
                                            capture_output=True, text=True, check=True).stdout, "")
            worktrees = Path(root) / "worktrees"
            calls = [path for path in worktrees.glob("*.calls/*") if path.is_dir()]
            self.assertEqual(len(calls), 4)
            for path in calls:
                self.assertEqual((path / "NEW.txt").read_text(), "a new file\n")
            # The root counts the five worktrees it made against the grant, the removed one too.
            made = (next(worktrees.glob("*.calls")) / "made").read_text().split()
            self.assertEqual(len(made), 5)
            self.assertLess({path.name for path in calls}, set(made))
            # Beside the root's worktree are its calls' worktrees and the run's own home.
            roots = [path for path in worktrees.iterdir()
                     if path.is_dir() and not path.name.endswith((".calls", ".home"))]
            self.assertEqual(len(roots), 1)
            self.assertFalse((roots[0] / "NEW.txt").exists())

    def test_a_refused_tool_use_does_not_end_the_run_and_the_result_lists_it(self):
        """Against the fake claude, whose `denial` answer refuses a Bash call: the sequential call, the parallel item and
        the pipeline stage each go on with the vendor's answer, and the run's result lists the four refusals."""
        with TemporaryDirectory() as root:
            repo, database, env = self.run_env(root)
            self.install_translation(database, env, "refusals.js", Path(root) / "refusals", repo)
            run = self.centurion(database, "run", "start", "refusals-js@1", "--input", '{"items":["a","b"]}', "--wait",
                                 "--timeout", "60", "--local", **env)
            self.assertIn("completed", run.stdout, run.stdout + run.stderr)
            outcome = self.result_of(run)
            self.assertEqual(outcome["result"]["first"], "could not")
            self.assertEqual(outcome["result"]["pair"], ["could not", "the answer"])
            self.assertEqual(outcome["result"]["staged"], ["could not", "could not"])
            refusals = outcome["refusals"]
            self.assertEqual(len(refusals), 4, refusals)
            # A refused Bash call names no target: only a file tool's path or a search's pattern is kept.
            self.assertTrue(all(r["tool"] == "Bash" and "target" not in r for r in refusals), refusals)
            self.assertEqual(sum(1 for r in refusals if r["call"].startswith("pipeline-1.item-")), 2, refusals)

    def test_a_call_reads_a_read_directory_and_is_refused_a_write_there(self):
        """With `--read-dir`, against the fake claude, which reads the file through the directory the argv names and
        is refused the write there by the rules the argv carries: the run completes with the answer and the refusal."""
        with TemporaryDirectory() as root:
            repo, database, env = self.run_env(root)
            reference = (Path(root) / "reference")
            reference.mkdir()
            (reference / "notes.txt").write_text("teal\n")
            self.install_translation(database, env, "read-dir.js", Path(root) / "read-dir", repo, "--read-dir",
                                     str(reference))
            run = self.centurion(database, "run", "start", "read-dir-js@1", "--input", "{}", "--wait", "--timeout", "60",
                                 "--local", **env)
            self.assertIn("completed", run.stdout, run.stdout + run.stderr)
            outcome = self.result_of(run)
            self.assertEqual(outcome["result"]["answer"], "read teal")
            self.assertEqual(outcome["refusals"], [{"call": "phase-0.agent-1", "tool": "Write",
                                                    "target": str(reference.resolve() / "written.txt")}])
            self.assertFalse((reference / "written.txt").exists())

    def test_each_call_gets_its_cap_in_the_vendors_argv(self):
        """The call that names no budget runs under the run cost ceiling, the one that names its own under that."""
        with TemporaryDirectory() as root:
            log = Path(root) / "argv.log"
            wrapper = Path(root) / "claude"
            wrapper.write_text(f'#!/bin/sh\nprintf "%s\\n" "$*" >> "{log}"\nexec "{FAKE_CLAUDE}" "$@"\n')
            wrapper.chmod(0o755)
            repo, database, env = self.run_env(root, CENTURION_CLAUDE=str(wrapper))
            self.install_translation(database, env, "caps.js", Path(root) / "caps", repo, "--max-run-usd", "3")
            run = self.centurion(database, "run", "start", "caps-js@1", "--input", "{}", "--wait", "--timeout", "60",
                                 "--local", **env)
            self.assertIn("completed", run.stdout, run.stdout + run.stderr)
            budgets = []
            for line in log.read_text().splitlines():
                argv = line.split()
                if "--max-budget-usd" in argv:
                    budgets.append(argv[argv.index("--max-budget-usd") + 1])
            self.assertEqual(budgets, ["3", "0.25"])

    def test_the_grant_shown_before_a_run_names_what_a_codex_call_reads(self):
        """A grant that names Codex is followed by the tool folders every Codex call can read, the host's own list."""
        grants = [{"capability": "agent.run", "limits": {"vendors": ["claude", "codex"]}}]
        note = js2lua.codex_grant_note({"needs": grants})
        for directory in js2lua.CODEX_TOOL_DIRECTORIES:
            self.assertIn(directory, note)
        self.assertIn("git directory", note)
        self.assertIsNone(js2lua.codex_grant_note({"needs": [{"capability": "agent.run", "limits": {"vendors": ["claude"]}}]}))
        self.assertIsNone(js2lua.codex_grant_note({}))
        # The host's constant is the same list, in the same order.
        header = (REPO / "src" / "capabilities" / "agent_contract.cppm").read_text()
        listed = re.search(r"codex_tool_directories\s*=\s*std::to_array<std::string_view>\(\{([^}]*)\}\)", header)
        self.assertIsNotNone(listed)
        self.assertEqual(tuple(re.findall(r'"([^"]+)"', listed.group(1))), js2lua.CODEX_TOOL_DIRECTORIES)

    def test_run_warns_before_the_start_about_args_the_input_lacks(self):
        """The script reads args.name and args.count and the input gives only name: `--run` warns about count before
        the run starts, and the run still goes on with it undefined, as JavaScript would."""
        with TemporaryDirectory() as root:
            repo, database, env = self.run_env(root)
            environ = dict(os.environ, CENTURION_CLAUDE=str(FAKE_CLAUDE), CENTURION_HOME=str(Path(root)),
                           CENTURION_BIN=str(CENTURION), **env)
            run = run_allowed(lambda database: subprocess.run(
                [sys.executable, str(HERE / "js2lua.py"), str(HERE / "fixtures" / "read-args.js"), "--run", "--repository",
                 str(repo), "--database", database, "--local", "--input", '{"name":"ada"}', "--timeout", "120"],
                capture_output=True, text=True, env=environ, check=False), database, environ)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            lines = run.stdout.splitlines()
            warned = [i for i, line in enumerate(lines) if line.startswith("warning: ")]
            self.assertEqual(len(warned), 1, run.stdout)
            self.assertIn("args.count", lines[warned[0]])
            self.assertNotIn("args.name", lines[warned[0]])
            started = next(i for i, line in enumerate(lines) if line.startswith("run: "))
            self.assertLess(warned[0], started)
            settled = next(i for i, line in enumerate(lines) if "  completed  " in line)
            outcome = json.loads(lines[settled + 1][len("  result: "):])
            self.assertEqual(outcome["result"]["many"], "missing")

    def paste_and_run(self, root, repo, database, env, script, *flags):
        """`js2lua.py SCRIPT --run` against the fake claude, in its own process; the process's output."""
        environ = dict(os.environ, CENTURION_CLAUDE=str(FAKE_CLAUDE), CENTURION_HOME=str(Path(root)),
                       CENTURION_BIN=str(CENTURION), **env)
        return run_allowed(lambda database: subprocess.run(
            [sys.executable, str(HERE / "js2lua.py"), str(script), "--run", "--repository", str(repo), "--database",
             database, "--local", "--timeout", "120", *flags],
            capture_output=True, text=True, env=environ, check=False), database, environ)

    def test_an_install_without_a_version_reuses_an_unchanged_script_and_takes_the_next_free_one_for_an_edit(self):
        """Without `--version` the install walks 1, 2, ... to the first version that is new or unchanged: the same script
        twice is `unchanged`, an edit is version 2, the edit reverted is version 1 again, and the installed source's
        header holds the script's SHA-256."""
        with TemporaryDirectory() as root:
            repo, database, env = self.run_env(root)
            first = "export const meta = { name: 'walk-js' }\nconst a = await agent('Say one. ok-text', " \
                    "{ model: 'haiku', effort: 'low', tools: ['Read'] })\nreturn { a }\n"
            second = first.replace("Say one.", "Say two.")
            path = Path(root) / "walk.js"

            def start(text):
                path.write_text(text)
                run = self.paste_and_run(root, repo, database, env, path)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                return run.stdout

            out = start(first)
            self.assertIn("installed walk-js@1", out)
            self.assertIn("bundle: walk-js@1", out)
            out = start(first)
            self.assertIn("unchanged walk-js@1", out)
            self.assertIn("bundle: walk-js@1", out)
            out = start(second)
            self.assertIn("installed walk-js@2", out)
            self.assertIn("bundle: walk-js@2", out)
            out = start(first)
            self.assertIn("unchanged walk-js@1", out)
            self.assertIn("bundle: walk-js@1", out)
            # The runs' frozen source says which script made it.
            exported = self.centurion(database, "run", "list", "--all", **env).stdout
            digests = {hashlib.sha256(text.encode("utf-8")).hexdigest() for text in (first, second)}
            run_ids = [line.split()[0] for line in exported.splitlines() if line and not line.startswith(" ")]
            frozen = "".join(self.centurion(database, "run", "export", run_id, **env).stdout for run_id in run_ids)
            for digest in digests:
                self.assertIn("Script SHA-256: " + digest, frozen)
            # A pinned version is installed as it is and refused when the text differs.
            path.write_text(second)
            pinned = self.paste_and_run(root, repo, database, env, path, "--version", "1")
            self.assertEqual(pinned.returncode, 1, pinned.stdout)
            self.assertIn("pass --version 2", pinned.stdout)

    def test_a_codex_schema_that_was_not_strict_runs_once_made_strict(self):
        """The host refuses a Codex schema outside the strict subset, so a script whose schema is not strict used to fail
        at its call. Translated, the schema is strict and the codex the host launches receives it so."""
        with TemporaryDirectory() as root:
            log = Path(root) / "schema.json"
            wrapper = Path(root) / "codex"
            wrapper.write_text('#!/bin/sh\nprevious=\nfor arg in "$@"; do\n'
                               f'  [ "$previous" = "--output-schema" ] && cat "$arg" > "{log}"\n'
                               '  previous=$arg\ndone\n'
                               f'exec "{FAKE_CODEX}" "$@"\n')
            wrapper.chmod(0o755)
            repo, database, env = self.run_env(root, CENTURION_CODEX=str(wrapper))
            self.install_translation(database, env, "codex-schema.js", Path(root) / "bundle", repo)
            run = self.centurion(database, "run", "start", "codex-schema-js@1", "--input", "{}", "--wait", "--timeout",
                                 "60", "--local", **env)
            self.assertIn("completed", run.stdout, run.stdout + run.stderr)
            self.assertEqual(self.result_of(run)["result"]["review"], {"verdict": "clean", "findings": []})
            schema = json.loads(log.read_text())
            self.assertIsNone(js2lua.strict_violation(schema))
            self.assertEqual(schema["required"], ["verdict", "findings"])

    def test_an_allowed_model_is_in_the_grant_that_run_prints_before_it_installs(self):
        with TemporaryDirectory() as root:
            repo, database, env = self.run_env(root, CENTURION_CODEX=str(FAKE_CODEX))
            run = self.paste_and_run(root, repo, database, env, HERE / "fixtures" / "codex-schema.js",
                                     "--allow-model", "codex=gpt-6.3-terra")
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            lines = run.stdout.splitlines()
            granted = next(i for i, line in enumerate(lines) if "gpt-6.3-terra" in line)
            self.assertTrue(lines[granted].startswith("  agent.run: "), lines[granted])
            self.assertIn('"gpt-6.2-astra"', lines[granted])
            installed = next(i for i, line in enumerate(lines) if line.startswith("installed "))
            self.assertLess(granted, installed)
            # The run itself still uses the model the script names.
            self.assertIn("completed", run.stdout)

    def test_isolated_calls_past_the_grant_end_the_run_refused(self):
        with TemporaryDirectory() as root:
            repo, database, env = self.run_env(root)
            self.install_translation(database, env, "isolated.js", Path(root) / "isolated", repo,
                                     "--isolated-worktrees", "2")
            run = self.centurion(database, "run", "start", "isolated-js@1", "--wait", "--timeout", "60", "--local", **env)
            self.assertIn("failed", run.stdout, run.stdout + run.stderr)
            self.assertIn("isolated worktrees are used", run.stdout + run.stderr)

    def test_try_catches_script_level_errors_and_never_a_boundary(self):
        """A `throw`, the translator's own checks and a Lua error inside `try` are caught and the run completes; a library
        refusal, an activity failure and an engine limit inside `try` still end the run with their own code; a `try`
        around a completed call replays to the same result; and outside every `try` a `throw` ends the run."""
        with TemporaryDirectory() as root:
            repo, database, env = self.run_env(root)
            out = Path(root) / "try"
            self.install_translation(database, env, "try-catch.js", out, repo)

            def start(mode, *extra):
                return self.centurion(database, "run", "start", f"{extra[0] if extra else 'try-catch-js'}@1", "--input",
                                      json.dumps({"mode": mode}), "--wait", "--timeout", "120", "--local", **env)

            def failure(run):
                self.assertIn("failed", run.stdout, run.stdout + run.stderr)
                return json.loads(run.stdout.split("error: ", 1)[1].splitlines()[0])

            run = start("caught")
            self.assertIn("completed", run.stdout, run.stdout + run.stderr)
            outcome = self.result_of(run)
            self.assertEqual(outcome["result"], {"thrown": "boom", "failed": "agent_failed", "typed": "TypeError",
                                                 "kept": "the answer"})
            self.assertEqual(outcome["logs"], ["phase: Try", "asking"])
            # Each call in a `try` was made once: the evaluations after it read its recorded result.
            scheduled = [key for _, name, key in self.history(database, env, run.stdout.split()[0])
                         if name == "activity.scheduled"]
            self.assertEqual(scheduled, ["[phase-1.agent-1]", "[phase-1.agent-2]"])

            # A library refusal inside `try` ends the run with the library's code, its log and its phase.
            error = failure(start("refused"))
            self.assertEqual(error["code"], "invalid_options")
            self.assertEqual(error["logs"], ["phase: Try"])
            self.assertEqual(error["phase"], "Try")

            # An engine limit inside `try`: twenty calls pass the sixteen attempts of a plain run start.
            run = start("limit")
            self.assertNotIn("completed", run.stdout)
            self.assertIn("resource_exhausted", run.stdout + run.stderr)

            # Outside every `try` a throw still ends the run with script_error.
            error = failure(start("thrown"))
            self.assertEqual(error["code"], "script_error")
            self.assertEqual(error["message"], "outside every try")

            # An activity failure inside `try`: the same bundle under a grant whose model the call does not name.
            manifest = json.loads((out / "bundle.json").read_text())
            manifest["name"] = "try-catch-refused-js"
            manifest["needs"][0]["limits"]["models"] = {"claude": ["sonnet"]}
            (out / "bundle.json").write_text(json.dumps(manifest, indent=2) + "\n")
            self.assertEqual(self.centurion(database, "bundle", "install", str(out), **env).returncode, 0)
            error = failure(start("activity", "try-catch-refused-js"))
            self.assertEqual(error["code"], "agent_input_refused")

    def check_review(self, outcome):
        self.assertEqual(outcome["result"]["reviewed"], 3)

    def check_plan_build_fix(self, outcome):
        # Round 1 does not pass (ok-findings has no `done`), round 2 does, and the loop breaks there.
        self.assertEqual(outcome["result"]["passed"], True)
        self.assertEqual(outcome["result"]["rounds"], 2)
        self.assertEqual([line for line in outcome["logs"] if line.startswith("phase: ")],
                         ["phase: Plan", "phase: Build 1", "phase: Verify 1", "phase: Build 2", "phase: Verify 2"])
        self.assertIn("round 1 did not pass", outcome["logs"])
        self.assertNotIn("round 2 did not pass", outcome["logs"])

    def check_shapes(self, outcome):
        result = outcome["result"]
        self.assertEqual(result["repos"], ["alpha", "beta"])  # de-duplicated, then sorted
        self.assertEqual(result["everything"], 5)
        self.assertEqual(result["unique"], 3)  # two titles from the flatMap, plus the one added
        self.assertEqual(result["hasExtra"], True)
        self.assertEqual(result["keys"], ["alpha", "beta"])
        self.assertEqual(result["entries"], 2)
        self.assertEqual(json.loads(result["report"]), {"repos": ["alpha", "beta"], "flat": [1, 2, 3]})
        self.assertTrue(result["report"].startswith('{\n  "flat": [\n    1,'))
        logged = [line for line in outcome["logs"] if line.startswith("{")]
        self.assertEqual(json.loads(logged[0])["notes"], {"alpha": "the answer", "beta": "the answer"})

    def check_holes(self, outcome):
        result = outcome["result"]
        # An array literal that starts with null or undefined is still an array.
        self.assertEqual(result["flatLen"], 4)
        self.assertEqual(result["prettyNull"], '[\n  null,\n  1\n]')
        self.assertEqual(result["prettyMissing"], '[\n  null,\n  1\n]')
        self.assertEqual(result["spreadLen"], 3)
        self.assertEqual(result["inner"], 2)

    def check_stringify_holes(self, outcome):
        # Every stringify, with or without an indent, writes every item and a missing one as null.
        result = outcome["result"]
        self.assertEqual(result["flat"], "[1,null]")
        self.assertEqual(result["zero"], "[1,null]")
        self.assertEqual(result["empty"], "[1,null]")
        self.assertEqual(result["missing"], "[1,null]")
        self.assertEqual(result["lead"], "[null,1]")
        self.assertEqual(result["inner"], '{"k":[null,2]}')
        self.assertEqual(result["pretty"], '[\n  1,\n  null\n]')

    def check_edges(self, outcome):
        result = outcome["result"]
        # An empty array and an empty object stay different, in the pretty form and in the plain one.
        self.assertEqual(result["empty"], '{\n  "list": [],\n  "map": {},\n  "nested": [\n    [],\n    {}\n  ]\n}')
        self.assertEqual(result["none"], "[]")
        self.assertEqual(result["filtered"], "[]")
        # Integers stay integers, and a fraction keeps its digits; keys are sorted, as the encoder writes them.
        self.assertEqual(result["numbers"],
                         '{\n "big": 1000000,\n "frac": 1.5,\n "int": 3,\n "neg": -2\n}')
        # Text outside ASCII is written as it is.
        self.assertEqual(result["text"], '{\n  "s": "caf\u00e9 \u4e2d"\n}')
        self.assertEqual(result["tabbed"], '[\n\t1,\n\t{\n\t\t"a": 1\n\t}\n]')
        self.assertEqual(result["compact"], '{"a":[1]}')
        # The default sort is by string, by byte; for text outside the first plane it is not JavaScript's order.
        self.assertEqual(result["words"], ["10", "9", "Z", "a", "b", "\u00e9"])
        self.assertEqual(result["numbersSorted"], [1, 10, 100, 9])
        self.assertEqual(result["astral"], ["\uff21", "\U0001f600"])
        self.assertEqual(result["flat"], "[1,2,[3]]")
        self.assertEqual(result["size"], 4)  # 1, "1", "a" and true: 1.0 is 1
        self.assertEqual(result["keys"], ["a", "b", "c"])
        self.assertEqual((result["first"], result["second"]), ("a", 2))


if __name__ == "__main__":
    unittest.main()
