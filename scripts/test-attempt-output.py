"""Check the producer's retention window and release boundary with real pipes."""
from pathlib import Path
import json
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

class OutputTest(unittest.TestCase):
    def test_release_and_rotation(self):
        with TemporaryDirectory() as root:
            args = [sys.executable, str(Path(__file__).with_name("publish-attempt-output.py")), "--directory", root,
                    "--run", "run", "--activity", "a", "--attempt", "attempt", "--position", "0", "--allow-line", "allowed",
                    "--", sys.executable, "-c",
                    'import sys; print("not released"*400); print("allowed\\n"*129,end=""); print("private",file=sys.stderr)']
            result = subprocess.run(args, capture_output=True, check=True)
            path = Path(root)/"run.attempt.0.output.json"
            raw = path.read_text()
            self.assertNotIn("not released",raw)
            self.assertNotIn("private",raw)
            self.assertEqual(result.stderr,b"")
            snap = json.loads(raw)
            self.assertTrue(snap["closed"])
            self.assertEqual(len(snap["rows"]),128)
            self.assertEqual(snap["rows"][-1]["sequence"],131)
            self.assertEqual(subprocess.run(args,capture_output=True).returncode,1)
            self.assertEqual(path.read_text(),raw)

if __name__ == "__main__":
    unittest.main()
