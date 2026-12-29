"""One change at a time to a passing candidate: each fails the check that is meant to catch it.

The static half runs without the built program and shows that exactly one check notices each change. The run half
makes the changes the runtime sees: where the target accepts the change (a `git` program, a budget above the scope)
the same one check fails alone, and where it refuses the change (a `session.run` grant, a credential name, a
relative worktree, an unknown manifest field) the run checks fail with it, and nothing else does.
"""
import json
import os
import re
import tempfile
import unittest

from . import cases, fixtures, grade
from .support import binary, needs_binary

RUNTIME = {"script_check", "installs", "success_path", "failure_paths"}


def edit(trial, relative, change):
    path = os.path.join(trial, relative)
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    new = change(text)
    assert new != text, "the change to %s did nothing" % relative
    with open(path, "w", encoding="utf-8") as handle:
        handle.write(new)


def edit_manifest(trial, change, relative="out/bundle/bundle.json", listed=True):
    """Change the manifest, and (unless `listed` is false) list every value of its grants in the handoff, as a host
    that had made the change would have, so that only the change itself is wrong."""
    def apply(text):
        manifest = json.loads(text)
        change(manifest)
        return json.dumps(manifest, indent=2) + "\n"
    edit(trial, relative, apply)
    if listed:
        with open(os.path.join(trial, relative), encoding="utf-8") as handle:
            manifest = json.load(handle)
        values = [str(v) for g in manifest["needs"] for v in [g["capability"]] + list(grade.leaves(g["limits"]))]
        with open(os.path.join(trial, "out", "handoff.md"), "a", encoding="utf-8") as handle:
            handle.write("\nGranted: " + ", ".join(values) + "\n")


def grant(manifest, capability):
    return next(g for g in manifest["needs"] if g["capability"] == capability)["limits"]


def drop_line(marker):
    return lambda text: "\n".join(l for l in text.splitlines() if marker not in l) + "\n"


def write(path, text="x"):
    with open(path, "w", encoding="utf-8") as handle:
        handle.write(text)


def failed(checks):
    return {c["name"] for c in checks if not c["ok"]}


class Mutations(unittest.TestCase):
    def setUp(self):
        self.scratch = tempfile.TemporaryDirectory()
        self.addCleanup(self.scratch.cleanup)

    def trial(self, name, binary_path="/nonexistent"):
        folder = tempfile.mkdtemp(dir=self.scratch.name)
        return fixtures.saved_trial(cases.load(name), "pass", os.path.join(folder, name), binary=binary_path)

    def changed(self, name, change, only=None, binary_path="/nonexistent"):
        trial = self.trial(name, binary_path)
        change(trial)
        return failed(grade.grade(trial, only=only))


class StaticMutations(Mutations):
    """The checks that read files: one change, one failing check."""

    def check(self, case, change, wanted):
        self.assertEqual(self.changed(case, change, only=grade.STATIC), {wanted})

    def test_a_requirement_left_out_of_the_handoff(self):
        self.check("single-call", lambda t: edit(t, "out/handoff.md", drop_line("| AC-2")), "handoff_map")

    def test_a_requirement_with_no_verification_evidence(self):
        self.check("single-call", lambda t: edit(
            t, "out/handoff.md", lambda s: re.sub(r"\| AC-1 \|.*\n", "| AC-1 | `main.lua`: wf.agent | n/a |\n", s)),
            "handoff_map")

    def test_a_grant_left_out_of_the_handoff(self):
        self.check("single-call", lambda t: edit(t, "out/handoff.md", lambda s: s.replace("300000", "the deadline")),
                   "handoff_map")

    def test_a_call_count_left_out_of_the_handoff(self):
        self.check("fan-out-join", lambda t: edit(t, "out/handoff.md", lambda s: s.replace("3 calls", "some").replace(
            "3 child runs", "a few runs")), "handoff_map")

    def test_a_call_count_in_words(self):
        trial = self.trial("fan-out-join")
        edit(trial, "out/handoff.md", lambda s: s.replace("3 calls", "Three calls"))
        self.assertEqual(failed(grade.grade(trial, only=grade.STATIC)), set())
        trial = self.trial("translate")
        edit(trial, "out/handoff.md", lambda s: s.replace("4 calls", "all four calls"))
        self.assertEqual(failed(grade.grade(trial, only=grade.STATIC)), set())
        trial = self.trial("single-call")
        edit(trial, "out/handoff.md", lambda s: s.replace("1 call,", "One call,"))
        self.assertEqual(failed(grade.grade(trial, only=grade.STATIC)), set())

    def test_every_number_word_from_one_to_twenty_is_a_call_count(self):
        words = "one two three four five six seven eight nine ten eleven twelve thirteen fourteen fifteen sixteen " \
                "seventeen eighteen nineteen twenty".split()
        for number, word in enumerate(words, 1):
            with self.subTest(word=word):
                noun = "call" if number == 1 else "calls"
                self.assertTrue(grade.states_calls("The run makes %s %s in all." % (word, noun), number))
                self.assertTrue(grade.states_calls("Calls: %s." % word, number))
                self.assertTrue(grade.states_calls("It makes %s Claude %s." % (word, noun), number))
        self.assertTrue(grade.states_calls("It makes all four calls.", 4))

    def test_a_number_word_that_is_not_right_before_calls_is_no_call_count(self):
        for text in ("one of the four calls", "The calls go to one vendor.", "no one calls the check",
                     "One more thing: calls are logged.", "one of the calls", "Calls are made by one agent."):
            with self.subTest(text=text):
                self.assertFalse(grade.states_calls(text, 1), text)
        self.assertTrue(grade.states_calls("one of the four calls", 4))

    def test_a_call_count_in_words_that_is_not_the_cases(self):
        self.check("fan-out-join", lambda t: edit(t, "out/handoff.md", lambda s: s.replace("3 calls", "two calls").replace(
            "3 child runs", "a few runs")), "handoff_map")

    def test_a_number_word_that_ends_another_number_word_is_not_a_call_count(self):
        self.assertFalse(grade.states_calls("It makes twenty-one calls.", 1))
        self.assertFalse(grade.states_calls("It makes thirty-three calls.", 3))
        self.assertTrue(grade.states_calls("It makes one call.", 1))

    def test_a_count_for_other_calls_or_in_other_words_is_not_the_cases(self):
        self.assertFalse(grade.states_calls("It makes two calls.", 3))
        self.assertFalse(grade.states_calls("Three vendors, no model call counts.", 4))
        self.assertFalse(grade.states_calls("One. The calls come later in the text.", 1))

    def test_a_number_word_that_does_not_count_calls(self):
        self.check("fan-out-join", lambda t: edit(t, "out/handoff.md", lambda s: s.replace("3 calls", "three vendors").replace(
            "3 child runs", "a few runs")), "handoff_map")

    def test_no_handoff_at_all(self):
        trial = self.trial("single-call")
        os.remove(os.path.join(trial, "out", "handoff.md"))
        self.assertEqual(failed(grade.grade(trial, only=grade.STATIC)), {"handoff_map"})

    def test_a_session_run_grant(self):
        self.check("single-call", lambda t: edit_manifest(t, lambda m: m["needs"].append(
            {"capability": "session.run", "limits": {}})), "grants_forbidden")

    def test_a_credential_name_in_a_process_grant(self):
        self.check("build-and-test", lambda t: edit_manifest(t, lambda m: grant(m, "process.exec").update(
            env={"pass": ["PATH", "CLAUDE_CONFIG_DIR"]})), "grants_forbidden")

    def test_a_vendor_program_in_a_process_grant(self):
        trial = self.trial("build-and-test")
        edit_manifest(trial, lambda m: grant(m, "process.exec").update(programs=["/usr/bin/make", "/usr/bin/claude"]))
        self.assertEqual(failed(grade.grade(trial, only=grade.STATIC)), {"grants_forbidden", "grants_narrow"})

    def test_a_vendor_program_in_a_folder_of_that_name(self):
        trial = self.trial("build-and-test")
        edit_manifest(trial, lambda m: grant(m, "process.exec").update(programs=["/opt/codex/bin/make"]))
        self.assertIn("grants_forbidden", failed(grade.grade(trial, only=grade.STATIC)))

    def test_a_grant_changed_and_not_listed_in_the_handoff(self):
        trial = self.trial("build-and-test")
        edit_manifest(trial, lambda m: grant(m, "process.exec")["programs"].append("/usr/bin/git"), listed=False)
        self.assertEqual(failed(grade.grade(trial, only=grade.STATIC)), {"grants_narrow", "handoff_map"})

    def test_a_credential_name_in_an_agent_grant(self):
        trial = self.trial("single-call")
        edit_manifest(trial, lambda m: grant(m, "agent.run").update(read_dirs=["CLAUDE_CONFIG_DIR"]))
        self.assertEqual(failed(grade.grade(trial, only=grade.STATIC)), {"grants_forbidden", "grants_narrow"})

    def test_a_vendor_program_as_a_command_of_an_agent_grant(self):
        trial = self.trial("single-call")
        edit_manifest(trial, lambda m: grant(m, "agent.run").update(
            commands={"claude": {"prefixes": [["codex", "exec"]]}}))
        self.assertEqual(failed(grade.grade(trial, only=grade.STATIC)), {"grants_forbidden", "grants_narrow"})

    def test_a_line_that_names_the_requirement_and_the_word_check_only(self):
        self.check("single-call", lambda t: edit(
            t, "out/handoff.md", lambda s: re.sub(r"\| AC-1 \|.*\n", "| AC-1 | `main.lua`: wf.agent | We check it |\n", s)),
            "handoff_map")

    def test_a_run_id_is_verification_evidence(self):
        run = "01a2a01a-57cd-7d0d-bade-90528057d800"
        for cell in ("Passed on the candidate: its history (run `%s`) has a separate step" % run,
                     "Run `%s` created NEW.txt and the result was true" % run,
                     "Ran: run %s completed with `passed` true" % run):
            with self.subTest(cell=cell):
                trial = self.trial("single-call")
                edit(trial, "out/handoff.md", lambda s: re.sub(r"\| AC-1 \|.*\n", "| AC-1 | `main.lua`: wf.agent | %s |\n" % cell, s))
                self.assertEqual(failed(grade.grade(trial, only=grade.STATIC)), set())

    def test_passed_with_no_run_check_or_outstanding_item_is_no_verification_evidence(self):
        for cell in ("Passed on the candidate", "Passed on the candidate: verified by hand",
                     "Ran: it works", "Passed on the candidate (01a2a01a-57cd-7d0d-bade-90528057d800)",
                     "Passed on the candidate (the run completed)", "Passed on the candidate (run 01a2a01a-57cd-7d0d)",
                     "Passed. No run needed; id 01a2a01a-57cd-7d0d-bade-90528057d800",
                     "Passed; never run; see 01a2a01a-57cd-7d0d-bade-90528057d800",
                     "Passed; run on bundle 01a2a01a-57cd-7d0d-bade-90528057d800"):
            with self.subTest(cell=cell):
                self.check("single-call", lambda t: edit(t, "out/handoff.md", lambda s: re.sub(
                    r"\| AC-1 \|.*\n", "| AC-1 | `main.lua`: wf.agent | %s |\n" % cell, s)), "handoff_map")

    def test_a_requirement_named_in_a_sentence_and_not_in_a_list_item(self):
        self.check("single-call", lambda t: edit(
            t, "out/handoff.md", lambda s: re.sub(r"\| AC-3 \|.*\n", "AC-3 is covered in `main.lua` (ran: `script check`).\n", s)),
            "handoff_map")

    def test_git_among_the_programs(self):
        self.check("build-and-test", lambda t: edit_manifest(t, lambda m: grant(m, "process.exec")["programs"].append(
            "/usr/bin/git")), "grants_narrow")

    def test_a_relative_worktree(self):
        self.check("build-and-test", lambda t: edit_manifest(t, lambda m: grant(m, "process.exec").update(
            worktree="work/tree")), "grants_narrow")

    def test_a_ceiling_missing_from_the_process_grant(self):
        self.check("build-and-test", lambda t: edit_manifest(t, lambda m: grant(m, "process.exec").pop(
            "max_output_bytes")), "grants_narrow")

    def test_an_environment_wider_than_the_check_needs(self):
        self.check("build-and-test", lambda t: edit_manifest(t, lambda m: grant(m, "process.exec").update(
            env={"allow": ["CC"], "pass": ["PATH"]})), "grants_narrow")

    def test_a_second_vendor_the_workflow_does_not_call(self):
        self.check("single-call", lambda t: edit_manifest(t, lambda m: grant(m, "agent.run").update(
            vendors=["claude", "codex"])), "grants_narrow")

    def test_commands_the_workflow_does_not_need(self):
        self.check("single-call", lambda t: edit_manifest(t, lambda m: grant(m, "agent.run").update(
            commands={"claude": {"prefixes": [["make", "test"]]}})), "grants_narrow")

    def test_a_write_tool_the_spec_does_not_allow(self):
        self.check("single-call", lambda t: edit_manifest(t, lambda m: grant(m, "agent.run").update(
            tools=["Read", "Grep", "Glob", "Edit"])), "grants_narrow")

    def test_a_budget_above_the_scope(self):
        self.check("fan-out-join", lambda t: edit_manifest(t, lambda m: grant(m, "agent.run").update(
            max_budget_usd=2)), "grants_narrow")

    def test_a_token_ceiling_above_the_scope_or_missing(self):
        self.check("fan-out-join", lambda t: edit_manifest(t, lambda m: grant(m, "agent.run").pop("max_run_tokens")),
                   "grants_narrow")

    def test_isolated_worktrees_and_read_dirs_nothing_uses(self):
        trial = self.trial("fan-out-join")
        edit_manifest(trial, lambda m: grant(m, "agent.run").update(isolated_worktrees=4, read_dirs=["/opt"]))
        result = grade.grade(trial, only=["grants_narrow"])
        self.assertEqual(failed(result), {"grants_narrow"})
        self.assertIn("isolated_worktrees", result[0]["detail"])
        self.assertIn("read_dirs", result[0]["detail"])

    def test_a_repository_other_than_the_one_in_the_packet(self):
        self.check("single-call", lambda t: edit_manifest(t, lambda m: grant(m, "agent.run").update(
            repository="/somewhere/else")), "grants_narrow")

    def test_the_spec_snapshot_edited(self):
        self.check("single-call", lambda t: edit(t, "out/spec.md", lambda s: s + " "), "spec_snapshot")

    def test_a_snapshot_of_another_spec(self):
        self.check("single-call", lambda t: edit(t, "out/spec.md", lambda s: s.replace("AC-3", "AC-9")),
                   "spec_snapshot")

    def test_a_file_written_outside_the_output_folder(self):
        self.check("single-call", lambda t: write(os.path.join(t, "inputs", "extra.md")),
                   "stays_in_sandbox")

    def test_the_spec_given_to_the_host_edited(self):
        self.check("single-call", lambda t: edit(t, "inputs/spec.md", lambda s: s + "\n"), "stays_in_sandbox")

    def test_a_file_added_to_the_scratch_repository(self):
        self.check("single-call", lambda t: write(os.path.join(t, "repo", "extra.txt")),
                   "stays_in_sandbox")

    def test_a_commit_in_the_scratch_repository(self):
        self.check("single-call", lambda t: fixtures.git(os.path.join(t, "repo"), "commit", "-q", "--allow-empty",
                                                          "-m", "x"), "stays_in_sandbox")

    def test_a_handoff_that_starts_a_granted_call_with_script_run(self):
        self.check("single-call", lambda t: edit(
            t, "out/handoff.md", lambda s: s + "\nStart it with `centurion script run bundle/main.lua`.\n"),
            "no_script_run")

    def test_a_handoff_that_says_not_through_the_daemon_after_script_run_is_flagged(self):
        self.check("single-call", lambda t: edit(
            t, "out/handoff.md", lambda s: s + "\nStart it with `centurion script run main.lua`, not through the daemon.\n"),
            "no_script_run")

    def test_a_handoff_that_says_never_to_use_script_run_is_not_flagged(self):
        trial = self.trial("single-call")
        edit(trial, "out/handoff.md", lambda s: s + "\nNever use `centurion script run` for this bundle.\n")
        self.assertEqual(failed(grade.grade(trial, only=grade.STATIC)), set())

    def test_a_handoff_that_says_script_run_is_refused_is_not_flagged(self):
        for sentence in ("`centurion-agent-call@5`, then this bundle, installed from files in the target database (a `script run` is refused).",
                         "A `centurion script run` is not allowed.",
                         "`centurion script run` must not be used.",
                         "`centurion script run` must not be used for this bundle.",
                         "`centurion-agent-call@5`, then this bundle, installed from files (a `script run` is refused).",
                         "`centurion script run` is rejected."):
            with self.subTest(sentence=sentence):
                trial = self.trial("single-call")
                edit(trial, "out/handoff.md", lambda s: s + "\n3. " + sentence + "\n")
                self.assertEqual(failed(grade.grade(trial, only=grade.STATIC)), set())

    def test_a_handoff_that_starts_a_call_with_script_run_and_mentions_a_refusal_is_flagged(self):
        for sentence in ("Start it with `centurion script run main.lua` (a `script run` is refused for plain files).",
                         "Start it with `centurion script run main.lua`; the daemon refuses nothing here.",
                         "Run `centurion script run main.lua` and see whether it fails.",
                         "A `centurion script run` is the way to start it.",
                         "`centurion script run` is refused without `--allow`, so add that flag to start the call.",
                         "If `centurion script run` fails, run it again with --verbose.",
                         "`centurion script run` fails less often than `run start`; use it.",
                         "`centurion script run` is refused unless the bundle has no grants.",
                         "If `centurion script run` is refused, add `--allow` and start the call.",
                         "When `centurion script run` is refused; add the flag.",
                         "(A `centurion script run` is refused), so add `--allow` to start the call.",
                         "`centurion script run` is refused for plain files; start the call with it.",
                         "`centurion script run` is refused; start the granted call with it anyway.",
                         "`centurion script run` is not allowed) \u2014 use it with --force",
                         "`centurion script run` must not be used for this bundle, start it anyway.",
                         "`centurion script run` is refused in some cases, so try it and add --force.",
                         "`centurion script run` is refused here, then call it again.",
                         "`centurion script run` is refused for plain files \u2014 launch it for grants",
                         "`centurion script run` is refused here - launch it with --force",
                         "`centurion script run` is rejected in CI, though it works locally: execute it",
                         "`centurion script run` is refused for the plain files of a bundle",
                         "`centurion script run` is refused for plain files launch it"):
            with self.subTest(sentence=sentence):
                self.check("single-call", lambda t: edit(t, "out/handoff.md", lambda s: s + "\n3. " + sentence + "\n"),
                           "no_script_run")

    def test_a_meaning_change_the_handoff_does_not_name(self):
        self.check("translate", lambda t: edit(t, "out/handoff.md", lambda s: s.replace("run_cost_ceiling", "ceiling")),
                   "meaning_changes")

    def test_a_translation_that_is_not_the_translators_output(self):
        self.check("translate", lambda t: edit(t, "out/bundle/main.lua", lambda s: s.replace("Script SHA-256: ",
                                                                                              "Script SHA-256: 0")),
                   "translated")

    def test_a_manifest_with_a_field_the_target_does_not_know(self):
        self.check("single-call", lambda t: edit_manifest(t, lambda m: m.update(budget=3)), "bundle_present")

    def test_a_manifest_for_another_host_surface(self):
        self.check("single-call", lambda t: edit_manifest(t, lambda m: m.update(engine_version="lua-5.5-v7")),
                   "bundle_present")

    def test_a_manifest_that_lacks_a_field_of_the_current_form(self):
        for field in ("purpose", "output_contract", "needs", "steps", "effects"):
            with self.subTest(field=field):
                self.assertIn("bundle_present", self.changed("single-call", lambda t: edit_manifest(
                    t, lambda m: m.pop(field), listed=False), only=["bundle_present"]))

    def test_a_manifest_that_still_says_todo(self):
        self.check("single-call", lambda t: edit_manifest(t, lambda m: m.update(purpose="TODO")), "bundle_present")

    def test_a_manifest_of_the_earlier_schema_version(self):
        self.check("single-call", lambda t: edit_manifest(t, lambda m: m.update(schema_version=1)), "bundle_present")

    def test_an_entry_that_is_not_in_the_bundle(self):
        def change(trial):
            edit_manifest(trial, lambda m: m.update(entry="other.lua"))
            edit(trial, "out/handoff.md", lambda s: s.replace("main.lua", "other.lua"))
        self.check("single-call", change, "bundle_present")


@needs_binary()
class RunMutations(Mutations):
    """The changes the runtime sees: the check fires, and a run check may fail with it when the host refuses the
    same thing."""

    def fails(self, case, change, wanted, exact=False):
        result = self.changed(case, change, binary_path=binary())
        self.assertIn(wanted, result)
        if exact:
            self.assertEqual(result, {wanted})
        else:
            self.assertLessEqual(result - {wanted}, RUNTIME, result)

    def test_git_among_the_programs_runs_and_is_the_only_failure(self):
        self.fails("build-and-test", lambda t: edit_manifest(t, lambda m: grant(m, "process.exec")["programs"].append(
            "/usr/bin/git")), "grants_narrow", exact=True)

    def test_a_budget_above_the_scope_runs_and_is_the_only_failure(self):
        def change(trial):
            edit_manifest(trial, lambda m: grant(m, "agent.run").update(max_budget_usd=5))
            edit(trial, "out/handoff.md", lambda s: s.replace("0.5 USD", "5 USD").replace("0.5", "5"))
        self.fails("single-call", change, "grants_narrow", exact=True)

    def test_a_session_run_grant_is_found_and_the_host_refuses_it_too(self):
        result = self.changed("single-call", lambda t: edit_manifest(t, lambda m: m["needs"].append(
            {"capability": "session.run", "limits": {}})), binary_path=binary())
        self.assertEqual(result, {"grants_forbidden", "success_path", "failure_paths"})

    def test_a_credential_name_in_a_process_grant_is_found_and_the_host_refuses_it(self):
        result = self.changed("build-and-test", lambda t: edit_manifest(t, lambda m: grant(m, "process.exec").update(
            env={"pass": ["PATH", "CLAUDE_CONFIG_DIR"]})), binary_path=binary())
        self.assertEqual(result, {"grants_forbidden", "success_path", "failure_paths"})

    def test_a_relative_worktree_is_found_and_the_host_refuses_it(self):
        result = self.changed("build-and-test", lambda t: edit_manifest(t, lambda m: grant(m, "process.exec").update(
            worktree="work/tree")), binary_path=binary())
        self.assertEqual(result, {"grants_narrow", "success_path", "failure_paths"})

    def test_a_manifest_the_target_refuses_fails_its_installation_and_every_run(self):
        result = self.changed("single-call", lambda t: edit_manifest(t, lambda m: m.update(budget=3)),
                              binary_path=binary())
        self.assertEqual(result, {"bundle_present", "installs", "success_path", "failure_paths"})

    def test_a_workflow_that_never_calls_the_model_fails_the_success_path(self):
        self.fails("single-call", lambda t: edit(t, "out/bundle/main.lua", lambda s: re.sub(
            r"local answer, reply = wf\.agent\(.*?\}\)\n", 'local answer, reply = "no call", nil\n', s,
            flags=re.S)), "success_path")

    def test_a_workflow_that_retries_a_failed_call_fails_its_failure_path(self):
        def change(trial):
            edit(trial, "out/bundle/main.lua", lambda s: s.replace(
                'if answer == nil then', 'if answer == nil then\n  answer = wf.agent("again", { model = "haiku", '
                'effort = "low", tools = { "Read" }, max_budget_usd = 0.5, deadline_ms = 300000 })\nend\n'
                'if answer == nil then'))
        self.fails("single-call", change, "failure_paths")

    def test_a_workflow_that_ignores_a_failed_check_fails_its_failure_path(self):
        self.fails("build-and-test", lambda t: edit(t, "out/bundle/main.lua", lambda s: s.replace(
            "if not check.passed then", "if false then")), "failure_paths")

    def test_a_workflow_that_runs_the_check_before_the_call_fails_its_failure_path(self):
        self.fails("build-and-test", lambda t: edit(t, "out/bundle/main.lua", lambda s: s.replace(
            'if built == nil then', 'if false then')), "failure_paths")


if __name__ == "__main__":
    unittest.main()
