export const meta = { name: 'example-review-js', description: 'Fan-out reviewers then verify' }
const concerns = ['correctness', 'tests', 'docs']
const FINDINGS = { type: 'object', required: ['findings'], properties: { findings: { type: 'array', items: { type: 'string' } } } }
phase('Review')
const reviews = await parallel(concerns.map(c => () => agent(`Review for ${c}. Focus: ${args.focus} ok-findings`, { model: 'haiku', effort: 'low', schema: FINDINGS, max_budget_usd: 0.5, deadline_ms: 300000 })))
phase('Verify')
const listed = []
for (const r of reviews) {
  if (r) for (const f of r.findings) listed.push(f)
}
const verdict = await agent(`Check findings ok-verdict: ${JSON.stringify(listed)}`, { model: 'haiku', effort: 'low', schema: { type: 'object', required: ['done', 'findings'], properties: { done: { type: 'boolean' }, findings: { type: 'array', items: { type: 'string' } } } } })
if (!verdict) throw new Error('verify did not complete')
return { done: verdict.done, reviewed: reviews.length }
