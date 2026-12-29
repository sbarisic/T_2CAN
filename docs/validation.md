# H784 bench report

**Scope** — one isolated ESP32-S3 H784. Starting with 2.6.1 testing, a USB CANable simulates ECUs on CAN A. Earlier tests used no separate CAN peer. Vehicle, production ECU, dashboard and single-wire tests remain open.

## H784.1-2.6.1 transmission confirmation

Pinned HTTPS OTA installed `build/t2can.bin` (1,440,448 bytes, SHA-256 `A46883C5291791930D5EAF29C719252C1B2F9B1D79B7BCB0DB64D9EB9029B3C1`) in slot 2. Slot 1 retained 2.6.0. The administrator login, editor, revision 14 and all three project hashes matched after installation.

The old driver could read CANINTF before TX finished and TXB0CTRL after it finished, then declare failure without checking TX0IF again. An unrelated latched interrupt flag could keep the loop running. The driver now masks disabled interrupts, waits for TXREQ to clear, then checks fresh TX0IF and abort, arbitration and error bits under the hardware lock. The host test forces the interleaving and checks pending, failure and SPI read error paths. See the [MCP2515 data sheet, sections 3 and 7](https://ww1.microchip.com/downloads/en/DeviceDoc/MCP2515-Family-Data-Sheet-DS20001801K.pdf).

| Firmware | CAN A rate | Correct polls before ATMA | Ordered monitor frames | Correct polls after ATMA |
|---|---|---:|---:|---:|
| 2.6.0 | 500 kbit/s | 50/50 | 1,000/1,000 | 29/50 |
| 2.6.1 | 500 kbit/s | 50/50 | 1,000/1,000 | 50/50 |
| 2.6.1 | 250 kbit/s | 50/50 | 1,000/1,000 | 50/50 |

The CANable saw all 50 requests in the failing run. Firmware 2.6.0 returned 21 false CAN ERROR replies. On 2.6.1 the physical protocol checks passed 32/32 and both missing-ACK tests reported failure followed by a confirmed send. During the 250 kbit/s monitor stream the aggregate controller error count increased by two. The cause remains unverified. No frames were lost, no controller overran or went bus-off, and the counts stayed unchanged during polling. The suite warns separately on monitor error counter changes.

After restoration, the [radio regression](../tests/elm_can.py) replayed 114 TCP probes with the expected 33 unsupported responses. BLE virtual 29-bit replies, flow-control setup and monitor controls passed. Physical requests were exercised via TCP. The BLE checks used virtual mode.

## CANable regression

[tests/canable.py](../tests/canable.py) changes CAN A to active mode, sends test traffic, deliberately tests one missing acknowledgement and reboots the board several times. Use a stable supply and an isolated two-node bench. Keep CAN B disconnected. Connect CANable H, L and GND to CANHA, CANLA and SGNDA. Use one 120 Ω terminator at each end. The stock H784 already has one on CAN A.

Use the 170 MHz CANable 2 running gs_usb with WinUSB on its CAN interface. Disconnect other adapters with USB ID `1D50:606F`. Start with both buses listen-only, no capture, preview or ELM clients, and ELM disabled or in persistent virtual mode. Stop custom Lua projects first. The [passive monitor](../examples/monitor/project.json) can stay running.

```powershell
python -m pip install gs-usb==0.3.1 pyusb==1.3.1 libusb-package==1.0.26.1
python tests/canable.py t2can.local --isolated-bench --cert .local/cert.pem
```

Use the board's address if mDNS is unavailable. The test prompts for the administrator password. Add `--rate 500000` or `--rate 250000` to run a single speed. The 500 kbit/s run also checks raw frames in both directions, RPM freshness and monitor filtering. Each speed exercises functional and directed queries, two responders, VIN flow control and timeout handling with both ID widths.

For the completion regression, the suite checks 50 directed RPM reads before and after a five-second stream of 1,000 numbered frames over Wi-Fi ELM `ATMA`. It validates each CAN request and USB echo, the complete monitor output, each ELM reply and controller counts. The final test stops the peer for one one-shot transmission, checks for a failed event, reconnects the peer and verifies the next transmission.

Results go to `.local/canable-*/results.jsonl`. Failures return a nonzero exit code. The suite restores the initial bus and ELM settings in a cleanup block. If power or connectivity is lost, check listen-only and ELM settings before reconnecting anything else. Reboots clear volatile logs and counters.

## H784.1-2.6.0 CAN protocols and monitoring

**Installed release** — `build/t2can.bin`, 1,440,512 bytes. SHA-256 `E37AF6664DF2D3B4E13133E73C61C2785A24C82A57091A42EE706DC6BF370EA3`. Build ID begins `3D45944AB3`.

Pinned HTTPS OTA installed the new image in slot 1 and retained 2.5.0 in slot 0. Login, embedded web assets, the running project at revision 14, all three project hashes, persistent virtual mode on both radios and both 500 kbit/s listen-only controllers were verified after reboot.

- [Device regression](../tests/elm_can.py) replayed the initial reset and the 114 captured checker probes over TCP. It verified protocol descriptions and numbers, virtual discovery replies for protocols 6–9, DLC, variable length, extended addressing, ID filtering and monitor entry and stop. A Windows BLE central checked 29-bit virtual replies, custom flow control setup and all three monitor commands. Both CAN transmit counts stayed unchanged.
- The subsequent Android ELM327 Identifier scan returned 81 recognized and 33 unsupported, compared with 39 and 75 on 2.5.0. The independent TCP log contained the initial reset and all 114 probes in the same order. No CAN-specific probe (35) or shared CAN probe (27) returned `?`. Rejections comprised 19 other protocol probes, six J1939 probes and eight general adapter functions. This is a recognition test. For instance, `ATRV` returned `NO DATA` with no EMU stream.
- Host tests used synthetic input for 11-bit and 29-bit responder IDs, multi-frame flow control, address prefixes, timing, filtering and monitor output. Chromium regression tests passed. No live ECU or second CAN controller supplied external traffic. Real arbitration, acknowledgment, 250 kbit/s signaling, segmented physical responses and monitor throughput remain unverified.

To repeat the board test use `python tests/elm_can.py BOARD_IP --cert PATH_TO_PUBLIC_CERT` with Python and Bleak, native virtual V3 mode, both radios free, no other T2CAN-OBD advertiser nearby and both 500 kbit/s buses isolated in listen-only mode.

## H784.1-2.5.0 ELM timing, long messages and communication log

**Previous release** — `build/t2can.bin`, 1,429,856 bytes. SHA-256 `3A2145F908E6F99D7BB78F7F8B75E122AD2CEAA0372F8CE9CBF57DD38CC0C500`. Build ID begins `D51582F174`.

The H784 installed the release over pinned HTTPS in slot 0. Slot 2 retained 2.4.1. Authentication, the embedded editor, project hashes, running revision 14, settings and persistent virtual ELM configuration matched after reboot. Both controllers remained ready and listen-only at 500 kbit/s.

- The BLE client reconnected. A headless Chromium session opened the board's live log, paused the view, filtered by transport and command type, and exported 128 BLE exchanges. All four `ATAT1` and four `ATAL` entries in that sample recorded the intended state and successful local sends of `OK`. The client repeated initialization after `0100` queries. Successful notification submission does not establish app receipt or resolution of the original warning.
- The [log test](../tests/elm_log.py) left the existing BLE client connected and used Wi-Fi for 11 controlled exchanges. It checked the raw requests, exact replies, timing modes, timeout ceiling, long/normal mode, an eight-byte virtual request with a 36-byte diagnostic reply, rejection after `ATNL`, defaults and authenticated log access. CAN transmit counts stayed unchanged.
- Host tests covered adaptive timeout changes and recovery, ISO-TP flow control, separate reply and reassembly deadlines, virtual long replies and physical request restrictions. The simulated Chromium test exercised pagination, escaping, filters, pause, export, clear and narrow viewports. No physical ECU participated. Actual ECU timing, segmented CAN transfers and the phone's interpretation remain unverified.

To repeat on an isolated board with both buses listen-only, enable native virtual mode with automatic startup or a temporary session and run `python tests/elm_log.py BOARD_IP --cert PATH_TO_PUBLIC_CERT` with Bleak installed. The test uses available transports, preserves adapter settings and leaves the trace available for inspection.

## H784.1-2.4.1 ELM327 over BLE and Wi-Fi

**Previous release** — `build/t2can.bin`, 1,421,664 bytes. SHA-256 `395B650C1FD835E2D5895621914698A230E38160A48C60DFD699322FBE126A53`. Build ID begins `4BBF34E938`.

The isolated H784 installed 2.4.1 in slot 2 over certificate-pinned HTTPS. The previous slot contains 2.4.0, which rejected the first BLE write on this Windows central. Version 2.4.1 also registers the connection when the central subscribes. After reboot, login, served editor bytes, settings, running revision 14 and all three saved project digests matched the pre-update checks.

- The [device test](../tests/elm_device.py) used a Windows BLE central and TCP port 35000 simultaneously. The board processed 45 commands. It advertised FFF0, accepted FFF2 writes with and without response and delivered multi-part FFF1 notifications. Each transport retained its own protocol and formatting. Tests covered fragmented commands, batched commands, discovery bitmaps and missing sensor values.
- The API rejected physical and hybrid requests on listen-only buses, invalid options and automatic startup with Lua callbacks. The embedded sensor CSV matched the repository file. After disabling ELM the listener, advertiser and both clients were inactive. Both CAN controllers remained ready at 500 kbit/s in listen-only mode with unchanged TX counts.
- Host tests covered simulated EMU readings, expiry, Lua callbacks, multi-frame formatting and request restrictions. Chromium used a simulated gateway for the settings panel and CSV download. Android Car Scanner, CSV import, startup after power cycling and physical ECU replies remain unverified.

To repeat on an isolated board, start with ELM off, both buses quiet and listen-only, no preview and no active capture. Use a PC with Bluetooth LE, Python and Bleak. Run `python tests/elm_device.py BOARD_IP --cert PATH_TO_PUBLIC_CERT` from the repository root. The test prompts for the administrator password and temporarily exposes the virtual adapter on both radios.

## H784.1-2.3.0 wireless CAN

**Previous release** — `build/t2can.bin`, 1,194,096 bytes. SHA-256 `D5FF90907B99A20C50FC4EE792EAD6EFD261E364C05FF084C5FD12A46E5A8193`. Build ID begins `23DC809DAA`.

The isolated board installed v2.3.0 over pinned HTTPS. After reboot, authentication, web assets, configuration, running revision 14 and all retained project hashes matched the pre-update checks. Both controllers remained ready and listen-only at 500 kbit/s. Firmware 2.2.0 remained available for rollback.

- [Device acceptance](../tests/wireless.py) used certificate-pinned HTTPS and WSS. The board pushed binary heartbeats, served the JSON monitor concurrently, accepted same-boot cursor resume, reported a bus and ID filter and closed the stream after logout. Invalid authentication, invalid filters and a different boot ID were rejected. The .NET client also received heartbeats on this board. No CAN peers were present.
- The C++ host suite replayed one million synthetic records and verified a known binary encoding, ring wrap, loss accounting, filtering and gap markers. Chromium tested recording and CSV download with a synthetic packet.
- The .NET 10 recorder passed its parser test and a separate loopback TLS simulation. A forced disconnect after 160 records resumed at the expected cursor and produced 162 CSV records in total with three reported overwrites. Actual bus throughput and inter-channel timing remain unverified.

See the [protocol and client guide](wireless.md) for recording limits and counter meanings.

## H784.1-2.2.0 native EMU Black input

**Previous release** — `build/t2can.bin`, 1,184,688 bytes. SHA-256 `CAAF9D4AD1F6455A41CB73196288F9F7665C7F25E7856081A54BF1BF046A91F3`. Build ID begins `A9A9560EA2`.

The isolated H784 installed the new build over pinned HTTPS in slot 2. The 2.1.0 image remained available for rollback. Login, served web UI, the active, draft and previous project digests, revision 14, Wi-Fi settings and both 500 kbit/s listen-only buses were verified after reboot. The saved projects were left untouched.

Host tests exercised [EMU Black input](emu-black.md) with synthetic vectors for all eight IDs, both position mappings and both published layouts for the last frame. Checks included a relocated base, rejected frames, independent expiration, source timestamps, gaps, runtime isolation and the passive example. A burst of 80,000 synthetic frames with the decoder enabled and no raw subscription produced zero queued Lua events and zero drops. The Chromium editor regression passed. Actual ECU traffic, variant selection and ESP32 CPU savings remain unmeasured.

## H784.1-2.1.0 light interface and Lua highlighting

**Previous release** — `build/t2can.bin`, 1,180,448 bytes. SHA-256 `532A9784BB183893CB1A9CD18FF73C3C36D776472114CEE4D05C78FB5E2C7B3B`. Build ID begins `72A0D72957`.

The isolated H784 accepted an authenticated update over certificate-pinned HTTPS. After reboot, slot 1 reported the new build and slot 0 retained 2.0.0 for rollback. The same password worked, the project at revision 14 resumed, and digests for the active, draft and previous projects matched. Both buses remained in listen-only mode at 500 kbit/s. The served HTML matched the local file. A Node DOM harness loaded the board's editor, signed in, checked WSS, switched views and verified that highlighted text matched the loaded Lua source.

[Browser tests](../tests/editor.cjs) used a simulated gateway and headless Chromium at six viewport widths from 320 to 1,380 pixels. They covered first access, navigation, module changes, Lua token colors, escaping, scrolling, undo, indentation and preservation of the source sent to Save draft. To repeat from the repository root with Node.js installed, run the following in PowerShell.

```powershell
npm.cmd install --prefix .local --no-save playwright@1.56.1
$env:NODE_PATH = "$PWD\.local\node_modules"
$env:PLAYWRIGHT_BROWSERS_PATH = "$PWD\.local\test-browser"
.\.local\node_modules\.bin\playwright.cmd install chromium --only-shell
node tests/editor.cjs
```

## H784.1-2.0.0 web setup and updates

**Previous release file** — `build/t2can.bin`, 1,161,856 bytes. SHA-256 `8B0190E88899A6F0822391371CBFB47F4E5527E6C2244BA26C2DE69664A3AAF9`. Build ID begins `CAB0FD99B5`. The app and private board identity are separate. A fresh build can have a different hash.

Before migration, the complete 16 MiB flash backup was verified against the device. This backup includes the old configuration and secrets. Keep it private and use it only with its original board.

| Acceptance check | Observed on the isolated board |
| --- | --- |
| Upgrade | Installed a rollback-enabled bootloader and three application slots. The original TLS fingerprint and station connection survived. Verified the complete original project partition, board identity and installed release against flash by digest. |
| First access | Old login blocked. Duplicate claim rejected. Two simultaneous attempts on a disposable fresh store produced one winner. The real editor under a Node DOM harness rejected mismatched entries, submitted a matching pair and signed in over pinned HTTPS. |
| Independent identity | The same release booted against a second device identity and a separate temporary storage layout on this H784. The original certificate pin failed against the second identity. Missing test configuration resulted in USB recovery with CAN disabled. |
| Client access | Tested authentication, WSS, firmware status, invalid administration requests, stale rollback target, bad MIME type, malformed, truncated and corrupt uploads. A disconnect at 32 KiB preserved the active and previous builds. Concurrent rollback and CAN requests were rejected. |
| Installation | The editor and a pinned Python client exercised uploads and manual restore in both directions. Verified installed slot and build after reboot. The browser code ran in a DOM harness with Node HTTPS and WebSocket transport. Visual rendering and native browser reconnection remain unverified. |
| Automatic recovery | Test-only images deliberately restarted before confirmation, both after initial installation and during a manual restore. Each returned to the last working build. These tests used resets, not physical power cuts. |
| Saved state | Verified revision 14, monitor, Corsa draft and previous project against their original contents. A deliberately stopped test project stayed stopped after an OTA cycle. The test stores and credentials were disposable. |

See `logs/configured.log`, `logs/rotation.log`, `logs/faults.log`, `logs/client-restore.log`, `logs/identity-test.log`, `logs/claim-ui.log`, `logs/update-test.log`, `logs/stopped.log`, `logs/match-pre-handoff.log` and `logs/handoff-boot.log` on the commissioning PC. The earlier bring-up results below are retained for context.

## Original single-application board evidence

| Check | Result |
| --- | --- |
| Original flash | 16,777,216 bytes backed up before installation. Matched ESP flash digest. |
| Controller probes | Separate isolated test build. MCP2515 internal loopback and TWAI self reception both passed standard and extended frames. |
| Original gateway application | ESP-IDF v6.0.2. Bench probes excluded. esptool verified the application write. Local image SHA-256 `F91B1B826C8C5EAF8DD5D1AC73633D3C87200A27D9FF09F259072A26CA2C6132`. A rebuild may have a different timestamp or device identity. |
| Network | USB commissioning, fallback AP startup logged, station DHCP, pinned HTTPS and authenticated WSS tested. Reconnected after two settings reboots. No client association to the fallback AP was tested. |
| Editor | Editor bytes matched the local file. A JavaScript DOM client exercised login, project modules, settings display, syntax check, preview start/stop and tab navigation against the device. Visual phone and laptop checks remain open. |
| Project controls | During bring-up the board rejected a stale save and an invalid activation, contained an infinite loop in preview, recorded proposed frames without TX, switched projects and rolled back twice. The final firmware loaded the monitor and retained its Corsa draft after restart. |
| Final guard checks | Rejected unauthenticated access, then accepted login. Rejected raw send, physical request and functional request on listen-only buses. Logout invalidated the token. No bus traffic was present. |
| Mixed bitrates | Both controllers reported ready in listen-only mode with A at 500000 and B at 33333. Restored both to 500000 and verified revision 14 running, no preview, both TX counters zero. No bit timing measurement. |
| Resource snapshot | With HTTPS and WSS connected at idle on the final build, minimum free CAN worker stack 5,220 bytes and Lua worker stack 18,048 bytes. Minimum total free heap reported 8,113,084 bytes including external memory. |

Private evidence on the commissioning PC is under `logs` and `backups`. See `bench.log`, `build.log`, `flash.log`, `boot.log`, `device.log`, `release.log`, `rate.log` and `backups/aligned.log`. They are excluded from Git along with the binary and credentials.

## Reproduce software tests

```powershell
# CMake and Visual Studio 2022 C++ tools
pwsh -NoProfile -File tools/test.ps1
# Python with websocket-client 1.9.0, device certificate in .local
python tests/device.py <station-address>
python tests/updates.py <station-address>
# Isolated test boards only. Intentionally suspend service and abort uploads.
python tests/updates.py <station-address> --interrupt build/t2can.bin
```

The Python checks prompt for the administrator password on a claimed board. Use only on an isolated board in listen-only mode with no preview in progress. `device.py` requests a syntax check, which ends a running preview. The optional `--exercise` mode writes projects and is intended only for a freshly initialized project store. Separate controller probes require an explicit CMake `T2CAN_BENCH=ON` build and may drive the wires at boot. Never use that build on a connected network. The standard build script forces the option off.

The host suite passed. It covers matching, ordered subscriptions versus cache replacement, software overflow, stale source suppression, optional fallback, gap recovery, code and memory limits, bad modules, reverse routing, the 3,000 RPM dashboard vector, an OBD RPM reply, ISO-TP transfers of 1, 7, 8, 22, 126 and 1,024 bytes, bad sequence and timeout handling. Preview and active VMs received **1,200,000 frames each** over 600 simulated seconds at 2,000 frames/s. The run asserted zero Lua drops and missed periods, 1,199,999 intentional cache replacements per VM, 30,000 scheduled outputs and 30,000 preview records. Peak active Lua allocation was 31,824 bytes. This uses synthetic timestamps on a PC. It does not measure SPI service rate or ESP32 timing.

## Remaining qualification

1. Use independently instrumented, correctly terminated test networks. Verify oscillator, physical rates, standard and extended TX/RX, ACK failures, bus-off recovery and command completion against a second node. Confirm the proposed external pins, electrical levels and SWCAN transceiver before using a dashboard.
2. Run 2,000 numbered frames/s at 500 kbit/s for 10 real minutes with traffic on the other bus, Lua, preview, diagnostics and a slow client. Compare captures with sequence numbers and drops. Measure end-to-end delay, output jitter, queue peak, minimum stack and heap, client losses and transport deadlines. Require no unexplained loss, overruns or missed diagnostic deadlines at target. Then overload and check recovery.
3. Interrupt physical power during firmware updates, confirmation, draft writes, activation and rollback. Verify the last complete project survives. Validate bounded retry, failed rollback and manual stop across hard resets. Check automotive supply protection and cranking behavior separately.
4. Verify station loss, fallback association and recovery with a Wi-Fi client. Exercise the editor on a phone and laptop. Confirm error and stale-value behavior against the actual EMU configuration and passive vehicle captures before enabling any output.

## Restore the original image

Restoring an entire flash backup overwrites all later firmware, credentials, settings and Lua projects. Export edits first. Use the original board on an isolated bench with stable power. Compare the USB MAC and backup digest with the values recorded **before** migration. Keep this recovery record private.

```powershell
$port = Read-Host "Verified USB port"
$backup = Read-Host "Original full flash backup path"
$expectedMac = Read-Host "Original board MAC (six colon-separated bytes)"
$expectedHash = Read-Host "Original SHA-256 digest"

if ($expectedMac -notmatch '^([0-9a-f]{2}:){5}[0-9a-f]{2}$') { throw 'Invalid MAC' }
if ((Get-Item -LiteralPath $backup -ErrorAction Stop).Length -ne 16MB) { throw 'Unexpected backup size' }
if ((Get-FileHash -LiteralPath $backup -ErrorAction Stop).Hash -ne $expectedHash) { throw 'Backup mismatch' }
$probe = python -m esptool --chip esp32s3 --port $port read-mac
if ($LASTEXITCODE -or !($probe -match [regex]::Escape($expectedMac))) { throw 'Device mismatch' }
python -m esptool --chip esp32s3 --port $port -b 460800 write-flash 0x0 $backup
```

The restore procedure has not been run on the test board.
