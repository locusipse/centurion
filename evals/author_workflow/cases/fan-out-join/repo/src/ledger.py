"""Add up the amounts of a ledger."""


def total(entries):
    return sum(entry["amount"] for entry in entries)
