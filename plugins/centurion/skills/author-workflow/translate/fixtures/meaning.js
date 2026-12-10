export const meta = { name: 'meaning-js', description: 'Calls that translate but mean something else' }
const FINDINGS = { type: 'object', required: ['findings'], properties: { findings: { type: 'array', items: { type: 'string' } } } }
phase('Calls')
// names no tools: Claude Code gives the agent every tool
const survey = await agent('Summarise the repository layout.', { model: 'haiku', effort: 'low' })
// asks for a command the read-only file agent cannot run
const tested = await agent('Run the test suite with npm test and report the failures.', { model: 'haiku', effort: 'low', tools: ['Read'] })
// names paths outside the repository
const outside = await agent('Read /etc/hosts and ../secrets/notes.txt and summarise them.', { model: 'haiku', effort: 'low', tools: ['Read'] })
phase('Write')
const found = await agent('List the problems in the repository.', { model: 'haiku', effort: 'low', tools: ['Read'], schema: FINDINGS })
if (!found) throw new Error('no findings')
// another agent's output reaches a call that can write
const fixed = await agent(`Apply these changes: ${JSON.stringify(found.findings)}`, { model: 'haiku', effort: 'low', tools: ['Edit', 'Write'] })
return { survey, tested, outside, fixed }
