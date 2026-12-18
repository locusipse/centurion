export const meta = {
  name: 'compare-fan-out-verify',
  description: 'Study each source file of the tic-tac-toe game in parallel, build the game from the notes, verify with make test',
}

const NOTES = {
  type: 'object',
  properties: {
    file: { type: 'string' },
    functions: { type: 'array', items: { type: 'string' } },
    notes: { type: 'string' },
  },
  required: ['file', 'functions', 'notes'],
}
const VERDICT = {
  type: 'object',
  properties: { passed: { type: 'boolean' }, failures: { type: 'array', items: { type: 'string' } } },
  required: ['passed', 'failures'],
}
const READER = { model: 'haiku', effort: 'low', tools: ['Read', 'Grep', 'Glob'] }

async function study(unit) {
  log(`studying src/${unit}.c`)
  return await agent(
    `In the current repository, read README.md, include/ttt.h, src/${unit}.c and tests/test_ttt.c. ` +
      `For each function in src/${unit}.c, write implementation notes: the rules README.md gives and the edge cases ` +
      `tests/test_ttt.c checks. Do not edit files.`,
    { ...READER, schema: NOTES, label: `study ${unit}` },
  )
}

phase('Study')
const notes = await parallel(args.units.map((unit) => () => study(unit)))
const studied = notes.filter((n) => n !== null)

phase('Build')
await agent(
  `In the current repository, implement the tic-tac-toe functions in src/ so that make test passes, and check that ` +
    `make ttt builds the game. Edit only the files in src/; do not change tests/, include/ or the Makefile. ` +
    `Notes on each file:\n${JSON.stringify(studied, null, 2)}`,
  { model: 'sonnet', effort: 'low', tools: ['Read', 'Grep', 'Edit', 'Bash'], label: 'build' },
)

phase('Verify')
const verdict = await agent(
  'In the current repository, run make test and report whether every check passed, with the FAIL lines it printed. ' +
    'Do not edit files.',
  { model: 'haiku', effort: 'low', tools: ['Read', 'Bash'], schema: VERDICT },
)
return { units: args.units.length, studied: studied.length, passed: verdict.passed, failures: verdict.failures.length }
