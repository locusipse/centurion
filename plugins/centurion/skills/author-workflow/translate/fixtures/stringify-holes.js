export const meta = { name: 'stringify-holes-js', description: 'JSON.stringify writes every item of an array, a missing one as null' }
const flat = JSON.stringify([{ a: 1 }].flatMap(x => [x.a, x.b]))
const zero = JSON.stringify([1, null], null, 0)
const empty = JSON.stringify([1, null], null, '')
const missing = JSON.stringify([1, args.missing])
const lead = JSON.stringify([null, 1])
const inner = JSON.stringify({ k: [null, 2] })
const pretty = JSON.stringify([1, args.missing], null, 2)
return { flat, zero, empty, missing, lead, inner, pretty }
