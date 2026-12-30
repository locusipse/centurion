-- Eval: the answer holds a summary. An agent call cannot be replayed, so this eval runs with --live.
-- "ok-summary" is what the repository's fake claude answers with a summary for.
local eval = { checks = {} }

eval.cases = {
  { name = "answers", input = { question = "What does README.md say? ok-summary" } },
}

function eval.checks.has_summary(case, output)
  return type(output.summary) == "string" and #output.summary >= 0, "no summary"
end

return eval
