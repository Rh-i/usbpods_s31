#!/usr/bin/env python3
"""Host-side unit/source-invariant tests for USBPods S31.

Run without a board:
    python3 -m unittest discover -s user/tools/tests -p 'test_*.py'
"""

from __future__ import annotations

import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
TOOLS = ROOT / "user" / "tools"
sys.path.insert(0, str(TOOLS / "usbpods_webui"))
sys.path.insert(0, str(TOOLS / "usbpods_tui"))
sys.path.insert(0, str(TOOLS))

import usbpods_webui as webui  # noqa: E402
import usbpods_tui as tui  # noqa: E402
import tui_text  # noqa: E402


class HostToolParsingTests(unittest.TestCase):
    def test_kv_and_as_int(self) -> None:
        self.assertEqual(webui._kv("state=connected vol=127 codec=LHDC"),
                         {"state": "connected", "vol": "127", "codec": "LHDC"})
        self.assertEqual(webui._as_int("0x10", 7), 7)
        self.assertEqual(webui._as_int("42"), 42)

    def test_webui_clean_name_utf8_limit(self) -> None:
        name = "A" + "中" * 20
        cleaned = webui.App._clean_name(name)
        self.assertLessEqual(len(cleaned.encode("utf-8")), 31)
        self.assertEqual(cleaned, "A" + "中" * 10)
        self.assertEqual(webui.App._clean_name("  bad\nname\x00  "), "badname")

    def test_webui_parse_state_volume_and_slot(self) -> None:
        app = webui.App(None, demo=True)
        sent: list[str] = []
        app._send = lambda cmd: sent.append(cmd)  # type: ignore[method-assign]
        app._parse_state("state=connected slot=2 codec=LHDC volpct=73 mac=AA:BB:CC:DD:EE:FF")
        self.assertEqual(app.link_state, "connected")
        self.assertEqual(app.cur_slot, 2)
        self.assertEqual(app.codec, "LHDC")
        self.assertEqual(app.volume, 73)
        self.assertEqual(app.mac, "AA:BB:CC:DD:EE:FF")
        self.assertIn("slots", sent)
        app._parse_state("state=connected slot=1 codec=AAC vol=64")
        self.assertEqual(app.volume, 50)

    def test_webui_parse_metrics_temp_and_rate(self) -> None:
        app = webui.App(None, demo=True)
        app._maybe_apply_host_rate = lambda *args: None  # type: ignore[method-assign]
        app._parse_metrics(
            "cpu0=5 cpu1=61 temp_c=58 usb_rate=48000 usb_bits=16 usb_ch=2 "
            "codec=5 codec_rate=48000 codec_bits=16 kbps=900 ldac_mode=0 "
            "sbc_bp=0 req_rate=0 req_bits=0 rx_bytes=100 rx_pkts=2 slot_ready=3"
        )
        self.assertEqual(app.cpu1, 61)
        self.assertEqual(app.temp_c, 58)
        self.assertEqual(app.kbps, 900)
        self.assertEqual(app.slot_ready, 3)
        app._parse_metrics("temp_c=-128")
        self.assertIsNone(app.temp_c)

    def test_webui_slotcfg_packet_type_fields(self) -> None:
        app = webui.App(None, demo=True)
        app.selected_slot = 2
        app._parse_slotcfg(
            "2 codec_dis=0 codecs=LDAC,LHDC,SBC ldac=990 ldac_hz=96000 "
            "ldac_bits=24 ldac_pkt=3dh5 lhdc=auto lhdc_hz=96000 lhdc_bits=24 "
            "lhdc_pkt=2dh5 tx=18")
        self.assertEqual(app.slot_cfg["ldac_pkt"], "3dh5")
        self.assertEqual(app.slot_cfg["lhdc_pkt"], "2dh5")
        app._parse_slotcfg(
            "2 codec_dis=0 codecs=LHDC,SBC ldac_pkt=bad lhdc_pkt=unknown tx=auto")
        self.assertEqual(app.slot_cfg["ldac_pkt"], "auto")
        self.assertEqual(app.slot_cfg["lhdc_pkt"], "auto")
        self.assertEqual(webui.PKT_MODES, ("auto", "2dh5", "3dh5"))

    def test_tui_helpers(self) -> None:
        self.assertEqual(tui._khz(44100), "44.1k")
        self.assertEqual(tui._khz(88200), "88.2k")
        self.assertEqual(tui._khz(0), "--")
        self.assertEqual(tui.App._truncate_utf8("中" * 20, 31), "中" * 10)
        self.assertEqual(tui_text.fmt_bytes(1024), "1K")
        self.assertEqual(tui_text.fmt_bytes(3 * 1024 * 1024), "3.0M")
        self.assertEqual(tui_text.pct(1, 4), "25%")

        app = tui.App("")
        app.send = lambda cmd: None  # type: ignore[method-assign]
        app._parse_state("state=connected slot=3 codec=SBC vol=127")
        self.assertEqual(app.cur_slot, 3)
        self.assertEqual(app.volume, 100)
        self.assertEqual(app.codec, "SBC")


class SourceInvariantTests(unittest.TestCase):
    def read(self, rel: str) -> str:
        return (ROOT / rel).read_text(encoding="utf-8")

    def test_hci_handle_sentinel_not_zero(self) -> None:
        src = self.read("user/src/device/bt/btstack_avdtp_source.c")
        self.assertNotIn("s_con_handle == 0U", src)
        self.assertNotIn("s_con_handle != 0U", src)
        self.assertIn("HCI_CON_HANDLE_INVALID", src)
        transport = self.read("user/src/device/bt/hci_transport_esp32_vhci_s31.c")
        self.assertNotIn("if (handle == 0U)", transport)
        self.assertIn("handle > 0x0EFFU", transport)

    def test_slot_lock_uses_safe_api(self) -> None:
        src = self.read("user/src/device/bt/a2dp_slots.c")
        self.assertNotIn("portENTER_CRITICAL_ISR(&s_slot_mux)", src)
        self.assertNotIn("portENTER_CRITICAL(&s_slot_mux)", src)
        self.assertNotIn("portEXIT_CRITICAL(&s_slot_mux)", src)
        self.assertIn("portENTER_CRITICAL_SAFE(&s_slot_mux)", src)

    def test_codec_wake_dispatch_and_implementations(self) -> None:
        dispatch = self.read("user/src/device/bt/codec/codec_wake.c")
        self.assertIn("void a2dp_slot_committed_hook(void)", dispatch)
        for codec in ("sbc", "aac", "aaceld", "lhdc"):
            self.assertIn(f"codec_{codec}_wake()", dispatch)
            self.assertIn(f"codec_{codec}_wake", self.read(
                f"user/src/device/bt/codec/codec_{codec}.c"))
        self.assertNotIn("codec_ldac_wake()", dispatch)
        slots = self.read("user/src/device/bt/a2dp_slots.c")
        self.assertNotIn("a2dp_slot_committed_hook(void) {}", slots)
        for codec in ("sbc", "aac", "aaceld"):
            src = self.read(f"user/src/device/bt/codec/codec_{codec}.c")
            self.assertIn("ulTaskNotifyTake", src)
        self.assertNotIn("ulTaskNotifyTake", self.read(
            "user/src/device/bt/codec/codec_ldac.c"))

    def test_asrc_spsc_and_memcpy_outside_mux(self) -> None:
        src = self.read("user/src/device/bt/usbpods_asrc.c")
        self.assertIn("s_ring_head", src)
        self.assertIn("s_ring_tail", src)
        self.assertIn("ASRC_RING_MASK", src)
        # ring memcpy must not sit between a s_mux enter/exit pair in push path
        push = src.split("void usbpods_asrc_push_s16", 1)[1]
        first_exit = push.find("portEXIT_CRITICAL_SAFE(&s_mux);")
        first_memcpy = push.find("memcpy")
        self.assertGreater(first_memcpy, first_exit)

    def test_pkt_pool_orphan_reclaim_and_console_mask(self) -> None:
        pool = self.read("user/src/device/bt/codec/codec_pkt_pool.c")
        self.assertIn("codec_pkt_pool_reclaim_orphan", pool)
        engine = self.read("user/src/device/bt/btstack_avdtp_source.c")
        self.assertIn("codec_pkt_pool_reclaim_orphan()", engine)
        self.assertIn("a2dp_source_console_pkt_valid", engine)
        self.assertNotIn("a2dp_source_force_2dh5", engine)
        self.assertNotIn("a2dp_source_force_3dh5", engine)

    def test_uac2_volume_and_mute(self) -> None:
        src = self.read("user/src/device/usb/uac2.c")
        hdr = self.read("user/src/device/usb/uac2.h")
        self.assertIn("-15360", src)
        self.assertIn("bool usb_audio_is_muted(void)", src)
        self.assertIn("bool usb_audio_is_muted(void)", hdr)
        self.assertIn("usb_audio_is_muted()", self.read(
            "user/src/device/bt/btstack_avdtp_source.c"))

    def test_ldac_lhdc_packet_type_selection(self) -> None:
        slots_h = self.read("user/src/service/settings/pair_slots.h")
        slots_c = self.read("user/src/service/settings/pair_slots.c")
        self.assertIn("ldac_pkt", slots_h)
        self.assertIn("lhdc_pkt", slots_h)
        self.assertIn("PAIR_PKT_2DH5", slots_h)
        self.assertIn("pair_audio_table_v4_t", slots_c)
        self.assertIn("PAIR_AUDIO_VERSION   5U", slots_c)
        engine = self.read("user/src/device/bt/btstack_avdtp_source.c")
        for token in ("active_pkt_pref", "ldac_use_2dh5_only",
                      "lhdc_use_2dh5_only", "apply_current_codec_packet_type",
                      "a2dp_source_force_packet_type"):
            self.assertIn(token, engine)
        self.assertNotIn("a2dp_source_force_lhdc_packet_type", engine)
        console = self.read("user/src/usbpods_console/console_cmd_slots.c")
        self.assertIn('"ldac_pkt "', console)
        self.assertIn('"lhdc_pkt "', console)
        html = self.read("user/tools/usbpods_webui/index.html")
        self.assertIn("ldac_pkt", html)
        self.assertIn("lhdc_pkt", html)
        self.assertIn("PKT_MODES", html)

    def test_lhdc_rollback_baseline(self) -> None:
        pump = self.read("user/src/device/bt/a2dp_pump.c")
        self.assertIn("codec_lhdc_resync_now(", pump)
        self.assertIn("LHDC_STARTUP_TRIM_MAX", pump)
        self.assertNotIn("LHDC_AUTO_FB", pump)
        self.assertIn("LDAC_PKT_QUEUE  100", self.read(
            "user/src/device/bt/codec/codec_ldac.c"))
        self.assertIn("LHDC_PKT_QUEUE  100", self.read(
            "user/src/device/bt/codec/codec_lhdc.c"))
        self.assertIn("CODEC_PKT_POOL_BYTES 91136U", self.read(
            "user/src/device/bt/codec/codec_pkt_pool.h"))
        self.assertIn("bytes(91136)", self.read(
            "user/tools/usbpods_webui/index.html"))

    def test_lhdc_rollback_boundaries(self) -> None:
        cfg = self.read("sdkconfig.defaults.esp32s31")
        self.assertNotIn("CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=19456", cfg)
        # third_party must remain untouched by this scope (check rt.rs allocator)
        rt = self.read("user/third_party/lhdcv5/src/rt.rs")
        self.assertIn("malloc(layout.size())", rt)


if __name__ == "__main__":
    unittest.main()
