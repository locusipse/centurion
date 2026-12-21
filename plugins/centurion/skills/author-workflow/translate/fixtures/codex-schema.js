export const meta = { name: 'codex-schema-js', description: 'A Codex call whose schema is not strict' }
const review = await agent('Review the change. ok-schema', {
  vendor: 'codex',
  model: 'gpt-6.2-astra',
  effort: 'high',
  tools: ['Read', 'Grep', 'Glob'],
  schema: {
    type: 'object',
    properties: { verdict: { type: 'string' }, findings: { type: 'array', items: { type: 'string' } } },
  },
})
if (!review) throw new Error('review did not complete')
return { review }
