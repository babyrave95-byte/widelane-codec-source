'use strict'
// Starts the real programs and controls them with the real link and actions of this module.
//   WLC_APPS="<folder with the programs>" WLC_CLIP="<a clip of 10 seconds or more, with sound>" node --test test/app.test.js
// Needs a display. Works without a sound card (SDL_AUDIODRIVER=dummy).
const test = require('node:test')
const assert = require('node:assert/strict')
const { spawn } = require('node:child_process')
const fs = require('node:fs')
const os = require('node:os')
const path = require('node:path')
const player = require('../src/player')
const batch = require('../src/batch')
const { connect, until, sleep, checkJunk, checkMany } = require('./drive')

const { WLC_APPS, WLC_CLIP } = process.env
const skip = !(WLC_APPS && WLC_CLIP) && 'WLC_APPS and WLC_CLIP are not set'
function start(t, name, ...args) {
  const file = { win32: `${name}.exe`, darwin: `${name}.app/Contents/MacOS/${name}` }[process.platform] || name
  const app = spawn(path.join(WLC_APPS, file), args, { stdio: 'inherit' })
  t.after(() => app.kill('SIGKILL'))
  return app
}

test('the real WLC Player', { skip, timeout: 60000 }, async (t) => {
  const app = start(t, 'WLC Player', WLC_CLIP)
  const remote = connect(player), { press, refused } = remote
  t.after(() => remote.link.close())
  await until('the clip plays', () => remote.state?.playing && remote.state.time >= 1, 20000)
  assert.equal(remote.data.version, '0.6.0')
  assert.equal(remote.state.file, path.basename(WLC_CLIP))
  assert.ok(remote.state.length >= 10 && remote.state.tracks[0].on && !remote.state.muted)

  await press('play')
  await until('paused', () => !remote.state.playing)
  const { time } = remote.state
  await sleep(1300)
  assert.equal(remote.state.time, time)
  await press('seek', { time: '0:05' })
  await until('at 5 seconds, still paused', () => remote.state.time === 5 && !remote.state.playing)
  await press('skip', { by: -3 })
  await until('at 2 seconds', () => remote.state.time === 2)
  await press('play', { on: 'on' })
  await until('time passes', () => remote.state.time >= 3)
  await press('restart')
  await until('from the start', () => remote.state.time === 0 && remote.state.playing)

  await press('sound')
  await until('sound off', () => remote.state.muted)
  await press('sound')
  await until('sound on, the same track', () => !remote.state.muted && remote.state.tracks[0].on)
  await press('track', { track: 1, on: 'off' })
  await until('track 1 off', () => !remote.state.tracks[0].on)

  await press('loop', { on: 'off' })
  await until('loop off', () => !remote.state.loop)
  await press('seek', { time: String(remote.state.length - 2) })
  await until('stops at the end', () => !remote.state.playing && remote.state.left <= 1)
  await press('play')
  await until('plays again from the start', () => remote.state.playing && remote.state.time === 0)

  assert.deepEqual(refused, [])
  remote.link.send('seek', { time: 1e9 })
  remote.link.send('skip', { by: 'x' })
  remote.link.send('track', { track: 0.5, on: true })
  remote.link.send('nonsense')
  await until('bad commands are refused', () => refused.length === 4)

  // A second window gets the next port, and is controlled by itself
  const second = start(t, 'WLC Player')
  const other = connect(player, player.port + 1)
  t.after(() => other.link.close())
  await until('the second window answers', () => other.state, 20000)
  assert.equal(other.state.file, '')
  await other.press('play')
  await until('nothing to play in the second window', () => other.refused.length === 1)
  second.kill('SIGKILL')

  await checkJunk(player.port)
  await checkMany(player)
  assert.ok(remote.link.connected && app.exitCode === null)
  app.kill('SIGKILL')
  await until('lost connection is noticed', () => !remote.link.connected)
})

test('the real WLC Batch Transcoder', { skip, timeout: 90000 }, async (t) => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'wlc-åäö-'))
  // Many files, so that a fast computer still has some left when the queue is cancelled
  const names = ['Åska.mp4', ...Array.from({ length: 14 }, (_, i) => `b${i}.mp4`)], count = names.length + 1
  for (const name of names) fs.copyFileSync(WLC_CLIP, path.join(dir, name))
  fs.writeFileSync(path.join(dir, 'c.mp4'), 'not a video')
  const app = start(t, 'WLC Batch Transcoder', dir)
  const remote = connect(batch), { press, refused } = remote
  t.after(() => remote.link.close())
  await until('all files waiting', () => remote.state?.waiting === count, 20000)
  await press('cancel')
  await until('nothing to cancel', () => refused.length === 1)
  await press('start')
  await until('running, with a file name', () => remote.state.running && remote.state.file)
  await press('start')
  await until('already running', () => refused.length === 2)
  await press('toggle')
  await until('cancelled', () => !remote.state.running)
  const { failed, waiting } = remote.state
  assert.ok(failed >= 1 && waiting >= 1 && failed + waiting + remote.state.done === count, JSON.stringify(remote.state))
  await press('toggle')
  await until('finished', () => !remote.state.running && !remote.state.waiting, 60000)
  assert.equal(remote.state.total, 100)
  assert.ok(remote.state.done >= 1)
  assert.equal(refused.length, 2, JSON.stringify(refused))
  await press('start')
  await until('nothing left to start', () => refused.length === 3)
  await checkJunk(batch.port)
  assert.ok(remote.link.connected && app.exitCode === null)
})
