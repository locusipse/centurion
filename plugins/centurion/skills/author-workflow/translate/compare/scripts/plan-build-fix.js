export const meta = {
  name: 'compare-plan-build-fix',
  description: 'Plan a fix of the stats module, build it, verify with the tests and fix again at most twice',
}

const VERDICT = {
  type: 'object',
  properties: { passed: { type: 'boolean' }, failures: { type: 'array', items: { type: 'string' } } },
  required: ['passed', 'failures'],
}

phase('Plan')
const plan = await agent(
  `In ${args.repo}, read stats/__init__.py and tests/test_stats.py and write a short plan that makes every test pass.`,
  { model: 'haiku', effort: 'low', tools: ['Read', 'Grep'] },
)

phase('Build')
await agent(
  `In ${args.repo}, change stats/__init__.py so every test in tests/test_stats.py passes. Do not change the tests.`,
  { model: 'sonnet', effort: 'low', tools: ['Read', 'Edit'] },
)

phase('Verify')
let verdict = await agent(
  `In ${args.repo}, run python3 -m unittest and report whether every test passed and which failed.`,
  { model: 'haiku', effort: 'low', tools: ['Read', 'Bash'], schema: VERDICT },
)
let rounds = 0
while (!verdict.passed && rounds < 2) {
  rounds += 1
  phase('Fix')
  await agent(
    `In ${args.repo}, these tests fail: ${verdict.failures.join(', ')}. Change stats/__init__.py, not the tests, so they pass.`,
    { model: 'sonnet', effort: 'low', tools: ['Read', 'Edit'] },
  )
  phase('Verify')
  verdict = await agent(
    `In ${args.repo}, run python3 -m unittest and report whether every test passed and which failed.`,
    { model: 'haiku', effort: 'low', tools: ['Read', 'Bash'], schema: VERDICT },
  )
}
return { plan: plan.length > 0, passed: verdict.passed, rounds }
