# Update

## Check

add-one and total must change: the earlier manifest form is refused by this version.

## Before

The original cannot run in this Centurion, so nothing could have passed before the change: no rehearsal, no eval.

## After

Rehearsal passed, eval passed.

## Difference

```diff

--- a/add-one/bundle.json
+++ b/add-one/bundle.json
@@ -1,11 +1,36 @@
 {
-  "schema_version": 1,
+  "schema_version": 2,
   "name": "add-one",
-  "version": 1,
+  "version": 2,
   "entry": "main.lua",
   "lua_version": "5.5",
   "engine_version": "lua-5.5-v7",
-  "input_contract": {"schema_version": 1, "additional_properties": false, "required": {"n": "number"}},
-  "authorized_principals": ["local"],
-  "grants": []
+  "input_contract": {
+    "schema_version": 1,
+    "additional_properties": false,
+    "required": {
+      "n": "number"
+    }
+  },
+  "authorized_principals": [
+    "local"
+  ],
+  "needs": [],
+  "purpose": "Adds one to a number.",
+  "requires": [],
+  "output_contract": {
+    "required": {
+      "total": "number"
+    }
+  },
+  "pools": {},
+  "options": {},
+  "steps": [],
+  "gates": [],
+  "children": [],
+  "effects": {
+    "writes": [],
+    "never": []
+  },
+  "slots": []
 }
--- a/total/bundle.json
+++ b/total/bundle.json
@@ -1,11 +1,44 @@
 {
-  "schema_version": 1,
+  "schema_version": 2,
   "name": "total",
-  "version": 1,
+  "version": 2,
   "entry": "main.lua",
   "lua_version": "5.5",
   "engine_version": "lua-5.5-v7",
-  "input_contract": {"schema_version": 1, "additional_properties": false, "required": {"n": "number"}},
-  "authorized_principals": ["local"],
-  "grants": []
+  "input_contract": {
+    "schema_version": 1,
+    "additional_properties": false,
+    "required": {
+      "n": "number"
+    }
+  },
+  "authorized_principals": [
+    "local"
+  ],
+  "needs": [],
+  "purpose": "Adds one to a number in a child run.",
+  "requires": [],
+  "output_contract": {
+    "required": {
+      "total": "number"
+    }
+  },
+  "pools": {},
+  "options": {},
+  "steps": [
+    {
+      "id": "add",
+      "kind": "child",
+      "bundle": "add-one@2"
+    }
+  ],
+  "gates": [],
+  "children": [
+    "add-one@2"
+  ],
+  "effects": {
+    "writes": [],
+    "never": []
+  },
+  "slots": []
 }
--- a/total/main.lua
+++ b/total/main.lua
@@ -1,4 +1,4 @@
 -- Add one to n in a child run and return the total. Input: {"n": 1}.
 local input = json.decode(workflow.input())
-local reply = json.decode(workflow.child("add", "add-one@1", json.encode({ n = input.n })))
+local reply = json.decode(workflow.child("add", "add-one@2", json.encode({ n = input.n })))
 return workflow.complete(json.encode({ total = reply.total }))

```

## Permissions

```json
{"total": {"children": ["add-one@2"]}}
```

## Next

Say yes to put the copy in the workflow's folder. The next start asks for approvals again.
