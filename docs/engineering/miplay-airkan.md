# MiPlay Music Receiver & AirKan Remote Integration

This document describes the incremental MiPlay (phone screen-mirror / audio casting receiver) and AirKan (Wi-Fi page-turn / remote control) features added alongside MiShare.

## Source & licensing

- MiPlay protocol behavior: ported from `MYHealer/esp-miply-1.85touch` (`esp_miplay-1.85c/components/miplay/miplay.c`), adapted to CrossMux's `Activity` / `ActivityManager` architecture and task ownership rules.
- AirKan protocol: `MYHealer/airkan-sdk` (Apache-2.0, `lib/AirKanSdk/LICENSE`), using pure Wi-Fi TCP ports 6095 (HTTP auth) and 6091 (key channel) — no BLE radio usage.
- AAC decoder: Helix AAC from `earlephilhower/ESP8266Audio` (`lib/MiPlay/src/helix/`, see `LICENSE.ESP8266Audio` and upstream Helix license terms). `-DUSE_DEFAULT_STDLIB` is set in `lib/MiPlay/library.json` so standard C `<stdlib.h>` / `<stdio.h>` are used instead of vendor `hlxclib`.

## Build isolation

Both features are compiled **only** when explicitly enabled:

- `waveshare_epaper_397_mishare_nightly` and `simulator_mishare` set `CROSSMUX_CAP_MIPLAY=1` and `CROSSMUX_CAP_AIRKAN=1`.
- Default `waveshare_epaper_397_nightly` does not define these macros and does not expose the MiPlay entry or link MiPlay/AirKan code. `AppId::MiPlay = 18` is unconditionally reserved so app bitmasks do not shift between builds.

## User experience

- **Entry**: Home / launcher `Apps` tab -> **MiPlay**.
- Opening MiPlay automatically joins the last used (or first saved) home Wi-Fi STA network; if none is reachable within 20 s, the system Wi-Fi picker opens. When MiShare hotspot transfer is active, MiPlay refuses to start and shows a hint instead.
- **Playback interface** (modeled after the original speaker's LVGL player in `lvgl_port_ui.c`):
  - Static album cover (HTTP/HTTPS JPEG or PNG `coverUrl` downloaded in a worker task and converted to a 1-bit dithered BMP on SD via `JpegToBmpConverter`/`PngToBmpConverter`) or a static vinyl fallback disc; static tonearm overlay whose angle changes only between `Playing` and `Paused/Stopped`. **No cover rotation or animation** (e-ink friendly).
  - Centered song title (`NOTOSANS_18` bold) + artist/album line.
  - Progress bar with left current time and right total duration (refreshed on a 5 s position bucket, minimum 900 ms between ordinary refreshes).
  - Large inverted Play/Pause button flanked by Prev / Next buttons (all touchable).
  - Volume bar with `-` / `+` touch buttons and on/off touch buttons for MiPlay and AirKan.
- **Physical shortcuts** (important: `BoardConfig` for `WAVESHARE_EPAPER_397` sets `NO_TOUCH`, so hardware and simulator run button-only): Confirm = play/pause (or start receiver when stopped), Left/Right = previous/next track, Up/Down or PageForward/PageBack = volume +5/-5, Back = return to `Apps` **without stopping playback**.
- **Long-press shortcuts** (700 ms; `wasLongPressed` suppresses the release edge so short-press never double-fires): long `Confirm` = cycle music sleep timer (Off -> 15 -> 30 -> 45 -> 60 min), long `Up` = AirKan ON/OFF, long `Down` = start/stop MiPlay receiver.

### Borrowed from other e-ink reader systems

- **PocketBook / Boox read-and-listen**: music controls live inside the existing reader UI so you never leave the book to control audio. When MiPlay is running in the background (`miplay::running()`), both the classic reader menu (`EpubReaderMenuActivity`) and the touch More overlay (`EpubReaderActivity`) gain four in-place rows: Play/Pause (live state value), Previous, Next, Volume (0..100% popup in 20% steps), . Like `NIGHT_MODE` / `FRONTLIGHT`, they never close the menu or turn the page; `MenuAction` values are appended at the enum tail and `MAX_MENU_ITEMS` is raised 19 -> 25.
- **KOReader UIManager + CrossMux `ReaderRefresh.h` refresh budget**: no cover rotation or looping animations. MiPlay playback redraws use `FAST_REFRESH` for small deltas (progress 5s buckets, volume, toggles), and promote to `HALF_REFRESH` (the same cleaning waveform CrossMux's reader uses) on track/cover changes, fresh playback start, first entry, and every 12 fast refreshes. This prevents dithered cover ghosting and accumulated gray floor without flashing on every progress tick.

- **Background listening**: leaving `MiPlayActivity` keeps music and AirKan running. While `miplay::isPlaying()` is true, `main.cpp` blocks both automatic deep sleep and idle CPU frequency downscaling. Deep sleep or explicit MiShare start cleanly stops MiPlay and AirKan first.
- **Mutual exclusion**: MiShare uses its own softAP + BLE discovery and takes exclusive ownership of Wi-Fi/BLE radios. Starting MiShare stops MiPlay/AirKan; starting MiPlay/AirKan via Wi-Fi STA stops BLE page-turner radio through `NetworkStartup::setMode(renderer, WIFI_STA)`.
- **Sound feedback coexistence**: `HalAudioOutput::musicActive` suppresses `SoundFeedback` key beeps and shutdown power-cut while music PCM streaming is active.

## Audio path & hardware ceiling

RTP -> MPEG-TS (`PID 0x1100`) -> PES (`00 00 01 C0`) -> AES-128-CBC decrypt of first 256 B with task-persistent `pesIv` / remaining counter across TS packets and RTP datagrams -> 64 KiB PSRAM AAC elementary stream buffer -> ADTS frame sync + Helix `AACDecode` -> mono mixdown -> continuous-phase Q32 linear resampling to 16 kHz -> 96 KiB PSRAM PCM ring -> `HalAudioOutput` (ES8311 + NS4150B).

**Audio quality limit**: On the Waveshare ESP32-S3 ePaper 3.97" board, the ES8311 MCLK / I2S clock tree and `HalAudioOutput` PCM path run at **16 kHz** (single channel after mono mixdown). Higher-rate phone audio (44.1/48 kHz stereo AAC) is resampled down to 16 kHz mono, so effective audio bandwidth tops out around 8 kHz — comparable to clear voice / casual music listening, not Hi-Fi stereo. This is a board audio-clock constraint, not a network or codec limitation.

## MiPlay protocol summary

- Discovery: mDNS `_mi-connect._udp` (port 56666, TV AppData type byte `0x03`) and `_lyra-mdns._udp` (port 5353), plus UDP 5355 multicast response for `_miplay_lan._tcp`.
- Control: TCP listener on port 8899, 9-byte big-endian framing (`0x24`, cmd, seq, payload len).
- Security: SafetyData AES-128-CBC framing with key derived from local/peer IP:port digit mapping (`0-9` -> `a-j`) MD5 hex; challenge / SafetyAuth `0x1402` -> deferred `0x1403` ack with `authMsgAck` HMAC verification; encrypted auto-seq from 8.
- After auth, empty `mediaInfoEx` (`0x0022`) is pushed so the phone enables skip / reverse control.
- Streaming: RTSP client back to phone `wfd://` host:port (default 8554) with `mirrorAuthKey` HMAC `OPTIONS`, self-`OPTIONS`, `GET_PARAMETER` (opens image + multi TCP channels, drains image channel in its own task, advertises `wfd_content_SP_protection`), `SETUP` (`MultiPort`), `PLAY`, then keepalive `GET_PARAMETER` loop. `TEARDOWN` or media failure only bumps `s_mediaGen` and schedules RTSP re-negotiation; it does not kill the whole MiPlay service.
- Concurrency rule: every socket is closed **only by the task that owns it**; all encrypted sends, IV state, notify sequence counters and shared encode buffers are serialized by `s_sendMutex`; task liveness counter `s_tasksAlive` is incremented before `xTaskCreatePinnedToCore` and decremented by the task itself right before `vTaskDelete`.

## AirKan key mapping

| Phone / remote key | Action in CrossMux |
| --- | --- |
| `UP` (19) / `LEFT` (21) | Previous page (`remoteTurn(false, false)`) |
| `DOWN` (20) / `RIGHT` (22) | Next page (`remoteTurn(true, false)`) |
| `DPAD_CENTER` (23) / `ENTER` (66) | Confirm click (`remoteClick(Confirm)`) |
| `VOL_UP` (24) / `VOL_DOWN` (25) | MiPlay volume +5 / -5 |
| `POWER` (26) | Safe Back (`remoteClick(Back)`) |

Keys are received on the AirKan network tasks, pushed to a FreeRTOS queue, and drained (up to 8 per tick) on the Arduino main loop through `ActivityManager::remoteTurn` / `remoteClick`. Outside a reader context `remoteTurn` safely returns false without touching UI. Because AirKan runs on Wi-Fi, **AirKan page turning and background MiPlay music work at the same time**.

## Serial commands (USB serial line protocol)

- `CMD:MIPLAY` — stop MiShare if active, join saved Wi-Fi (async), then start MiPlay.
- `CMD:MIPLAY_STOP` — stop MiPlay receiver and audio output.
- `CMD:AIRKAN` — start AirKan Wi-Fi remote (joins saved Wi-Fi if needed).
- `CMD:AIRKAN_STOP` — stop AirKan servers.

## Real-device verification checklist (not yet hardware-tested)

1. HyperOS / MIUI Control Center -> Cast / MiShare -> audio or screen casting discovers `CrossMux(...)`.
2. SafetyAuth handshake completes (watch serial logs for `0x1402`/`0x1403` and HMAC errors) and phone shows connected receiver with working play/pause/skip/volume.
3. RTSP negotiation (OPTIONS / GET_PARAMETER / SETUP / PLAY) succeeds, PES IV extraction and AES-CBC chain decrypt produce clean ADTS frames, and actual ES8311 audio quality / lip-sync / jitter at 16 kHz mono.
4. AirKan discovery and HTTP auth on port 6095 + persistent key link on 6091 with the intended phone / remote model, including version handshake (`airkan_is_controlable`).

## Player UI & casting lifecycle redesign (2026-12-24 round 2)

- **Clean player UI (no ON/OFF switch boxes)**: framed square album art (Gray2 + 4x4 Bayer halftone), play-state dot and text, centered track/artist, slim progress scrubber, vector `|◀` / big circle play-pause / `▶|` transport row, and a compact volume row (`音量 [-] bar [+] %`). Bottom has two thin-bordered text entries: `睡眠定时` (opens `OptionPopup` preset picker) and `播放设置` (opens `OptionPopup` holding MiPlay receiver and AirKan toggles off the main face).
- **Physical keys on player**: Confirm short = play/pause (start receiver if stopped), Left/Right = prev/next track, Up/Down = volume ±5 (logical Up/Down only, avoiding `PageBack`/`PageForward` aliasing on `PREV_NEXT` side layout). Long Confirm (700 ms) = Sleep timer picker popup; long Down = Playback settings popup. `Back` pops the activity stack back to the previous screen.
- **Push stack lifecycle**: `goToMiPlay()` and auto-open use `ActivityManager::pushMiPlay()` (`pushActivity`) rather than `replaceActivityWith`, so the underlying reader activity is never destroyed (`onExit` is not called on push). Popping returns to the exact in-memory `EpubReaderActivity` page and reading position with zero reflow.
- **Cast auto-open / auto-exit (`main.cpp` `handleMiPlayCastAutomation`)**: when external casting becomes active (`running && connected && (mediaActive || state==Playing)`), after 600 ms metadata settle MiPlay is auto-pushed unless suppressed. When cast session drops, after a 2.5 s reconnect grace it pops back to the previous page (only if it auto-pushed and is still in front). Manual `Back` suppresses auto-open for the remainder of that cast session while music continues; suppression resets once cast ends so the next cast session auto-opens again.
- **AirKan context routing (`AirKanKeyRouter.h`)**: on `"MiPlay"` screen AirKan keys control music (`UP`/`LEFT` prev track, `DOWN`/`RIGHT` next track, OK play/pause, `VOL` volume, `MENU` sleep timer popup, `POWER` back to previous screen). In reading/other screens AirKan keys drive reading (`UP`/`LEFT`/`VOL_UP` prev page, `DOWN`/`RIGHT`/`VOL_DOWN` next page, OK Confirm, `MENU` reader menu, `POWER` Back). AirKan preference defaults to `enabled=true` on `CROSSMUX_CAP_AIRKAN` builds (NVS still respected once changed).
- **Responsiveness balance**: `net::enqueueReceiverControl` pushes reverse-control commands onto a FreeRTOS queue drained by a dedicated `miplay_ctrl` worker task (never blocking the UI loop on `s_sendMutex` / TCP up to 2 s). Consecutive volume updates coalesce to the latest value; track skips apply immediate local progress reset and a 250 ms same-direction `TrackSkipDebouncer` to suppress bounce while allowing fast deliberate skips and direction reversals.

## Pure player UI (current, replaces timer/switch-box experiments)

- **Sleep timer feature removed entirely** (core deadline/pause logic, `MiPlayTimerUi.h`, reader menu timer row, player timer button, and i18n keys `STR_MIPLAY_TIMER` / `STR_MIPLAY_SLEEP_TIMER` are all gone). `MiPlayVolumeUi.h` now holds only the volume picker and play-state label helpers.
- **Player screen** is a clean PocketBook/Boox-style music face: no header title banner, no "MiPlay 播放中" status line, no switch boxes, no timer entry. It shows: square cover (Gray2 + 4x4 Bayer halftone, or minimal line-art vinyl), bold track title + artist/album, thin progress bar with elapsed/total times, pure-icon transport row (`|◀` / circle play-pause / `▶|` without square borders), slim volume slider row, and native CrossMux button hints. Only a small three-dot overflow mark sits in the top-right corner.
- **Playback settings popup** (`播放设置`) holds the MiPlay receiver and AirKan switches off the main face. Opened via long `Confirm` (700 ms), small three-dot touch target (touch builds), or AirKan `MENU` key on the music screen.
