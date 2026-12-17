# ESP32-S31 VHCI / BTstack error-path reproduction (bug branch)

Branch: `bug` (do not merge into `main`)
Baseline: `v1.0.9` (`354382f`)
ESP-IDF: `v6.1.1`
Target: ESP32-S31 WROOM-3
Headset used for the streaming test: AirPods Pro (AAC-ELD, slot 1)

Full environment details (host, toolchain, board, firmware, BTstack, serial ports, source/hashes): [ENVIRONMENT.md](ENVIRONMENT.md).

## TL;DR

1. On ESP32-S31 IDF 6.1.1, `esp_vhci_host_send_packet()` returns `void` and
   **never reports an error**. When the controller is not
   `ESP_BT_CONTROLLER_STATUS_ENABLED`, it simply returns and drops the packet.
2. `esp_vhci_host_check_send_available()` returns
   `esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED`.
   The `-1` in our custom transport is our own check/return, not an error
   returned by Espressif's API.
3. The real, reproducible bug in our firmware/server chain is what happens
   when `transport_send_packet()` *does* return `-1`:
   - unpatched BTstack leaks `connection->num_packets_sent` (and, for
     multi-fragment ACL packets, fragmentation state);
   - after 10 forced ACL failures, no more ACL packets reach the transport,
     audio TX stops permanently, and even clearing the fault injection does
     not recover;
   - the same error paths also leak the reserved L2CAP packet buffer and make
     AVDTP media-send APIs return success for missing endpoints/media CID.
4. The error paths are fixed by the PR #777 backport (`b390176`):
   with the same 20 forced ACL failures the connection keeps streaming
   (33-34 packets/s) and recovers immediately.

## 0. Historical context (git + 12/14-12/15 session record)

- `8a0d3b8` (2026-12-14 12:26 +0800) moved the application under `user/`; the
  S31 VHCI driver at that point waited up to 100 ms with `vTaskDelay(1)` when
  `esp_vhci_host_check_send_available()` was false. The comment says the
  upstream synchronous path silently dropped ACL packets while the controller
  was not ready (SDP/AVDTP got no reply).
- `a2273e2` (2026-12-15 00:53 +0800, v1.0.7) changed that wait into the
  fail-fast `return -1` path.
- PR #777 was created on 2026-12-15 22:30 +0800 with four commits
  (`hci`, `l2cap`, `avdtp_source`, tests); the local firmware backport is
  `b390176` (2026-12-15 22:55 +0800).
- The 12/15-12/16 session record shows the PR was written from code inspection
  and the earlier bring-up observation, not from a captured runtime log; this
  branch provides that captured reproduction.

## 1. ESP-IDF S31 VHCI implementation (actual source and disassembly)

Source: `/home/rh/.espressif/v6.1.1/esp-idf/components/bt/porting_btdm/transport/driver/vhci/hci_driver_standard.c`

```c
esp_err_t esp_vhci_host_register_callback(const esp_vhci_host_callback_t *callback)
{
    if (esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_ENABLED) {
        return ESP_FAIL;
    }
    ...
}

void esp_vhci_host_send_packet(uint8_t *data, uint16_t len)
{
    if (esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_ENABLED) {
        return;   /* no error return; packet is silently dropped */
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

The final ELF (`usbpods_s31.elf`) contains the same logic:

- `esp_vhci_host_send_packet` loads controller status, returns early unless
  status == 2 (`ENABLED`), otherwise jumps to `hci_driver_vhci_host_tx`.
- `esp_vhci_host_check_send_available` returns `(status - 2) == 0`.

=> There is no `esp_vhci_host_send_packet()` error return to reproduce.
The testable condition is: controller status != ENABLED =>
`check_send_available() == false`, and a raw `send_packet()` call drops the
packet silently.

## 2. Boot probe: before / after controller enable

The `bug` branch adds a temporary boot probe in
`user/src/device/bt/hci_transport_esp32_vhci_s31.c`. It explicitly calls
`transport_send_packet()` and `esp_vhci_host_send_packet()` before
`esp_bt_controller_enable()` (normal BTstack only sends after enable, so the
probe makes the window observable), then logs the state after enable.

Observed on both baseline and fixed builds:

```
VHCI_REPRO before_enable: status=1 check=0 transport_send_packet_rc=-1
VHCI_REPRO before_enable: esp_vhci_host_send_packet(Reset) called, void return, status=1 check=0 (silently dropped)
VHCI_REPRO after_enable: status=2 check=1
VHCI_REPRO register_callback rc=0 status=2
```

- `status=1` = `ESP_BT_CONTROLLER_STATUS_INITED`; `status=2` = `ENABLED`.
- Before enable: `check_send_available()` is false, our
  `transport_send_packet()` returns `-1`, the raw API call has no return value
  and no error.
- After enable: `check_send_available()` is true, normal BTstack HCI init
  succeeds and prints the controller version information.

Note: in the normal boot path `transport_open()` enables the controller before
returning to BTstack, so BTstack does not naturally hit this window in our
normal startup sequence. The fail-fast `-1` is a defensive guard in the custom
transport, not a natural Espressif API failure.

## 3. A/B reproduction of the BTstack error-path damage

Two patches are applied to the BTstack v1.8.3 submodule (`b390176`) for the
A/B test (stored in `bug/patches/`):

- `btstack_bug_baseline.patch`: reverts the PR #777 error-path fixes
  (`hci.c`, `l2cap.c`, `avdtp_source.c` behavior) and adds a `printf` in
  `hci_send_acl_packet_fragments()` showing `num_packets_sent` and
  `acl_packets_total_num`.
- `btstack_fixed_debug.patch`: only adds the same `printf` to the fixed
  backport.

Fault injection: `vhcifail 20` makes the next 20 ACL `transport_send_packet()`
calls return `-1` while the A2DP stream is active; `vhcifail 0` stops the
injection. The same script was run on both builds with only the patch differing.

### 3.1 Unpatched baseline (`bug/results/bug_baseline.log`)

Before injection: `tx_pkts=34`, `push_drops=0`, `send_fails=0`.

During injection, the first 10 ACL packets fail; every failure leaves
`num_packets_sent` incremented in BTstack:

```
REPRO hci_send_acl_packet_fragments: err=-1 num_packets_sent=1 acl_total=10 frag_pos=0 frag_total=0
...
REPRO hci_send_acl_packet_fragments: err=-1 num_packets_sent=10 acl_total=10 frag_pos=0 frag_total=0
```

After the 10th failure (`num_packets_sent == acl_total == 10`), BTstack stops
calling the transport entirely (`acl_failed=10`, `fail_remaining=10` unused):

```
vhcistat: status=2 check=1 fail_remaining=10 acl_total=313 acl_failed=10 check_false=1
rates: ms=999 rx_bytes=0 rx_pkts=0 tx_pkts=0 push_drops=48000 send_fails=0 slot_ready=5 ...
```

After `vhcifail 0` and waiting 3 seconds, it is still stuck:

```
vhcistat: status=2 check=1 fail_remaining=0 acl_total=313 acl_failed=10 check_false=1
rates: ms=999 rx_bytes=0 rx_pkts=0 tx_pkts=0 push_drops=48000 send_fails=0 ...
stats: tx_pkts=255 push_drops=526080 send_fails=10
```

`acl_total` never increases again, `tx_pkts=0`, and `push_drops=48000/s`
continues while the A2DP stream remains connected (`stream=1`).

### 3.2 Fixed backport (`bug/results/fixed.log`)

Same `vhcifail 20` injection. Every failure rolls back the credit:

```
REPRO hci_send_acl_packet_fragments: err=-1 num_packets_sent=0 acl_total=10 frag_pos=0 frag_total=0
... (20 times)
```

Transport sends keep flowing during and after the injection; after clearing it:

```
rates: ms=999 ... tx_pkts=33 push_drops=0 send_fails=0 ...
stats: tx_pkts=707 push_drops=0 send_fails=20
vhcistat: status=2 check=1 fail_remaining=0 acl_total=705 acl_failed=20 check_false=1
```

### 3.3 L2CAP buffer leak and AVDTP return values (`bterrortest`)

`bterrortest` runs on the BTstack main thread and tests:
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

Note: the test's single ACL packets are not fragmented, so
`frag_pos/frag_total` are `0/0` in these logs; the multiple-fragment state reset
in the same `hci.c` error path is covered by the PR change itself.

## 4. Reproducing it

Stop WebUI first (it owns the product CDC port), then choose the desired build:

```sh
# Bug baseline
git -C user/third_party/btstack checkout -- src/hci.c src/l2cap.c src/classic/avdtp_source.c
git -C user/third_party/btstack apply "$PWD/bug/patches/btstack_bug_baseline.patch"
. user/tools/env/env_idf.sh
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

`vhcistat` on bug branch reports:
`status=<controller status> check=<check_send_available> fail_remaining=<injection left> acl_total=<ACL transport calls> acl_failed=<injected failures> check_false=<transport -1 returns>`.

## 5. Responsibility breakdown: USBPods vs Espressif vs BTstack

### What USBPods (this project) did

- Forked BTstack's ESP32 VHCI transport into `hci_transport_esp32_vhci_s31.c`
  and used the synchronous path (S31 is not in the async target list).
- Added a send-availability check in `transport_send_packet()`: first a
  100 ms `vTaskDelay` wait, then in v1.0.7 a fail-fast `return -1` when
  `esp_vhci_host_check_send_available()` was false.
- Added RX-side workarounds: event-space reservation in the ring buffer,
  length/bounds validation, and returning `Host_Number_Of_Completed_Packets`
  credits for dropped ACL packets.
- Submitted PR #777 for the BTstack error paths found by code inspection and
  backported it as BTstack commit `b390176` (v1.8.3 + fixes).
- On this branch: added boot probes, `vhcifail`/`vhcistat`/`bterrortest`
  console commands, baseline/fixed BTstack patches, `vhci_repro.py`, and the
  raw A/B logs.

**Our mistake in the PR description:** describing the issue as an error from
`esp_vhci_host_send_packet()`. That function returns `void`; the `-1` came from
our own transport guard.

### What Espressif (ESP-IDF 6.1.1 for ESP32-S31) did

- Implemented S31 VHCI (linked from
  `components/bt/porting_btdm/transport/driver/vhci/hci_driver_standard.c`)
  such that:
  - `esp_vhci_host_check_send_available()` returns
    `controller_status == ESP_BT_CONTROLLER_STATUS_ENABLED`;
  - `esp_vhci_host_send_packet()` is `void` and silently returns/drops the
    packet when the controller is not ENABLED;
  - `esp_vhci_host_register_callback()` fails when the controller is not
    ENABLED;
  - S31 uses synchronous VHCI; no `notify_host_send_available` wakeup is
    delivered.
- This is not an error-returning API, and no IDF crash/error appeared. The
  contributory issue is API contract clarity: silent packet drop plus
  ENABLED-only availability state, with no documented readiness notification
  or retry mechanism. That makes it easy for host transports to invent
  divergent backpressure behavior and hard to know when to retry.

### What BTstack did

- The upstream ESP32 VHCI transport is synchronous for S31 and calls
  `esp_vhci_host_send_packet()` without checking availability; it assumes
  `send_packet()` never fails.
- Before PR #777, the error paths were indeed fragile:
  - `hci_send_acl_packet_fragments()` on transport error did not roll back
    `connection->num_packets_sent` or ACL fragmentation state;
  - the HCI command path decrements `num_cmd_packets` before calling
    `send_packet()` and does not roll it back on error (a failed command has
    no Command Complete/Status to restore it);
  - `l2cap_send_prepared()` / `l2cap_send_prepared_connectionless()` returned
    errors without releasing the reserved outgoing packet buffer;
  - `avdtp_source_stream_send_media_payload_rtp()` returned success for a
    missing stream endpoint/media CID and advanced the RTP sequence number
    before L2CAP send success; `request_can_send_now` returned `void`.
- PR #777 fixes the HCI ACL, L2CAP and AVDTP source paths. The HCI command
  path and the transport failure contract are still worth discussing upstream.
  The maintainer's point that transport send failures should not be exposed as
  per-packet errors is valid; a transport should retry internally or report an
  unrecoverable hardware error.

### Whose problem is it?

- **Immediate trigger (`transport_send_packet() == -1`): ours.** The `-1`
  exists only because our custom transport added a fail-fast guard; IDF does
  not return that error, and normal BTstack boot enables the controller before
  sending. In normal startup/playback we did not observe a natural `-1`; the
  reproduction makes the condition observable via the boot probe and
  `vhcifail`.
- **State corruption consequence: BTstack's error-path bugs.** If a transport
  or internal L2CAP/AVDTP error occurs, unpatched BTstack can leak ACL
  credits, leak the prepared L2CAP buffer, or return false success / advance
  RTP sequence incorrectly. PR #777 is a valid robustness fix; L2CAP/AVDTP
  error paths can also be reached from application teardown/backpressure races
  without the synthetic VHCI failure.
- **API contract ambiguity: Espressif's documentation/API design gap.**
  Silent drop and no readiness notification on S31 synchronous VHCI make
  correct host behavior non-obvious; this should be clarified with Espressif.
- **Misleading phrasing in the PR report: ours.** `esp_vhci_host_send_packet()`
  does not return an error. The accurate report is: "our transport returns -1
  when check_send_available() is false; exposing that error revealed the
  BTstack error-path bugs."

## 6. What this means for BTstack / Espressif

- `esp_vhci_host_send_packet()` has no error return on S31; the real contract
  issue is that `check_send_available()` is false whenever the controller is
  not ENABLED and the raw send then silently drops.
- A transport that returns `-1` for a packet failure exposes thin error
  handling in BTstack: HCI ACL credit (`num_packets_sent`) is not rolled back
  without the PR #777 fix, which permanently wedges the connection after ACL
  credits are exhausted. The HCI command path also assumes send never fails.
- Preferred long-term behavior for transports like this: keep ownership of a
  pending packet, retry when ready (or wait in a non-blocking transport), and
  only surface an unrecoverable failure as a hardware error; a per-command
  `-1` return is problematic for HCI command credits.
- We still do not have a natural BTstack-flow reproduction of
  `check_send_available() == false` during steady playback; it requires calling
  send while the controller is disabled/not yet enabled (or our explicit fault
  injection). If Espressif has a documented readiness notification or a
  different intended usage for S31 VHCI, that would be worth confirming.
