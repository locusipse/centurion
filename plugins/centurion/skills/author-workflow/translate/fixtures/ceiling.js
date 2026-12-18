export const meta = { name: 'ceiling-js', description: 'Three sequential calls under a run cost ceiling' }
phase('Spend')
const a = await agent('First ok-text', { model: 'haiku', effort: 'low', tools: ['Read'] })
log('first done')
const b = await agent('Second ok-text', { model: 'haiku', effort: 'low', tools: ['Read'] })
log('second done')
const c = await agent('Third ok-text', { model: 'haiku', effort: 'low', tools: ['Read'] })
return { a, b, c }
