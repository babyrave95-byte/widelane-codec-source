'use strict'
const net = require('net')
const { EventEmitter } = require('events')

const RETRY_MS = 2000
const SILENT_MS = 6000 // the program sends something at least every 2 seconds

/**
 * Keeps a connection to the program open and hands on what it says.
 * Events: up(hello), down(reason), state(data), refused(error).
 */
class Link extends EventEmitter {
  /** program: { name, needs }, for the messages */
  constructor(host, port, program) {
    super()
    Object.assign(this, { host, port, program, nextId: 1, connected: false })
    this.open()
  }

  open() {
    const { name, needs } = this.program
    const socket = (this.socket = net.createConnection({ host: this.host, port: this.port }))
    let rest = '', reason = 'Connection lost'
    const wrong = (why) => { reason = why; socket.destroy() }
    socket.setEncoding('utf8')
    socket.setNoDelay(true)
    socket.setTimeout(SILENT_MS)
    socket.on('data', (text) => {
      const lines = (rest + text).split('\n')
      rest = lines.pop()
      for (const line of lines) {
        let m
        try { m = JSON.parse(line) } catch { return wrong(`This is not ${name}`) }
        if (m?.type === 'hello' && m.app !== name) return wrong(`This is not ${name}, but ${m.app}`)
        this.take(m)
      }
    })
    socket.on('timeout', () => wrong(`No answer from ${this.host}`))
    socket.on('error', (e) => {
      reason = e.code === 'ECONNREFUSED' ? `${name} is not running there, does not allow control from this computer, or is older than ${needs}` : e.message
    })
    socket.on('close', () => {
      if (this.closed) return
      this.connected = false
      this.emit('down', reason)
      this.retry = setTimeout(() => this.open(), RETRY_MS)
    })
  }

  take(m) {
    if (m?.type === 'hello') {
      this.connected = true
      this.emit('up', m)
    } else if (m?.type === 'reply') {
      if (!m.ok) this.emit('refused', m.error)
    } else if (m?.type === 'state') this.emit('state', m.data)
  }

  send(cmd, args = {}) {
    if (!this.connected) return false
    this.socket.write(JSON.stringify({ id: this.nextId++, cmd, args }) + '\n')
    return true
  }

  close() {
    this.closed = true
    this.connected = false
    clearTimeout(this.retry)
    this.socket.destroy()
  }
}

module.exports = { Link }
