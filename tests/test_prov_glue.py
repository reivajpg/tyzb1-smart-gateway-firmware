"""Guard the SDK glue's save-slot lifetime around join, commit, and followups."""
import os
import pathlib
import re
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
SRC = pathlib.Path(os.environ.get(
    "GW_PROV_SRC", ROOT / "fw/component/common/example/gw_prov"))


class ProvisioningGlueTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = (SRC / "gw_prov.c").read_text()
        match = re.search(
            r"static void dispatch\(uint8_t ev, uint32_t arg, uint32_t at\)\s*\{"
            r"(?P<body>.*?)\n\}\n\nstatic void supervise",
            cls.source, re.S)
        if not match:
            raise AssertionError("could not find the manager dispatch body")
        cls.dispatch = match.group("body")

    def test_save_lease_spans_action_execution_and_followups(self):
        body = self.dispatch
        execution = body.index("execute(&out, &f);")
        followups = body.index("dispatch(f.ev[i], f.arg[i], gw_now_ms());")
        release = re.search(
            r"if \(ev == GWE_SAVE\) \{\s*lock\(\);\s*"
            r"release_trial_locked\(arg\);\s*unlock\(\);\s*\}",
            body[followups:])
        self.assertLess(execution, followups)
        self.assertIsNotNone(release, "save lease must be released after all nested followups")

    def test_accepted_save_is_not_released_before_join_actions(self):
        execution = self.dispatch.index("execute(&out, &f);")
        before_actions = self.dispatch[:execution]
        self.assertEqual(before_actions.count("release_trial_locked(arg);"), 1)
        self.assertRegex(
            before_actions,
            r"if \(ev == GWE_SAVE\) \{\s*s_save_accepted = out.join_trial;\s*"
            r"if \(!out.join_trial\)\s*release_trial_locked\(arg\);",
            "only a rejected save may release before its actions")

    def test_save_queue_ids_are_checked_before_fsm_transition(self):
        guard = self.dispatch.index(
            "if (ev == GWE_SAVE && !gw_prov_save_matches(&s_save_slot, arg))")
        transition = self.dispatch.index("gw_prov_fsm_event(&s_fsm")
        self.assertLess(guard, transition)

    def test_sdk_ota_example_task_stays_excluded(self):
        """The SDK example's own button task must never start."""
        makefile_patch = (ROOT / "fw/patches/0001-makefile-gw-prov-sources.patch").read_text()
        ota_disable_patch = (ROOT / "fw/patches/0005-disable-http-ota.patch").read_text()

        self.assertIn("-CSRC += $(DIR)/ota_http/example_ota_http.c", makefile_patch)
        self.assertRegex(ota_disable_patch, r"#define\s+CONFIG_EXAMPLE_OTA_HTTP\s+0")
        self.assertIn("+CSRC += $(DIR)/gw_prov/gw_prov_ota.c", makefile_patch)
        self.assertIn("+CSRC += $(DIR)/gw_prov/gw_ota.c", makefile_patch)

    def test_button_ota_is_run_by_the_glue_not_the_fsm(self):
        body = self.dispatch
        intercept = re.search(
            r"if \(ev == GWE_BUTTON_OTA\) \{.*?gw_ota_button\(\);\s*return;\s*\}", body, re.S)
        self.assertIsNotNone(intercept, "GWE_BUTTON_OTA must start the OTA and skip the FSM")
        self.assertLess(intercept.start(), body.index("gw_prov_fsm_event(&s_fsm"))
        self.assertIn("gw_ota_start();", self.source)
        self.assertNotIn("http_update_ota", self.source)

    def test_ota_glue_contract(self):
        glue = (SRC / "gw_ota.c").read_text()
        # Listener on the STA address only, on the configured port.
        listen = re.search(r"static int listen_on\(uint32_t ip_be\)\s*\{(?P<b>.*?)\n\}", glue, re.S)
        self.assertIsNotNone(listen)
        self.assertIn("address.sin_addr.s_addr = ip_be;", listen.group("b"))
        self.assertIn("htons(GW_OTA_LISTEN_PORT)", listen.group("b"))
        self.assertNotIn("INADDR_ANY", glue)
        self.assertRegex(glue, r"uint32_t ip = gw_prov_sta_ip\(\);")
        self.assertRegex(glue, r"server = listen_on\(ip\);")
        # Requests go through the one-at-a-time gate with the STA state and
        # the boot state (no OTA while the running image is on trial).
        self.assertRegex(glue, r"gw_ota_gate_try\(&s_gate, gw_prov_sta_ip\(\) != 0, "
                               r"gw_boot_ota_allowed\(\)\)")
        # Own writer; reset only after it returns GW_OTA_OK; failure releases the gate.
        task = re.search(r"static void ota_task\(void \*arg\)\s*\{(?P<b>.*?)\n\}", glue, re.S)
        self.assertIsNotNone(task)
        body = task.group("b")
        self.assertRegex(body, r"ret = gw_ota_install\(&io, s_running, s_buf, sizeof\(s_buf\)\);")
        self.assertRegex(body, r"if \(ret == GW_OTA_OK\) \{[^}]*ota_platform_reset\(\);")
        self.assertEqual(body.count("ota_platform_reset"), 1)
        self.assertLess(body.index("gw_ota_install"), body.index("ota_platform_reset"))
        self.assertLess(body.index("gw_ota_install"), body.index("gw_ota_gate_done(&s_gate)"))
        # The running slot is sampled before the writer runs.
        self.assertLess(body.index("s_running = running_slot();"), body.index("gw_ota_install"))

    def test_ota_glue_uses_flash_api_only(self):
        """ota1 froze the chip in the SDK writer (FLASH_EraseXIP + ota_writestream_user)."""
        glue = (SRC / "gw_ota.c").read_text()
        for banned in ("http_update_ota", "ota_writestream_user", "ota_readstream_user",
                       "FLASH_EraseXIP", "FLASH_TxData12B", "FLASH_RxData", "FLASH_WriteStream",
                       "change_ota_signature", "gw_ota_sdk_"):
            self.assertNotIn(banned, glue)
        for name, call in (("ota_erase", "flash_erase_sector(&s_flash, sector);"),
                           ("ota_write", "flash_stream_write(&s_flash, at, n, (uint8_t *)data + done)"),
                           ("ota_read", "flash_stream_read(&s_flash, addr, len, out)")):
            fn = re.search(r"static int %s\(.*?\n\}" % name, glue, re.S).group(0)
            lock, op, unlock = (fn.index("device_mutex_lock(RT_DEV_LOCK_FLASH);"), fn.index(call),
                                fn.index("device_mutex_unlock(RT_DEV_LOCK_FLASH);"))
            self.assertLess(lock, op)
            self.assertLess(op, unlock)
            if name != "ota_read":
                self.assertLess(fn.index("flash_span_ok("), lock)
        guard = re.search(r"static int flash_span_ok\(.*?\n\}", glue, re.S).group(0)
        self.assertIn("addr == s_running && len == 4u", guard)
        self.assertIn("(data[0] | data[1] | data[2] | data[3]) == 0", guard)
        # The writer never reaches the reserved backup/state sectors.
        self.assertIn("end = target + GW_OTA_MAX_IMAGE_LEN;", guard)
        self.assertIn("vTaskDelay(1);", re.search(r"static void ota_yield\(.*?\n\}", glue, re.S).group(0))
        # Bounded network waits.
        self.assertIn("SO_RCVTIMEO", re.search(r"static int open_server\(void\)\s*\{.*?\n\}", glue, re.S).group(0))
        self.assertRegex(glue, r"#define OTA_NET_TIMEOUT_S 15\b")

    def test_ota_glue_reports_and_reboot(self):
        glue = (SRC / "gw_ota.c").read_text()
        table = re.search(r"k_diag\[GW_OTA_STAGE_COUNT\] = \{(?P<b>.*?)\};", glue, re.S).group("b")
        names = re.findall(r"(GW_DIAG_\w+)", table)
        self.assertEqual(names, ["GW_DIAG_EVENT_COUNT", "GW_DIAG_OTA_START", "GW_DIAG_OTA_HEADER_OK",
                                 "GW_DIAG_OTA_ERASE", "GW_DIAG_OTA_WRITE", "GW_DIAG_OTA_VERIFY_OK",
                                 "GW_DIAG_OTA_SWITCH", "GW_DIAG_OTA_REBOOT", "GW_DIAG_OTA_REJECTED",
                                 "GW_DIAG_OTA_VERIFY_FAILED", "GW_DIAG_OTA_FAILED"])
        header = (SRC / "gw_prov_ota_writer.h").read_text()
        stages = re.search(r"enum gw_ota_stage \{(?P<b>.*?)\};", header, re.S).group("b")
        self.assertEqual(re.findall(r"^\s*(GW_OTA_STAGE_\w+)", stages, re.M)[1:-1],
                         ["GW_OTA_STAGE_START", "GW_OTA_STAGE_HEADER_OK", "GW_OTA_STAGE_ERASE",
                          "GW_OTA_STAGE_WRITE", "GW_OTA_STAGE_VERIFY_OK", "GW_OTA_STAGE_SWITCH",
                          "GW_OTA_STAGE_REBOOT", "GW_OTA_STAGE_REJECTED",
                          "GW_OTA_STAGE_VERIFY_FAILED", "GW_OTA_STAGE_FAILED"])
        patch = (ROOT / "fw/patches/0011-diag-ota-events.patch").read_text()
        for event in names[1:] + ["GW_DIAG_REBOOT_REQUEST"]:
            self.assertIn("+    %s," % event, patch)
        for text in ("ota_start", "ota_header_ok", "ota_erase", "ota_write", "ota_verify_ok", "ota_switch",
                     "ota_reboot", "ota_rejected", "ota_verify_failed", "ota_failed", "reboot_request"):
            self.assertIn('"%s"' % text, patch)
        # /reboot: reply first, then reset after the delay, from the listener task.
        handler = re.search(r"case GW_OTA_ROUTE_REBOOT:(?P<b>.*?)break;", glue, re.S).group("b")
        self.assertLess(handler.index('send_text(fd, "200 OK", "rebooting\\n")'),
                        handler.index("s_reboot_requested = 1;"))
        reboot = re.search(r"static void reboot_now\(void\)\s*\{(?P<b>.*?)\n\}", glue, re.S).group("b")
        self.assertLess(reboot.index("vTaskDelay(pdMS_TO_TICKS(REBOOT_DELAY_MS));"),
                        reboot.index("ota_platform_reset();"))
        self.assertRegex(glue, r"#define REBOOT_DELAY_MS 500u")
        server = re.search(r"static void server_task\(void \*arg\)\s*\{(?P<b>.*?)\n\}", glue, re.S).group("b")
        self.assertLess(server.index("close(fd);"), server.index("reboot_now();"))

    def test_sdk_ota_writer_patch_is_gone(self):
        self.assertFalse((ROOT / "fw/patches/0010-ota-http-image-checks.patch").exists())
        makefile_patch = (ROOT / "fw/patches/0001-makefile-gw-prov-sources.patch").read_text()
        self.assertIn("+CSRC += $(DIR)/gw_prov/gw_prov_ota_writer.c", makefile_patch)

    def test_boot_glue_guard_and_order(self):
        """gw_boot.c writes only the other slot, its own reserved sectors and
        a zero signature word; it decides before the OTA listener starts."""
        boot = (SRC / "gw_boot.c").read_text()
        guard = re.search(r"static int span_ok\(.*?\n\}", boot, re.S).group(0)
        self.assertIn("gw_boot_other(s_running)", guard)
        self.assertIn("gw_boot_backup_sector(s_running)", guard)
        self.assertIn("GW_OTA_RESERVED_LEN", guard)
        write = re.search(r"static int boot_write\(.*?\n\}", boot, re.S).group(0)
        self.assertIn("addr == s_running && len == 4u && memcmp(data, zero, 4) == 0", write)
        self.assertLess(write.index("span_ok("), write.index("device_mutex_lock(RT_DEV_LOCK_FLASH);"))
        erase = re.search(r"static int boot_erase\(.*?\n\}", boot, re.S).group(0)
        self.assertLess(erase.index("span_ok("), erase.index("flash_erase_sector"))
        for banned in ("FLASH_EraseXIP", "FLASH_WriteStream", "FLASH_SetStatus", "EFUSE", "OTP"):
            self.assertNotIn(banned, boot)
        # Decide first, then the watchdog, then the supervised loop.
        task = re.search(r"static void boot_task\(void \*arg\)\s*\{(?P<b>.*?)\n\}", boot, re.S)
        body = task.group("b")
        self.assertLess(body.index("decide();"), body.index("watchdog_on();"))
        self.assertIn("WDG_Refresh();", body)
        self.assertIn("init.RstAllPERI = 1;", boot)
        start = re.search(r"void gw_prov_start\(void\)\s*\{(?P<b>.*?)\n\}", self.source, re.S).group("b")
        self.assertLess(start.index("gw_boot_begin();"), start.index("gw_ota_start();"))
        self.assertIn("gw_mdns_start();", start)
        glue = (SRC / "gw_ota.c").read_text()
        self.assertIn("ota_prepare", glue)
        self.assertRegex(glue, r"return gw_boot_prepare\(info->running, info->target, info->image_len,\s*"
                               r"s_target.rollback_test, s_target.cut\);")

    def test_boot_and_mdns_build_and_events(self):
        make = (ROOT / "fw/patches/0001-makefile-gw-prov-sources.patch").read_text()
        for name in ("gw_prov_boot.c", "gw_boot.c", "gw_mdns.c"):
            self.assertIn("+CSRC += $(DIR)/gw_prov/%s" % name, make)
        patch = (ROOT / "fw/patches/0012-diag-boot-events.patch").read_text()
        boot = (SRC / "gw_boot.c").read_text() + (SRC / "gw_mdns.c").read_text()
        events = ("BOOT_UNMANAGED", "BOOT_PENDING", "BOOT_CONFIRMED", "BOOT_ROLLBACK",
                  "BOOT_NO_FALLBACK", "BOOT_TRIAL_TIMEOUT", "BOOT_TEST_ARMED", "BOOT_ROLLED_BACK",
                  "WATCHDOG_ON", "WATCHDOG_TEST", "MDNS_UP", "MDNS_ERROR")
        for event in events:
            self.assertIn("+    GW_DIAG_%s," % event, patch)
            self.assertIn('"%s"' % event.lower(), patch)
            self.assertIn("GW_DIAG_%s" % event, boot)

    def test_mdns_matches_home_assistant_zha(self):
        """HA zha manifest.json: {"type": "_zigbee-coordinator._tcp.local.", "name": "*"};
        config_flow requires TXT radio_type (zigpy RadioType name) and serial_number."""
        mdns = (SRC / "gw_mdns.c").read_text()
        self.assertIn('"_zigbee-coordinator._tcp"', mdns)
        self.assertIn('"local"', mdns)
        self.assertIn('txt_put(&txt, "radio_type", GW_MDNS_RADIO_TYPE);', mdns)
        self.assertIn('txt_put(&txt, "serial_number", serial);', mdns)
        self.assertIn("(unsigned short)GW_BRIDGE_PORT", mdns)
        config = (SRC / "gw_prov_config.h").read_text()
        self.assertRegex(config, r'#define GW_MDNS_RADIO_TYPE "ezsp"')
        self.assertRegex(config, r'#define GW_MDNS_HOSTNAME "smart-gateway"')
        self.assertRegex(config, r"#define GW_BRIDGE_PORT 80u")
        hostname = (ROOT / "fw/patches/0013-mdns-hostname.patch").read_bytes()
        self.assertIn(b"+\treturn gw_mdns_hostname();\r\n", hostname)
        self.assertIn(b'-\treturn "ameba";\r\n', hostname)
        # Nothing secret in the advertisement.
        for banned in ("password", "passphrase", "psk", "ssid"):
            self.assertNotIn(banned, mdns.lower())

    def test_scan_band_comes_from_the_channel(self):
        """The driver leaves rtw_scan_result.band at 0 (= RTW_802_11_BAND_5GHZ) for every
        network, so the portal showed 2.4 GHz networks as 5G."""
        sdk = (SRC / "gw_prov_sdk.c").read_text()
        helper = re.search(r"static int scan_is_5ghz\(unsigned int channel\)\s*\{.*?\n\}", sdk, re.S).group(0)
        self.assertIn("return channel > 14;", helper)
        self.assertEqual(sdk.count("e->band_5ghz = scan_is_5ghz(ap->channel);"), 2)
        self.assertNotIn("ap->band", sdk)

    def test_review_s7_s9_glue(self):
        """S7: the manager re-reads the AP's station count; S9: the AP channel
        comes from gw_prov_ap_channel() and a refused channel stops the AP."""
        self.assertRegex(self.source, r"#define STATION_POLL_MS 5000u")
        self.assertIn("int stations = gw_sdk_ap_station_count();", self.source)
        self.assertIn("dispatch(GWE_AP_STATIONS, (uint32_t)stations, s_station_poll_ms);",
                      self.source)
        sdk = (SRC / "gw_prov_sdk.c").read_text()
        start = re.search(r"static int ap_start\(const char \*ssid_in, size_t ssid_len\)\n\{.*?\n\}",
                          sdk, re.S).group(0)
        self.assertIn("channel = gw_prov_ap_channel(linked, channel);", start)
        self.assertLess(start.index("if (channel < 0)"), start.index("wifi_set_mode(RTW_MODE_STA_AP)"))
        count = re.search(r"int gw_sdk_ap_station_count\(void\)\s*\{.*?\n\}", sdk, re.S).group(0)
        self.assertNotIn("printf", count)

    def test_ota4_receive_window(self):
        """tyzb1-v1.0: the download connection's receive window is clamped
        in the tcpip thread before the GET and given back before the close;
        flash programs are page-sized; lwIP pool sizes are not touched."""
        glue = (SRC / "gw_ota.c").read_text()
        self.assertIn("#define OTA_RCV_WND ((uint32_t)GW_OTA_RCV_WND_SEGS * TCP_MSS)", glue)
        self.assertIn("tcpip_api_call(window_adjust, &w.call)", glue)
        adjust = re.search(r"static err_t window_adjust\(.*?\n\}", glue, re.S).group(0)
        self.assertIn("pcb->state != ESTABLISHED || pcb->rcv_wnd != TCP_WND_MAX(pcb)", adjust)
        self.assertIn("pcb->rcv_ann_wnd = pcb->rcv_wnd;", adjust)
        self.assertIn("wnd > TCP_WND_MAX(pcb) ? TCP_WND_MAX(pcb) : wnd", adjust)
        opener = re.search(r"static int open_server\(void\)\s*\{.*?\n\}", glue, re.S).group(0)
        clamp = opener.index("window_call(fd, (int32_t)(TCP_WND - OTA_RCV_WND), &s_local_port)")
        self.assertLess(opener.index("connect(fd,"), clamp)
        self.assertLess(clamp, opener.index("send_all(fd, request"))
        close = re.search(r"static void ota_close\(void \*ctx\)\s*\{.*?\n\}", glue, re.S).group(0)
        self.assertLess(close.index("window_call(s_fd, -(int32_t)(TCP_WND - OTA_RCV_WND)"),
                        close.index("close(s_fd);"))
        write = re.search(r"static int ota_write\(.*?\n\}", glue, re.S).group(0)
        self.assertIn("n = GW_OTA_WRITE_PIECE - at % GW_OTA_WRITE_PIECE;", write)
        self.assertLess(write.index("flash_span_ok("), write.index("while (ok && done < len)"))
        for name in ("gw_ota.c", "gw_prov.c", "gw_prov_sdk.c", "gw_prov_config.h"):
            text = (SRC / name).read_text()
            for banned in ("#define PBUF_POOL_SIZE", "#define TCP_WND ", "#define MEMP_NUM",
                           "#define PBUF_POOL_BUFSIZE"):
                self.assertNotIn(banned, text)
        self.assertIn("extern volatile uint32_t gw_eth_rx_nopbuf;", glue)
        self.assertIn("gateway_diag_event(GW_DIAG_OTA_POOL_MIN", glue)
        self.assertIn("gateway_diag_event(GW_DIAG_OTA_RX_NOPBUF", glue)

    def test_ota4_patches_add_lines_only(self):
        diag = (ROOT / "fw/patches/0014-diag-wifi-test-events.patch").read_text()
        events = ("AP_OPEN", "AP_CLOSE", "AP_FAIL", "STA_CHANNEL", "STA_JOINED", "STA_LINK_LOST",
                  "WIFI_DROP_TEST", "BOOT_CUT", "OTA_POOL_MIN", "OTA_RX_NOPBUF")
        glue = "".join((SRC / n).read_text() for n in ("gw_prov.c", "gw_ota.c", "gw_boot.c"))
        for event in events:
            self.assertIn("+    GW_DIAG_%s," % event, diag)
            self.assertIn('"%s"' % event.lower(), diag)
            self.assertIn("GW_DIAG_%s" % event, glue)
        eth = (ROOT / "fw/patches/0015-ethernetif-rx-nopbuf-counter.patch").read_bytes()
        self.assertIn(b"+volatile u32_t gw_eth_rx_nopbuf;\r\n", eth)
        self.assertIn(b"+\t\t++gw_eth_rx_nopbuf;\r\n", eth)
        self.assertEqual(eth.count(b"++gw_eth_rx_nopbuf"), 1)
        # ethernetif.c: added lines only. gateway_diag.c: only the last name
        # of the table gains a comma.
        removed = [l for l in eth.split(b"\n") if l.startswith(b"-") and not l.startswith(b"---")]
        self.assertEqual(removed, [])
        removed = [l for l in diag.split("\n") if l.startswith("-") and not l.startswith("---")]
        self.assertEqual(removed, ['-    "mdns_up", "mdns_error"'])
        self.assertIn('+    "mdns_up", "mdns_error",\n', diag)

    def test_ota4_wifi_test_hooks(self):
        """POST /ap/open, /ap/close, /wifi/drop-test run through the FSM in
        the manager; GET /wifi reads a snapshot; nothing secret is shown."""
        glue = (SRC / "gw_ota.c").read_text()
        test = re.search(r"static void send_test\(.*?\n\}", glue, re.S).group(0)
        self.assertLess(test.index("!gw_boot_ota_allowed()"), test.index("gw_prov_test("))
        self.assertIn("GW_PROV_TEST_DROP", test)
        api = re.search(r"int gw_prov_test\(enum gw_prov_test test.*?\n\}", self.source, re.S).group(0)
        self.assertIn("GWE_TEST_AP_OPEN, GWE_TEST_AP_CLOSE, GWE_TEST_DROP", api)
        self.assertIn("xSemaphoreTake(s_test_done, pdMS_TO_TICKS(GW_PROV_TEST_WAIT_MS))", api)
        finish = re.search(r"static void test_finish\(.*?\n\}", self.source, re.S).group(0)
        order = [finish.index(x) for x in ("test_reply(seq, code, buf);",
                                           "vTaskDelay(pdMS_TO_TICKS(GW_PROV_TEST_DROP_DELAY_MS));",
                                           "force_link_lost();")]
        self.assertEqual(order, sorted(order))
        lost = re.search(r"static void force_link_lost\(void\)\n\{.*?\n\}", self.source, re.S).group(0)
        order = [lost.index(x) for x in ("gw_sdk_disconnect();", "s_sta_ip = 0;",
                                         "dispatch(GWE_LINK_LOST, 0, gw_now_ms());")]
        self.assertEqual(order, sorted(order))
        self.assertIn("out->start_ap && s_ap_up", finish)
        dispatch = re.search(r"static void dispatch\(uint8_t ev, uint32_t arg, uint32_t at\)\n\{.*?\n\}",
                             self.source, re.S).group(0)
        self.assertIn("test_finish(ev, arg, &out);", dispatch)
        view = re.search(r"int gw_prov_wifi_text\(.*?\n\}", self.source, re.S).group(0)
        for call in ("wifi_get_", "wext_", "gw_sdk_sta_channel", "gw_sdk_sta_rssi", "sample_wifi"):
            self.assertNotIn(call, view)
        for text in (view, test, finish):
            for banned in ("password", "passphrase", "bssid", "mac"):
                self.assertNotIn(banned, text.lower())

    def test_ota4_boot_cut_glue(self):
        boot = (SRC / "gw_boot.c").read_text()
        decide = re.search(r"static void decide\(void\)\s*\{.*?\n\}", boot, re.S).group(0)
        cut = decide[decide.index("if (info.cut_hit)"):]
        self.assertLess(cut.index("gateway_diag_event(GW_DIAG_BOOT_CUT"), cut.index("ota_platform_reset();"))
        self.assertNotIn("BOOT_EVENT_FLUSH_MS", cut[:cut.index("ota_platform_reset();")])
        self.assertLess(decide.index("if (info.cut_hit)"),
                        decide.index("if (info.state == GW_BOOT_ROLLBACK)"))
        self.assertIn("gw_boot_install_flags(rollback_test, cut)", boot)
        build = (ROOT / "fw/tools/build.sh").read_text()
        self.assertIn("((baseline)) || check_image_limits", build)
        self.assertIn('check_digest "$BASELINE_KM0_BOOT_SHA256"', build)
        self.assertIn('check_digest "$BASELINE_KM4_BOOT_SHA256"', build)


    def test_ota5_listener_survives_rejoin(self):
        """:8080 keeps its listener while the STA is down, rebinds only to a
        new non-zero address, with SO_REUSEADDR before bind()."""
        glue = (SRC / "gw_ota.c").read_text()
        listen = re.search(r"static int listen_on\(uint32_t ip_be\)\n\{.*?\n\}", glue, re.S).group(0)
        self.assertLess(listen.index("setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse))"),
                        listen.index("bind(fd,"))
        task = re.search(r"static void server_task\(void \*arg\)\n\{.*?\n\}", glue, re.S).group(0)
        self.assertIn("if (ip && ip != bound) {", task)
        self.assertNotIn("if (ip != bound)", task)
        self.assertIn("failures++ % SERVER_REBIND_LOG_EVERY == 0", task)
        self.assertLess(task.index("close(server);"), task.index("server = listen_on(ip);"))
        self.assertIn("return ip != 0 && ip == gw_prov_sta_ip();", glue)
        test = re.search(r"static void send_test\(.*?\n\}", glue, re.S).group(0)
        self.assertLess(test.index('printf("gw_ota: test %s: requested\\n", test_name(route));'),
                        test.index("gw_prov_test("))
        patch = (ROOT / "fw/patches/0017-listener-reuseaddr-rx-stall-event.patch").read_text()
        for name in ("example_socket_tcp_trx_1.c", "gateway_diag.c"):
            section = patch.split("+++ b/component/common/example/socket_tcp_trx/" + name, 1)[1]
            section = section.split("\n--- a/", 1)[0]
            self.assertIn("SO_REUSEADDR, &reuse, sizeof(reuse));", section)
        bridge = patch.split("example_socket_tcp_trx_1.c", 2)[2].split("\n--- a/", 1)[0]
        self.assertLess(bridge.index("SO_REUSEADDR"), bridge.index("memset(&server_addr"))

    def test_ota5_rx_watch_glue(self):
        """After every STA <-> STA+AP switch with the STA online the manager
        watches STA reception and rejoins at once when it stays silent."""
        src = self.source
        arm = re.search(r"static void rxwatch_arm\(const char \*after\)\n\{.*?\n\}", src, re.S).group(0)
        self.assertLess(arm.index("if (!s_sta_ip)"), arm.index("gw_prov_rxwatch_arm("))
        self.assertIn("gw_sdk_sta_probe_gateway();", arm)
        stop = re.search(r"static void ap_stop\(void\)\n\{.*?\n\}", src, re.S).group(0)
        self.assertLess(stop.index("gw_sdk_ap_stop();"), stop.index('rxwatch_arm("AP close");'))
        start = re.search(r"static int ap_start\(void\)\n\{.*?\n\}", src, re.S).group(0)
        self.assertLess(start.index("if (e != 0)"), start.index('rxwatch_arm("AP open");'))
        poll = re.search(r"static void rxwatch_poll\(void\)\n\{.*?\n\}", src, re.S).group(0)
        self.assertIn("!s_sta_ip || gw_sdk_scan_busy()", poll)
        lost = poll[poll.index("case GW_RXW_LOST:"):]
        order = [lost.index(x) for x in ("gateway_diag_event(GW_DIAG_STA_RX_STALL",
                                         "force_link_lost();", "break;")]
        self.assertEqual(order, sorted(order))
        self.assertIn("case GW_RXW_PROBE:\n        gw_sdk_sta_probe_gateway();", poll)
        loop = re.search(r"static void manager_task\(void \*arg\)\n\{.*?\n\}", src, re.S).group(0)
        self.assertLess(loop.index("supervise();"), loop.index("rxwatch_poll();"))
        sdk = (SRC / "gw_prov_sdk.c").read_text()
        probe = re.search(r"static void probe_gateway\(void \*ctx\)\n\{.*?\n\}", sdk, re.S).group(0)
        self.assertIn("s_probe_queued = 0;", probe)
        self.assertIn("!ip4_addr_isany(gw)", probe)
        self.assertIn("etharp_request(n, gw)", probe)
        self.assertIn("tcpip_callback_with_block(probe_gateway, NULL, 0)", sdk)
        self.assertIn("return (uint32_t)gw_eth_rx_sta_frames;", sdk)
        eth = (ROOT / "fw/patches/0016-ethernetif-sta-rx-counter.patch").read_bytes()
        self.assertIn(b"+volatile u32_t gw_eth_rx_sta_frames;\r\n", eth)
        self.assertIn(b"+\tif (netif_get_idx(netif) == 0)\r\n+\t\t++gw_eth_rx_sta_frames;\r\n", eth)
        removed = [l for l in eth.split(b"\n") if l.startswith(b"-") and not l.startswith(b"---")]
        self.assertEqual(removed, [])
        # The count comes before the pbuf allocation: a frame that found no
        # buffer still proves the radio receives.
        body = eth.decode().replace("\r", "")
        self.assertLess(body.index("++gw_eth_rx_sta_frames"), body.index("#if CONFIG_BRIDGE"))
        patch = (ROOT / "fw/patches/0017-listener-reuseaddr-rx-stall-event.patch").read_text()
        self.assertIn("+    GW_DIAG_STA_RX_STALL,", patch)
        self.assertIn('+    "sta_rx_stall"', patch)
        removed = [l for l in patch.split("\n") if l.startswith("-") and not l.startswith("---")]
        self.assertEqual(removed, ['-    "wifi_drop_test", "boot_cut", "ota_pool_min", "ota_rx_nopbuf"'])


if __name__ == "__main__":
    unittest.main()
