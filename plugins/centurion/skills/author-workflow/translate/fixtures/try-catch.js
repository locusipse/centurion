export const meta = { name: 'try-catch-js', description: 'try and catch over script-level errors, by mode' }
phase('Try')
if (args.mode === 'caught') {
  let thrown = null
  try {
    throw new Error('boom')
  } catch (e) {
    thrown = e.message
  }
  let failed = null
  try {
    const answer = await agent('Fail with an error', { model: 'haiku', effort: 'low', tools: ['Read'] })
    failed = 'not caught: ' + answer.length
  } catch (e) {
    failed = e.code
  }
  let typed = null
  try {
    typed = args.missing.deeper
  } catch (e) {
    typed = e.name
  }
  let kept = 'none'
  try {
    log('asking')
    kept = await agent('Answer ok-text', { model: 'haiku', effort: 'low', tools: ['Read'] })
  } catch (e) {
    kept = 'lost'
  }
  return { thrown, failed, typed, kept }
}
if (args.mode === 'refused') {
  try {
    const out = await parallel([() => agent('Answer ok-text', { model: 'haiku', effort: 'low', tools: ['Read'] })], { concurrency: 0 })
    log('not reached ' + out.length)
  } catch (e) {
    return { caught: e.message }
  }
}
if (args.mode === 'activity') {
  try {
    const answer = await agent('Answer ok-text', { model: 'haiku', effort: 'low', tools: ['Read'] })
    log('not reached ' + answer)
  } catch (e) {
    return { caught: e.message }
  }
}
if (args.mode === 'limit') {
  try {
    for (let i = 0; i < 20; i++) {
      const answer = await agent('Answer ok-text ' + i, { model: 'haiku', effort: 'low', tools: ['Read'] })
      log('call ' + i + ' ' + answer)
    }
  } catch (e) {
    return { caught: e.message }
  }
}
if (args.mode === 'thrown') {
  throw new Error('outside every try')
}
return { mode: args.mode }
