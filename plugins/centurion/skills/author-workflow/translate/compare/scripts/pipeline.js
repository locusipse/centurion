export const meta = {
  name: 'compare-pipeline',
  description: 'For each source file of the tic-tac-toe game: implement it, then review it, with no barrier between files',
}

const REVIEW = {
  type: 'object',
  properties: { file: { type: 'string' }, problems: { type: 'array', items: { type: 'string' } } },
  required: ['file', 'problems'],
}

const results = await pipeline(
  args.units,
  async (unit) => await agent(
    `In the current repository, implement the functions of src/${unit}.c as README.md specifies and ` +
      `tests/test_ttt.c checks. Edit only src/${unit}.c: other agents write the other files of src/ at the same ` +
      `time, so do not run make. Check that your file compiles with ` +
      `cc -std=c11 -Wall -Wextra -Werror -pedantic -Iinclude -fsyntax-only src/${unit}.c`,
    { model: 'sonnet', effort: 'low', tools: ['Read', 'Grep', 'Edit', 'Bash'] },
  ),
  async (report, unit) => await agent(
    `In the current repository, review src/${unit}.c against README.md and the checks of tests/test_ttt.c. ` +
      `Its author reported:\n${report}\nList the problems you find; an empty list when there are none. ` +
      'Do not edit files.',
    { model: 'haiku', effort: 'low', tools: ['Read', 'Grep'], schema: REVIEW },
  ),
)
const reviewed = results.filter((r) => r !== null)
return {
  units: args.units.length,
  reviewed: reviewed.length,
  clean: reviewed.filter((r) => r.problems.length === 0).length,
}
