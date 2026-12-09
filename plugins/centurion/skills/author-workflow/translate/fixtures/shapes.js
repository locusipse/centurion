export const meta = { name: 'shapes-js', description: 'Spread, flatMap, Set, sort, pretty JSON, Object.keys and the try fallback' }
const FINDINGS = { type: 'object', required: ['findings'], properties: { findings: { type: 'array', items: { type: 'string' } } } }
const given = args.repos || ['beta', 'alpha', 'beta']
const repos = [...new Set(given)].sort()
const everything = [...repos, 'gamma', ...repos]
phase('Survey')
const notes = {}
for (const repo of repos) {
  let note = null
  try {
    note = await agent(`Summarise repository ${repo}. ok-text`, { model: 'haiku', effort: 'low', tools: ['Read'] })
  } catch (e) {
    note = 'no note'
  }
  notes[repo] = note
}
phase('Findings')
const found = await agent('List the problems. ok-findings', { model: 'haiku', effort: 'low', tools: ['Read'], schema: FINDINGS })
if (!found) throw new Error('no findings')
const titles = found.findings.flatMap(f => [f.title, f.severity])
const unique = new Set(titles)
unique.add('extra')
log(JSON.stringify({ repos, notes, titles: [...unique] }, null, 2))
return {
  repos,
  everything: everything.length,
  unique: unique.size,
  hasExtra: unique.has('extra'),
  keys: Object.keys(notes),
  entries: Object.entries(notes).length,
  report: JSON.stringify({ repos, flat: [[1], [2, 3]].flatMap(x => x) }, null, 2),
}
