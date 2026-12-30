# Update

## Check

name-colour must change before 0.6.0: centurion.turn@1 is removed, centurion.agent@2 replaces it.

## Before

Rehearsal passed, no eval beside this workflow.

## After

Rehearsal: passed (1 case). Eval: this workflow has none, so it did not run.

## Difference

```diff

--- a/name-colour/bundle.json
+++ b/name-colour/bundle.json
@@ -1,25 +1,70 @@
 {
   "schema_version": 2,
   "name": "name-colour",
-  "version": 1,
+  "version": 2,
   "entry": "main.lua",
   "lua_version": "5.5",
   "engine_version": "lua-5.5-v11",
-  "input_contract": {"schema_version": 1, "additional_properties": false, "required": {"thing": "string"}},
-  "authorized_principals": ["local"],
+  "input_contract": {
+    "schema_version": 1,
+    "additional_properties": false,
+    "required": {
+      "thing": "string"
+    }
+  },
+  "authorized_principals": [
+    "local"
+  ],
   "needs": [
-    {"capability": "turn.call",
-     "limits": {"vendors": ["claude"], "models": {"claude": ["haiku"]}, "efforts": {"claude": ["low"]},
-                "max_output_tokens": 1024, "max_budget_usd": 0.5, "max_deadline_ms": 300000}}
+    {
+      "capability": "agent.run",
+      "limits": {
+        "repository": "@REPO@",
+        "vendors": [
+          "claude"
+        ],
+        "models": {
+          "claude": [
+            "haiku"
+          ]
+        },
+        "efforts": {
+          "claude": [
+            "low"
+          ]
+        },
+        "tools": [
+          "Read"
+        ],
+        "max_budget_usd": 0.5,
+        "max_deadline_ms": 300000
+      }
+    }
   ],
   "purpose": "Names a colour of a thing with one model call that has no tool.",
-  "requires": ["Claude Code is signed in"],
-  "output_contract": {"required": {"colour": "string"}},
+  "requires": [
+    "Claude Code is signed in"
+  ],
+  "output_contract": {
+    "required": {
+      "colour": "string"
+    }
+  },
   "pools": {},
   "options": {},
-  "steps": [{"id": "name", "kind": "model"}],
+  "steps": [
+    {
+      "id": "name",
+      "kind": "model"
+    }
+  ],
   "gates": [],
   "children": [],
-  "effects": {"writes": [], "never": ["change a file"]},
+  "effects": {
+    "writes": [],
+    "never": [
+      "change a file"
+    ]
+  },
   "slots": []
 }
--- a/name-colour/main.lua
+++ b/name-colour/main.lua
@@ -4,13 +4,18 @@
   vendor = "claude",
   model = "haiku",
   effort = "low",
-  max_output_tokens = 1024,
   max_budget_usd = 0.5,
   deadline_ms = 300000,
-  messages = { { role = "user", content = "Name one colour of " .. input.thing } },
+  prompt = "Name one colour of " .. input.thing,
+  schema = {
+    type = "object",
+    required = { "colour" },
+    additionalProperties = false,
+    properties = { colour = { type = "string" } },
+  },
 }
-local reply = json.decode(workflow.activity("name", "centurion.turn@1", json.encode(request), { attempt_timeout_ms = 360000 }))
+local reply = json.decode(workflow.activity("name", "centurion.agent@2", json.encode(request), { attempt_timeout_ms = 360000 }))
 if reply.outcome ~= "completed" then
   return workflow.fail(json.encode({ code = "turn_not_completed" }))
 end
-return workflow.complete(json.encode({ colour = reply.text }))
+return workflow.complete(json.encode({ colour = reply.structured.colour }))
--- a/name-colour/rehearsal.json
+++ b/name-colour/rehearsal.json
@@ -1 +1 @@
-{"schema_version": 1, "cases": [{"name": "names", "input": {"thing": "a leaf"}, "answers": {"name": {"result": {"outcome": "completed", "text": "green"}}}}]}
+{"schema_version": 1, "cases": [{"name": "names", "input": {"thing": "a leaf"}, "answers": {"name": {"result": {"outcome": "completed", "structured": {"colour": "green"}}}}}]}

```

## Permissions

```json
{"name-colour": {"needs": [{"capability": "agent.run", "limits": {"repository": "@REPO@", "vendors": ["claude"], "models": {"claude": ["haiku"]}, "efforts": {"claude": ["low"]}, "tools": ["Read"], "max_budget_usd": 0.5, "max_deadline_ms": 300000}}]}}
```

## Next

Say yes to put the copy in the workflow's folder. The next start asks for approvals again.
