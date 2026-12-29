# Programming reference

## Lua 5.4

A project is a JSON object mapping module names to Lua source strings. Use `main` as the entry point, `require("cluster")` for a local module and `exports.name = function(arg) return "result" end` for an API call. The editor displays file extensions. Use bare keys in JSON, 1–48 ASCII letters, digits or underscores, up to 32 modules and 65,536 bytes including the compact JSON terminator. All files compile together. Only required modules execute.

The VM provides basic Lua functions, math, table, string and UTF-8. There is no filesystem, network, OS, debug, dynamic loading, metatable manipulation, protected calls or coroutine library. `print(text)` logs the first argument. Limit log lines to 111 bytes. Each VM has a 384 KiB Lua allocation budget. The instruction hook samples every 500 instructions with approximate limits of 500,000 instructions or 150 ms for startup and 40,000 or 5 ms per callback. Native library calls can run between samples. Use trusted code and short callbacks.

```lua
local rpm = signal.create(250)
local job = can.periodic(CAN_B, 0x411, "", 20, false, rpm)
can.subscribe(CAN_A, 0x600, function(f)
    if f.rtr or f.dlc ~= 8 then return end
    local value = string.unpack("<I2", f.data)
    can.update(job, string.pack(">I2", value), rpm)
end)
```

This isolated-bench example repacks two bytes. Lua payloads are **binary strings**. `CAN_A` is 0 and `CAN_B` is 1. IDs above `0x7FF` imply extended format. Specify `true` explicitly for an extended frame with a low numeric ID. Durations are integer milliseconds from 1 through 86,400,000. Controller timing and scheduling granularity limit practical rates.

### EMU Black native input

Call `emu.configure(CAN_A, "v3")` at startup. Use `local read = emu.bind("rpm", "clt", "lambda")` once and `local rpm, clt, lambda = read()` in a timer or export. Each stale channel returns nil independently. See the [channel list, V2/V3 differences and examples](emu-black.md).

### Phone gauges

Register a custom sensor at startup with `obd.pid(0x22, 0x2001, callback, "u16", 100)`. A matching ELM request invokes the callback when Lua access is enabled. Return a number or nil. See [encoding, limits and a working example](elm327.md#lua-gauges).

### Register while loading

| Binding | Effect |
| --- | --- |
| `can.subscribe(bus,id,fn[,ext[,mask]])` | Up to 64 ordered subscriptions. Match masked ID bits within the chosen bus and format. Omitting mask matches exactly. A zero mask accepts the whole format. |
| `can.watch(bus,id[,ext])` | Reserve one of 64 exact last-value slots. Returns a numeric handle. Remote frames do not replace data. |
| `can.on_gap(fn)` | One callback `fn(bus,count)` for accumulated gap notifications. Invalidate application state here. The count represents detected gaps, not the number of missing frames. |
| `signal.create(ttl)` | Create one of 48 initially invalid signals. |
| `can.periodic(bus,id,bytes,period,ext[,signal...])` | Reserve an output ID and return a job. All declared signals must be fresh. No dependencies means unconditional output each period. Up to 32 jobs. |
| `can.fallback(job,bytes)` | Opt into a fixed payload on expiry after the job first becomes valid. Default is silence. Do not select a fallback until the receiver's invalid-value encoding is known. |
| `timer.every(period,fn)` | Register one of 32 Lua callbacks. Missed intervals are skipped. |
| `isotp.listen(bus,rx,tx,fn[,ext])` | Register an exclusive normal-addressing pair. Returns a link. `fn(payload,error)` receives a complete PDU or nil and an error. |

### Use in callbacks

- `can.latest(watch)` returns a frame table or no value before receipt or after a gap. Both cached samples and subscription callbacks include `bus,id,ext,rtr,dlc,data,seq,us,age_ms`. Timestamps are monotonic microseconds since boot, captured in the receive ISR or when draining the MCP2515. Reading a sample leaves its timestamp unchanged.
- `can.update(job,bytes[,signal[,frame]])` updates the scheduled payload. Specify a signal to refresh it using the current subscription frame or supply the actual cached frame as the fourth argument. A timer has no implicit source. `signal.valid(signal)` checks age. Refreshing several dependencies takes one update per signal. Never reuse stale timestamps across a bus gap.
- `can.send(bus,id,bytes[,ext])` returns whether a one-shot frame was queued. The 32-slot queue expires unsent requests after 100 ms. Native periodic outputs use the latest payload and skip missed periods. Inspect `tx` and `failed` events for controller completion.
- `isotp.request(link,bytes)` sends a PDU and waits asynchronously for a response. `isotp.reply(link,bytes)` sends without waiting for a response. Both return acceptance. Each link allows one transfer at a time. Use `string.char(1,12)` for an RPM query, without PCI or padding. See [the responder example](../examples/bench/project.json).
- `exports` functions take one text argument and return text, truncated to 511 bytes. A failing export is a project fault. Keep arbitrary binary data out of text fields.

Native ISO-TP supports 11- and 29-bit Classic CAN normal addressing, 1–1024 bytes, eight links per transport and a one-second inactivity timeout. Receivers request unlimited block size and 2 ms separation. The sender handles block size, separation and bounded WAIT. Timing is software scheduled. No CAN FD, extended addressing byte, automatic UDS pending-response policy or generic PID database is included. Active ISO-TP listeners can issue flow control. Preview cannot transmit even flow control and can only follow fragments already on the wire.

## HTTPS API v1

For [initial setup, firmware status, binary uploads and rollback](updates.md), use the dedicated routes. Other actions accept JSON by `POST /api/v1/<action>` with `Content-Type: application/json`. Maximum JSON body size is 70,000 bytes. Pin the device certificate first. `login` takes `{"password":"..."}` and returns `token,first`. For the protected actions below send `Authorization: Bearer <token>`. Use an empty object for actions with no fields. Up to six sessions last one hour each. An invalid password imposes a two-second delay. Expect HTTP 401 for missing credentials, 429 for login throttling and 400 with an `error` string for rejected operations. A browser must use the same origin. See [the pinned Python client](../tests/device.py).

| Action | Body and response |
| --- | --- |
| `logout` / `password` | End current session or set `password` of 12–128 bytes, ending all sessions. |
| `elm` | Apply [Car Scanner settings](elm327.md#management-api) or disable with `{"enabled":false}`. Reconfiguring closes both ELM sessions. |
| `elm-log` | Read [ELM communication history](elm327.md#communication-log) using `{}`, then send the returned `epoch` and `cursor` to continue. `{"clear":true}` clears both radios' history. |
| `elm-sensors` | Returns the native EMU Black sensor CSV as a JSON string. |
| `status` | Returns uptime, project metadata, VM counters, heap and stack statistics, configuration and `buses` in A, B order. Check `ready` after a restart. |
| `settings` | Partial configuration. `rateA,rateB` in bit/s, booleans `listenA,listenB,external`, `ssid,pass` and recovery fields. A successful write reboots. Omit pass to retain it for the same SSID. Empty SSID selects AP only. |
| `project` | Returns `files` and metadata. Defaults to draft or active. Pass `slot` from `active,previous,draft` to read a specific retained project. A slot of -1 is absent. |
| `save` | Supply `revision,files`. Use the resulting revision for the next operation. A stale revision is rejected. |
| `check` / `preview` / `end-preview` | Supply `revision`. Check compiles only. Preview initializes separately and ends after 120 seconds or on a fault. |
| `activate` / `rollback` / `restart` / `stop` | Supply `revision`. Activate loads the draft or current project. Restart loads the active revision. Rollback swaps with previous. Stop leaves native monitoring and authenticated API access available. |
| `invoke` | `{"name":"rpm","arg":""}` calls the active project and returns a JSON string. |
| `events` | Optional `cursor,bus,id`. Returns up to 64 rows plus `cursor,lost`. Poll with the returned cursor. Start a new cursor after a reboot. |
| `send` | `bus,id,data[,ext]`. Hex data without separators, 0–8 bytes. Returns a `command` ID on acceptance. |
| `request` | Same fields plus `rx[,rx_ext]`. Supply a 1–1024 byte ISO-TP PDU in hex. `id` is the transmit ID. Returns `command`. |
| `functional` | `{"bus":0,"id":2015,"data":"010C","responders":[{"tx":2016,"rx":2024}]}` sends one functional request of 1–7 bytes. List up to eight distinct physical pairs. Returns `commands` in responder order. |
| `result` | Supply `command` for a diagnostic transfer. Returns `id,data,error`. Pending or unknown is an error. The last 12 completed results are retained in RAM. |

IDs in JSON are integers. Raw and diagnostic writes require a ready bus with listen-only disabled. Scripted periodic jobs and diagnostic pairs reserve their IDs. An accepted API command is not proof of receipt by an ECU. Correlate `command` in the event stream and avoid blind retries after a disconnect. Changing the active project cancels pending work, including external diagnostic transfers.

Supported rates are 33333, 50000, 100000, 125000, 250000, 500000 and 1000000. A also accepts 20000. Recovery `policy` is 0 for manual stop, 1 for bounded retries or 2 for rollback. Set `retries` from 0 to 10 and `delay` from 1 to 3600 seconds. A minute of stable running clears retry history. Failure during preparation leaves the current project in place. Activation verifies and commits the stored revision before switching. Boot always creates a new VM.

### Wireless CAN capture

Use [`wss://<device>/capture`](wireless.md) for a pushed binary feed independent of Lua and the JSON journal. The `capture` object in `status` reports `streaming`, `capacity`, `boot`, `lost`, `bus` and `id`.

### Secure WebSocket

Connect to `wss://<device>/stream`. Each JSON text message `{"token":"...","bus":0,"id":1536}` requests the next batch of up to 80 rows. Only the token is required. The first message starts at the journal head. Continue polling on that socket. Each client owns a cursor into a 1,024-entry ring. `lost` reports overwritten rows. Frame filters leave non-frame events visible. Use HTTP `events` for recent history.

Rows include `seq,us,source,kind` and optionally `message` or `bus,id,ext,rtr,dlc,data,command,frame_us,bus_seq`. Distinguish journal sequence from per-bus receive sequence. Preview produces `would_send` or `unsent_pdu`. The latter is a truncated log entry. Compare `lost` from the journal with per-bus receive losses, controller overruns and Lua drops. A cache replacement by itself is expected.
