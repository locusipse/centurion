# Update

## Check

agent-answer must change before 0.6.0: centurion.agent@1 is removed, centurion.agent@2 replaces it.

## Before

Rehearsal passed, eval passed.

## After

Rehearsal passed, eval passed.

## Difference

```diff

--- a/agent-answer/main.lua
+++ b/agent-answer/main.lua
@@ -20,7 +20,7 @@
 
 -- No retry policy: a refusal is not retryable and a retry returns the recorded call. The attempt timeout is the
 -- call's deadline plus 60 seconds.
-local reply = json.decode(workflow.activity("ask", "centurion.agent@1", json.encode(request), { attempt_timeout_ms = 360000 }))
+local reply = json.decode(workflow.activity("ask", "centurion.agent@2", json.encode(request), { attempt_timeout_ms = 360000 }))
 
 -- A call that did not complete is a value, not a failure: the workflow decides.
 if reply.outcome ~= "completed" then

```

## Permissions

None new or wider.

## Next

Say yes to put the copy in the workflow's folder. The next start asks for approvals again.
