# Xiaomi MiShare (HyperOS Share) Receiver — Porting Notes

Experimental fork-only capability. Source protocol implementation:
[Kingtous/esp32-multidrop](https://github.com/Kingtous/esp32-multidrop)
(`src/mi_share.cpp`, `src/mi_share_files.cpp`), which follows the Tandem
HyperOS PC-mode receiver (`tandem/mtapc.py`).

## Build

```bash
pio run -e waveshare_epaper_397_mishare_nightly
pio run -e waveshare_epaper_397_mishare_nightly -t upload --upload-port COMx
```

This is an **opt-in** environment derived from `waveshare_epaper_397_hardware`:
`custom_i18n_builtin_langs = en,zh-CN` narrows the built-in UI languages to free
flash for the BLE/HTTPS receiver inside the 6,553,600-byte (0x640000) app slot.
The standard `waveshare_epaper_397_nightly` image is unchanged.

## Usage (a book-transfer method, nothing else)

1. On the device: **File Transfer → MiShare Book Transfer**. This releases Wi-Fi
   and the BLE page-turner radio, starts continuous MiShare discovery, and returns
   Home so you can keep using the reader while waiting for a book. (USB serial
   `CMD:MISHARE` / `CMD:MISHARE_STOP` also work for debugging.)
2. On a Xiaomi/HyperOS phone, share an EPUB/TXT via **Mi Share / 小米互传** and
   select **MultiDrop**. The receiver automatically accepts the offer, derives the
   temporary 2.4 GHz hotspot password, joins it, and pulls the file over
   `https://<host>:9999/api/1.0/`.
3. Files are staged as `/.mishare-rx-*` on the SD root and renamed to
   `/<safe-name>` (with an 8-hex prefix only on collision) after a complete
   download and MD5 check — so they appear right in Browse Files / Library like
   any web-uploaded book.
4. Keep the microSD unmounted from USB while receiving (`Storage.usbDriveState()`
   is checked before starting a transfer).

## Port mapping (esp32-multidrop -> CrossMux)

| Reference project | CrossMux replacement |
|---|---|
| `BLEDevice` / `BLEScan` / `BLEAdvertisedDeviceCallbacks` (Bluedroid) | `NimBLEDevice` / `NimBLEScan` / `NimBLEScanCallbacks` (NimBLE-Arduino 2.5.1) |
| `BLEAdvertisementData` non-connectable adv | `NimBLEAdvertising::setConnectableMode(BLE_GAP_CONN_MODE_NON)` |
| `FsVolume` / `FsFile` / `StorageGuard` | `HalStorage` (`Storage`) / `HalFile` / `Storage::StorageLock` |
| `showScreen()` / `display.h` | `LOG_INF` / `LOG_ERR` (`Logging.h`) |
| `ProgressReporter` FreeRTOS task | Inline progress POST on a second TLS connection |
| `mbedtls_md5_*_ret` (IDF 4.4) | `mbedtls_md5_*` (IDF 5 / mbedTLS 3), with version macro |

Protocol constants (`0x038f` company ID, offer TLV parser, AES-128-CBC key/IV,
`/api/1.0/` endpoints, report state machine) are kept compatible.

## Known limits and verification status

- **Not compiled or hardware-tested yet.** Verify with the cloud build first;
  expect to iterate on NimBLE/sdkconfig or flash headroom.
- NimBLE must have `CONFIG_BT_NIMBLE_ROLE_OBSERVER` and
  `CONFIG_BT_NIMBLE_ROLE_BROADCASTER` enabled. The BLE page turner is stopped
  while MiShare discovery is active and stays off while Wi-Fi is up.
- `WiFiClientSecure::setInsecure()` is required by the phone's self-signed
  certificate; only connect to a targeted MiShare hotspot advertised by an
  offer addressed to this device.
- The desktop simulator uses BLE stubs and does not emulate MiShare radio or
  Wi-Fi STA joining; it can preview UI additions only.
- Upstream `SCOPE.md` freezes new external network connectors; this is a
  fork-only custom build, not a public Nightly/OTA target.

## Physical acceptance checklist

- [ ] Cloud build fits within the 6,553,600-byte app slot.
- [ ] `CMD:MISHARE` starts BLE adv/scan; phone shows **MultiDrop** in Mi Share.
- [ ] Offer is addressed to this device (`deviceId` matches), accept advert sent.
- [ ] 2.4 GHz phone hotspot found and joined (password derivation verified).
- [ ] `fileinfo` / `file` / `report` / `fileverify` / `taskcomplete` succeed.
- [ ] File appears on the SD root (Browse Files / Library) with matching MD5 and survives reboot.
- [ ] USB Drive ownership blocks receiving and BLE page turner resumes after exit.
- [ ] Sleep/deep-sleep cleans up Wi-Fi and BLE without hangs or OOM.
