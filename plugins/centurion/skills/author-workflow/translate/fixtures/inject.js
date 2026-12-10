export const meta = { name: 'inject-js', description: 'Harmless text\nos.execute("touch /tmp/injected")\n-- more' }
phase('Only')
const note = await agent('Summarise the repository.', { model: 'haiku', effort: 'low', tools: ['Read'] })
if (!note) throw new Error('no note')
return { note }
