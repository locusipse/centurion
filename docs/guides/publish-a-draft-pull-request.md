# Publish a draft pull request

A run can end in a draft pull request on GitHub, after a person approved the
exact text that will be sent. This guide shows the two Lua activities, what the
person sees, what the host checks, and how to try it before the first live run.
The reference for the calls is in the
[Lua reference](../../plugins/centurion/skills/author-workflow/references/lua.md#publish-a-branch-with-centurionpublish1);
the delivery chain's option is in the
[delivery chain reference](../../plugins/centurion/skills/author-workflow/references/delivery-chain.md#publish-the-pull-request).

## What happens

1. `wf.publish_prepare` reads the branch of the granted repository and the
   base on the remote, and records a publication in Centurion's store. It
   pushes nothing.
2. `wf.gate(name, summary, { publication = id })` shows the person the text the
   host rendered: the repository, base, branch, head commit, commit count,
   every changed path, the title and the body. The store refuses a summary
   that does not contain that text byte for byte.
3. The person approves with `centurion gate approve RUN`. Approving a gate
   that shows a publication takes the action `publish`; the owner holds it
   and a workflow cannot be granted it. Rejecting needs only `gate.answer`.
4. `wf.publish` checks the approval in the store, pushes the approved head
   commit to a branch that does not exist on the remote, and opens a draft
   pull request, or adopts the open draft an earlier attempt opened.

## The grant

The bundle's manifest names one repository and one GitHub remote:

```json
{"capability": "git.publish", "limits": {
  "repository": "/abs/path/to/repo",
  "remote_url": "git@github.com:owner/name.git",
  "github": {"owner": "owner", "name": "name"},
  "base": "main",
  "branch_prefix": "centurion/",
  "draft": true,
  "git": "/usr/bin/git",
  "gh": "/opt/homebrew/bin/gh",
  "max_title_bytes": 256,
  "max_body_bytes": 16384}}
```

Every key is required and `draft` must be `true`. The remote address must be
`git@github.com:owner/name`, `https://github.com/owner/name` or
`ssh://git@github.com/owner/name`, with or without `.git`.

Centurion stores no credential and passes none. Git uses your own SSH agent or
credential helper, and `gh` uses the sign-in you made with `gh auth login`.
Both run from the granted absolute paths with a closed environment. If either
is not signed in the run ends `git_unauthenticated` or `gh_unauthenticated`.

## What the host checks

- The branch is a plain name under `branch_prefix` and is not the base.
- The title is one line and the body fits its bound. Neither holds a control
  character, a bidirectional control or an `@` that GitHub reads as a mention
  (write `@` followed by a zero-width space).
- At most 64 commits and 64 changed paths, each path at most 100 bytes. A path
  that a commit changed and the net change no longer names is refused, so the
  list the person sees is the list of what the branch changes.
- Repository configuration, hooks and remotes are never read, and a Git
  configuration that rewrites the granted address refuses the call.
- The push never forces. A branch that already exists on the remote at another
  commit ends the run `remote_branch_diverged`, and a pull request from that
  branch that is not the open draft to adopt ends it `pull_request_exists`.

A refusal ends the run with its code and nothing has been pushed. The codes are
listed in the Lua reference.

## Try it without GitHub

The tests of this repository use a local bare repository as the remote and a
stand-in `gh` that keeps the pull requests in a file; see
`src/cmds/centurion/publish.t.cpp` and `src/host/testdata/`. To try a bundle by
hand, grant a `remote_url` of a scratch repository you own on GitHub, a `base`
that exists there, and run it against a branch with one small commit.

## Resume

A run that stopped after the push but before the pull request was recorded
continues without a second push or a second pull request: `wf.publish` reads
the remote branch and the pull requests first, and adopts what it finds. A call
that already finished returns its recorded result with `outcome` `recorded`.

## Watch it

The call is the span `centurion.publish`, the counter
`centurion.publish.outcomes` (by step and outcome) and, for a refusal, the log
`publish refused` with its code. None of them carries a title, a body, an
address, a branch or a path.
