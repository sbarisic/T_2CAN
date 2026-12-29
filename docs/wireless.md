# Wireless CAN capture

Firmware 2.3.0 adds an authenticated, receive-only WebSocket at `wss://<device>/capture`. It operates alongside the Lua project, EMU Black decoder, web editor and [JSON API](api.md). CAN settings remain independent of recording. **Starting a capture leaves all transmit permissions and running jobs unchanged.** For passive observation, verify both controllers show **Listen only** in the status cards. Configure their bitrates under Settings before recording. Saving settings restarts the board.

## Record in the browser

1. Open **CAN & diagnostics → Wireless CAN**.
2. Select both buses, CAN A or CAN B. Choose **Start recording**.
3. Choose **Stop recording** and **Save CSV** before closing or reloading the tab. The browser stops at 100,000 records. A connection loss ends the browser recording and retains received records in the tab.

Only one binary recorder can be active. A desktop app subscribes directly without starting the browser recorder. The JSON monitor has its own cursor and can remain open. The browser CSV repeats the session's total overwritten count on each row. Gap records mark issues detected at a controller or its queue. Use the desktop CSV for additional counter detail.

## Record on Windows

Run the [.NET 10 console recorder](../tools/WirelessCan/Program.cs) from the repository root. It uses the commissioning certificate in `.local/cert.pem` to pin both HTTPS and WSS. Supply a separate verified public certificate as the fifth argument for another board. Never transfer the device's private key. The recorder prompts for the administrator password without echoing it and creates a new CSV. Use a fresh filename for each run.

```powershell
$gateway = Read-Host "Gateway IP address"
dotnet run --project tools/WirelessCan -c Release -- $gateway drive.csv both 0
```

Arguments are the host, a new CSV path, optional `both`, `A` or `B`, duration in seconds (0 until Ctrl+C), and optional certificate path. The recorder flushes periodically and reconnects up to five times after a network interruption using the same login. An expired session or reboot ends the capture. Sign in again to start a new file. Administrator sessions expire after one hour. An uninterrupted capture beyond that limit requires a client that renews its login and resumes with the previous cursor.

## Build a client

1. Pin the device TLS certificate. POST a fixed-length JSON body with `password` to `/api/v1/login` over HTTPS. Read the returned token. Avoid putting tokens in URLs or logs.
2. Open `wss://<device>/capture` with that same certificate pin. Use the device's HTTPS origin or omit Origin from a native client. Send **one** unfragmented text message of at most 256 bytes.
3. Read binary messages until done. The server pushes batches of up to 160 records and an empty heartbeat roughly once per second when idle. No polling is required. Close the socket to stop. Log out of the API when done.

```json
{"token":"<token>","bus":-1,"id":-1}
```

Omit both filters to capture everything. Bus 0 means A, 1 means B and -1 means both. ID is an integer from 0 through 0x1FFFFFFF, or -1 for any ID. The ID filter matches either format. Gap markers survive ID filtering on the selected bus. These are software filters and do not change what Lua receives.

The first authenticated subscription starts a 16,384-record rolling buffer in PSRAM, about 384 KiB plus metadata. The buffer keeps rolling after disconnection until reboot, with no flash writes. A new subscription starts at the current head. To recover after a short interruption, add both `boot` and `cursor` from the last fully processed packet to the subscription, preserving the same filters. An authorized reconnect with the same token supersedes its older socket. The client must discard a partial message. A different administrator session gets `busy` while a recorder is active. Text replies indicate rejection, for example `unauthorized`, `reset`, `busy`, `maintenance` or `invalid filter or cursor`. A reset requires a fresh capture. OTA, restart, logout, session expiration or a password change can interrupt the feed.

## T2C1 wire format

All integers are unsigned little-endian. Check the message length equals 64 + 24 × count, including for empty packets. See [the C# parser](../tools/WirelessCan/Packet.cs) and [the firmware layout](../components/gateway/capture.hpp).

| Header offset | Type | Meaning |
| --- | --- | --- |
| 0 | 4 ASCII bytes | T2C1 |
| 4, 6 | u16 each | Header length 64, record count |
| 8 | u64 | Next cursor in the combined unfiltered ring |
| 16 | u64 | Overwritten ring records since the previous packet, before filtering |
| 24 | u64 | Gateway monotonic time in microseconds at packet creation |
| 32 | u32 | Boot identifier |
| 36 | u32 | Bits 0 and 1 indicate ready A and B. Bits 2 and 3 indicate listen-only A and B |
| 40, 44 | u32 each | Cumulative software queue losses on A and B |
| 48, 52 | u32 each | Reported controller overruns on A and B |
| 56, 60 | u32 each | Detected receive gaps on A and B |

| Record offset | Type | Meaning |
| --- | --- | --- |
| 0 | u64 | Monotonic frame timestamp in microseconds |
| 8 | u32 | Arbitration ID |
| 12 | u16 | Low 16 bits of the per-bus RX sequence. Ignore on other records |
| 14 | u8 | Classic CAN DLC, 0 to 8 |
| 15 | u8 | Bit 0 selects B, bit 1 extended ID, bit 2 RTR. Bits 3, 4 and 5 indicate TX completed, TX failed or a gap respectively. All three clear means RX |
| 16 | 8 bytes | Payload in wire order, zero padded. No payload for RTR or gaps |

RX timestamps come from the TWAI receive ISR on B and the MCP2515 drain on A. TX timestamps mark the gateway observing completion or failure. Record order is insertion order. Timestamps can arrive out of order between controllers. A gap uses ID and DLC zero. Preview proposals, Lua logs and raw CAN error frames are excluded.

The feed is best effort. Ring overwrite counts, queue losses and controller gap indications measure different events and can overlap. They cannot establish an exact number of missing wire frames. A high-rate, fully loaded dual-bus test requires external CAN peers and a reference capture.
