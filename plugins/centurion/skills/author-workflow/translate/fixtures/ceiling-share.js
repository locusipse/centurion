export const meta = { name: 'ceiling-share-js', description: 'A fan-out whose children share the run cost ceiling' }
async function three(x) {
  const a = await agent(`One ${x} ok-text`, { model: 'haiku', effort: 'low', tools: ['Read'] })
  const b = await agent(`Two ${x} ok-text`, { model: 'haiku', effort: 'low', tools: ['Read'] })
  const c = await agent(`Three ${x} ok-text`, { model: 'haiku', effort: 'low', tools: ['Read'] })
  return [a, b, c].length
}
phase('Share')
const counts = await parallel(args.xs.map(x => () => three(x)))
return { counts }
