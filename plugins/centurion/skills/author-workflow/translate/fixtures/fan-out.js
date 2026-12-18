export const meta = { name: 'fan-out-js', description: 'Fan-out over a top-level helper, one item throws' }
const FINDINGS = { type: 'object', required: ['findings'], properties: { findings: { type: 'array', items: { type: 'object' } } } }
const PREFIX = 'Review'
async function reviewFile(file, round) {
  if (file === 'bad') throw new Error('cannot review ' + file)
  log(`reviewing ${file}`)
  const r = await agent(`${PREFIX} ${file} round ${round} ok-findings`, { model: 'haiku', effort: 'low', schema: FINDINGS })
  return { file, count: r.findings.length }
}
phase('Review')
const reviews = await parallel(args.files.map(f => () => reviewFile(f, 1)))
const done = reviews.filter(Boolean)
return { done: done.length, total: reviews.length, files: done.map(d => d.file) }
