export const meta = { name: 'isolated-js', description: 'Agent calls that each write in a worktree of their own' }
async function edit(name) {
  return agent(`Edit ${name} edit-files`, { model: 'haiku', effort: 'low', tools: ['Read', 'Edit', 'Write'], isolation: 'worktree' })
}
const one = await agent('Edit edit-files', { model: 'haiku', effort: 'low', tools: ['Read', 'Edit', 'Write'], isolation: 'worktree' })
const pair = await parallel([
  () => agent('Look ok-text', { model: 'haiku', effort: 'low', tools: ['Read', 'Edit', 'Write'], isolation: 'worktree' }),
  () => agent('Write edit-files', { model: 'haiku', effort: 'low', tools: ['Read', 'Edit', 'Write'], isolation: 'worktree' }),
])
const helped = await parallel([() => edit('a'), () => edit('b')])
return { one, pair, helped }
