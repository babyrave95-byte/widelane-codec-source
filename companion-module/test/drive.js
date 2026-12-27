'use strict'
// Helps the tests that start the real program and control it with the real link and actions of this module.
const assert = require('node:assert/strict')
const net = require('node:net')
const { Link } = require('../src/link')
const { actionsFor } = require('./checks')

const sleep = (ms) => new Promise((r) => setTimeout(r, ms))
async function until(what, check, ms = 8000) {
  const end = Date.now() + ms
  while (!check()) {
    if (Date.now() > end) assert.fail(`Never happened: ${what}`)
    await sleep(20)
  }
}

/** Connects like the module does. `remote.state` is what the program last said. */
function connect(program, port = program.port) {
  const remote = { data: { state: null, version: '' }, refused: [], reasons: [], link: new Link('127.0.0.1', port, program) }
  remote.link.on('up', (hello) => { remote.data.version = hello.version })
  remote.link.on('state', (s) => { remote.data.state = s })
  remote.link.on('down', (reason) => remote.reasons.push(reason))
  remote.link.on('refused', (e) => remote.refused.push(e))
  Object.defineProperty(remote, 'state', { get: () => remote.data.state })
  remote.press = async (id, options) => {
    const { calls, warnings, press } = actionsFor(program, remote.data)
    await press(id, options)
    assert.deepEqual(warnings, [])
    for (const [cmd, args] of calls) assert.ok(remote.link.send(cmd, args), 'not connected')
  }
  return remote
}

/** Everything that is not our own format must be cut off: web pages, junk and endless lines. */
async function checkJunk(port) {
  for (const text of ['POST / HTTP/1.1\r\nHost: x\r\n\r\n{"cmd":"next"}\n', '[1]\n', '{"cmd":1}\n', 'x'.repeat(300000)]) {
    await new Promise((resolve, reject) => {
      const s = net.connect(port, '127.0.0.1', () => s.write(text))
      const timer = setTimeout(() => reject(new Error(`Not cut off: ${text.slice(0, 12)}`)), 5000)
      s.on('error', () => {})
      s.on('close', () => { clearTimeout(timer); resolve() })
      s.resume()
    })
  }
}

/** Several connections at once, each one gets the state. */
async function checkMany(program, port = program.port) {
  const more = [...Array(5)].map(() => connect(program, port))
  await until('all got the state', () => more.every((r) => r.state))
  more.forEach((r) => r.link.close())
}

module.exports = { connect, until, sleep, checkJunk, checkMany }
