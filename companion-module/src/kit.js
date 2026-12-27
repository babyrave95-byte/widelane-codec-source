'use strict'
// Building blocks for actions, feedbacks and buttons. The same file in every Widelane module that has a program.js.

const rgb = (hex) => parseInt(hex.slice(1), 16)
const C = {
  back: rgb('#13151a'), text: rgb('#e8ecf2'), dim: rgb('#8d96a3'), white: rgb('#ffffff'), black: rgb('#000000'),
  go: rgb('#1c736b'), green: rgb('#138a5e'), amber: rgb('#fab338'), red: rgb('#a32a24'), blue: rgb('#1f4f8f'), track: rgb('#2b303a'),
}
const lit = (bgcolor, color = C.white) => ({ bgcolor, color })
const GREEN = lit(C.green), AMBER = lit(C.amber, C.black), RED = lit(C.red)

const pad = (n) => String(n).padStart(2, '0')
/** 90 -> "1:30", 3700 -> "1:01:40", -5 -> "-0:05" */
function clock(seconds) {
  const s = Math.abs(Math.trunc(seconds)), h = Math.floor(s / 3600)
  return (seconds <= -1 ? '-' : '') + (h ? `${h}:${pad(Math.floor(s / 60) % 60)}:${pad(s % 60)}` : `${Math.floor(s / 60)}:${pad(s % 60)}`)
}
/** "90", "1:30" and "1:01:40" -> seconds, null for anything else */
function seconds(text) {
  const parts = String(text).trim().replace(',', '.').split(':')
  if (parts.length > 3 || !parts.every((p) => /^\d+(\.\d+)?$/.test(p))) return null
  return parts.reduce((sum, p) => sum * 60 + Number(p), 0)
}

const list = (pairs) => pairs.map(([id, label]) => ({ id, label }))
const dropdown = (id, label, choices, value = choices[0]?.id, extra = {}) => ({ type: 'dropdown', id, label, choices, default: value, ...extra })
const number = (id, label, value, min, max, extra = {}) => ({ type: 'number', id, label, default: value, min, max, ...extra })
const text = (id, label, value = '', extra = {}) => ({ type: 'textinput', id, label, default: value, useVariables: true, ...extra })
const onOff = (labels = ['Toggle', 'On', 'Off']) => dropdown('on', 'Do', list([['toggle', labels[0]], ['on', labels[1]], ['off', labels[2]]]))
const isOn = (v) => ({ on: true, off: false })[v] ?? 'toggle'

const say = async (context, value) => (await context.parseVariablesInString(String(value ?? ''))).trim()

/** An on/off feedback. `check(options, context)` */
const boolean = (name, options, defaultStyle, check) => ({ type: 'boolean', name, options, defaultStyle, callback: (f, context) => check(f.options, context) })

/** A progress bar along the top of the button, clear of the text. `progress` is 0-100 or undefined. */
const bar = (name, progress, colour) => ({
  type: 'advanced', name, options: [],
  callback: ({ image }) => {
    const p = progress()
    if (!image || typeof p !== 'number') return {}
    const width = image.width, height = Math.max(3, Math.round(image.height * 0.08)), full = Math.round((width * p) / 100), on = colour()
    const buf = Buffer.alloc(width * height * 4)
    for (let i = 0; i < width * height; i++) buf.writeUInt32BE((((i % width < full ? on : C.track) << 8) | 0xff) >>> 0, i * 4)
    return { imageBuffer: buf.toString('base64'), imageBufferEncoding: { pixelFormat: 'RGBA' }, imageBufferPosition: { x: 0, y: 0, width, height } }
  },
})

/** Ready-made buttons. `label` is the name of the connection, needed for variables in button texts. */
function presetList(label) {
  const presets = {}
  return {
    presets,
    v: (id) => `$(${label}:${id})`,
    act: (actionId, options = {}) => ({ actionId, options }),
    fb: (feedbackId, options = {}, style) => ({ feedbackId, options, ...(style ? { style } : {}) }),
    heading: (id, category, name, info = '') => { presets[id] = { type: 'text', category, name, text: info } },
    add: (id, category, name, label, down, more = {}) => {
      const { feedbacks = [], size = '14', color = C.text, bgcolor = C.back, left, right } = more
      presets[id] = {
        type: 'button', category, name,
        style: { text: label, size, color, bgcolor, show_topbar: false },
        options: { relativeDelay: false, stepAutoProgress: true, rotaryActions: !!left },
        steps: [{ down: down ? [down] : [], up: [], ...(left ? { rotate_left: [left], rotate_right: [right] } : {}) }],
        feedbacks,
      }
    },
  }
}

module.exports = { rgb, C, lit, GREEN, AMBER, RED, clock, seconds, list, dropdown, number, text, onOff, isOn, say, boolean, bar, presetList }
