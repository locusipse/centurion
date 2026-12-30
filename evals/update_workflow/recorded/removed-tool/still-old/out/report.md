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

```

## Permissions

None new or wider.

## Next

Say yes to put the copy in the workflow's folder. The next start asks for approvals again.
