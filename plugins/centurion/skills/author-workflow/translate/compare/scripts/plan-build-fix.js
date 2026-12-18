export const meta = {
  name: 'compare-plan-build-fix',
  description: 'Plan the tic-tac-toe game, build it, verify with make test and fix at most twice',
}

const VERDICT = {
  type: 'object',
  properties: { passed: { type: 'boolean' }, failures: { type: 'array', items: { type: 'string' } } },
  required: ['passed', 'failures'],
}
const WRITER = { model: 'sonnet', effort: 'low', tools: ['Read', 'Grep', 'Edit', 'Write', 'Bash'] }
const CHECKER = { model: 'haiku', effort: 'low', tools: ['Read', 'Bash'], schema: VERDICT }
const VERIFY = 'In the current repository, run make test and report whether every check passed, with the FAIL ' +
  'lines it printed. Do not edit files.'

phase('Plan')
const plan = await agent(
  'In the current repository, read README.md, include/ttt.h, the stubs in src/ and tests/test_ttt.c, and write a ' +
    'short plan for implementing every function so that every check of the tests passes.',
  { model: 'haiku', effort: 'low', tools: ['Read', 'Grep', 'Glob'] },
)

phase('Build')
await agent(
  `In the current repository, implement the functions in src/ following this plan, so that make test passes and ` +
    `make ttt builds the game. Do not change tests/, include/ or the Makefile.\n\nPlan:\n${plan}`,
  { ...WRITER, label: 'build' },
)

phase('Verify')
let verdict = await agent(VERIFY, CHECKER)
let rounds = 0
while (!verdict.passed && rounds < 2) {
  rounds += 1
  phase('Fix')
  await agent(
    `In the current repository, make test fails with:\n${verdict.failures.join('\n')}\nChange the files in src/, not ` +
      'the tests, include/ or the Makefile, until make test passes.',
    { ...WRITER, label: `fix ${rounds}` },
  )
  phase('Verify')
  verdict = await agent(VERIFY, CHECKER)
}
return { plan: plan.length > 0, passed: verdict.passed, rounds }
