-- Eval: the total is one more than n.
local eval = { checks = {} }

eval.cases = {
  { name = "one", input = { n = 1 }, expect = 2 },
}

function eval.checks.exact(case, output)
  return output.total == case.expect, "wanted " .. case.expect
end

return eval
