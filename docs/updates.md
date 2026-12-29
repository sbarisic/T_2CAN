# T-2CAN web setup and updates

## First access

Use a trusted network. Open the device's HTTPS address, verify the certificate fingerprint against USB `fingerprint` or the output of `tools/device.py`, enter the new administrator password twice and sign in. The first valid submission wins. Anyone who can reach the device before setup finishes can claim it. If you see a normal login when you expect the first-access screen, investigate before entering credentials.

The legacy administrator password no longer works after migration. The setup key is only for connecting to the fallback Wi-Fi network. The gateway enables administrator access and starts the saved project after setup. Future boots restore normal operation without waiting for a browser.

## Updating

Choose **Settings → Firmware**. Compare the running version and build, select a trusted application file and click **Install and restart**. Confirm once with the vehicle parked and power stable. Save draft edits first. The update pauses Lua, CAN transmission and diagnostics, cancels in-flight work and stops preview. Allow the board to reboot and reconnect. Sign in again to check the running build. If the IP changes, use USB logs or the fallback network.

An authenticated admin may install custom, unsigned builds. A checksum detects accidental corruption but cannot establish who built the file. Firmware runs with access to the board's secrets and CAN controllers. Never install an untrusted file.

The upload must be an ESP-IDF **application** image for ESP32-S3, from 4,096 through 4,194,304 bytes with its SHA-256 trailer. The ESP app descriptor must have project name `t2can` and a version beginning `H784.1-` followed by a nonempty release name. This prefix declares the H784 hardware, three-slot layout and v2 storage contract. A compatible build must preserve the layout, identity format and data schemas, implement first-boot checks and maintain rollback history. The device cannot prove custom code honors these contracts. Bootloaders, merged backups and the stock bench-test image are unsuitable.

Use **Restore previous** to select the earlier confirmed build without uploading again. This becomes available after the first successful update. Restoring firmware keeps the current Wi-Fi, administrator, CAN configuration and projects. Roll back Lua projects separately. If the new firmware cannot start normally, [ESP-IDF rollback](https://docs.espressif.com/projects/esp-idf/en/v6.0.2/esp32s3/api-reference/system/ota.html) can return to the last good image on the next boot. It cannot protect against a faulty application after it has already confirmed itself, or against malicious firmware.

## HTTPS API

All endpoints are relative to `/api/v1`. Use JSON bodies except for the binary upload. Pass `Authorization: Bearer <token>` after login. The [Python client](../tools/update.py) pins the certificate and prompts for the password without saving it.

| Method and path | Contract |
| --- | --- |
| `GET /setup` | Public. Returns `{"setup_required":true}` or false. |
| `POST /setup` | Public while unclaimed. Submit matching `password` and `confirm` strings, 12–128 bytes. Success is 201. Existing account returns 409. No token is issued. |
| `POST /login` | Submit `password` and use the returned token until logout, expiry or restart. |
| `GET /firmware` | Authenticated. Returns `running`, `previous`, `pending`, `phase`, `operation`, `last_result`, `received`, `total` and `max_bytes`. Each image has a slot, version and build ID. Missing images are null. |
| `POST /firmware` | Authenticated. Send raw binary with `Content-Type: application/octet-stream` and an exact Content-Length. Upload progress counts received bytes. |
| `POST /firmware/rollback` | Authenticated. Send `{"build":"<previous.build>"}` using the full build ID returned by the status endpoint. |

Both installation routes return HTTP 202 with `operation` and `target` after boot selection. They restart automatically. After reconnecting, log in, match the operation ID and running build and slot, then check for `installed` or `restored`. A return to the former firmware can report `reverted`. On a lost response check status before retrying. Do not equate 100% upload progress with installation.

Errors include 400 for malformed requests, 401 for missing authentication, 409 for conflicting work or a stale target, 413 for an oversized upload, 415 for the wrong content type and 422 for a rejected image. A failed transfer before selection leaves the running image selected. Monitor status over a second HTTPS connection during a transfer.

```powershell
# Replace ADDRESS with the device's current IP
python tools/update.py ADDRESS
python tools/update.py ADDRESS --install build/t2can.bin
python tools/update.py ADDRESS --rollback
```

## USB installation

The commissioned H784 has already been migrated. These instructions apply to a new board or the legacy single-application layout only. Routine upgrades use HTTPS. Never apply a legacy migration over an existing OTA installation.

1. Isolate the board, confirm its USB port and MAC and back up the entire 16 MiB flash. Verify the backup against the device before writing. Retain the current TLS files for a v1 migration. Ensure the new partitions do not overlap valuable data.
2. Run `tools/build.ps1`. In an exported ESP-IDF v6.0.2 prompt generate an identity for a blank board using `python tools/device.py --dir .local/BOARD`. For migration point `--dir` to the directory containing the existing matching `cert.pem` and `key.pem` and append `--migrate`. This prevents accidentally generating a replacement. Compare the fingerprint with the original certificate. Keep `identity.bin` and the private key local.
3. Verify the new OTA selection data is erased and the new update journal is empty. With the verified port and identity path substituted, install the bootloader, table, application, initial boot selection and identity in the same operation. The USB migration itself needs stable power.

```powershell
python -m esptool --chip esp32s3 --port PORT -b 460800 write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m 0x0 build/bootloader/bootloader.bin 0x8000 build/partition_table/partition-table.bin 0x10000 build/t2can.bin 0x530000 build/ota_data_initial.bin 0xd40000 .local/BOARD/identity.bin
```

4. Check USB logs for `confirmed usb_baseline`, both controllers and the expected TLS fingerprint. For a new board use `python tools/provision.py PORT --key` to retrieve the fallback key. Optional `--join SSID` prompts for station credentials before password setup. Use `--cert .local/BOARD/cert.pem` for subsequent CLI access.
5. On a failed migration, use USB to restore the complete, verified pre-migration backup of this same board. That will replace all later changes, including passwords and projects. A damaged configuration must be recovered explicitly. Never use a factory erase as a routine repair.

See [the partition table](../partitions.csv). The three application slots are 4 MiB each. The two ESP-IDF boot records select a boot target. A separate pair of checksummed NVS records tracks the previous confirmed image, so the updater can protect both it and the running image while writing the third slot. Per-device identity and saved projects are independent of these slots.
