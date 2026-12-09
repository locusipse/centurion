export const meta = { name: 'holes-js', description: 'Array literals whose first item is null or undefined' }
const xs = [{ a: 1 }, { b: 2 }]
const flatLen = xs.flatMap(x => [x.a, x.b]).length
const prettyNull = JSON.stringify([null, 1], null, 2)
const prettyMissing = JSON.stringify([args.missing, 1], null, 2)
const spreadLen = [...[args.missing, 1], 2].length
const entries = Object.entries({ k: [args.missing, 1] })
return { flatLen, prettyNull, prettyMissing, spreadLen, inner: entries[0][1].length }
