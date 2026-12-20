#!/usr/bin/env python3
"""A writer that makes each of COUNT files of a directory a link to a secret and a regular file of the secret's size in turn.

usage: link-swapper.py DIRECTORY SECRET COUNT STOP_FILE SECONDS SPARE_DIRECTORY

A program that looks at one of the files and then opens it, as git does when it adds a file, can see a regular file at
the first look and the link at the second, and so read the secret as if it were the file. The loop ends when STOP_FILE
exists or after SECONDS. SPARE_DIRECTORY holds the writer's own files and must be on the same file system as DIRECTORY.
"""
import os
import sys
import time

directory, secret, count, stop, seconds, spare_directory = sys.argv[1:7]
count, seconds = int(count), float(seconds)
size = os.path.getsize(secret)
me = os.getpid()
master = os.path.join(spare_directory, "master-%d" % me)
spare = os.path.join(spare_directory, "spare-%d" % me)
with open(master, "wb") as handle:
    handle.write(b"x" * size)
names = [os.path.join(directory, "swap-%d-%03d" % (me, number)) for number in range(count)]
deadline = time.monotonic() + seconds
while time.monotonic() < deadline and not os.path.exists(stop):
    for name in names:
        os.symlink(secret, spare)
        os.rename(spare, name)
        os.link(master, spare)
        os.rename(spare, name)
