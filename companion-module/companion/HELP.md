## Widelane WLC

Controls WLC Player and WLC Batch Transcoder, and shows on the buttons what they are doing. Needs version **0.6.0** or later of the programs and **Companion 4.0** or later.

### Set up

Add one connection for each program that you want to control, and choose the program in the connection.

1. If Companion runs on the same computer, leave the address as it is, `127.0.0.1`.
2. If Companion runs on another computer, let it in from the program. In WLC Player, click the **Companion** button at the bottom until it says **Network**. In WLC Batch Transcoder, choose **The whole network** under **Bitfocus Companion**. If the computer's firewall asks, allow it.

The connection has no password. Use the network choice only on a network you trust.

### Several WLC Player windows

Each window has its own port: the first one that opens gets 4876, the next one 4877, and so on up to 4879, so four windows can be controlled. Add one connection for each window and enter its port. Click **Inspect** in a window to see its address and port. WLC Batch Transcoder uses 4886.

### Ready-made buttons

Open **Buttons, Presets, WLC** and drag what you need to the grid.

- **WLC Player:** play and pause, start over, jump back and forward, loop, time left, sound on and off, and one button for each audio track.
- **WLC Batch Transcoder:** start and cancel the queue, turn the watch folder on and off (needs version **0.8.0**), progress for the current file and for the whole queue, and a button that turns red when a file has failed.
- Buttons marked _Dial_ also work on a Stream Deck +.

### Good to know

- Clips are opened in WLC Player and files are added in WLC Batch Transcoder, not from Companion.
- The queue and the watch folder use the format and folders that are chosen in WLC Batch Transcoder.
- Cancel also turns the watch folder off. Otherwise the next file would start at once.
