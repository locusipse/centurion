#!/bin/sh
# Verify the ADR ratification convention recorded in docs/adr/README.md.
#
# The convention makes independent acceptance legible from the ADR file alone:
# every ADR numbered FIRST_RATIFIED_ADR or higher carries `Author`,
# `Accepted-by`, `Accepted-on`, `Ratification` and — when independent —
# `Ratification-evidence` header fields, the declared `Ratification` word must
# agree with the two identity fields, and the index entry must repeat the same
# answer so the index is readable without opening the file.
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
# passing silently. It then runs this script's own main path over those
# fixtures twice, asserting a violating tree exits 1 and a clean tree exits 0,
# so the gate's failure wiring is a control rather than an assumption.

set -eu

FIRST_RATIFIED_ADR=53

script_path=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)/$(basename -- "$0")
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

# is_accepted_status STATUS — the status words that mean "the project is
# committed to this decision".
is_accepted_status() {
  case $1 in
  accepted | accepted\ * | superseded*) return 0 ;;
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

# acceptance_commit_date FILE
#
# The date of the earliest commit whose version of FILE already carried an
# accepted status — the commit that recorded the acceptance, which is not
# necessarily the commit that introduced the file. Empty when git history is
# unavailable, when the file is uncommitted, or when no committed revision is
# accepted yet (ratifying in the working tree, before the ratifying commit).
acceptance_commit_date() {
  command -v git >/dev/null 2>&1 || return 0
  git -C "$repo_root" rev-parse --git-dir >/dev/null 2>&1 || return 0
  rel=${1#"$repo_root"/}
  git -C "$repo_root" log --reverse --format='%H %ad' --date=short \
    -- "$1" 2>/dev/null |
    while read -r hash when; do
      revision_status=$(git -C "$repo_root" show "$hash:$rel" 2>/dev/null |
        sed -n '1,/^## /p' |
        sed -n 's/^- Status:[[:space:]]*//p' |
        head -1 |
        sed 's/[[:space:]]*$//')
      if is_accepted_status "$revision_status"; then
        printf '%s' "$when"
        break
      fi
    done
}

# check_adr FILE INDEX_FILE
check_adr() {
  file=$1
  index=$2
  number=$(adr_number "$file")
  [ -n "$number" ] || return 0

  base=$(basename -- "$file")
  index_line=$(grep -F "($base)" "$index" | head -1 || true)
  if [ -z "$index_line" ]; then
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

  # The index entry repeats the file's own answer, so a reader scanning the
  # index is not told to go and open the file. Checked only when the entry
  # exists at all — an absent entry is already reported above.
  if [ -n "$index_line" ]; then
    case $ratification in
    independent) index_want="ratified by $(normalize "$accepted_by")" ;;
    self) index_want="self-accepted" ;;
    *) index_want="ratification pending" ;;
    esac
    case $(normalize "$index_line") in
    *"$index_want"*) ;;
    *)
      report index-ratification-mismatch "$base" \
        "index entry does not name the ratification ($index_want)"
      ;;
    esac
  fi

  accepted_status=0
  if is_accepted_status "$status"; then
    accepted_status=1
  fi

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

  # Git-backed coherence: a ratification cannot be dated after the commit that
  # already recorded the acceptance — that revision could not have known a date
  # still in its future. The boundary is deliberately the accepting commit and
  # not the commit that introduced the file: the convention blesses committing
  # an ADR as `proposed`/`pending` and ratifying it in a later edit, and a rule
  # aimed at the introducing commit would forbid exactly that, leaving
  # back-dating `Accepted-on` as the only way out. The check is skipped —
  # loudly — wherever the accepting revision is not in history yet (the
  # ratifying edit before it is committed, a source export, the container build
  # context, which excludes .git).
  accepted_commit=$(acceptance_commit_date "$file")
  if [ -z "$accepted_commit" ]; then
    skips=$((skips + 1))
    printf 'skip\t%s\tratified-after-acceptance: acceptance not in git history\n' \
      "$base"
  elif [ "$accepted_on" \> "$accepted_commit" ]; then
    report ratified-after-acceptance "$base" \
      "Accepted-on: $accepted_on is later than the commit that recorded the acceptance ($accepted_commit)"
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
# Self-test: negative controls with exactly asserted finding codes, then the
# real main path over the same fixtures.
# ---------------------------------------------------------------------------

# fixture NAME INDEX_PARENTHETICAL <<content
fixture() {
  cat >"$adr_dir/$1.md"
  printf -- '- [%s](%s.md) (%s)\n' "$1" "$1" "$2" >>"$adr_dir/README.md"
}

# The two timeline fixtures exist in two revisions: committed first as
# `proposed`/`pending`, then ratified by a later commit. 0916 is the workflow
# docs/adr/README.md blesses and must pass; 0915 dates its ratification after
# the commit that recorded the acceptance and must not.
write_timeline_fixtures() {
  # $1 — "proposed" for the first revision, "ratified" for the second.
  if [ "$1" = proposed ]; then
    cat >"$adr_dir/0915-ratified-after-acceptance.md" <<'EOF'
# 0915 — Ratification dated after the acceptance was recorded
- Status: proposed
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending
## Context
EOF
    cat >"$adr_dir/0916-ok-ratified-later.md" <<'EOF'
# 0916 — Proposed first, ratified by a later commit
- Status: proposed
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending
## Context
EOF
    return 0
  fi
  cat >"$adr_dir/0915-ratified-after-acceptance.md" <<'EOF'
# 0915 — Ratification dated after the acceptance was recorded
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Accepted-on: 2026-02-05
- Ratification: independent
- Ratification-evidence: task:1
## Context
EOF
  cat >"$adr_dir/0916-ok-ratified-later.md" <<'EOF'
# 0916 — Proposed first, ratified by a later commit
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Accepted-on: 2026-02-02
- Ratification: independent
- Ratification-evidence: task:1
## Context
EOF
}

# fixture_commit DATE MESSAGE
fixture_commit() {
  GIT_AUTHOR_DATE="$1T00:00:00+0000" GIT_COMMITTER_DATE="$1T00:00:00+0000" \
    git -C "$fixtures" -c user.name=fixture -c user.email=fixture@invalid \
    -c commit.gpgsign=false add -A >/dev/null 2>&1 &&
    GIT_AUTHOR_DATE="$1T00:00:00+0000" GIT_COMMITTER_DATE="$1T00:00:00+0000" \
      git -C "$fixtures" -c user.name=fixture -c user.email=fixture@invalid \
      -c commit.gpgsign=false commit -q -m "$2" >/dev/null 2>&1
}

self_test() {
  fixtures=$(mktemp -d "${TMPDIR:-/tmp}/adr-ratification-selftest.XXXXXX")
  trap 'rm -rf "$fixtures"' EXIT HUP INT TERM
  adr_dir=$fixtures/docs/adr
  mkdir -p "$adr_dir" "$fixtures/scripts"
  cp "$script_path" "$fixtures/scripts/check-adr-ratification.sh"
  : >"$adr_dir/README.md"

  fixture 0900-ok-independent 'accepted; ratified by Ratifying Operator' <<'EOF'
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

  fixture 0901-ok-self 'accepted; self-accepted' <<'EOF'
# 0901 — Fine, and says so
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Drafting Agent (coder)
- Accepted-on: 2026-01-01
- Ratification: self
## Context
EOF

  fixture 0902-ok-proposed 'proposed; ratification pending' <<'EOF'
# 0902 — Not yet ratified
- Status: proposed
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending
## Context
EOF

  fixture 0903-missing-author 'accepted; ratified by Ratifying Operator' <<'EOF'
# 0903 — No author
- Status: accepted
- Date: 2026-01-01
- Accepted-by: Ratifying Operator
- Accepted-on: 2026-01-02
- Ratification: independent
- Ratification-evidence: task:1
## Context
EOF

  fixture 0917-missing-accepted-by 'accepted; ratified by Ratifying Operator' <<'EOF'
# 0917 — Accepted by nobody in particular
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-on: 2026-01-02
- Ratification: independent
- Ratification-evidence: task:1
## Context
EOF

  fixture 0918-missing-accepted-on 'accepted; ratified by Ratifying Operator' <<'EOF'
# 0918 — Undated acceptance
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Ratification: independent
- Ratification-evidence: task:1
## Context
EOF

  fixture 0919-missing-ratification 'accepted; ratified by Ratifying Operator' <<'EOF'
# 0919 — Identity fields without the word
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Accepted-on: 2026-01-02
- Ratification-evidence: task:1
## Context
EOF

  fixture 0904-independent-but-same 'accepted; ratified by Drafting Agent (coder)' <<'EOF'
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

  fixture 0905-self-but-distinct 'accepted; self-accepted' <<'EOF'
# 0905 — Ratification understated
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Accepted-on: 2026-01-02
- Ratification: self
## Context
EOF

  fixture 0906-missing-evidence 'accepted; ratified by Ratifying Operator' <<'EOF'
# 0906 — Unfalsifiable claim
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Accepted-on: 2026-01-02
- Ratification: independent
## Context
EOF

  fixture 0907-bad-date 'accepted; ratified by Ratifying Operator' <<'EOF'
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

  fixture 0908-ratified-before-decision 'accepted; ratified by Ratifying Operator' <<'EOF'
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

  fixture 0909-pending-on-accepted 'proposed; ratification pending' <<'EOF'
# 0909 — Accepted by nobody
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending
## Context
EOF

  fixture 0910-bad-ratification-value 'accepted; ratified by Ratifying Operator' <<'EOF'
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

  fixture 0911-named-accepter-on-unaccepted 'accepted; ratified by Ratifying Operator' <<'EOF'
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
  fixture 0052-legacy-exempt 'accepted' <<'EOF'
# 0052 — Predates the convention
- Status: accepted
- Date: 2026-01-01
## Context
EOF

  fixture 0913-unexpected-evidence 'accepted; self-accepted' <<'EOF'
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

  fixture 0914-pending-field-mismatch 'proposed; ratification pending' <<'EOF'
# 0914 — Pending in word only
- Status: proposed
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Accepted-on: pending
- Ratification: pending
## Context
EOF

  fixture 0920-index-ratification-mismatch 'accepted' <<'EOF'
# 0920 — Coherent in the file, silent in the index
- Status: accepted
- Date: 2026-01-01
- Author: Drafting Agent (coder)
- Accepted-by: Ratifying Operator
- Accepted-on: 2026-01-02
- Ratification: independent
- Ratification-evidence: task:1
## Context
EOF

  printf -- '- [0915](0915-ratified-after-acceptance.md) (accepted; ratified by Ratifying Operator)\n' \
    >>"$adr_dir/README.md"
  printf -- '- [0916](0916-ok-ratified-later.md) (accepted; ratified by Ratifying Operator)\n' \
    >>"$adr_dir/README.md"
  write_timeline_fixtures ratified

  cat >"$adr_dir/0912-not-indexed.md" <<'EOF'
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
0917-missing-accepted-by=missing-field:Accepted-by
0918-missing-accepted-on=missing-field:Accepted-on
0919-missing-ratification=missing-field:Ratification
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
0920-index-ratification-mismatch=index-ratification-mismatch
0916-ok-ratified-later=
0912-not-indexed=missing-index-entry'

  # Give the fixtures a two-commit history: everything at 2026-02-01 with the
  # timeline fixtures still `proposed`, then their ratification at 2026-02-02.
  # 0916 is then ratified by a later commit — the flow docs/adr/README.md
  # blesses — and must pass; 0915 claims 2026-02-05 and must not. Where git is
  # unavailable (the container build context has no .git) the 0915 control is
  # dropped loudly rather than silently passing.
  git_dated=0
  if command -v git >/dev/null 2>&1 && git init -q "$fixtures" 2>/dev/null; then
    write_timeline_fixtures proposed
    if fixture_commit 2026-02-01 'fixtures proposed'; then
      write_timeline_fixtures ratified
      if fixture_commit 2026-02-02 'fixtures ratified'; then
        git_dated=1
      fi
    fi
    write_timeline_fixtures ratified
  fi
  if [ "$git_dated" -eq 1 ]; then
    expectations="$expectations
0915-ratified-after-acceptance=ratified-after-acceptance"
  else
    printf 'self-test NOTE: git unavailable; the ratified-after-acceptance control is not exercised here.\n' >&2
    rm -f "$adr_dir/0915-ratified-after-acceptance.md"
  fi

  actual=$fixtures/actual.tsv
  findings=0
  repo_root=$fixtures
  scan "$adr_dir" "$adr_dir/README.md" >"$actual" 2>&1 || true

  printf '%s\n' "$expectations" | while IFS= read -r expectation; do
    name=${expectation%%=*}
    want=${expectation#*=}
    got=$(awk -F'\t' -v f="$name.md" '$1 != "skip" && $2 == f { print $1 }' \
      "$actual" | sort | tr '\n' ',' | sed 's/,$//')
    want=$(printf '%s' "$want" | tr ' ' ',')
    if [ "$got" != "$want" ]; then
      printf 'self-test FAILED %s: expected [%s] got [%s]\n' "$name" "$want" "$got"
      echo x >>"$fixtures/failed"
    else
      printf 'self-test ok %s: [%s]\n' "$name" "$want"
    fi
  done

  # The rule engine is only half the gate. Run this script's own main path over
  # the fixture tree and assert the exit status, so that rewiring the failure
  # exit — or the report that drives it — fails here instead of turning the
  # live check into a no-op that always passes.
  fixture_check=$fixtures/scripts/check-adr-ratification.sh
  if sh "$fixture_check" >"$fixtures/main-violating.log" 2>&1; then
    printf 'self-test FAILED main-path: a tree with %s violating ADRs exited 0\n' \
      "$(printf '%s\n' "$expectations" | grep -c '=.')"
    echo x >>"$fixtures/failed"
  else
    printf 'self-test ok main-path: a violating tree exits non-zero\n'
  fi

  printf '%s\n' "$expectations" | while IFS= read -r expectation; do
    [ -z "${expectation#*=}" ] || rm -f "$adr_dir/${expectation%%=*}.md"
  done
  if sh "$fixture_check" >"$fixtures/main-clean.log" 2>&1; then
    printf 'self-test ok main-path: the remaining clean tree exits 0\n'
  else
    printf 'self-test FAILED main-path: a clean tree exited non-zero\n'
    sed 's/^/  /' "$fixtures/main-clean.log"
    echo x >>"$fixtures/failed"
  fi

  if [ -e "$fixtures/failed" ]; then
    printf 'ADR ratification self-test failed; the rule engine is not evidence.\n' >&2
    return 1
  fi
  printf 'ADR ratification self-test passed: %s negative controls, 2 main-path controls.\n' \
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
