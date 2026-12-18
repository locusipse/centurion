export const meta = { name: 'inline-items-js', description: 'Parallel items with a body of their own, one throws' }
const SUFFIX = 'ok-text'
phase('Review')
const reviews = await parallel(args.files.map((file, i) => async () => {
  if (file === 'bad') throw new Error('cannot review ' + file)
  log(`reviewing ${file}`)
  const answer = await agent(`Review ${file} ${SUFFIX}`, { model: 'haiku', effort: 'low', tools: ['Read'] })
  return { file, index: i, answer }
}))
const pair = await parallel([
  () => agent(`Plain ${SUFFIX}`, { model: 'haiku', effort: 'low', tools: ['Read'] }),
  () => {
    const note = 'block'
    return note + ' item'
  },
])
return { reviews: reviews.filter(Boolean), nulls: reviews.length - reviews.filter(Boolean).length, pair }
