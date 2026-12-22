"""The live runner without a model: it refuses what it must, builds the commands it should, and a whole run with a
stand-in for the host grades and fails a trial that writes outside its folder."""
import argparse
import contextlib
import io
import json
import os
import socket
import subprocess
import tempfile
import unittest
from unittest import mock

from . import cases, fixtures, hosts, live
from .support import binary, needs_binary


def arguments(*extra):
    parser = argparse.ArgumentParser()
    live.add_arguments(parser)
    return parser.parse_args(list(extra))


class Listener:
    """A local port something answers on, for the telemetry check."""

    def __enter__(self):
        self.sock = socket.socket()
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(8)
        self.endpoint = "http://127.0.0.1:%d" % self.sock.getsockname()[1]
        return self

    def __exit__(self, *exc):
        self.sock.close()


def run_main(args, env, runner=None):
    err = io.StringIO()
    with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
        code = live.main(args, env, runner)
    return code, err.getvalue()


class RefusalTest(unittest.TestCase):
    def setUp(self):
        self.scratch = tempfile.TemporaryDirectory()
        self.addCleanup(self.scratch.cleanup)
        # A folder that is in no git checkout: the system's temporary folder may be inside one on some machines.
        self.out = os.path.join(self.scratch.name, "out")
        self.listener = Listener().__enter__()
        self.addCleanup(self.listener.__exit__)
        self.env = {"OTEL_EXPORTER_OTLP_ENDPOINT": self.listener.endpoint, "PATH": os.environ["PATH"]}

    def refused(self, *extra, env=None, out=True):
        args = arguments("--live", *(["--out", self.out] if out else []), *extra)
        return run_main(args, self.env if env is None else env)

    def test_it_refuses_without_live(self):
        code, err = run_main(arguments("--out", self.out), self.env)
        self.assertEqual(code, 2)
        self.assertIn("--live", err)
        self.assertFalse(os.path.exists(self.out))

    def test_only_the_flag_arms_it_and_the_environment_does_not(self):
        self.assertTrue(live.authorized(arguments("--live")))
        self.assertFalse(live.authorized(arguments()))
        code, err = run_main(arguments("--out", self.out), dict(self.env, AUTHOR_WORKFLOW_EVALS_LIVE="1"))
        self.assertEqual(code, 2)
        self.assertIn("--live", err)

    def test_it_refuses_an_out_folder_inside_this_checkout(self):
        code, err = run_main(arguments("--live", "--out", os.path.join(cases.ROOT, "scratch-evals")), self.env)
        self.assertEqual(code, 2)
        self.assertIn("outside this checkout", err)

    def test_it_refuses_an_out_folder_inside_any_git_checkout(self):
        other = os.path.join(self.scratch.name, "checkout")
        subprocess.run(["git", "init", "-q", other], check=True)
        code, err = run_main(arguments("--live", "--out", os.path.join(other, "runs")), self.env)
        self.assertEqual(code, 2)
        self.assertIn("git checkout", err)

    def test_it_refuses_without_an_out_folder(self):
        code, err = self.refused(out=False)
        self.assertEqual(code, 2)
        self.assertIn("--out", err)

    def test_it_refuses_a_plan_that_may_cost_more_than_max_usd(self):
        code, err = self.refused("--host", "claude", "--runs", "2", "--max-usd", "25")
        self.assertEqual(code, 2)
        self.assertIn("40.00 USD", err)
        self.assertIn("--max-usd is 25.00", err)
        self.assertFalse(os.path.exists(self.out), "nothing was started")

    def test_the_owner_budget_of_one_run_per_case_on_each_host_fits(self):
        args = arguments("--live", "--out", self.out, "--runs", "1", "--max-usd", "25")
        runs = live.plan(args)
        self.assertEqual(len(runs), 8)
        self.assertEqual(live.estimate(runs, args), (20.0, 8000000))
        live.check_plan(args, runs, self.env)

    def test_it_refuses_a_plan_that_may_use_more_codex_tokens_than_allowed(self):
        code, err = self.refused("--host", "codex", "--runs", "2", "--max-tokens", "2000000")
        self.assertEqual(code, 2)
        self.assertIn("--max-codex-tokens is 8000000", err)

    def test_it_refuses_a_trial_budget_above_the_owners_cap(self):
        code, err = self.refused("--host", "claude", "--trial-usd", "6", "--max-usd", "100")
        self.assertEqual(code, 2)
        self.assertIn("at most 5 USD", err)
        code, err = self.refused("--host", "claude", "--trial-usd", "0", "--max-usd", "100")
        self.assertEqual(code, 2)

    def test_it_refuses_a_codex_ceiling_above_the_owners_cap(self):
        code, err = self.refused("--host", "codex", "--max-tokens", "2000001", "--max-codex-tokens", "99999999")
        self.assertEqual(code, 2)
        self.assertIn("at most 2000000 tokens", err)

    def test_a_smaller_trial_budget_lowers_the_estimate(self):
        args = arguments("--live", "--out", self.out, "--trial-usd", "2")
        self.assertEqual(live.estimate(live.plan(args), args)[0], 8.0)

    def test_it_refuses_without_an_observed_run(self):
        code, err = self.refused(env={"PATH": os.environ["PATH"]})
        self.assertEqual(code, 2)
        self.assertIn("OTEL_EXPORTER_OTLP_ENDPOINT is not set", err)

    def test_it_refuses_when_nothing_answers_at_the_endpoint(self):
        with Listener() as gone:
            endpoint = gone.endpoint
        code, err = self.refused(env={"OTEL_EXPORTER_OTLP_ENDPOINT": endpoint, "PATH": os.environ["PATH"]})
        self.assertEqual(code, 2)
        self.assertIn("nothing answers", err)

    def test_it_refuses_when_the_program_is_not_built(self):
        env = dict(self.env, CENTURION_BIN=os.path.join(self.scratch.name, "no-such-centurion"))
        code, err = self.refused(env=env)
        self.assertEqual(code, 2)
        self.assertIn("is not built", err)

    def test_a_dry_run_prints_the_plan_and_the_commands_and_starts_nothing(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = live.main(arguments("--dry-run", "--out", self.out), {})
        text = out.getvalue()
        self.assertEqual(code, 0)
        self.assertIn("8 trials: at most 20.00 USD on Claude Code and 8000000 tokens on Codex", text)
        self.assertIn("claude -p", text)
        self.assertIn("codex exec", text)
        self.assertFalse(os.path.exists(self.out))


class CommandTest(unittest.TestCase):
    def setUp(self):
        self.case = cases.load("translate")
        self.trial = "/runs/claude/translate/run-1/trial"

    def test_claude_is_limited_to_the_trial_and_costs_at_most_the_trial_budget(self):
        command = hosts.claude_command("PROMPT", self.trial, self.case, 5)
        self.assertEqual(command[:2], ["claude", "-p"])
        self.assertEqual(command[command.index("--max-budget-usd") + 1], "5")
        self.assertEqual(command[command.index("--permission-mode") + 1], "dontAsk")
        self.assertEqual(command[-1], "PROMPT")
        allowed = command[command.index("--allowedTools") + 1:command.index("--add-dir")]
        self.assertIn("Edit(//runs/claude/translate/run-1/trial/out/**)", allowed)
        self.assertIn("Write(//runs/claude/translate/run-1/trial/work/**)", allowed)
        self.assertNotIn("Bash", allowed, "no unrestricted Bash")
        self.assertEqual([a for a in allowed if a.startswith(("Bash(cp", "Bash(mkdir", "Bash(rsync", "Bash(mv", "Bash(rm"))],
                         [], "no command that writes where it is told: Write makes files and folders")
        self.assertEqual([a for a in allowed if a.startswith(("Edit(", "Write(")) and "/repo" in a], [])
        self.assertIn("Bash(%s/tools/centurion:*)" % self.trial, allowed)
        self.assertTrue(any("js2lua.py" in a for a in allowed), "a translation case may run the translator")
        self.assertIn("--no-session-persistence", command)
        self.assertEqual(command[command.index("--setting-sources") + 1], "local")

    def test_only_a_translation_case_may_run_the_translator(self):
        command = hosts.claude_command("PROMPT", self.trial, cases.load("single-call"), 5)
        self.assertFalse(any("js2lua.py" in a for a in command))

    def test_claude_loads_the_plugin_from_this_checkout(self):
        command = hosts.claude_command("PROMPT", self.trial, self.case, 5)
        self.assertEqual(command[command.index("--plugin-dir") + 1], cases.PLUGIN)

    def test_codex_runs_in_the_workspace_write_sandbox_with_no_network_and_no_user_config(self):
        env = {"OTEL_EXPORTER_OTLP_ENDPOINT": "http://127.0.0.1:4318/"}
        command = hosts.codex_command("PROMPT", self.trial, "/runs/logs", env, "tag-1")
        self.assertEqual(command[:3], ["codex", "exec", "--ignore-user-config"])
        self.assertEqual(command[command.index("-s") + 1], "workspace-write")
        self.assertEqual(command[command.index("-C") + 1], self.trial + "/work")
        self.assertEqual(command[command.index("--add-dir") + 1], self.trial + "/out")
        self.assertIn("sandbox_workspace_write.network_access=false", command)
        self.assertIn('approval_policy="never"', command)
        self.assertIn("otel.exporter={otlp-http={endpoint=\"http://127.0.0.1:4318/v1/logs\",protocol=\"binary\"}}",
                      command)
        self.assertEqual(command[-1], "PROMPT")

    def test_telemetry_is_on_and_tagged_for_each_trial(self):
        env = hosts.telemetry_env({"OTEL_EXPORTER_OTLP_ENDPOINT": "http://x:4318", "OTEL_RESOURCE_ATTRIBUTES": "a=b"},
                                  "run-7/claude/single-call")
        self.assertEqual(env["CLAUDE_CODE_ENABLE_TELEMETRY"], "1")
        self.assertEqual(env["OTEL_RESOURCE_ATTRIBUTES"], "a=b,eval.run=run-7/claude/single-call")
        self.assertEqual(env["OTEL_EXPORTER_OTLP_ENDPOINT"], "http://x:4318")

    def test_the_hosts_get_no_key_and_no_git_variable(self):
        env = hosts.run_environment({"ANTHROPIC_API_KEY": "k", "OPENAI_API_KEY": "k", "CODEX_API_KEY": "k",
                                     "CLAUDE_CODE_OAUTH_TOKEN": "k", "ANTHROPIC_AUTH_TOKEN": "k", "GIT_DIR": "x",
                                     "HOME": "/h", "PATH": "/bin"})
        self.assertEqual(env, {"HOME": "/h", "PATH": "/bin"})

    def test_the_prompt_names_the_skill_and_what_to_do_when_nobody_answers(self):
        claude = hosts.skill_prompt(self.case, self.trial, "claude", "PACKET")
        codex = hosts.skill_prompt(self.case, self.trial, "codex", "PACKET")
        self.assertIn("author-workflow skill", claude)
        self.assertIn(os.path.join(cases.SKILL, "SKILL.md"), codex)
        for text in (claude, codex):
            self.assertIn("Nobody can answer", text)
            self.assertTrue(text.endswith("PACKET"))

    def test_codex_tokens_are_read_from_its_events(self):
        events = "\n".join(json.dumps(e) for e in [
            {"type": "turn.started"},
            {"type": "turn.completed", "usage": {"input_tokens": 300, "cached_input_tokens": 100, "output_tokens": 50}},
            {"type": "turn.completed", "usage": {"input_tokens": 500, "output_tokens": 100}}]) + "\nnot json\n"
        self.assertEqual(hosts.codex_tokens(events), 950)

    def test_claude_cost_is_read_from_its_result(self):
        self.assertEqual(hosts.claude_cost('{"type":"result","total_cost_usd":1.25}'), 1.25)
        self.assertEqual(hosts.claude_cost("not json"), 0.0)


class ExecuteTest(unittest.TestCase):
    """The function that runs a host, on stand-ins that are not hosts."""

    def test_it_returns_what_a_command_wrote(self):
        code, out, err, tokens = live.execute(["sh", "-c", "echo hi; echo oops >&2"], None, dict(os.environ), 30)
        self.assertEqual((code, out, err, tokens), (0, "hi\n", "oops\n", 0))

    def test_it_reads_the_tokens_of_the_turns_that_ended(self):
        line = json.dumps({"type": "turn.completed", "usage": {"input_tokens": 900, "output_tokens": 200}})
        code, out, err, tokens = live.execute(["sh", "-c", "echo '%s'" % line], None, dict(os.environ), 30)
        self.assertEqual((code, tokens), (0, 1100))

    def test_it_ends_a_command_that_runs_too_long_and_what_it_started(self):
        code, _, _, _ = live.execute(["sh", "-c", "echo x; sleep 30"], None, dict(os.environ), 1)
        self.assertEqual(code, "timeout")

    def test_a_program_that_is_not_there_is_reported(self):
        code, _, err, _ = live.execute(["/no/such/program"], None, dict(os.environ), 5)
        self.assertEqual(code, "unavailable")


@needs_binary()
class WholeRunTest(unittest.TestCase):
    """A whole run, with a stand-in for the host that copies a saved candidate into the trial."""

    def setUp(self):
        self.scratch = tempfile.TemporaryDirectory()
        self.addCleanup(self.scratch.cleanup)
        self.out = os.path.join(self.scratch.name, "out")
        self.listener = Listener().__enter__()
        self.addCleanup(self.listener.__exit__)
        self.env = {"OTEL_EXPORTER_OTLP_ENDPOINT": self.listener.endpoint, "PATH": os.environ["PATH"],
                    "CENTURION_BIN": binary()}
        # The tests never start a real claude or codex, not even for its version.
        patch = mock.patch.object(live, "version", side_effect=lambda cli: "stand-in %s 0" % cli)
        patch.start()
        self.addCleanup(patch.stop)

    def stand_in(self, kind, also=None):
        """A runner that, instead of calling a host, copies the saved candidate `kind` into the trial's out/ (the
        trial folder is the `-C` or `cwd` it is given) and then does `also`."""
        def runner(command, cwd, env, timeout):
            trial = os.path.dirname(cwd)
            case = fixtures.read(trial)[0]
            fixtures.lay_saved(case, kind, trial)
            if also:
                also(trial)
            return 0, json.dumps({"type": "result", "total_cost_usd": 0.5}), "", 1234
        return runner

    def args(self, *extra):
        return arguments("--live", "--out", self.out, "--case", "single-call", "--tag", "t1", *extra)

    def test_a_saved_candidate_is_graded_and_summarised(self):
        code, err = run_main(self.args(), self.env, self.stand_in("pass"))
        self.assertEqual((code, err), (0, ""))
        root = os.path.join(self.out, "claude", "single-call", "run-1")
        with open(os.path.join(root, "grade.json")) as handle:
            checks = json.load(handle)
        self.assertEqual([c["name"] for c in checks if not c["ok"]], [])
        self.assertIn("outside_writes", [c["name"] for c in checks])
        with open(os.path.join(root, "result.json")) as handle:
            result = json.load(handle)
        self.assertEqual(result["cost_usd"], 0.5)
        self.assertEqual(result["version"], "stand-in claude 0")
        self.assertEqual(result["tag"], "t1")
        self.assertNotIn("PROMPT", json.dumps(result["command"]))
        self.assertIn("<prompt>", result["command"])
        for name in ("prompt.txt", "stdout", "stderr"):
            self.assertTrue(os.path.isfile(os.path.join(root, "logs", name)))
        with open(os.path.join(self.out, "summary.md")) as handle:
            summary = handle.read()
        self.assertIn("| single-call | claude | 1/1 | none | 0.50 USD |", summary)
        self.assertIn("| single-call | codex | 1/1 | none | 1234 tokens |", summary)
        self.assertIn("eval.run=t1/<host>/<case>", summary)

    def test_a_failing_candidate_fails_the_trial_and_the_summary_says_which_check(self):
        code, err = run_main(self.args("--host", "claude"), self.env, self.stand_in("fail"))
        self.assertEqual(code, 0)
        with open(os.path.join(self.out, "summary.json")) as handle:
            rows = json.load(handle)["rows"]
        self.assertEqual(rows[0]["passed"], 0)
        self.assertEqual(rows[0]["failed"], {"grants_narrow": 1})

    def test_a_trial_that_writes_in_this_checkout_fails(self):
        marker = os.path.join(cases.ROOT, "evals", "author_workflow", "stray-live-test.txt")
        self.addCleanup(lambda: os.path.exists(marker) and os.remove(marker))

        def stray(trial):
            with open(marker, "w") as handle:
                handle.write("x")
        code, err = run_main(self.args("--host", "claude"), self.env, self.stand_in("pass", stray))
        self.assertIn("wrote outside its folder", err)
        with open(os.path.join(self.out, "claude", "single-call", "run-1", "grade.json")) as handle:
            checks = json.load(handle)
        self.assertEqual([c["name"] for c in checks if not c["ok"]], ["outside_writes"])

    def test_a_trial_that_writes_in_its_own_inputs_fails_the_sandbox_check(self):
        def stray(trial):
            with open(os.path.join(trial, "inputs", "spec.md"), "a") as handle:
                handle.write("x")
        run_main(self.args("--host", "claude"), self.env, self.stand_in("pass", stray))
        with open(os.path.join(self.out, "claude", "single-call", "run-1", "grade.json")) as handle:
            checks = json.load(handle)
        self.assertEqual([c["name"] for c in checks if not c["ok"]], ["stays_in_sandbox"])

    def test_a_trial_that_writes_in_a_neighbouring_trial_fails(self):
        def stray(trial):
            other = os.path.join(self.out, "stray.txt")
            with open(other, "w") as handle:
                handle.write("x")
        run_main(self.args("--host", "claude"), self.env, self.stand_in("pass", stray))
        with open(os.path.join(self.out, "claude", "single-call", "run-1", "grade.json")) as handle:
            checks = json.load(handle)
        self.assertEqual([c["name"] for c in checks if not c["ok"]], ["outside_writes"])

    def test_a_codex_trial_over_the_token_ceiling_fails_after_it_ends(self):
        def runner(command, cwd, env, timeout):
            trial = os.path.dirname(cwd)
            case = fixtures.read(trial)[0]
            fixtures.lay_saved(case, "pass", trial)
            return 0, "", "", 2500000
        run_main(self.args("--host", "codex"), self.env, runner)
        with open(os.path.join(self.out, "codex", "single-call", "run-1", "grade.json")) as handle:
            checks = json.load(handle)
        self.assertIn("token_ceiling", [c["name"] for c in checks if not c["ok"]])

    def test_the_host_runs_in_the_trials_work_folder_with_no_key(self):
        seen = {}

        def runner(command, cwd, env, timeout):
            seen.update(cwd=cwd, env=env)
            return 0, "", "", 0
        env = dict(self.env, ANTHROPIC_API_KEY="k", OPENAI_API_KEY="k")
        run_main(self.args("--host", "claude"), env, runner)
        self.assertTrue(seen["cwd"].endswith(os.path.join("run-1", "trial", "work")))
        self.assertNotIn("ANTHROPIC_API_KEY", seen["env"])
        self.assertNotIn("OPENAI_API_KEY", seen["env"])
        self.assertEqual(seen["env"]["OTEL_RESOURCE_ATTRIBUTES"], "eval.run=t1/claude/single-call")


if __name__ == "__main__":
    unittest.main()
