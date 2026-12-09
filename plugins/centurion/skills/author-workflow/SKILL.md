---
name: author-workflow
description: Author or revise a Centurion Lua workflow and its bundle from an approved feature spec, including Forma specs. Use for spec-to-workflow handoffs, child runs and joins, activity wiring, and checking a candidate before submission.
---

# Author a Centurion workflow

Work from the supplied spec and its acceptance checks, the target Centurion
build and host, and the operator's output directory. Preserve the spec and
its IDs. If the target or an activity contract is missing, report what is
needed to qualify the workflow.

1. Map each acceptance condition to a task, its prerequisites, and the
   evidence that proves it passed. Use a sequential child for dependent work
   and a bounded child group for independent work. Define branch inputs,
   stable keys, failure behavior, and which child results the parent returns.
2. Author fresh Lua for this spec. Use the [Lua authoring reference](references/lua.md)
   and the activity contracts registered by the target host. Keep decisions
   deterministic and route effects through supported activities. Make the
   workflow succeed only after its required checks pass. Run builds and
   tests with `centurion.check@1`, as the [Lua reference](references/lua.md#run-a-build-or-test-with-centurioncheck1)
   describes, and test its `passed` value.
3. Write the bundle directory or directories. Keep a snapshot of the spec
   and acceptance checks alongside the candidate, with a handoff mapping
   each requirement to the relevant workflow and verification evidence.
   Include the requested grants, budget, and attachment paths in the
   handoff. A `process.exec` grant follows the
   [grant rules](references/validation.md#grant-processexec-for-centurioncheck1).
   Use only fields supported by the target manifest schema.
4. Check the candidate with the target runtime. Exercise success and the
   relevant failure paths with fakes or a disposable effect-free bundle.
   Report which checks ran, which are outstanding, and what would be
   required for authorized submission.

Read [bundle and runtime checks](references/validation.md) for the local
commands, versioning rules, and live admission boundary. Return the paths
to the bundle, spec snapshot, and handoff plus the check results. Submission
is a separate operator or orchestration step.
