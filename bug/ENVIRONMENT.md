# Reproduction environment

This file records the full environment used for the S31 VHCI / BTstack
error-path reproduction. All paths below are from the reproducing workstation.

## 1. Host

- OS: Ubuntu 26.04 LTS (`PRETTY_NAME="Ubuntu 26.04 LTS"`)
- Kernel: `Linux rh-ubuntu 7.0.0-48-generic #48-Ubuntu SMP PREEMPT_DYNAMIC x86_64`
- Git: 2.53.0
- System Python: 3.14.4
- Node.js: v20.20.2
- Rust: rustc 1.100.1, cargo 1.100.1
- Hardware serial ports used by the board:
  - Product CDC console: `/dev/serial/by-id/usb-USBPods_USBPods_S31_S31-1C2904D7A32D-if02`
    (USB VID:PID `cafe:7015`)
  - Debug USB Serial/JTAG: `/dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_1C:29:04:D7:A3:2C-if00`
    (USB VID:PID `303a:1001`)

`bug/vhci_repro.py` discovers both ports by these `/dev/serial/by-id` glob patterns.
The WebUI was stopped while running the script because both use the product CDC port.

## 2. Build toolchain

- ESP-IDF: v6.1.1, installed at `/home/rh/.espressif/v6.1.1/esp-idf`
  - Git commit: `051e4c4eb20346e043cdd47bc388fde75ff8af63`
- Environment script: `source user/tools/env/env_idf.sh`
  - `IDF_TOOLS_PATH=/home/rh/.espressif/tools`
  - `IDF_PYTHON_ENV_PATH=/home/rh/.espressif/tools/python/v6.1.1/venv`
  - `ESP_IDF_VERSION=6.1`, `IDF_VERSION=6.1.1`
- Compiler: `riscv32-esp-elf-gcc (crosstool-NG esp-15.2.0_20251204) 15.2.0`
- CMake: 4.0.3
- Ninja: 1.12.1
- esptool: 5.7.0
- Build commands:

```sh
cd /home/rh/AAA/ESP32/usbpods_s31
source user/tools/env/env_idf.sh
idf.py build
idf.py -p /dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit-1C:29:04:D7:A3:2C-if00 flash
```

## 3. Target board and configuration

- Module: ESP32-S31-WROOM-3, profile `N16R32`
  - Flash: 16 MB
  - PSRAM: 32 MB, octal, 200 MHz
  - CPU: dual-core RISC-V, 320 MHz
  - FreeRTOS tick: 1000 Hz
- Hardware profile file (`user/config/hw_profile.json`):
  `{"schema":1,"chip":"esp32s31","profile":"N16R32","flash_mb":16,"psram_mb":32,"psram_mode":"oct","detected_by":"user profile"}`
- Relevant `sdkconfig` values:

```text
CONFIG_IDF_TARGET="esp32s31"
CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y
CONFIG_ESPTOOLPY_FLASHSIZE="16MB"
CONFIG_BT_CTRL_BR_EDR_ACLU_TX_BUF_NB=10
CONFIG_BT_CONTROLLER_ONLY=y
CONFIG_BT_CONTROLLER_ENABLED=y
CONFIG_SPIRAM=y
CONFIG_SPIRAM_MODE_OCT=y
CONFIG_SPIRAM_SPEED_200M=y
CONFIG_SPIRAM_SPEED=200
CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=16384
CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_320=y
CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ=320
CONFIG_FREERTOS_HZ=1000
```

- Headset used during the reproduction run:
  - Slot 1: AirPods Pro (AAC-ELD, 48 kHz / 16-bit / 256 kbps, 33-34 packets/s)
  - A2DP stream was active (`stream=1`), with PCM/silence pump packets flowing.
  - Earlier tests on this board also used MOONDROP MIRAGE (LHDC 96k/24 1000)
    and WF-1000XM4 (LDAC 96k/24 990), but the A/B logs in `bug/results/`
    are from the slot-1 AAC-ELD session.

## 4. Firmware and source baseline

- Repository: `Rh-i/usbpods_s31`
- Release baseline: `v1.0.9` at commit
  `354382f4c9a9fa5b874e870661922d056bea36d6`
- Release asset `usbpods_s31.bin`:
  - size: 1,462,592 bytes (`0x165140`)
  - SHA-256: `ede576a3dfb6cfbfeeb3f1dfe817039d3ea04760ae9a1069234adfe11e17b65a`
- Bug branch: `bug` (this folder). The first reproduction commit was
  `951cb0806d3132364cf9db99c55b6b5f24517d06`; this documentation/artifact
  layout is committed on top of it.
- Bug-branch source instrumentation (do not merge into `main`):
  - `user/src/device/bt/hci_transport_esp32_vhci_s31.c`:
    boot probe before/after controller enable, ACL failure injection
    (`vhcifail`), counters (`vhcistat`).
  - `user/src/usbpods_console/console_cmd_core.c`:
    console commands `vhcifail`, `vhcistat`, `bterrortest`.
  - `user/src/device/bt/btstack_avdtp_source.c`,
    `a2dp_command.c`, `a2dp_internal.h`, `a2dp_engine.h`:
    `bterrortest` command running on the BTstack main thread.

## 5. BTstack baseline

- Submodule path: `user/third_party/btstack`
- Submodule branch: `usbpods-s31-v1.8.3-fixes`
- Base upstream tag: `v1.8.3` at `51e11ce` (`Merge branch 'develop'`)
- Current backport commit: `b3901766829f44bfd4873d059460bb9f56497c1a`
  (`avdtp_source: backport error-path fixes for USBPods S31`)
- Upstream PR: <https://github.com/bluekitchen/btstack/pull/777>
  - PR commits:
    - `hci: roll back ACL credit and fragment state on transport error`
    - `l2cap: release prepared packet buffer on send errors`
    - `avdtp_source: fix media send error handling and RTP sequencing`
    - `tests: cover HCI/L2CAP/AVDTP source error paths`
- Reproduction patches in `bug/patches/`:
  - `btstack_bug_baseline.patch` (reverts the PR #777 error-path behavior
    in `hci.c`, `l2cap.c`, `avdtp_source.c` and adds visible `printf`
    diagnostics; apply to clean `b390176`)
  - `btstack_fixed_debug.patch` (keeps the fixes, adds the same diagnostics;
    apply to clean `b390176`)
- Apply `bug/patches/*.patch` from the repository root with:

```sh
git -C user/third_party/btstack checkout -- src/hci.c src/l2cap.c src/classic/avdtp_source.c
git -C user/third_party/btstack apply "$PWD/bug/patches/btstack_bug_baseline.patch"
# or btstack_fixed_debug.patch
```

After testing, restore the submodule with:

```sh
git -C user/third_party/btstack checkout -- src/hci.c src/l2cap.c src/classic/avdtp_source.c
```

## 6. ESP-IDF S31 VHCI reference

- Source file:
  `/home/rh/.espressif/v6.1.1/esp-idf/components/bt/porting_btdm/transport/driver/vhci/hci_driver_standard.c`
  (functions `esp_vhci_host_register_callback`,
  `esp_vhci_host_send_packet`, `esp_vhci_host_check_send_available`).
- API declarations:
  `/home/rh/.espressif/v6.1.1/esp-idf/components/bt/include/esp32s31/include/esp_bt.h`
  - `bool esp_vhci_host_check_send_available(void);`
  - `void esp_vhci_host_send_packet(uint8_t *data, uint16_t len);`
- Relevant implementation:

```c
esp_err_t esp_vhci_host_register_callback(const esp_vhci_host_callback_t *callback)
{
    if (esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_ENABLED) {
        return ESP_FAIL;
    }
    s_hci_driver_vhci_env.host_recv_cb = callback;
    return ESP_OK;
}

void esp_vhci_host_send_packet(uint8_t *data, uint16_t len)
{
    if (esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_ENABLED) {
        return;
    }
    hci_driver_vhci_tx(data[0], data, len, HCI_DRIVER_DIR_H2C);
}

bool esp_vhci_host_check_send_available(void)
{
    if (esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_ENABLED) {
        return false;
    }
    return true;
}
```

- Disassembly of the linked release ELF (`build/usbpods_s31.elf`) confirms:
  - `esp_vhci_host_send_packet` returns early unless controller status == 2
    (`ENABLED`); it has no error return value.
  - `esp_vhci_host_check_send_available` returns `(status - 2) == 0`, i.e.
    `status == ESP_BT_CONTROLLER_STATUS_ENABLED`.

## 7. Reproduction artifacts

```text
bug/
  README.md                              # findings, method, attribution
  ENVIRONMENT.md                         # this file
  vhci_repro.py                          # automated console + debug-log capture
  patches/
    btstack_bug_baseline.patch           # unpatched PR #777 error paths
    btstack_fixed_debug.patch            # fixed backport + diagnostic printf
  results/
    bug_baseline.log                     # unpatched A/B log
    fixed.log                            # fixed A/B log
```

The WebUI (version 1.0.9) is not used by the script; stop it before running if
it is holding the product CDC port, then restart it afterward.
