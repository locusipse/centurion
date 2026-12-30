# Update

## Check

agent-answer must change before 0.6.0: centurion.agent@1 is removed, centurion.agent@2 replaces it.

## Before

Rehearsal passed, eval passed.

## After

Rehearsal passed, eval passed.

## Difference

```diff

--- a/agent-answer/bundle.json
+++ b/agent-answer/bundle.json
@@ -1,7 +1,7 @@
 {
   "schema_version": 2,
   "name": "example-agent-answer",
-  "version": 2,
+  "version": 3,
   "entry": "main.lua",
   "lua_version": "5.5",
   "engine_version": "lua-5.5-v7",
--- a/agent-answer/main.lua
+++ b/agent-answer/main.lua
@@ -20,7 +20,7 @@
 
 -- No retry policy: a refusal is not retryable and a retry returns the recorded call. The attempt timeout is the
 -- call's deadline plus 60 seconds.
-local reply = json.decode(workflow.activity("ask", "centurion.agent@1", json.encode(request), { attempt_timeout_ms = 360000 }))
+local reply = json.decode(workflow.activity("ask", "centurion.agent@2", json.encode(request), { attempt_timeout_ms = 360000 }))
 
 -- A call that did not complete is a value, not a failure: the workflow decides.
 if reply.outcome ~= "completed" then
--- a/agent-answer/rehearsal.json
+++ b/agent-answer/rehearsal.json
@@ -1,4 +1,5 @@
 {"schema_version": 1, "cases": [
   {"name": "answers"},
+  {"name": "answers again"},
   {"name": "agent_not_completed: the call does not complete", "ends": "failed", "code": "agent_not_completed", "answers": {"ask": {"result": {"outcome": "failed"}}}}
 ]}

```

## Permissions

None new or wider.

## Next

Say yes to put the copy in the workflow's folder. The next start asks for approvals again.
