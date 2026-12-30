'use strict'
const test = require('node:test')
const assert = require('node:assert/strict')
const fs = require('node:fs')
const path = require('node:path')
const player = require('../src/player')
const batch = require('../src/batch')
const { actionsFor, lights, checkProgram } = require('./checks')

const source = (file) => fs.readFileSync(path.join(__dirname, '../..', file), 'utf8')
/** The commands that a program compares with in its source code. */
const commands = (file) => new Set([...source(file).matchAll(/cmd == "(\w+)"/g)].map((m) => m[1]))

const clip = (extra = {}) => ({
  file: 'Clip.mov', playing: true, loop: false, muted: false, tracks: [{ name: 'Track 1', on: true }, { name: 'Track 2', on: false }],
  time: 65, left: 9, length: 74, progress: 87, codec: 'WLC1', width: 3840, height: 2160, fps: 50, dropped: 0, ...extra,
})
const queue = (extra = {}) => ({ running: true, cancelling: false, file: 'a.mov', info: '', progress: 50, files: 4, waiting: 2, done: 1, failed: 0, total: 37, watching: false, ...extra })

test('WLC Player: actions, variables, feedbacks and buttons fit together', () => checkProgram(player, clip(), commands('src/player.cpp')))
test('WLC Batch Transcoder: the same', async () => {
  const known = commands('src/gui_transcoder.cpp')
  await checkProgram(batch, queue(), known)
})

test('ports are the same as in the programs', () => {
  assert.ok(source('src/player.cpp').includes(`remote("WLC Player", ${player.port}, 4)`))
  assert.ok(source('src/gui_transcoder.cpp').includes(`remote("WLC Batch Transcoder", ${batch.port}, 1)`))
})

test('times, tracks and sound', async () => {
  const data = { state: clip(), version: '' }, lit = lights(player, data)
  assert.deepEqual([player.values(data).time, player.values(data).time_left, player.values(data).sound], ['1:05', '0:09', 'On'])
  assert.deepEqual([await lit('track', { track: 1 }), await lit('track', { track: 2 }), await lit('track', { track: 9 })], [true, false, false])
  assert.deepEqual([await lit('timebelow', { seconds: 10 }), await lights(player, { state: clip({ loop: true }) })('timebelow', { seconds: 10 })], [true, false])
  const { calls, warnings, press } = actionsFor(player, data)
  await press('seek', { time: '1:02:03.5' })
  await press('seek', { time: 'soon' })
  await press('sound', { on: 'off' })
  assert.deepEqual(calls, [['seek', { time: 3723.5 }], ['mute', { on: true }]])
  assert.equal(warnings.length, 1)
  const empty = { state: { file: '', playing: false, loop: true, tracks: [], muted: false }, version: '' }
  assert.deepEqual([player.values(empty).state, player.values(empty).time, await lights(player, empty)('paused')], ['No clip', '--:--', false])
})

test('the queue: waiting, finished and failed', async () => {
  const lit = async (s) => { const on = lights(batch, { state: s }); return [await on('running'), await on('waiting'), await on('finished'), await on('failed')] }
  assert.deepEqual(await lit(queue()), [true, false, false, false])
  assert.deepEqual(await lit(queue({ running: false })), [false, true, false, false])
  assert.deepEqual(await lit(queue({ running: false, waiting: 0, done: 4 })), [false, false, true, false])
  assert.deepEqual(await lit(queue({ running: false, waiting: 0, done: 3, failed: 1 })), [false, false, false, true])
  assert.deepEqual(await lit(queue({ running: false, files: 0, waiting: 0, done: 0 })), [false, false, false, false])
})

test('the watch folder, also with an older program that has none', async () => {
  const lit = (s) => lights(batch, { state: s })('watching')
  const old = queue()
  delete old.watching
  assert.deepEqual([await lit(queue({ watching: true })), await lit(queue()), await lit(old)], [true, false, false])
  assert.equal(batch.values({ state: old, version: '0.6.0' }).watching, 'Off')
  const { calls, press } = actionsFor(batch, { state: queue(), version: '' })
  await press('watch', { on: 'off' })
  assert.deepEqual(calls, [['watch', { on: false }]])
})
