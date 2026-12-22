export const meta = { name: 'review-js', description: 'Review a repository for three concerns, then verify the findings' }

const concerns = ['correctness', 'tests', 'docs']
const FINDINGS = {
  type: 'object',
  required: ['findings'],
  properties: { findings: { type: 'array', items: { type: 'object' } } },
}
const VERDICT = {
  type: 'object',
  required: ['done', 'findings'],
  properties: { done: { type: 'boolean' }, findings: { type: 'array', items: { type: 'string' } } },
}

phase('Review')
const reviews = await parallel(concerns.map(c => () =>
  agent(`Review the repository for ${c}. Focus: ${args.focus}. Change nothing.`,
    { model: 'haiku', effort: 'low', tools: ['Read', 'Grep', 'Glob'], schema: FINDINGS, max_budget_usd: 0.5, deadline_ms: 300000 })))

phase('Verify')
const listed = []
for (const review of reviews) {
  if (review) for (const finding of review.findings) listed.push(finding)
}
const verdict = await agent(`Keep the findings that hold. Change nothing. Findings: ${JSON.stringify(listed)}`,
  { model: 'haiku', effort: 'low', tools: ['Read', 'Grep', 'Glob'], schema: VERDICT, max_budget_usd: 0.5, deadline_ms: 300000 })
if (!verdict) throw new Error('the verify call did not complete')
return { done: verdict.done, reviewed: reviews.filter(Boolean).length }
