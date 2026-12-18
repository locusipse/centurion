export const meta = {
  name: 'compare-pipeline',
  description: 'For each function of the stats module: find its fault, then propose a fix, with no barrier between functions',
}

const results = await pipeline(
  args.functions,
  async (name) => await agent(
    `In ${args.repo}, read stats/__init__.py and tests/test_stats.py and name the fault of ${name} in one sentence.`,
    { model: 'haiku', effort: 'low', tools: ['Read', 'Grep'] },
  ),
  async (fault, name) => await agent(
    `A reviewer wrote about ${name}: ${fault}\nPropose the smallest fix as a unified diff. Do not edit files.`,
    { model: 'haiku', effort: 'low', tools: ['Read'] },
  ),
)
return { functions: args.functions.length, proposals: results.filter((r) => r !== null).length }
