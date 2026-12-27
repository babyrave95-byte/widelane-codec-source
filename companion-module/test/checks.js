'use strict'
// Checks that hold for every program in a Widelane module, without Companion and without the program itself.
const assert = require('node:assert/strict')

const context = { parseVariablesInString: async (s) => s }
const defaults = (def) => Object.fromEntries(def.options.map((o) => [o.id, o.default]))
const image = { width: 72, height: 58 }

/** The actions of a program, and what they send and warn about. `press(id, options)` presses a button. */
function actionsFor(program, data) {
  const calls = [], warnings = []
  const actions = program.actions({ data, send: (cmd, args = {}) => calls.push([cmd, args]), warn: (t) => warnings.push(t) })
  const press = (id, options = {}) => actions[id].callback({ options: { ...defaults(actions[id]), ...options } }, context)
  return { calls, warnings, actions, press }
}
const feedbacksFor = (program, data) => program.feedbacks({ data, isConnected: () => !!data.state })
const lights = (program, data) => (id, options = {}) => feedbacksFor(program, data)[id].callback({ options, image }, context)

/** `known` is the set of commands that the program itself takes. */
async function checkProgram(program, state, known) {
  const live = { state, version: '1.2.3' }, gone = { state: null, version: '' }
  const { calls, warnings, actions, press } = actionsFor(program, live)
  for (const id of Object.keys(actions)) {
    const before = calls.length
    await press(id)
    assert.ok(calls.length > before, `${id} did nothing`)
  }
  assert.deepEqual(warnings, [])
  assert.deepEqual([...new Set(calls.map((c) => c[0]))].sort(), [...known].sort(), 'commands of the module and the program')

  for (const data of [live, gone]) {
    const names = program.variables(data), values = program.values(data)
    assert.deepEqual(Object.keys(values).sort(), Object.keys(names).sort())
    for (const [id, v] of Object.entries(values)) assert.ok(/^[a-z0-9_]+$/.test(id) && v !== undefined && v === v, id)
    const feedbacks = feedbacksFor(program, data), actions = actionsFor(program, data).actions
    for (const [id, f] of Object.entries(feedbacks)) await f.callback({ options: defaults(f), image }, context)
    for (const [id, p] of Object.entries(program.presets(data, 'wl'))) {
      if (p.type === 'text') continue
      for (const [, name] of p.style.text.matchAll(/\$\(wl:([^)]+)\)/g)) assert.ok(name in names, `${id}: ${name}`)
      const s = p.steps[0]
      const used = [...p.feedbacks.map((f) => [feedbacks, f.feedbackId, f.options]), ...[...s.down, ...(s.rotate_left || []), ...(s.rotate_right || [])].map((a) => [actions, a.actionId, a.options])]
      for (const [defs, what, options] of used) {
        assert.ok(defs[what], `${id}: ${what}`)
        assert.deepEqual(Object.keys(options).sort(), Object.keys(defaults(defs[what])).sort(), `${id}: ${what}`)
      }
    }
  }
  // Without a connection nothing may look live
  for (const [id, f] of Object.entries(feedbacksFor(program, gone))) {
    const answer = await f.callback({ options: defaults(f), image }, context)
    assert.ok(answer === false || (typeof answer === 'object' && !Object.keys(answer).length), `${id} is lit without a connection`)
  }
}

module.exports = { actionsFor, lights, checkProgram }
