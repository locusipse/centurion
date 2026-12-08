import os
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch
from link import destination, main

RUN = "01a2531f-5959-7f8c-984b-affe8325fcd0"


class ExplorerLinkTest(unittest.TestCase):
    def test_writes_the_same_destination_to_summary_and_outputs(self):
        with TemporaryDirectory() as directory:
            outputs = Path(directory) / "output"
            summary = Path(directory) / "summary"
            with patch.dict(os.environ, dict(EXPLORER_ORIGIN="https://review.example.org/", CENTURION_RUN_ID=RUN,
                        CENTURION_EVENT_SEQUENCE="7", GITHUB_OUTPUT=str(outputs), GITHUB_STEP_SUMMARY=str(summary))):
                main()
            self.assertIn(f"url=https://review.example.org/runs/{RUN}#event-7\n", outputs.read_text())
            self.assertIn("markdown="+summary.read_text().strip(), outputs.read_text())
            self.assertEqual(destination("https://review.example.org",RUN,""),f"https://review.example.org/runs/{RUN}")

    def test_rejects_ambiguous_or_unshareable_destinations(self):
        for origin, run, seq in [
            ("http://example.org",RUN,""), ("https://example.org?key=x",RUN,""),
            ("https://user@example.org",RUN,""), ("https://example.org",RUN,"0"),
            ("https://example.org",RUN,"1\nnext=1"), ("https://example.org","../other",""),
        ]:
            with self.subTest(origin=origin,run=run,seq=seq), self.assertRaises(ValueError):
                destination(origin,run,seq)
