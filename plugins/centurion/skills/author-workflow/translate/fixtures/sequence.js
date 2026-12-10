export const meta = { name: 'sequence-js', description: 'Sequential calls with a phase, a loop and a gate' }
const repos = args.repos || ['alpha', 'beta']
let total = 0
phase('Survey')
for (const repo of repos) {
  const note = await agent(`Summarise repository ${repo}. ok-text`, { model: 'haiku', effort: 'low', tools: ['Read', 'Grep'] })
  if (note) {
    log(`note for ${repo}: ${note}`)
    total += 1
  } else {
    log('no note for ' + repo)
  }
}
phase('Decide')
const verdict = await agent(`Decide given ${total} notes. ok-verdict`, {
  model: 'haiku',
  effort: 'low',
  schema: { type: 'object', required: ['done', 'findings'], properties: { done: { type: 'boolean' }, findings: { type: 'array', items: { type: 'string' } } } },
})
const done = verdict && verdict.done ? 'yes' : 'no'
return { total, done, checked: repos.length, label: `${repos.length} repos` }
