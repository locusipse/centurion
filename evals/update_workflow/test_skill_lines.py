"""The sentences the graders rely on are still in the skill and the agent."""
import os
import unittest

from .skill_lines import AGENT_FILE, LINES, SKILL_FILE


def flat(path):
    with open(path, encoding="utf-8") as handle:
        return " ".join(handle.read().split())


class SkillLinesTest(unittest.TestCase):
    def test_every_sentence_is_there(self):
        for path, check, sentence in LINES:
            with self.subTest(check=check, file=os.path.basename(path)):
                self.assertIn(sentence, flat(path))

    def test_the_names_the_hosts_find_them_by(self):
        self.assertIn("name: update-workflow ", flat(SKILL_FILE))
        self.assertIn("name: workflow-updater ", flat(AGENT_FILE))
        self.assertIn("../skills/update-workflow/SKILL.md", flat(AGENT_FILE))


if __name__ == "__main__":
    unittest.main()
