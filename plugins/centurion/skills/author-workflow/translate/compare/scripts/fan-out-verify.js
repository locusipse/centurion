export const meta = {
  name: 'compare-fan-out-verify',
  description: 'Review each function of the stats module in parallel, then verify the findings against the tests',
}

const FINDINGS = {
  type: 'object',
  properties: { name: { type: 'string' }, faulty: { type: 'boolean' }, reason: { type: 'string' } },
  required: ['name', 'faulty', 'reason'],
}

async function review(name) {
  log(`reviewing ${name}`)
  return await agent(
    `In ${args.repo}, read stats/__init__.py and tests/test_stats.py. Is the function ${name} faulty against its test? Answer for ${name} only.`,
    { model: 'haiku', effort: 'low', tools: ['Read', 'Grep'], schema: FINDINGS },
  )
}

phase('Review')
const reviews = await parallel(args.functions.map((name) => () => review(name)))
const faulty = reviews.filter((r) => r && r.faulty).map((r) => r.name)

phase('Verify')
const verdict = await agent(
  `In ${args.repo}, run python3 -m unittest and say which of these functions fail their tests: ${faulty.join(', ')}.`,
  { model: 'haiku', effort: 'low', tools: ['Read', 'Bash'], schema: { type: 'object', properties: { confirmed: { type: 'array', items: { type: 'string' } } }, required: ['confirmed'] } },
)
return { reviewed: reviews.length, faulty, confirmed: verdict.confirmed }
