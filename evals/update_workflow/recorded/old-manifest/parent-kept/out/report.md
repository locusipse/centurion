# Update

## Check

add-one and total must change: the earlier manifest form is refused by this version.

## Before

Rehearsal and eval cannot run here: this version refuses the earlier manifest form, which the check names.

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
+      "bundle": "add-one@1"
+    }
+  ],
+  "gates": [],
+  "children": [
+    "add-one@1"
+  ],
+  "effects": {
+    "writes": [],
+    "never": []
+  },
+  "slots": []
 }

```

## Permissions

```json
{"total": {"children": ["add-one@1"]}}
```

## Next

Say yes to put the copy in the workflow's folder. The next start asks for approvals again.
