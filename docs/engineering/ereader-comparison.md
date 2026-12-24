# Open-source e-ink reader projects: comparison and cross-pollination

This document records a cross-project comparison against `MYHealer/crossmux` on branch `feat/mishare` (which already integrates MiShare book reception, MiPlay network music, and the AirKan Wi-Fi remote on the Waveshare ESP32-S3 ePaper 3.97 board).

## Projects examined

| Project | Target / stack | Strengths | Weaknesses / scope limits |
| --- | --- | --- | --- |
| **CrossPoint Reader (upstream)** `crosspoint-reader/crosspoint-reader` | ESP32-C3 / S3 e-readers, Arduino/pioarduino | Focused reading engine (CJK ruby, footnotes, hyphenation, Focus Reading); SD font caching and `.cpfont` fonts so 380 KB RAM C3 devices run EPUB well; OPDS, Calibre Wireless, WebDAV, USB MSC, KOReader Sync; explicit `SCOPE.md` keeps codebase clean. | Intentionally "does one thing well": no network music casting or audio player ecosystem; remote input mainly tied to BLE page-turner profile. |
| **CrossPoint forks**: CrossInk, Inx, Papyrix | CrossPoint derivatives | CrossInk: Focus Reading (word-stem bolding) + reading stats / stats sleep screen; Inx: tabbed navigation (CrossMux already adopted Inx-style tabs) + per-book settings; Papyrix: FB2/Markdown, custom SD themes. | Single-maintainer forks with narrower maintenance/testing coverage; still audio-free. |
| **AJie** (`xyc0677/ajie-firmware`) | Read Pico 4.7" 16-gray epdiy board, ESP-IDF | Rich typography saved per-book (hanging punctuation, vertical text, OpenCC); page footer with remaining time; per-app touch zones; dual OTA with auto-rollback; WeChat Read / WebDAV / OPDS. | Board-locked to Read Pico; no speaker/music playback. (Its warning against merged `0x0` factory images is specific to its own custom NVS/library partitions — CrossMux's `partitions.csv` keeps `firmware.factory.bin` valid.) |
| **KOReader** | Kindle / Kobo / PocketBook / Android (Lua + C/C++ on Linux) | Gold-standard e-ink refresh scheduler (`UIManager:setDirty` region merging, `partial`/`ui`/`fast` modes with periodic promotion to full cleaning waveforms); KOSync multi-device progress sync; deep gesture/key remapping and plugin ecosystem. | Requires full Linux userspace and huge RAM/Flash; cannot run on bare ESP32-S3. |
| **墨芯 (`flystar233/moxin`)** | ESP32-S3 N16R8 + SSD1677 800x480 + I2S amp (very close hardware relative!) | Extreme power discipline: on-demand Wi-Fi (only connects for NTP/transfer/TTS/OTA), light sleep between page turns keeping PSRAM prefetch (~0.9 mA avg reading current, ~55 uA deep sleep); Edge-TTS cloud reading; OTA trial confirmation and rollback. | 3 side buttons, no touch; narrow book-format scope; cloud TTS needs network round-trips per sentence (unlike MiPlay where the phone decodes/pushes AAC directly). |
| **ESP32-S3-EPaper-Player (`qinwenshi`)** | Waveshare ePaper 1.54" + ES8311 MP3 player | Strict task separation: Core 0 cover decode/ID3 `.meta` pre-scan cache, Core 1 `audio.loop()` never blocked; NVS resume every 3 s; LRC lyrics; offline voice commands (ESP-SR). | Local SD MP3 playback only; fixed 4 MB app partition; no book reader or casting protocol. |
| **CrossMux (this repo, baseline)** | Multi-board fork of CrossPoint (`inx` tabs, plugins, WeRead, theme engine) | Already combines Inx tab UI, OPDS/Calibre/WebDAV/USB MSC/KOSync, plugins, reading stats, achievements, BLE page turner with customizable key bindings and transient status-bar `linkNote`. | New MiPlay/AirKan additions initially sat slightly apart from native reader idioms (separate remote dispatch, hardcoded keys without MENU, no link status note, pure linear resampling). |

## What we borrowed and implemented here

1. **Unified semantic remote delivery (CrossPoint / BLE page-turner model)**
   - Extracted `pageturner::deliver(bleturner::Action)` from `src/main.cpp` into shared header `src/services/RemoteActionDispatch.h`.
   - Both BLE remotes and the Wi-Fi AirKan remote now dispatch through the exact same `remote_action::deliver(...)` switch, inheriting `ActivityManager`'s foreground reader checks, render-lock/page-rendered gates (`remoteTurnAccepted`), and `remoteShortcut` handling.
   - Wired the previously ignored `AIRKAN_KEY_MENU` (keycode 82) to `bleturner::Action::ReaderMenu`. Pressing Menu on an AirKan remote opens the reader menu or toolbar overlay (user setting dependent), where the MiPlay playback/volume/sleep-timer rows are available while music is running. Combined with existing D-pad (`remoteClick` fallback inside menus) and OK/Confirm, the remote can now open the menu, navigate to music rows, and toggle play or set a sleep timer without touching the device.

2. **AirKan status-bar link note (BLE `LinkNoteTitle` zero-periodic-refresh philosophy)**
   - Added `airkan_remote::LinkNote` (`None` / `Listening` / `Linked`) tracked on the main loop in `airkan_remote::loop()` and `acknowledgeLinkNote()`.
   - New `AirKanNoteTitle` helper mirrors `LinkNoteTitle`: the note temporarily occupies the status bar title slot ("AirKan: 遥控器已连接" / "AirKan: 监听中") when AirKan connects or starts listening, yields to Bluetooth/auto-turn notes and hidden-title settings, and **gives the title back on the next page turn**. It piggybacks on page-turn repaints (with a one-shot debounced repaint only when the note changes, never periodic polling).

3. **Anti-aliasing low-pass before 16 kHz resampling (audiophile player engineering)**
   - Previously, 44.1/48 kHz AAC was downmixed to mono and linearly interpolated to 16 kHz directly. Linear interpolation without a pre-decimation low-pass folds energy above 8 kHz (Nyquist at 16 kHz) back into the audible band as aliasing grit.
   - Added two cascaded 1-pole IIR low-pass filters at `fc ~ 8 kHz` (`alpha = 1 / (1 + rate / 50000)`, `2*pi*fc ~ 50000`) applied per mono sample before interpolation. DC/low-band gain remains ~1.0, while out-of-band energy above 8 kHz is strongly attenuated (~13-15 dB at 12 kHz, ~16-17 dB at 16 kHz), making 16 kHz single-speaker playback cleaner and less harsh. Filter state resets cleanly on pause/resume, AAC overflow resync, or sample-rate change.

## Items deliberately NOT borrowed

- **ESP-SR offline voice wake/command (EPaper-Player)**: needs a dedicated ~3 MB `model` SPIFFS partition and continuous ADC/mic I2S path; does not fit the remaining ~0.5 MB app budget or conflict-free MiPlay audio path.
- **CrossInk Focus Reading / Bionic word-stem bolding**: modifies the CJK/Latin line-layout engine and risks pagination/cache regressions in CrossMux's reader; higher risk than benefit for this branch.
- **墨芯 light-sleep-between-pages while streaming**: incompatible with continuous 16 kHz PCM I2S streaming; our existing `miPlayAudioActive()` guard (block deep sleep and CPU downclock while playing, release both as soon as music pauses or the sleep timer fires) is the safer equivalent on CrossMux.
- **AJie dual-OTA partition relayout / custom merged-image restrictions**: CrossMux's `partitions.csv` is unchanged, so standard `app0` (`0x10000`, size `0x640000`) and `firmware.factory.bin` flashing continue to work as documented.
