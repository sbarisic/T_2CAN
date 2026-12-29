# T-2CAN programmable gateway

Turn a [LILYGO T-2CAN H784](https://wiki.lilygo.cc/products/industrial-series/t-2can/) into a dual-channel Classic CAN recorder and programmable gateway. Capture both buses over Wi-Fi, inspect frames in a browser, or run a Lua project on the ESP32-S3 to translate selected messages between buses. Saved projects start without waiting for Wi-Fi.

**Firmware 2.6.1 · Bench release.** Both buses default to listen-only at 500 kbit/s. The firmware forwards nothing automatically. Full-load capture on two physical buses and vehicle-specific dashboard messages still need [qualification](docs/validation.md#remaining-qualification).

[First installation](docs/updates.md#usb-installation) · [Wireless capture](docs/wireless.md) · [Lua and HTTPS API](docs/api.md) · [EMU Black channels](docs/emu-black.md) · [Bench results](docs/validation.md)

![T-2CAN web editor with two CAN status panels and a highlighted Lua dashboard project](docs/images/lua-editor.png)

*The embedded editor showing the Corsa example with simulated CAN data.*

## Choose a workflow

| Goal | Start here |
| --- | --- |
| Record a trace | **CAN & diagnostics → Wireless CAN** records either bus or both to CSV in the browser. |
| Build a desktop analyzer | Subscribe to [`/capture`](docs/wireless.md) for timestamped binary batches, filters, gap reports and cursor recovery. A .NET 10 recorder is included. |
| Translate messages | Use [Lua 5.4](docs/api.md) subscriptions, latest values, timed callbacks and periodic outputs with freshness checks. |
| Read an EMU Black | The [native V2/V3 decoder](docs/emu-black.md) caches the eight standard frames and exposes scaled values to Lua. |
| Display gauges on Android | Use [Car Scanner over BLE or Wi-Fi](docs/elm327.md) with EMU Black broadcast data or standard OBD-II queries. |
| Run diagnostics | Use native ISO-TP for physical requests, functional OBD queries and scripted responders. |
| Maintain a board | Configure Wi-Fi and bus rates, edit multi-file projects and install or roll back firmware over HTTPS. |

## Quick start

For a blank board, [build the firmware](#build-and-test-on-windows) and follow the [one-time USB installation](docs/updates.md#usb-installation). Provision a unique TLS identity for every board and retain the original flash backup privately. A fresh installation has the Corsa example in the draft slot and no active script.

1. **Connect.** Open the station address from the USB console. Without station credentials, the board starts its access point immediately. If station access fails for about 15 seconds, join `T2CAN-xxxxxx` with the USB setup key and open [the fallback editor](https://192.168.4.1/).
2. **Verify and claim the board.** Match the certificate SHA-256 fingerprint against the USB `fingerprint` command or the output from provisioning. The first visitor sets the administrator password, so use a trusted network. Sign in with that password. The Wi-Fi setup key only controls access to the fallback network.
3. **Check the interfaces.** In **Settings**, match each bus bitrate to the hardware and keep both interfaces in **Listen only** for passive monitoring. Saving settings reboots the board. Confirm both status cards show the expected rates and modes.
4. **Record.** Under **CAN & diagnostics → Wireless CAN**, select **Both buses**, then **Start recording**. Stop and choose **Save CSV** before leaving the page. A browser recording holds up to 100,000 records. Starting a recording leaves running Lua jobs and transmit permissions unchanged.

### Car Scanner on Android

In **Settings → Car Scanner · ELM327**, select **Virtual ECU · EMU Black**, match the channel, ECU version and base ID to your stream, then choose **Enable for 1 hour**. This mode works in listen-only. In Car Scanner, use the generic OBD-II profile and select Bluetooth LE device `T2CAN-OBD` or Wi-Fi at the board address on TCP port `35000`.

Open **Settings → ELM communication log** to inspect the requests and responses, filter by transport or AT command, and save a JSON trace. Start the view before reconnecting the phone to capture initialization.

[ELM CAN protocols 6–9](docs/elm327.md#can-protocols-and-monitoring) support 11-bit and 29-bit IDs at 250 or 500 kbit/s. The adapter is off by default. ELM clients connect without authentication and can monitor incoming frames on the selected bus, including in virtual mode. Use a trusted environment. See the [phone setup guide](docs/elm327.md) for additional gauges, Lua sensors, physical queries and startup options.

### Desktop capture

From the repository root, run the [C# recorder](tools/WirelessCan/Program.cs) with .NET 10. Supply the verified public certificate from provisioning and choose a new output file. The recorder prompts for the administrator password.

```powershell
$gateway = Read-Host "Gateway IP address"
dotnet run --project tools/WirelessCan -c Release -- $gateway trace.csv both 60 .local/BOARD/cert.pem
```

This records both channels for 60 seconds. Use `A` or `B` for one channel and `0` for capture until Ctrl+C. One binary recorder can be active at a time. The device retains 16,384 records in a rolling PSRAM buffer after the first subscription. Check the [loss counters and session limits](docs/wireless.md) when interpreting a trace.

### Your first Lua project

For a passive EMU Black V3 monitor, enable the standard stream on the ECU and use the following as `main.lua`. This example assumes CAN A, base ID `0x600` and a 250 ms timeout.

```lua
emu.configure(CAN_A, "v3", 0x600, 250)
local read = emu.bind("rpm", "clt", "lambda")

exports.engine = function()
    local rpm, coolant, lambda = read()
    return string.format("RPM %s, coolant %s C, lambda %s",
        rpm or "-", coolant or "-", lambda or "-")
end
```

In **Project**, enter the code or import an example JSON file. Choose **Save draft**, **Check**, then **Preview**. Preview records proposed sends for up to two minutes while the active project continues running. **Activate** replaces the running project. For the snippet above, call `engine` under **CAN & diagnostics → Lua exports**. A dash means the channel is missing or stale.

**Rollback** swaps active and previous projects. **Stop** persists across reboots. Disabling listen-only permits transmission by the running project and authenticated API clients.

## Example projects

| Example | Behavior |
| --- | --- |
| [EMU Black](examples/emu-black/project.json) | Passive [native V2/V3 stream decoder](docs/emu-black.md). Read scaled channels with `emu.bind` or call the example’s `dashboard` export. |
| [Monitor](examples/monitor/project.json) | Receive only. Call the exported `rpm` function to read the latest value or `stale`. |
| [Corsa](examples/corsa/project.json) | Illustrative EMU Black ID `0x600` on A, 8 bytes with unsigned little-endian RPM first. Uses a lookup table to encode extended ID `0x102CA040` on B every 20 ms. Stops after 250 ms without valid input. Test vector `B80B000000000000` produces `00002E0000000000`. |
| [Bidirectional bench and OBD](examples/bench/project.json) | Synthetic IDs for a simulator. A `0x600` feeds B `0x411`. B `0x412` feeds A `0x413`. Answers physical Mode 01 PID 0C on B if RPM is fresh. |

Verify the EMU stream, scaling, cluster encoding, update interval, alive counters and existing message owners with captures for the particular car. These examples do not replace the BCM or an OEM ECU. Avoid duplicating IDs or creating feedback between bridges.

## Hardware

| Logical port | Board connection | Firmware pins |
| --- | --- | --- |
| CAN A / 0 | CAN 1, MCP2515 via SPI, 16 MHz timing assumption | CS 10, SCLK 12, MOSI 11, MISO 13, INT 8, RESET 9 |
| CAN B / 1 | CAN 2, ESP32-S3 TWAI | TX 7, RX 6 |
| CAN B external | Alternate TWAI routing for a separate transceiver | TX 4, RX 5, verify breakout and levels on your revision |

Keep the EMU on the existing 500 kbit/s network with CAN A. For a 33.333 kbit/s single-wire dashboard network, use a properly engineered [SAE J2411 transceiver](https://www.onsemi.com/download/data-sheet/pdf/ncv7356-d.pdf) and leave onboard CAN 2 disconnected. Selecting a bitrate only changes timing. External mode reroutes the TWAI logic pins. It does not provide level conversion, power, mode control or wake circuitry. Never connect GPIO directly to a vehicle bus.

Use ignition-switched, fused and transient-protected power appropriate to the board. Check termination, grounds, isolation and polarity on the actual hardware. The firmware assumes abrupt power removal. It does not enter a key-off sleep mode.

## Firmware updates

Use **Settings → Firmware** to upload a trusted application `.bin` and confirm once. Park the vehicle and keep power stable. CAN transmission, diagnostics and Lua will pause. After reboot, sign in and check the running build and update status. **Restore previous** is available once another compatible version has booted successfully.

The same application works across provisioned H784 boards. Each board has its own private HTTPS identity, Wi-Fi, administrator password, CAN settings and Lua revisions. The administrator can install compatible unsigned firmware. Only install builds whose source you trust. See [migration, API and rollback](docs/updates.md).

## Build and test on Windows

Use ESP-IDF **v6.0.2** with the ESP32-S3 toolchain, its Python environment and CMake. The build verifies the bundled [Lua 5.4.8](https://www.lua.org/ftp/) and [cJSON 1.7.19](https://github.com/DaveGamble/cJSON/releases/tag/v1.7.19) source archives by SHA-256. It embeds the web app, including Lua syntax highlighting, for offline operation.

If upgrading a development checkout from 2.3 or earlier, check the ignored `sdkconfig` before building. An existing configuration can override the new NimBLE settings. Back up your local configuration outside the checkout and move it aside so ESP-IDF regenerates it from [sdkconfig.defaults](sdkconfig.defaults). Reapply any board-specific changes you need. This step only applies to building from source.

```powershell
# Adjust the ESP-IDF location to match your installation
pwsh -NoProfile -File tools/build.ps1 -IdfRoot C:\esp\v6.0.2\esp-idf

# Host tests require CMake and the Visual Studio 2022 C++ tools
pwsh -NoProfile -File tools/test.ps1

# Desktop packet decoder test requires the .NET 10 SDK
dotnet run --project tools/WirelessCan -c Release -- --self-test
```

The application image is `build/t2can.bin`. Use the [USB installation procedure](docs/updates.md#usb-installation) for initial setup and the web updater for later releases. Running `idf.py flash` or `app-flash` on a commissioned device can overwrite a selected or protected slot.

See the [bench report](docs/validation.md) for browser tests, isolated hardware checks and remaining work. The [CANable regression suite](docs/validation.md#canable-regression) exercises physical CAN A, ELM monitoring and transmission confirmation on an isolated two-node bench.

## Access and storage

One administrator controls configuration, scripts, transmissions and firmware. Use a trusted, isolated LAN and protect physical access. Keep the device off the public internet. The TLS key and network credentials reside in unencrypted flash. USB access exposes the fallback Wi-Fi key. Keep private identities, flash backups, logs and vehicle captures out of Git.

## License

The gateway is available under the [MIT License](LICENSE). Lua and cJSON retain the licenses included in their source archives.
