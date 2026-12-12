export const meta = { name: 'build-then-review-js', description: 'Claude builds and runs make test, Codex reviews' }
phase('Build')
const built = await agent('Make the change, then run make test. stream-build', { model: 'haiku', effort: 'low', tools: ['Read', 'Edit', 'Write', 'Bash'], max_budget_usd: 0.5 })
if (!built) throw new Error('build did not complete')
phase('Review')
const review = await agent('Review the change. ok-text', { vendor: 'codex', model: 'gpt-6.2-astra', effort: 'high', tools: ['Read', 'Grep', 'Glob'] })
if (!review) throw new Error('review did not complete')
return { built, review }
