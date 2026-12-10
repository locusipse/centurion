export const meta = { name: 'unsupported-js', description: 'Constructs the translator refuses' }
const out = await Promise.all([agent('a', { agentType: 'x:y' }), agent('b')])
try {
  await agent('risky')
} catch (e) {
  log(String(e))
}
const r = await pipeline([() => agent('c')])
return { out, r, when: Date.now() }
