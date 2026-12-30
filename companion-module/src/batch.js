'use strict'
// WLC Batch Transcoder: actions, feedbacks, variables and ready-made buttons.
const K = require('./kit')
const { C } = K

const VARIABLES = {
  state: 'Running, Cancelling or Stopped', file: 'Current file: name', progress: 'Current file: progress %', info: 'Current file: details', total: 'Whole queue: progress %',
  files: 'Files in the queue', waiting: 'Files waiting', done: 'Files done', failed: 'Files that failed', watching: 'Watch folder is On or Off', version: 'WLC Batch Transcoder version',
}

function values({ state: s, version }) {
  const out = Object.fromEntries(Object.keys(VARIABLES).map((k) => [k, '']))
  out.version = version
  if (!s) return out
  const { file, progress, info, total, files, waiting, done, failed } = s
  return Object.assign(out, { state: s.cancelling ? 'Cancelling' : s.running ? 'Running' : 'Stopped', file, progress, info, total, files, waiting, done, failed, watching: s.watching ? 'On' : 'Off' })
}

const actions = ({ data, send }) => ({
  start: { name: 'Queue: start', description: 'Uses the format and folder that are chosen in WLC Batch Transcoder', options: [], callback: () => send('start') },
  cancel: { name: 'Queue: cancel', description: 'Stops the current file at once. It counts as failed. Also stops watching the folder.', options: [], callback: () => send('cancel') },
  toggle: { name: 'Queue: start, or cancel if it runs', options: [], callback: () => send(data.state?.running ? 'cancel' : 'start') },
  watch: { name: 'Watch folder: on or off', description: 'New files in the watch folder are converted at once. The folder is chosen in WLC Batch Transcoder. Needs version 0.8.0.', options: [K.onOff()], callback: ({ options: o }) => send('watch', { on: K.isOn(o.on) }) },
})

function feedbacks({ data, isConnected }) {
  const on = (name, style, check) => K.boolean(name, [], style, () => !!data.state && check(data.state))
  const finished = (s) => !s.running && s.files > 0 && !s.waiting
  return {
    connected: K.boolean('Connected to WLC Batch Transcoder', [], K.GREEN, () => isConnected()),
    running: on('Queue is running', K.lit(C.blue), (s) => s.running),
    waiting: on('Files are waiting and the queue is stopped', K.AMBER, (s) => !s.running && s.waiting > 0),
    finished: on('Queue is finished without errors', K.GREEN, (s) => finished(s) && !s.failed),
    watching: on('Watching a folder', K.GREEN, (s) => !!s.watching),
    failed: on('A file has failed', K.RED, (s) => s.failed > 0),
    fileprogress: K.bar('Progress bar: current file', () => (data.state?.running ? data.state.progress : undefined), () => C.green),
    totalprogress: K.bar('Progress bar: whole queue', () => (data.state?.files ? data.state.total : undefined), () => C.green),
  }
}

function presets(data, label) {
  const { presets, v, act, fb, add, heading } = K.presetList(label)
  const running = fb('running', {}, K.lit(C.blue))
  heading('q_h', 'Queue', 'Run the queue', 'Files, format and folder are chosen in WLC Batch Transcoder.')
  add('q_start', 'Queue', 'Start', 'Start\\nqueue', act('start'), { size: '18', feedbacks: [fb('waiting', {}, K.lit(C.go)), running] })
  add('q_cancel', 'Queue', 'Cancel', 'Cancel', act('cancel'), { size: '18', color: C.dim, feedbacks: [fb('running', {}, K.RED)] })
  add('q_watch', 'Queue', 'Watch folder on or off', `Watch\\n${v('watching')}`, act('watch', { on: 'toggle' }), { size: '18', feedbacks: [fb('watching', {}, K.GREEN)] })

  heading('s_h', 'Queue', 'How it is going')
  add('s_total', 'Queue', 'Whole queue', `Queue\\n${v('total')} %`, null, { size: '18', feedbacks: [running, fb('finished', {}, K.GREEN), fb('failed', {}, K.RED), fb('totalprogress')] })
  add('s_file', 'Queue', 'Current file', `${v('file')}\\n${v('progress')} %`, null, { feedbacks: [fb('fileprogress')] })
  add('s_count', 'Queue', 'Files done and waiting', `Done ${v('done')}\\nWaiting ${v('waiting')}`, null)
  add('s_failed', 'Queue', 'Files that failed', `Failed\\n${v('failed')}`, null, { size: '18', color: C.dim, feedbacks: [fb('failed', {}, K.RED)] })
  add('s_connection', 'Queue', 'Connection', 'WLC\\nBatch', null, { size: '18', bgcolor: C.red, feedbacks: [fb('connected', {}, K.GREEN)] })
  return presets
}

module.exports = {
  id: 'batch', name: 'WLC Batch Transcoder', needs: '0.6.0', port: 4886,
  shape: () => 0, variables: () => VARIABLES, values, actions, feedbacks, presets,
}
