export const meta = { name: 'dynamic-options-js', description: 'Agent options built in a variable' }
// One options object, bound once and used as it is.
const READER = { model: 'sonnet', effort: 'medium', tools: ['Read', 'Grep'] }
// Spread from it, with keys of its own that only shape the display.
const NAMED = { ...READER, label: 'named reader' }

// A helper whose options come from its callers: every call passes literals, so the grant is known.
async function ask(topic, opts) {
  return agent(`Look at ${topic} ok-text`, Object.assign({ tools: ['Read'] }, opts, { label: 'ask ' + topic }))
}

const plain = await agent('Read the README ok-text', READER)
const named = await agent('Read the Makefile ok-text', { ...NAMED, phase: 'Read', label: 'reader ' + args.who })
const quick = await ask('the tests', { model: 'haiku', effort: 'low' })
const deep = await ask('the header', { model: 'sonnet', effort: 'high' })
const plainer = await ask('the board')
// A display key set later, from what the run knows.
const shown = { model: 'haiku', effort: 'low', tools: ['Read'] }
shown.label = 'shown ' + args.who
const last = await agent('Read the notes ok-text', shown)
return { plain, named, quick, deep, plainer, last }
