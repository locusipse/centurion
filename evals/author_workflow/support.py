"""What the tests share: the built program, and trials made from the saved candidates."""
import os
import unittest

from . import fixtures


def binary():
    return fixtures.centurion_binary()


def needs_binary():
    """Skip the test class when the built program is missing, unless CENTURION_REQUIRE_RUN=1 makes that a failure."""
    path = binary()
    if os.path.isfile(path):
        return lambda cls: cls
    if os.environ.get("CENTURION_REQUIRE_RUN") == "1":
        def fail(cls):
            @classmethod
            def setUpClass(klass):
                raise AssertionError("CENTURION_REQUIRE_RUN=1 and the centurion program is missing: " + path)
            cls.setUpClass = setUpClass
            return cls
        return fail
    return unittest.skip("needs the built centurion program: " + path)
