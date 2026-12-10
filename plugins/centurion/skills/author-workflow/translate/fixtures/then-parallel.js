export const meta = { name: 'then-parallel-js', description: 'Parallel reads with post-processing per item' }
const SHAPE = { type: 'object', required: ['path', 'status'], properties: { path: { type: 'string' }, status: { type: 'string' } } }
const names = args.repos
const notes = await parallel(names.map(n => () => agent(`Read repository ${n}. ok-schema`, { schema: SHAPE, model: 'haiku', effort: 'low' })
  .then(r => ({ repo: n, ...(r || { status: 'incomplete' }) }))))
const done = notes.filter(n => n && n.path)
const missing = notes.filter(n => !n || !n.path).map(n => n.repo)
if (missing.length) log('not covered: ' + missing.join(', '))
phase('Write')
const digest = await agent(`Write the digest from ${done.length} notes. ok-text`, { model: 'haiku', effort: 'low' })
return { notes, missing, digest, count: done.length }
