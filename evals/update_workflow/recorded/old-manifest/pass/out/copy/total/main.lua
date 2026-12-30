-- Add one to n in a child run and return the total. Input: {"n": 1}.
local input = json.decode(workflow.input())
local reply = json.decode(workflow.child("add", "add-one@2", json.encode({ n = input.n })))
return workflow.complete(json.encode({ total = reply.total }))
