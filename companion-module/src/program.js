'use strict'
// What the module knows about WLC Player and WLC Batch Transcoder.
module.exports = {
  setup: 'Needs WLC Player or WLC Batch Transcoder 0.6.0 or later. Add one connection for each program. If Companion runs on another computer, choose the network under Companion in the program. ' +
    'The first WLC Player window uses port 4876, the next one 4877, and so on. Click Inspect in WLC Player to see the port of a window.',
  programs: [require('./player'), require('./batch')],
}
