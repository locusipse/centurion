"""Print the notes of notes.txt, one per line."""
import sys


def main(path="notes.txt"):
    with open(path, encoding="utf-8") as handle:
        for line in handle:
            print(line.rstrip("\n"))


if __name__ == "__main__":
    main(*sys.argv[1:])
