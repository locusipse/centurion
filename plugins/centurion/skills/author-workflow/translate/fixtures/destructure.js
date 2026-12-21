export const meta = { name: 'destructure-js', description: 'Flat array destructuring of parallel and of a list' }
const opts = { model: 'haiku', effort: 'low', tools: ['Read'] }
const [first, , third] = await parallel([
  () => agent('One. ok-text', opts),
  () => agent('Two. ok-text', opts),
  () => agent('Three. ok-text', opts),
])
let [low, high] = [1, 2]
return { first, third, low, high }
