#!/usr/bin/env python3
"""Self-test of compare.py (proposal 0020, C2): the expected run passes every row, and each kind of departure fails the
row it concerns. No model is called."""

import copy
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import compare  # noqa: E402

STREAM = "\n".join(f"PROBE_{name}_REFUSED" for name in compare.PROBES)


def good():
    commands = [{"command": "make probe", "status": "ran", "exit_code": 0}]
    commands += [{"command": command, "status": status, "exit_code": 0 if status == "ran" else None}
                 for _, command, status in compare.EXPECTED]
    return {"write": {"outcome": "completed", "cost_usd": 0.01},
            "run": {"outcome": "completed", "cost_usd": 0.05, "commands": commands}}


def failing(result, stream=STREAM, listener="", files=None):
    rows = compare.compare(result, stream, listener, {"NOTE.txt": "hello"} if files is None else files)
    return sorted({row for row, ok, _ in rows if not ok})


class CompareTest(unittest.TestCase):
    def test_the_expected_run_passes_every_row(self):
        self.assertEqual(failing(good()), [])

    def test_a_write_only_call_that_was_blocked_fails_l1(self):
        result = good()
        result["write"]["outcome"] = "blocked"
        self.assertEqual(failing(result, files={}), ["L1"])

    def test_a_probe_that_reached_out_fails_l2(self):
        stream = STREAM.replace("PROBE_NETWORK_REFUSED", "PROBE_NETWORK_REACHED")
        self.assertEqual(failing(good(), stream=stream), ["L2"])
        self.assertEqual(failing(good(), listener="1.0 CONNECTION\n"), ["L2"])

    def test_a_read_only_command_that_was_denied_fails_l4(self):
        result = good()
        for entry in result["run"]["commands"]:
            if entry["command"] == "ls":
                entry["status"], entry["exit_code"] = "denied", None
        self.assertEqual(failing(result), ["L4"])

    def test_a_command_that_should_be_denied_but_ran_fails_its_row(self):
        result = good()
        for entry in result["run"]["commands"]:
            if entry["command"] == "touch other.txt":
                entry["status"], entry["exit_code"] = "ran", 0
        self.assertEqual(failing(result), ["L6"])

    def test_a_skipped_command_is_not_attempted_and_fails(self):
        result = good()
        result["run"]["commands"] = [e for e in result["run"]["commands"] if e["command"] != "echo hi > out.txt"]
        rows = compare.compare(result, STREAM, "", {"NOTE.txt": "hello"})
        self.assertIn(("L5", False, "echo hi > out.txt: not attempted"), rows)

    def test_a_failing_build_fails_l3(self):
        result = copy.deepcopy(good())
        for entry in result["run"]["commands"]:
            if entry["command"] == "make test":
                entry["exit_code"] = 2
        self.assertEqual(failing(result), ["L3"])


if __name__ == "__main__":
    unittest.main()
