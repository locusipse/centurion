export const meta = { name: 'caps-js', description: 'A call that names no cap and one that names its own' }
const open = await agent('Look around: ok-text', { model: 'haiku', effort: 'low', tools: ['Read'] })
const own = await agent('Look closer: ok-text', { model: 'haiku', effort: 'low', tools: ['Read'], max_budget_usd: 0.25, deadline_ms: 60000 })
return { open, own }
