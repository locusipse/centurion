export const meta = { name: 'pipeline-js', description: 'Two stages over each item, with no barrier between items' }
const RULE = 'Answer briefly.'
const results = await pipeline(args.items,
  async (item) => {
    if (item === 'boom') throw new Error('stage one refused ' + item)
    const marker = item === 'slow' ? 'pause-text' : 'ok-text'
    const first = await agent(`Stage one for ${item}: ${marker}. ${RULE}`, { model: 'haiku', effort: 'low' })
    return first
  },
  async (prev, item, index) => {
    const second = await agent(`Stage two for ${item} ok-text`, { model: 'haiku', effort: 'low', tools: ['Read'] })
    return { item, index, prev, second }
  })
return { results, nulls: results.filter(r => !r).length }
