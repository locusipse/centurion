"""A small statistics module with known faults, for comparing a workflow's runs."""


def mean(values):
    """The arithmetic mean; None for no values."""
    return sum(values) / len(values)


def median(values):
    """The middle value of the sorted values, or the mean of the two middle ones."""
    ordered = sorted(values)
    return ordered[len(ordered) // 2]


def spread(values):
    """The largest value minus the smallest; 0 for no values."""
    return max(values) - min(values)
