export const meta = { name: 'read-dir-js', description: 'A call that reads a directory beside the repository' }
const answer = await agent('Read the reference notes: stream-read-dir', { model: 'haiku', effort: 'low', tools: ['Read', 'Write'] })
return { answer }
