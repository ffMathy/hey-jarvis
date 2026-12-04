---
paths:
  - "home-assistant-voice-firmware/**"
---

# Ending a Conversation

> Part of [Home Assistant Voice Firmware](home-assistant-voice-firmware.md). Paths in it are relative to `home-assistant-voice-firmware/` unless they say otherwise.

The `elevenlabs_stream` component (`components/elevenlabs_stream/`) hangs up on its own
in three cases. Each ends through `stop_stream()`, so `on_end` fires, the wake word
restarts and the LEDs go idle:

- **`end_call`** — the agent's system tool, received as an `agent_tool_response`. The
  device waits for the farewell to finish playing first. This is also how a finished
  request hangs up: the agent's `turnTimeout` prompts Jarvis after 7 s of silence, and
  he calls `end_call` without a word. The device keeps no clock of its own for it.
  A finished command does not wait for the silence here: as each conversation starts,
  the device tells the agent where it is (`DEVICE_NOTE`, a `contextual_update` sent once
  `conversation_initiation_metadata` arrives), and on that note alone the routing
  instructions (`COMMAND_DONE_INSTRUCTIONS` in `mcp/mastra/verticals/routing/workflows.ts`)
  have Jarvis call `end_call` straight after confirming a command. The two texts must
  match word for word; every other device keeps the line open after a command.
- **Announcement window** — `announce` starts a stream with a `timeout`, and a quiet
  window hangs up if nobody answers. Speech (`vad_score` ≥ 0.5) only pushes that clock
  back, and the first transcript drops it. After that the conversation behaves like a
  wake-word one.

- **The connection closes** — ElevenLabs closes the websocket itself straight after
  `end_call`, usually while the farewell is still queued in the speaker. A close is
  hung up like `end_call`: `loop()` lets the queued audio play, then calls
  `stop_stream()`. It used to only set the state to OFF and fire `on_end` from the
  websocket's task, so the `end_call` hang-up never ran (it waits for state ON), the
  microphone kept running, and the speaker callback turned the LEDs back to listening
  once the farewell ended. While hanging up, the speaker callback no longer fires
  `on_listening`.

A failed or dropped connection (`handle_error`) also ends in `stop_stream()`, so the
microphone stops, the wake word restarts and the LEDs go idle there too. Close and error
callbacks carry their connection's number (`connection_generation_`), so a late one from
a connection that was stopped and replaced cannot end the new conversation.

The announcement window is timed on the device because ElevenLabs'
`silence_end_call_timeout` is not an overridable setting.

## A dropped connection

A connection that drops mid-call ("Connection reset by peer", which ElevenLabs logs as
`Client disconnected: 1006`) is reported as a websocket error on the websocket's own task.
`handle_error` is deferred to the main loop, because it disconnects, and disconnecting
destroys the client. A close is deferred for the same reason. **Never stop or destroy the websocket client from a callback it
raised.** Done from that task, ESP-IDF refused the stop but the destroy went ahead, and
the next event-loop call asserted (`spinlock_acquire ... lock->count == 0`), so a network
blip rebooted the device.
