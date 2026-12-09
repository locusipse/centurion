-- Run the worktree's build script, then its test script, with centurion.check@1. Input: {}. Host surface: v7.
-- Needs the process.exec grant in bundle.json, with its worktree set to a real directory holding build.sh and test.sh.

local function check(key, script)
  return json.decode(workflow.activity(key, "centurion.check@1", json.encode({ name = key, argv = { "sh", script } })))
end

-- A command that fails is a value (passed = false), so the workflow decides what a failure means.
local build = check("build", "build.sh")
if not build.passed then
  return workflow.fail(json.encode({ code = "build_failed", exit_status = build.exit_status, stderr = build.stderr.text }))
end

local test = check("test", "test.sh")
if not test.passed then
  return workflow.fail(json.encode({ code = "test_failed", exit_status = test.exit_status, stderr = test.stderr.text }))
end
return workflow.complete(json.encode({ passed = true, build = build.stdout.text, test = test.stdout.text }))
