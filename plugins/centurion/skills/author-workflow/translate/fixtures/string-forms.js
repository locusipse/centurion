export const meta = { name: 'string-forms-js', description: 'Template literals, String(x) and string + follow JavaScript for arrays and objects' }
const xs = ['a', 'b']
const holes = [1, args.missing, 3]
const nulls = [null, 'z']
const nested = [[1, 2], [3]]
const none = []
const o = { k: 1 }
const plain = 'x' + 1.5 + true
return {
  template: `${xs}`,
  coerced: String(xs),
  plus: 'list=' + xs,
  holes: `${holes}`,
  nulls: `${nulls}`,
  nested: `${nested}`,
  none: `[${none}]`,
  object: `${o}`,
  objectPlus: 'o=' + o,
  inArray: `${[o, 'q']}`,
  plain,
}
