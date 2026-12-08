> 本文件与仓库根 README 同步；更详细的历史设计见 docs/ 下其他文件。

# USBPods S31

ESP32-S31 USB Bluetooth audio adapter: the PC sees a USB UAC2 sound card and
the firmware transmits A2DP to one headset at a time.

- ESP32-S31-WROOM-3 (dual-core RISC-V, USB HS, 16 MB PSRAM / 32 MB Flash)
- BTstack A2DP Source over BR/EDR
- SBC, AAC-LC, Apple AAC-ELD, LDAC 330/660/990, LHDC V5 256/400/500/900/1000
- 4 pairing slots; per-slot codec / LDAC quality / LHDC bitrate / TX power
- Linux curses TUI with Chinese UI, scanning, pairing and per-slot settings
- USB composite: UAC2 + CDC console + HID consumer keys
- No S31 resampling / bit-depth conversion; the host is asked to switch format
- Encoder tasks run on CPU1; BTstack/controller/USB/business tasks run on CPU0

This is a port of a personal RP2350 A2DP-source project to the ESP32-S31. The
RP2350 implementation is reference material only; this repository contains the
S31 firmware and does not build or ship RP2350 code.

## Build

Install ESP-IDF 6.1.x and the managed components, then:

```sh
export IDF_PATH=/path/to/esp-idf
. "$IDF_PATH/export.sh"
idf.py build
idf.py -p /dev/ttyACM0 flash
```

`env_idf.example.sh` is a portable environment helper. A local `env_idf.sh`
can be used for a machine-specific EIM install; it is intentionally ignored.

The debug port (`303a:1001`) is USB Serial/JTAG. The product USB
(`cafe:7015`) carries UAC2/CDC/HID.

## TUI

```sh
python3 tools/usbpods_tui/usbpods_tui.py          # auto-detect cafe:7015
python3 tools/usbpods_tui/usbpods_tui.py --list
```

Keys: arrows navigate, Tab opens codec/TX, Enter pairs/selects, `g` connects,
`s` scans, `d` disconnects, `f` forgets, `r` renames, `+`/`-` adjusts AVRCP
volume, `h` help, `q` quits.

## Layout

```text
code/      original firmware code + custom IDF components + third-party sources
docs/      design, bring-up, codec and hardware notes
main/      ESP-IDF entry component
tools/     Linux TUI and canary projects
managed_components/  component-manager output (not committed)
```

See `docs/README.md` and `docs/目录结构说明.md` for details.

## Status and limitations

- LHDC 192k/1000 is supported but the encoder occupies about 95% of one core;
  this is a hardware/codec limit.
- I2S + UART mode is a future backend. The mode selector and NVS persistence
  exist, but the I2S/UART driver and the P4 format-negotiation protocol are not
  implemented yet (`MODE usb i2s_available=0`).
- Display support is future work.
- Modes: USB composite and I2S+UART are mutually exclusive by design.
- The console has a small command queue for BTstack main-thread operations;
  multi-field settings writes are protected by settings locks.

## Acknowledgments and license

This firmware is a port and derivative of the personal project
[wasdwasd0105/USBPods-Pico2W](https://github.com/wasdwasd0105/USBPods-Pico2W).
The upstream project and its GPL-3.0 licensing are acknowledged here.

The firmware source is distributed under **GPL-3.0-only** plus the upstream
GPLv3 section 7 link exception for BTstack, FDK AAC, LDAC/LHDC and TinyUSB.
See `LICENSE` and `LICENSE-EXCEPTIONS.md`. The exception does not change the
third-party terms.

Third-party components have their own terms; see
`THIRD_PARTY_NOTICES.md` and `LICENSES/`. In particular:

- BTstack clause 4 restricts use to personal/non-commercial purposes; a
  commercial product needs a BlueKitchen commercial license.
- FDK AAC has source-redistribution conditions and separate AAC patent
  licensing.
- LDAC/LHDC codec patent licensing is separate from the Apache-2.0 source
  licenses.

This is a personal project. Any commercial distribution still requires the
third-party licenses listed above, including a BlueKitchen BTstack license.
