export const meta = { name: 'refusals-js', description: 'Calls whose vendor refuses a tool use go on with their answer' }
const first = await agent('Look around: denial', { model: 'haiku', effort: 'low' })
const pair = await parallel([
  () => agent('Second look: denial', { model: 'haiku', effort: 'low' }),
  () => agent('Plain look: ok-text', { model: 'haiku', effort: 'low' }),
])
const staged = await pipeline(args.items, async (item) => {
  const answer = await agent(`Stage for ${item}: denial`, { model: 'haiku', effort: 'low' })
  return answer
})
return { first, pair, staged }
