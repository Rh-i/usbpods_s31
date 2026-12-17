# ESP32-S31 VHCI / BTstack error-path reproduction

- Branch: `bug` (reproduction branch; do not merge into `main`)
- Baseline: `v1.0.9` (`354382f4c9a9fa5b874e870661922d056bea36d6`)
- Target: ESP32-S31-WROOM-3 (N16R32)
- ESP-IDF: `v6.1.1` (commit `051e4c4eb20346e043cdd47bc388fde75ff8af63`)
- BTstack submodule: `b390176` (v1.8.3 `51e11ce` + PR #777 backport)
- Full environment and hashes: [ENVIRONMENT.md](ENVIRONMENT.md)

Transparency note: this reproduction branch, its scripts, logs, and documentation
were prepared with AI assistance. All firmware builds, flashing, device runs, and
A/B measurements were executed and checked by the project author.

## Summary

1. **`esp_vhci_host_send_packet()` does not return an error.** On ESP-IDF 6.1.1
   for ESP32-S31 it returns `void`; when the controller is not
   `ESP_BT_CONTROLLER_STATUS_ENABLED`, it returns early and silently drops the
   packet.
2. **The `-1` mentioned in the PR came from our custom transport.**
   `transport_send_packet()` returned `-1` when
   `esp_vhci_host_check_send_available()` was false. That is our own guard,
   not an Espressif API error.
3. **The error path is real, but it is synthetic in this reproduction.** The
   normal boot flow enables the controller before BTstack sends; we did not
   observe `check_send_available() == false` naturally during steady state.
   The condition was made observable with a boot probe and a console fault
   injection (`vhcifail`).
4. **Once a transport error is returned, unpatched BTstack corrupts state:**
   - HCI ACL: `num_packets_sent` and ACL fragmentation state are not rolled
     back; after 10 failed sends (`acl_packets_total_num == 10`), TX stops
     permanently and does not recover after clearing the injection.
   - L2CAP prepared-send error paths leak the reserved outgoing packet buffer.
   - AVDTP source returns success for a missing endpoint/media CID and advances
     the RTP sequence number before L2CAP send success.
5. **The PR #777 backport fixes the reproduced HCI/L2CAP/AVDTP error paths.**
   With 20 injected ACL failures, the fixed build keeps streaming at
   33-34 packets/s with `push_drops=0`; the baseline stops at `tx_pkts=0`.

## 1. Corrections to the earlier PR explanation

- **Incorrect:** "`esp_vhci_host_send_packet()` returns/reports an error or
  `-1`." The function is `void` and has no error return on S31 IDF 6.1.1.
- **Inaccurate:** "This was a sending failure seen during normal startup or
  playback." In the normal flow, `transport_open()` enables the controller
  before returning to BTstack, so BTstack does not naturally send while the
  controller is not ENABLED. No natural `-1` was observed.
- **Correct statement:** our custom transport added a fail-fast `-1` guard
  when `check_send_available()` was false; injecting that error into BTstack
  exposed the error-path bugs fixed by PR #777.

## 2. ESP-IDF S31 VHCI behavior (source and ELF)

Source:
`$IDF_PATH/components/bt/porting_btdm/transport/driver/vhci/hci_driver_standard.c`

```c
void esp_vhci_host_send_packet(uint8_t *data, uint16_t len)
{
    if (esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_ENABLED) {
        return; /* silent drop; no error return */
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

- `esp_vhci_host_register_callback()` also fails when the controller is not
  ENABLED.
- S31 uses synchronous VHCI; no `notify_host_send_available` readiness callback
  is delivered.
- Disassembly of the linked release ELF confirms the same logic:
  `send_packet` returns early for status != 2 (`ENABLED`), and
  `check_send_available` returns `(status - 2) == 0`.

This is an API contract observation, not an IDF crash or error return: the
availability check is status-based, and a raw send while not ENABLED is
silently ignored. The documentation does not define a non-blocking retry or
readiness notification path for S31.

## 3. Boot probe (before and after controller enable)

`bug` branch instrumentation in `hci_transport_esp32_vhci_s31.c` explicitly
calls the transport and raw API before `esp_bt_controller_enable()` to make the
condition observable, then logs state after enable. Normal BTstack startup does
not call send in this window.

```
VHCI_REPRO before_enable: status=1 check=0 transport_send_packet_rc=-1
VHCI_REPRO before_enable: esp_vhci_host_send_packet(Reset) called, void return, status=1 check=0 (silently dropped)
VHCI_REPRO after_enable: status=2 check=1
VHCI_REPRO register_callback rc=0 status=2
```

- `status=1` = INITED, `status=2` = ENABLED.
- `check_false=1` in the `vhcistat` output below comes from this deliberate
  pre-enable probe; it is not a steady-state occurrence.
- After enable, `check=1` and normal BTstack initialization succeeds.

## 4. A/B reproduction of the BTstack error paths

Patches applied to a clean BTstack `b390176` submodule:

- `patches/btstack_bug_baseline.patch`: reverts the PR #777 error-path fixes
  in `hci.c`, `l2cap.c`, and `avdtp_source.c` (keeping the current function
  signatures so the application still compiles), with a visible `printf`
  showing `num_packets_sent` and `acl_packets_total_num`.
- `patches/btstack_fixed_debug.patch`: keeps the PR #777 fixes and adds the
  same diagnostic `printf`.

Both runs use the same `bug/vhci_repro.py` script and the same active A2DP
stream (AirPods Pro, slot 1, AAC-ELD 48k/16): `vhcifail 20` makes the next 20
ACL transport sends return `-1`; `vhcifail 0` stops the injection. The logs are
saved in `results/bug_baseline.log` and `results/fixed.log`.

### 4.1 Observed results

| Test | Unpatched baseline | Fixed backport |
|---|---|---|
| 20x ACL `vhcifail` | Only 10 injected failures occur; `num_packets_sent` = 1..10 (`acl_total=10`) | All 20 injected failures occur; every `num_packets_sent` = 0 |
| Streaming after injection | `tx_pkts` = 0, `push_drops` = 48000/s | `tx_pkts` = 33-34/s, `push_drops` = 0 |
| After `vhcifail 0` + 3 s | Still `tx_pkts=0`; `acl_total` stays 313; no recovery | `tx_pkts=33/s`, `push_drops=0`; `send_fails` only counts the 20 injected failures |
| L2CAP invalid CID | `reserved_after=1` (reserved buffer leaked) | `reserved_after=0` (released) |
| AVDTP missing SEID | `rc=0x00` (false success) | `rc=0x02` (error) |
| `request_can_send_now` missing SEID | `rc=0x00` (false success) | `rc=0x02` (error) |

Key baseline log excerpt:

```
REPRO hci_send_acl_packet_fragments: err=-1 num_packets_sent=1 acl_total=10 ...
...
REPRO hci_send_acl_packet_fragments: err=-1 num_packets_sent=10 acl_total=10 ...
vhcistat: status=2 check=1 fail_remaining=10 acl_total=313 acl_failed=10 check_false=1
rates: ms=999 rx_bytes=0 rx_pkts=0 tx_pkts=0 push_drops=48000 send_fails=0 slot_ready=5 ...
```

Key fixed log excerpt:

```
REPRO hci_send_acl_packet_fragments: err=-1 num_packets_sent=0 acl_total=10 ...
... (20 times)
vhcistat: status=2 check=1 fail_remaining=0 acl_total=705 acl_failed=20 check_false=1
rates: ms=999 rx_bytes=0 rx_pkts=0 tx_pkts=33 push_drops=0 send_fails=0 ...
```

### 4.2 `bterrortest` details

`bterrortest` runs on the BTstack main thread:

- `l2cap_reserve_packet_buffer(); l2cap_send_prepared(0xFFFF, 4)` (missing channel)
- `avdtp_source_stream_send_media_payload_rtp(0, 0xFF, ...)` (missing SEID)
- `avdtp_source_stream_endpoint_request_can_send_now(0, 0xFF)` (missing SEID)

Baseline:

```
BTSTACK_REPRO l2cap_send_prepared(invalid_cid=0xffff) rc=0x6e reserved_after=1 BUG: packet buffer leaked
BTSTACK_REPRO avdtp_send(missing_seid=0xff) rc=0x00 BUG: returned success
BTSTACK_REPRO request_can_send(missing_seid=0xff) rc=0x00 BUG: returned success
```

Fixed:

```
BTSTACK_REPRO l2cap_send_prepared(invalid_cid=0xffff) rc=0x6e reserved_after=0 OK: packet buffer released
BTSTACK_REPRO avdtp_send(missing_seid=0xff) rc=0x02 OK: returned error
BTSTACK_REPRO request_can_send(missing_seid=0xff) rc=0x02 OK: returned error
```

The test's ACL packets are single-fragment (size 50), so `frag_pos/frag_total`
are `0/0` in the logs; the multi-fragment reset in the same `hci.c` error path
is covered by the PR code change but not exercised by this fault injection.

## 5. What our custom driver added / why

- Forked BTstack's ESP32 VHCI transport as `hci_transport_esp32_vhci_s31.c`
  and uses the synchronous path (S31 is not in the async target list).
- Added a send-availability check in `transport_send_packet()`: first a
  100 ms `vTaskDelay` wait, then v1.0.7 fail-fast `return -1` when
  `esp_vhci_host_check_send_available()` was false.
- Added RX-side robustness: event-space reservation in the RX ring, bounds
  checks, and returning `Host_Number_Of_Completed_Packets` credits for dropped
  ACL packets.
- Added S31 application setup (controller core, TX power range) and diagnostic
  counters. These are application-specific, not required for basic VHCI.
- On this branch: boot probes, `vhcifail`/`vhcistat`/`bterrortest` commands,
  baseline/fixed BTstack patches, `vhci_repro.py`, and raw A/B logs.

The fail-fast `-1` is an application-side workaround. It is not recommended
for upstream in its current form; the BTstack synchronous ESP32 path works
without it, and the S31 target does not need to be added to the async macro.

## 6. Scope of responsibility

| Area | Observed fact | Status / owner |
|---|---|---|
| Direct `-1` return | Our custom transport returns `-1` when `check_send_available()` is false; IDF `send_packet()` is `void` | Our application workaround |
| HCI ACL error path | Unpatched BTstack leaks `num_packets_sent` (and fragment state) on transport error; credit exhaustion stops TX permanently | BTstack error-path bug; fixed by PR #777 (`hci.c`) for ACL |
| L2CAP prepared send | Unpatched BTstack leaks reserved outgoing buffer on error returns | BTstack error-path bug; fixed by PR #777 (`l2cap.c`) |
| AVDTP source | Missing endpoint/media CID returns success; RTP sequence advances before send success; `request_can_send_now` lacks status/checks | BTstack error-path bug; fixed by PR #777 (`avdtp_source.c`) |
| HCI command error path | `num_cmd_packets` is decremented before `send_packet()`; no rollback on failure | Still open for discussion; not covered by PR #777 |
| S31 VHCI API contract | `send_packet()` is void and silently drops when not ENABLED; check only reports ENABLED; no readiness notification | Espressif API/documentation gap; worth clarifying |
| PR description | Said `esp_vhci_host_send_packet()` returned an error/-1 | Our wording error; corrected here |

In short: the immediate `-1` trigger is ours; the state corruption it exposes
is in BTstack's unpatched error paths; the silent-drop/no-readiness API
contract is an Espressif documentation/design gap to clarify; and the
"`esp_vhci_host_send_packet()` returned an error" statement was our mistake.

## 7. Reproducing

Stop the WebUI first (it owns the product CDC port).

```sh
# Baseline (unpatched error paths + diagnostics)
git -C user/third_party/btstack checkout -- src/hci.c src/l2cap.c src/classic/avdtp_source.c
git -C user/third_party/btstack apply "$PWD/bug/patches/btstack_bug_baseline.patch"
source user/tools/env/env_idf.sh
idf.py build
idf.py -p /dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit-*-if00 flash
python3 bug/vhci_repro.py --label bug --out bug/results/bug_baseline.log

# Fixed comparison
git -C user/third_party/btstack checkout -- src/hci.c src/l2cap.c src/classic/avdtp_source.c
git -C user/third_party/btstack apply "$PWD/bug/patches/btstack_fixed_debug.patch"
idf.py build
idf.py -p /dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit-*-if00 flash
python3 bug/vhci_repro.py --label fixed --out bug/results/fixed.log
```

Restore the clean submodule afterward:

```sh
git -C user/third_party/btstack checkout -- src/hci.c src/l2cap.c src/classic/avdtp_source.c
```

Manual console sequence (product CDC, one command per line):

```
vhcistat
rates
bterrortest
vhcifail 20
# wait ~3 s
vhcistat
rates
vhcifail 0
# wait ~3 s
vhcistat
rates
stats
```

`vhcistat` fields on this branch:
`status=<controller status> check=<check_send_available>
fail_remaining=<injection left> acl_total=<ACL transport calls>
acl_failed=<injected failures> check_false=<transport -1 returns>`.

## 8. Limitations

- `esp_vhci_host_send_packet()` has no error return; no API error was observed
  or reproducible because none exists in this IDF version.
- No natural BTstack flow reproduced `check_send_available() == false` during
  steady playback; the pre-enable window is exposed by the boot probe and the
  error path is forced by `vhcifail`.
- Multi-fragment ACL error state is not exercised by the single-fragment ACL
  packets used here; it is covered by the PR #777 source change.
- The HCI command error path and the best transport retry/error contract remain
  open design questions. For S31, polling `check_send_available()` or asking
  Espressif for explicit readiness semantics is still needed; an upstream issue
  with Espressif would be appropriate.

## 9. Artifacts

```text
bug/
  README.md
  ENVIRONMENT.md
  vhci_repro.py
  patches/
    btstack_bug_baseline.patch
    btstack_fixed_debug.patch
  results/
    bug_baseline.log
    fixed.log
```
