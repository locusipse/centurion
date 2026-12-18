export const meta = { name: 'read-args-js', description: 'A script that reads two inputs' }
const who = args.name
const many = args['count']
const summary = await agent(`Say hello to ${who}: ok-text`, { model: 'haiku', effort: 'low', tools: ['Read'] })
return { who, many: many === undefined ? 'missing' : many, summary }
