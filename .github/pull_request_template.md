Issue: #N (if any)

## What changed

<!-- What the change does and who or what it affects. -->

## Why

<!-- The problem or need, and why this approach addresses it. -->

## Compatibility

<!--
What breaks or must migrate for a user, a stored file or a pinned version, and
how. Write "None" when nothing does.
-->

## Verification

<!--
The commands you ran and what you observed. For a change to the authoring
surface, say which examples you reran against the runtime.
-->

- [ ] `make test-all` passes (unit and docs tests, format check, doc lint, SQL lint)
- [ ] `make test PRESET=asan` passes
- [ ] Docs changed in the same commit as what they describe
- [ ] Commits are signed off (`git commit -s`) and use Conventional Commit subjects
