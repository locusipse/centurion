export const meta = { name: 'plan-build-fix-js', description: 'Plan, then rounds of build and verify with an early break on success' }
const PLAN = { type: 'object', required: ['done', 'findings'], properties: { done: { type: 'boolean' }, findings: { type: 'array', items: { type: 'string' } } } }
const MAX_ROUNDS = 3
phase('Plan')
const plan = await agent(`Plan the change for ${args.goal || 'the task'}. ok-verdict`, { model: 'haiku', effort: 'low', tools: ['Read', 'Grep'], schema: PLAN })
if (!plan) throw new Error('no plan')
log(`plan has ${plan.findings.length} steps`)
let built = null
let passed = false
let rounds = 0
for (let round = 1; round <= MAX_ROUNDS; round++) {
  rounds = round
  phase(`Build ${round}`)
  // Read only: the prompt carries the plan agent's output, so this call must not be given Edit or Write.
  built = await agent(`Build round ${round} of the plan: ${plan.findings.join('; ')}. ok-text`, { model: 'haiku', effort: 'low', tools: ['Read', 'Grep'] })
  if (!built) throw new Error('build failed')
  phase(`Verify ${round}`)
  const verdict = await agent(`Verify build round ${round}. ${round < 2 ? 'ok-findings' : 'ok-verdict'}`, { model: 'haiku', effort: 'low', tools: ['Read'], schema: PLAN })
  if (!verdict) throw new Error('verify failed')
  if (verdict.done) {
    passed = true
    break
  }
  log(`round ${round} did not pass`)
}
return { passed, rounds, built }
