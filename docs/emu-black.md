# EMU Black native CAN input

Gateway 2.2.0 adds an optional receive-only decoder. On the ECU, enable **Send EMU stream over CAN-Bus** and match the bitrate and base ID to the chosen gateway bus. Confirm the ID range belongs to the ECU. The stream has no sender identity or firmware version field. The gateway does not configure the ECU, change bitrate or enable transmission.

Import the [passive monitor](../examples/emu-black/project.json) to try it. Its `dashboard` and `rpm` exports work through `/api/v1/invoke`. Existing projects keep their original code until edited.

```lua
emu.configure(CAN_A, "v3", 0x600, 250, "manual")
local read = emu.bind("rpm", "clt", "oil_pressure", "coolant_fan")

timer.every(50, function()
    local rpm, clt, oil, fan = read()
    if not rpm or not clt then return end
    -- Use fresh RPM and coolant temperature here.
    -- Oil and fan may still be nil. A valid fan state may be false.
end)
```

## API and timing

- `emu.configure(bus, version[, base[, timeout_ms[, layout]]])` runs once during initialization. Select `CAN_A` or `CAN_B` and `"v2"` or `"v3"`. Defaults are shown above. The base must be 0 through 0x7F8. Timeout accepts 1 through 86,400,000 ms. Each project, including preview, has an independent cache.
- `emu.bind(name, ...)` resolves 1–16 channel names once and returns a function. Call it for multiple return values under one lock, without creating a frame table. Each value carries the freshness of its own frame. Different IDs can have different arrival times.
- `emu.read(name)` returns one scaled number or flag. Use this for occasional reads. Unknown names raise an error. For a dashboard, bind once and poll at the display rate.
- `emu.sample(name)` returns the value and a small source table containing `bus`, `id` and `us` for `can.update`. Both results are nil for missing or stale input. Use the actual receive timestamp so a timer cannot refresh stale data.

```lua
-- After emu.configure. Illustrative bench ID and format only.
local valid = signal.create(250)
local job = can.periodic(CAN_B, 0x411, "", 20, false, valid)
timer.every(20, function()
    local rpm, source = emu.sample("rpm")
    if rpm then can.update(job, string.pack(">I2", rpm), valid, source) end
end)
```

Only standard eight-byte data frames on the configured bus refresh a value. Before reception, at or beyond the timeout and after a receive gap on that bus, affected values are nil. Decoding consumes no watch or subscription slots. Explicit raw subscriptions continue to receive their normal callbacks. A fresh value can still represent a failed sensor. Check the relevant fault flags before use.

## Channels by base ID offset

All multibyte values use little-endian order. Pressure is absolute where specified by the ECU. Percentages use 0–100 units. Gear and gearbox mode are separate numeric codes.

| Offset | Lua names and units |
| --- | --- |
| +0 | `rpm`, `pps` (V3) or `tps` (V2) %, `iat` °C, `map` kPa, `inj_pw` ms |
| +1 | `ain1`, `ain2`, `ain3`, `ain4` V |
| +2 | `speed` km/h, `baro` kPa, `oil_temp` °C, `oil_pressure` and `fuel_pressure` bar, `clt` °C |
| +3 | `ign_angle` degrees, `dwell` ms, `lambda`, `lambda_corr` %, `egt1` and `egt2` °C |
| +4 | `gear`, `ecu_temp` °C, `battery` V, `errors`, `flags`, `ethanol` % |
| +5 | `dbw_pos` (also `tps` on V3) and `dbw_target` %, `tc_drpm_raw` signed, `tc_drpm`, `tc_reduction` and `pit_reduction` % |
| +6 | `ain5` and `ain6` V, `outflags1` through `outflags4` |
| +7 | `boost_target` kPa, `pwm1` and `pwm2` %, `gearbox_mode`, `lambda_target`, `fuel_used` L |

The decoder also exposes these bits directly as booleans, in ascending bit order starting at bit zero.

| Mask | Boolean channels |
| --- | --- |
| `errors` | `err_clt`, `err_iat`, `err_map`, `err_wbo`, `err_egt1`, `err_egt2`, `err_alarm`, `knocking`, `err_flex`, `err_dbw`, `err_fpr` |
| `flags` | `gearcut`, `als`, `launch`, `idle`, `table2`, `tc_active`, `pit_limiter`, `brake_switch` (DBC only) |
| `outflags4` | `fuel_pump`, `coolant_fan`, `ac_clutch`, `ac_fan`, `nitrous`, `starter_req`, `boost_map`, `cruise_active` (DBC only) |

## V3 differences and conflicting published layouts

The [Black manual](https://www.ecumaster.com/files/EMU_BLACK/EMU_BLACK_manual.pdf) and the English CANSerial help in [V3 Studio 3.073b](https://community.ecumaster.com/t/v3-studio-3-073b/6722) describe the same eight standard IDs. [V3 release 3.027](https://community.ecumaster.com/t/new-software-3-027-is-available/1509) explicitly changes the interpretation of the two position bytes. The V3 profile follows that release note for versions from 3.027, despite older labels in the help. Compare pedal and throttle with ECU logs on your particular setup. The [V3 software guide](https://ecumaster.com/files/EMU_BLACK_V3/EMU_BLACK_V3_Software_Guide.pdf) describes separately configured user-defined frames. Continue to handle those and vehicle-specific messages with the generic CAN API.

The [ECUMaster DBC attachment](https://community.ecumaster.com/t/emu-pro-can-protocol/656) differs from the manuals. Neither firmware generation uniquely selects the layout. Use zero-based byte numbers to compare a capture against the ECU log.

| Layout | Base + 7 byte 2 | Byte 3 | Byte 4 |
| --- | --- | --- | --- |
| `"manual"` (default) | PWM1 | Gearbox mode, low nibble | Lambda target / 100 |
| `"dbc"` | Gearbox mode | Lambda target / 128 | PWM1 |

For example, at a known target of 1.00, check for 100 in byte 4 or 128 in byte 3 over multiple operating points. Verify this before relying on any of the three disputed fields. Actual lambda is independent, from base + 3 byte 2 divided by 128. No AFR conversion or automatic layout detection is performed.
