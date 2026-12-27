'use strict'
const { InstanceBase, InstanceStatus, runEntrypoint } = require('@companion-module/base')
const { Link } = require('./link')
const { programs, setup } = require('./program')

class Module extends InstanceBase {
  /** What the program last told us. Always the same object, since actions and feedbacks hold on to it. */
  data = { state: null, version: '' }
  values = {}
  shape = ''

  async init(config) { await this.configUpdated(config) }

  async destroy() { this.disconnect() }

  getConfigFields() {
    const many = programs.length > 1
    return [
      { type: 'static-text', id: 'info', width: 12, label: '', value: setup },
      ...(many ? [{ type: 'dropdown', id: 'program', label: 'Program', width: 6, default: programs[0].id, choices: programs.map((p) => ({ id: p.id, label: p.name })) }] : []),
      { type: 'textinput', id: 'host', label: 'IP address of the computer with the program', width: many ? 6 : 8, default: '127.0.0.1', tooltip: '127.0.0.1 is this computer' },
      { type: 'number', id: 'port', label: 'Port (0 is the usual one)', width: 4, default: 0, min: 0, max: 65535 },
    ]
  }

  async configUpdated(config) {
    this.disconnect()
    this.program = programs.find((p) => p.id === config.program) || programs[0]
    this.define()
    this.refresh()
    const host = String(config.host || '').trim()
    if (!host) return this.updateStatus(InstanceStatus.BadConfig, 'Enter the IP address')
    this.updateStatus(InstanceStatus.Connecting)
    const link = (this.link = new Link(host, Number(config.port) || this.program.port, this.program))
    link.on('up', (hello) => {
      this.data.version = hello.version || ''
      this.reason = ''
      this.updateStatus(InstanceStatus.Ok)
      this.refresh()
    })
    link.on('down', (reason) => {
      if (this.reason !== reason) this.log('warn', reason)
      this.reason = reason
      this.updateStatus(InstanceStatus.ConnectionFailure, reason)
      this.forget()
    })
    link.on('refused', (error) => this.log('warn', error))
    link.on('state', (state) => {
      this.data.state = state
      this.define()
      this.refresh()
    })
  }

  disconnect() {
    this.link?.close()
    this.link = null
    this.forget()
  }

  /** The connection is gone, so no button may look live. */
  forget() {
    if (!this.data.state && !this.data.version) return
    Object.assign(this.data, { state: null, version: '' })
    this.refresh()
  }

  /** Some choices and buttons follow what is open in the program, so renew them when that changes. */
  define() {
    const { data, program } = this
    const shape = JSON.stringify([program.id, this.label, data.state && program.shape(data.state)])
    // Keep the lists after a lost connection, so that open menus and buttons do not lose their choices.
    if (shape === this.shape || (!data.state && this.shape && this.defined === program)) return
    this.shape = shape
    this.defined = program
    const context = { data, isConnected: () => !!this.link?.connected, send: (cmd, args) => this.send(cmd, args), warn: (t) => this.log('warn', t) }
    this.setActionDefinitions(program.actions(context))
    this.setFeedbackDefinitions(program.feedbacks(context))
    this.setVariableDefinitions(Object.entries(program.variables(data)).map(([variableId, name]) => ({ variableId, name })))
    this.setPresetDefinitions(program.presets(data, this.label))
    this.values = {}
  }

  refresh() {
    if (!this.program) return
    const next = this.program.values(this.data), changed = {}
    for (const [k, v] of Object.entries(next)) if (this.values[k] !== v) changed[k] = v
    this.values = next
    if (Object.keys(changed).length) this.setVariableValues(changed)
    this.checkFeedbacks()
  }

  send(cmd, args) {
    if (!this.link?.send(cmd, args)) this.log('warn', `Not connected to ${this.program.name}`)
  }
}

runEntrypoint(Module, [])
