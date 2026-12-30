-- Return n plus one. Input: {"n": 1}.
local input = json.decode(workflow.input())
return workflow.complete(json.encode({ total = input.n + 1 }))
