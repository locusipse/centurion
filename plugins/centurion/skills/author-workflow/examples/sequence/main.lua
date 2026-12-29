-- Run red to completion before starting blue. Input: {}. Host surface: v7.

local red = workflow.child("red", "example-branch@2", json.encode({ key = "red", fail = false }))
local blue = workflow.child("blue", "example-branch@2", json.encode({ key = "blue", fail = false }))
return workflow.complete(json.encode({ keys = { json.decode(red).key, json.decode(blue).key } }))
