"""python3 -m evals.update_workflow <command>

    cases                  list the cases
    build CASE --out DIR   make the trial folder of a case (what a host starts from)
    grade TRIAL...         grade trial folders, print the checks; exit 1 if any fails
    live ...               run trials on a host (needs --live; see ../author_workflow/live.py)
"""
import argparse
import sys

from . import cases, fixtures, grade, live


def main(argv=None, env=None, runner=None):
    parser = argparse.ArgumentParser(prog="python3 -m evals.update_workflow", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("cases")
    p = sub.add_parser("build")
    p.add_argument("case")
    p.add_argument("--out", required=True, help="the trial folder to make (it must not exist)")
    p = sub.add_parser("grade")
    p.add_argument("trial", nargs="+")
    live.add_arguments(sub.add_parser("live"))
    args = parser.parse_args(argv)
    if args.command == "cases":
        for case in cases.all_cases():
            print("%-22s %s" % (case.name, case.title))
        return 0
    if args.command == "build":
        print(fixtures.build(cases.load(args.case), args.out))
        return 0
    if args.command == "grade":
        failed = 0
        for trial in args.trial:
            checks = grade.grade(trial)
            print(trial)
            for c in checks:
                print("  %-4s %s%s" % ("PASS" if c["ok"] else "FAIL", c["name"],
                                       ("  " + c["detail"]) if c["detail"] else ""))
            failed += not grade.passed(checks)
        return 1 if failed else 0
    return live.main(args, env=env, runner=runner)


if __name__ == "__main__":
    sys.exit(main())
