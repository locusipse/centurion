-- Run red to completion before starting blue. Input: {}. Host surface: v7.

local red = workflow.child("red", "example-branch@1", json.encode({ key = "red", fail = false }))
local blue = workflow.child("blue", "example-branch@1", json.encode({ key = "blue", fail = false }))
return workflow.complete(json.encode({ json.decode(red).key, json.decode(blue).key }))
