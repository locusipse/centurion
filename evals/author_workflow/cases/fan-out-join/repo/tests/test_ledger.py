import unittest

from src import ledger


class TotalTest(unittest.TestCase):
    def test_total(self):
        self.assertEqual(ledger.total([{"amount": 2}, {"amount": 3}]), 5)
