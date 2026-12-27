'use strict'
// WLC Player: actions, feedbacks, variables and ready-made buttons.
const K = require('./kit')
const { C } = K

const isOpen = (s) => !!s?.file
const IDLE = '--:--'

const VARIABLES = {
  file: 'Clip: file name', state: 'Playing, Paused or No clip', time: 'Time gone', time_left: 'Time left', length: 'Length', seconds: 'Time gone in seconds', seconds_left: 'Time left in seconds',
  progress: 'Progress %', loop: 'Loop is on', sound: 'Sound is on', codec: 'Codec', resolution: 'Resolution', fps: 'Frames per second', dropped: 'Dropped frames', version: 'WLC Player version',
}

function values({ state: s, version }) {
  const out = Object.fromEntries(Object.keys(VARIABLES).map((k) => [k, '']))
  Object.assign(out, { version, time: IDLE, time_left: IDLE, length: IDLE })
  if (!s) return out
  Object.assign(out, { state: 'No clip', loop: s.loop ? 'On' : 'Off' })
  if (isOpen(s)) Object.assign(out, {
    file: s.file, state: s.playing ? 'Playing' : 'Paused', time: K.clock(s.time), time_left: K.clock(s.left), length: K.clock(s.length), seconds: s.time, seconds_left: s.left,
    progress: s.progress, sound: !s.tracks.length ? 'None' : s.muted ? 'Off' : 'On', codec: s.codec, resolution: `${s.width}x${s.height}`, fps: s.fps, dropped: s.dropped,
  })
  return out
}

const track = ({ state }) => {
  const tracks = state?.tracks || []
  return K.dropdown('track', 'Audio track', tracks.length ? tracks.map((t, i) => ({ id: i + 1, label: `${i + 1}. ${t.name}` })) : [{ id: 1, label: '1' }], 1, { allowCustom: true, regex: '/^[1-9]\\d*$/', tooltip: 'Choose a track, or type its number' })
}

function actions({ data, send, warn }) {
  const toggle = (name, cmd, labels) => ({ name, options: [K.onOff(labels)], callback: ({ options: o }) => send(cmd, { on: K.isOn(o.on) }) })
  return {
    play: toggle('Play or pause', 'play', ['Play or pause', 'Play', 'Pause']),
    restart: { name: 'Play from the start', options: [], callback: () => send('restart') },
    seek: {
      name: 'Go to a time', options: [K.text('time', 'Time (1:30 or 90)', '0:00')],
      callback: async ({ options: o }, context) => {
        const text = await K.say(context, o.time), time = K.seconds(text)
        if (time === null) warn(`Go to a time: "${text}" is not a time`)
        else send('seek', { time })
      },
    },
    skip: { name: 'Jump back or forward', options: [K.number('by', 'Seconds (below 0 is back)', 10, -36000, 36000, { step: 0.1 })], callback: ({ options: o }) => send('skip', { by: Number(o.by) }) },
    loop: toggle('Loop', 'loop'),
    sound: { name: 'Sound', options: [K.onOff()], callback: ({ options: o }) => { const on = K.isOn(o.on); send('mute', { on: on === 'toggle' ? on : !on }) } },
    track: { name: 'Audio track on or off', options: [track(data), K.onOff()], callback: ({ options: o }) => send('track', { track: Number(o.track), on: K.isOn(o.on) }) },
  }
}

function feedbacks({ data, isConnected }) {
  const on = (name, style, check, options = []) => K.boolean(name, options, style, (o) => !!data.state && check(data.state, o))
  return {
    connected: K.boolean('Connected to WLC Player', [], K.GREEN, () => isConnected()),
    playing: on('Clip is playing', K.GREEN, (s) => s.playing),
    paused: on('Clip is paused', K.AMBER, (s) => isOpen(s) && !s.playing),
    loop: on('Loop is on', K.lit(C.blue), (s) => s.loop),
    muted: on('Sound is off', K.RED, (s) => s.muted),
    track: on('Audio track is on', K.GREEN, (s, o) => !!s.tracks[Number(o.track) - 1]?.on, [track(data)]),
    timebelow: on('Less time left than, when loop is off', K.AMBER, (s, o) => isOpen(s) && !s.loop && s.left <= Number(o.seconds), [K.number('seconds', 'Seconds', 10, 0, 36000)]),
    dropped: on('Frames have been dropped', K.RED, (s) => s.dropped > 0),
    progress: K.bar('Progress bar', () => (isOpen(data.state) ? data.state.progress : undefined), () => (data.state.playing ? C.green : C.amber)),
  }
}

function presets(data, label) {
  const { presets, v, act, fb, add, heading } = K.presetList(label)
  const playing = fb('playing', {}, K.GREEN), paused = fb('paused', {}, K.AMBER)

  heading('p_h', 'Playback', 'Play')
  add('p_play', 'Playback', 'Play or pause', 'Play', act('play', { on: 'toggle' }), { size: '24', feedbacks: [playing, paused, fb('progress')] })
  add('p_name', 'Playback', 'Play or pause, with name and time left', `${v('file')}\\n${v('time_left')}`, act('play', { on: 'toggle' }), { feedbacks: [playing, paused, fb('progress')] })
  add('p_restart', 'Playback', 'Play from the start', 'From\\nstart', act('restart'), { size: '18', bgcolor: C.go, color: C.white })
  add('p_back', 'Playback', '10 seconds back', '-10 s', act('skip', { by: -10 }), { size: '18' })
  add('p_forward', 'Playback', '10 seconds forward', '+10 s', act('skip', { by: 10 }), { size: '18' })
  add('p_loop', 'Playback', 'Loop on or off', `Loop\\n${v('loop')}`, act('loop', { on: 'toggle' }), { size: '18', feedbacks: [fb('loop', {}, K.lit(C.blue))] })

  heading('t_h', 'Playback', 'Time', 'Amber for the last 10 seconds when loop is off.')
  add('t_left', 'Playback', 'Time left. Dial: jump 1 second', v('time_left'), null, { size: '24', feedbacks: [fb('timebelow', { seconds: 10 }, K.AMBER), fb('progress')], left: act('skip', { by: -1 }), right: act('skip', { by: 1 }) })
  add('t_gone', 'Playback', 'Time gone and length', `${v('time')}\\n${v('length')}`, null, { size: '18', feedbacks: [fb('progress')] })

  heading('s_h', 'Sound', 'Sound')
  add('s_mute', 'Sound', 'Sound on or off', `Sound\\n${v('sound')}`, act('sound', { on: 'toggle' }), { size: '18', feedbacks: [fb('muted', {}, K.RED)] })
  const tracks = Math.min(Math.max(data.state?.tracks?.length || 0, 2), 64)
  for (let i = 1; i <= tracks; i++) add(`s_${i}`, 'Sound', `Audio track ${i} on or off`, `Track\\n${i}`, act('track', { track: i, on: 'toggle' }), { size: '18', feedbacks: [fb('track', { track: i }, K.GREEN)] })

  heading('i_h', 'Clip', 'Clip and program')
  add('i_connection', 'Clip', 'Connection', 'WLC\\nPlayer', null, { size: '18', bgcolor: C.red, feedbacks: [fb('connected', {}, K.GREEN)] })
  add('i_clip', 'Clip', 'Codec, size and frame rate', `${v('codec')}\\n${v('resolution')}\\n${v('fps')} fps`, null)
  add('i_dropped', 'Clip', 'Dropped frames', `Dropped\\n${v('dropped')}`, null, { feedbacks: [fb('dropped', {}, K.RED)] })
  return presets
}

module.exports = {
  id: 'player', name: 'WLC Player', needs: '0.6.0', port: 4876,
  shape: (s) => s.tracks.map((t) => t.name), variables: () => VARIABLES, values, actions, feedbacks, presets,
}
