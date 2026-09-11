#!/bin/sh
# Verify the ADR ratification convention recorded in docs/adr/README.md.
#
# The convention makes independent acceptance legible from the ADR file alone:
# every ADR numbered FIRST_RATIFIED_ADR or higher carries `Author`,
# `Accepted-by`, `Accepted-on`, `Ratification` and — when independent —
# `Ratification-evidence` header fields, and the declared `Ratification` word
# must agree with the two identity fields.
#
# What this check can and cannot establish is deliberately narrow. It verifies
# that a file's ratification claim is internally coherent, dated coherently,
# and indexed. It cannot verify that the named accepter actually ratified the
# decision: the claim is attributable, not proved. Git authorship supplies no
# independent signal here either — every commit in this repository is authored
# by the operator regardless of which agent drafted the text — which is exactly
# why the record has to live in the file.
#
# Usage:
#   scripts/check-adr-ratification.sh              # check docs/adr
#   scripts/check-adr-ratification.sh --self-test  # negative controls only
#
# The self-test runs the same rule engine over synthetic fixtures whose
# expected finding codes are asserted exactly, so a rule that stops firing —
# or one that starts firing too broadly — fails the self-test rather than
# passing silently.

set -eu

FIRST_RATIFIED_ADR=53

repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

findings=0
skips=0

# report CODE FILE DETAIL
report() {
  findings=$((findings + 1))
  printf '%s\t%s\t%s\n' "$1" "$2" "$3"
}

# header_field FILE NAME
#
# Reads `- NAME: value` from the header block (everything before the first
# level-2 heading) and trims surrounding whitespace.
header_field() {
  sed -n '1,/^## /p' "$1" |
    sed -n "s/^- $2:[[:space:]]*//p" |
    head -1 |
    sed 's/[[:space:]]*$//'
}

# normalize IDENTITY — case-folded, whitespace-squeezed, for equality only.
normalize() {
  printf '%s' "$1" | tr 'A-Z' 'a-z' | tr -s '[:space:]' ' ' | sed 's/^ //; s/ $//'
}

is_iso_date() {
  case $1 in
  [0-9][0-9][0-9][0-9]-[0-1][0-9]-[0-3][0-9]) return 0 ;;
  *) return 1 ;;
  esac
}

# adr_number FILE -> NNNN with leading zeros stripped, or empty.
adr_number() {
  base=$(basename -- "$1")
  case $base in
  [0-9][0-9][0-9][0-9]-*.md)
    printf '%s' "${base%%-*}" | sed 's/^0*//; s/^$/0/'
    ;;
  *) printf '' ;;
  esac
}

# check_adr FILE INDEX_FILE
check_adr() {
  file=$1
  index=$2
  number=$(adr_number "$file")
  [ -n "$number" ] || return 0

  base=$(basename -- "$file")
  if ! grep -q "($base)" "$index"; then
    report missing-index-entry "$base" "not linked from $(basename -- "$index")"
  fi

  # ADRs below the threshold predate the convention. They are read as
  # unevidenced — the file claims nothing either way — and are never edited to
  # add a record; see docs/adr/README.md.
  [ "$number" -ge "$FIRST_RATIFIED_ADR" ] || return 0

  status=$(header_field "$file" Status)
  date=$(header_field "$file" Date)
  author=$(header_field "$file" Author)
  accepted_by=$(header_field "$file" Accepted-by)
  accepted_on=$(header_field "$file" Accepted-on)
  ratification=$(header_field "$file" Ratification)
  evidence=$(header_field "$file" Ratification-evidence)

  for pair in "Author=$author" "Accepted-by=$accepted_by" \
    "Accepted-on=$accepted_on" "Ratification=$ratification"; do
    if [ -z "${pair#*=}" ]; then
      report "missing-field:${pair%%=*}" "$base" "header field is absent or empty"
    fi
  done
  [ -n "$author" ] && [ -n "$accepted_by" ] && [ -n "$accepted_on" ] &&
    [ -n "$ratification" ] || return 0

  case $ratification in
  independent | self | pending) ;;
  *)
    report bad-ratification-value "$base" \
      "Ratification: $ratification (expected independent, self or pending)"
    return 0
    ;;
  esac

  accepted_status=0
  case $status in
  accepted | accepted\ * | superseded*) accepted_status=1 ;;
  esac

  if [ "$ratification" = pending ] && [ "$accepted_status" -eq 1 ]; then
    report pending-on-accepted "$base" \
      "Status: $status but Ratification: pending"
  fi
  if [ "$ratification" != pending ] && [ "$accepted_status" -eq 0 ]; then
    report named-accepter-on-unaccepted "$base" \
      "Ratification: $ratification but Status: $status"
  fi

  if [ "$ratification" != independent ] && [ -n "$evidence" ]; then
    report unexpected-evidence "$base" \
      "Ratification: $ratification carries a Ratification-evidence reference"
  fi

  if [ "$ratification" = pending ]; then
    for pair in "Accepted-by=$accepted_by" "Accepted-on=$accepted_on"; do
      if [ "${pair#*=}" != pending ]; then
        report pending-field-mismatch "$base" \
          "Ratification: pending but ${pair%%=*}: ${pair#*=}"
      fi
    done
    return 0
  fi

  same_identity=0
  if [ "$(normalize "$author")" = "$(normalize "$accepted_by")" ]; then
    same_identity=1
  fi

  if [ "$ratification" = independent ] && [ "$same_identity" -eq 1 ]; then
    report independent-but-same "$base" \
      "Ratification: independent but Accepted-by repeats Author ($author)"
  fi
  if [ "$ratification" = self ] && [ "$same_identity" -eq 0 ]; then
    report self-but-distinct "$base" \
      "Ratification: self but Accepted-by ($accepted_by) differs from Author ($author)"
  fi
  if [ "$ratification" = independent ] && [ -z "$evidence" ]; then
    report missing-evidence "$base" \
      "Ratification: independent requires a Ratification-evidence reference"
  fi

  if ! is_iso_date "$accepted_on"; then
    report bad-date "$base" "Accepted-on: $accepted_on is not YYYY-MM-DD"
    return 0
  fi
  if is_iso_date "$date" && [ "$accepted_on" \< "$date" ]; then
    report ratified-before-decision "$base" \
      "Accepted-on: $accepted_on precedes Date: $date"
  fi

  # Git-backed coherence: a ratification claimed *after* the commit that
  # introduced the file cannot have preceded implementation. The check is
  # skipped — loudly — wherever git history is unavailable (a fresh file, a
  # source export, the container build context, which excludes .git).
  introduced=""
  if command -v git >/dev/null 2>&1 &&
    git -C "$repo_root" rev-parse --git-dir >/dev/null 2>&1; then
    introduced=$(git -C "$repo_root" log --diff-filter=A --format=%ad \
      --date=short -- "$file" 2>/dev/null | tail -1)
  fi
  if [ -z "$introduced" ]; then
    skips=$((skips + 1))
    printf 'skip\t%s\tratified-after-introduction: no git history for this file\n' \
      "$base"
  elif [ "$accepted_on" \> "$introduced" ]; then
    report ratified-after-introduction "$base" \
      "Accepted-on: $accepted_on is later than the commit that added the file ($introduced)"
  fi
}

# scan DIR INDEX -> findings on stdout, count in $findings
scan() {
  for file in "$1"/[0-9][0-9][0-9][0-9]-*.md; do
    [ -e "$file" ] || continue
    check_adr "$file" "$2"
  done
}

# ---------------------------------------------------------------------------
# Self-test: negative controls with exactly asserted finding codes.
# ---------------------------------------------------------------------------

fixture() {
  cat >"$fixtures/$1.md"
  printf -- '- [%s](%s.md)\n' "$1" "$1" >>"$fixtures/README.md"
}

self_test() {
  fixtures=$(mktemp -d "${TMPDIR:-/tmp}/adr-ratification-selftest.XXXXXX")
  trap 'rm -rf "$fixtures"' EXIT HUP INT TERM
  : >"$fixtures/README.md"

  fixture 0900-ok-independent <<'EOF'
# 0900 — Fine
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Accepted-on: 2026-01-02
- Ratification: independent
- Ratification-evidence: task:1
## Context
EOF

  fixture 0901-ok-self <<'EOF'
# 0901 — Fine, and says so
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Drafting Agent (coder)
- Accepted-on: 2026-01-01
- Ratification: self
## Context
EOF

  fixture 0902-ok-proposed <<'EOF'
# 0902 — Not yet ratified
- Status: proposed
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending
## Context
EOF

  fixture 0903-missing-author <<'EOF'
# 0903 — No author
- Status: accepted
- Date: 2026-01-01
- Accepted-by: Ratifying Operator
- Accepted-on: 2026-01-02
- Ratification: independent
- Ratification-evidence: task:1
## Context
EOF

  fixture 0904-independent-but-same <<'EOF'
# 0904 — Self-acceptance dressed as ratification
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: drafting   agent (CODER)
- Accepted-on: 2026-01-02
- Ratification: independent
- Ratification-evidence: task:1
## Context
EOF

  fixture 0905-self-but-distinct <<'EOF'
# 0905 — Ratification understated
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Accepted-on: 2026-01-02
- Ratification: self
## Context
EOF

  fixture 0906-missing-evidence <<'EOF'
# 0906 — Unfalsifiable claim
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Accepted-on: 2026-01-02
- Ratification: independent
## Context
EOF

  fixture 0907-bad-date <<'EOF'
# 0907 — Undated ratification
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Accepted-on: last Tuesday
- Ratification: independent
- Ratification-evidence: task:1
## Context
EOF

  fixture 0908-ratified-before-decision <<'EOF'
# 0908 — Ratified before it was written
- Status: accepted
- Date: 2026-01-05
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Accepted-on: 2026-01-02
- Ratification: independent
- Ratification-evidence: task:1
## Context
EOF

  fixture 0909-pending-on-accepted <<'EOF'
# 0909 — Accepted by nobody
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending
## Context
EOF

  fixture 0910-bad-ratification-value <<'EOF'
# 0910 — Invented vocabulary
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Accepted-on: 2026-01-02
- Ratification: probably
- Ratification-evidence: task:1
## Context
EOF

  fixture 0911-named-accepter-on-unaccepted <<'EOF'
# 0911 — Ratified but still proposed
- Status: proposed
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Accepted-on: 2026-01-02
- Ratification: independent
- Ratification-evidence: task:1
## Context
EOF

  # Below the threshold: no ratification fields at all, and that is correct.
  fixture 0052-legacy-exempt <<'EOF'
# 0052 — Predates the convention
- Status: accepted
- Date: 2026-01-01
## Context
EOF

  fixture 0913-unexpected-evidence <<'EOF'
# 0913 — Self-acceptance with an evidence reference
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Drafting Agent (coder)
- Accepted-on: 2026-01-01
- Ratification: self
- Ratification-evidence: task:1
## Context
EOF

  fixture 0914-pending-field-mismatch <<'EOF'
# 0914 — Pending in word only
- Status: proposed
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Accepted-on: pending
- Ratification: pending
## Context
EOF

  fixture 0915-ratified-after-introduction <<'EOF'
# 0915 — Ratified after the file already existed
- Status: accepted
- Date: 2026-03-01
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Accepted-on: 2026-03-02
- Ratification: independent
- Ratification-evidence: task:1
## Context
EOF

  cat >"$fixtures/0912-not-indexed.md" <<'EOF'
# 0912 — Absent from the index
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Accepted-on: 2026-01-02
- Ratification: independent
- Ratification-evidence: task:1
## Context
EOF

  # Fixture basename -> the exact set of codes the rule engine must produce.
  expectations='0900-ok-independent=
0901-ok-self=
0902-ok-proposed=
0903-missing-author=missing-field:Author
0904-independent-but-same=independent-but-same
0905-self-but-distinct=self-but-distinct
0906-missing-evidence=missing-evidence
0907-bad-date=bad-date
0908-ratified-before-decision=ratified-before-decision
0909-pending-on-accepted=pending-on-accepted
0910-bad-ratification-value=bad-ratification-value
0911-named-accepter-on-unaccepted=named-accepter-on-unaccepted
0052-legacy-exempt=
0913-unexpected-evidence=unexpected-evidence
0914-pending-field-mismatch=pending-field-mismatch
0912-not-indexed=missing-index-entry'

  # Give the fixtures a git history dated after every well-formed fixture's
  # ratification, so the commit-date rule is exercised rather than skipped.
  # Where git is unavailable (the container build context has no .git), that
  # one control is dropped loudly rather than silently passing.
  git_dated=0
  if command -v git >/dev/null 2>&1 && git init -q "$fixtures" 2>/dev/null; then
    if GIT_AUTHOR_DATE='2026-02-01T00:00:00+0000' \
      GIT_COMMITTER_DATE='2026-02-01T00:00:00+0000' \
      git -C "$fixtures" -c user.name=fixture -c user.email=fixture@invalid \
        -c commit.gpgsign=false add -A >/dev/null 2>&1 &&
      GIT_AUTHOR_DATE='2026-02-01T00:00:00+0000' \
        GIT_COMMITTER_DATE='2026-02-01T00:00:00+0000' \
        git -C "$fixtures" -c user.name=fixture -c user.email=fixture@invalid \
          -c commit.gpgsign=false commit -q -m fixtures >/dev/null 2>&1; then
      git_dated=1
    fi
  fi
  if [ "$git_dated" -eq 1 ]; then
    expectations="$expectations
0915-ratified-after-introduction=ratified-after-introduction"
  else
    printf 'self-test NOTE: git unavailable; the ratified-after-introduction control is not exercised here.\n'
  fi

  actual=$fixtures/actual.tsv
  findings=0
  repo_root=$fixtures
  scan "$fixtures" "$fixtures/README.md" >"$actual" 2>&1 || true

  failures=0
  printf '%s\n' "$expectations" | while IFS= read -r expectation; do
    name=${expectation%%=*}
    want=${expectation#*=}
    got=$(awk -F'\t' -v f="$name.md" '$1 != "skip" && $2 == f { print $1 }' \
      "$actual" | sort | tr '\n' ',' | sed 's/,$//')
    want=$(printf '%s' "$want" | tr ' ' ',')
    if [ "$got" != "$want" ]; then
      printf 'self-test FAILED %s: expected [%s] got [%s]\n' "$name" "$want" "$got"
      failures=$((failures + 1))
      echo x >>"$fixtures/failed"
    else
      printf 'self-test ok %s: [%s]\n' "$name" "$want"
    fi
  done

  if [ -e "$fixtures/failed" ]; then
    printf 'ADR ratification self-test failed; the rule engine is not evidence.\n' >&2
    return 1
  fi
  printf 'ADR ratification self-test passed: %s negative controls.\n' \
    "$(printf '%s\n' "$expectations" | grep -c '=.')"
  return 0
}

case ${1:-} in
--self-test)
  self_test
  exit $?
  ;;
"") ;;
*)
  printf 'usage: %s [--self-test]\n' "$0" >&2
  exit 2
  ;;
esac

scan "$repo_root/docs/adr" "$repo_root/docs/adr/README.md"

if [ "$findings" -gt 0 ]; then
  printf '\n%s ADR ratification finding(s); see docs/adr/README.md.\n' \
    "$findings" >&2
  exit 1
fi
printf 'ADR ratification convention holds (%s git-history check(s) skipped).\n' \
  "$skips"
