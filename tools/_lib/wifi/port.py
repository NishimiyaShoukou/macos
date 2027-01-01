"""Pinned Tab S8 macOS network stack. No SM8450 controller, MSI or DRAM addresses."""
import hashlib
import json
import subprocess as sp
from tempfile import TemporaryDirectory
from pathlib import Path

from .ath11k import OUT, MODULE, MODULE_REV, adapt_digest, require
from .upstream import GTS, GTS_REV, export


def adapt(src):
    """Use the upstream allocator, config helpers and privileged control socket verbatim
    except for bounded DMA translation, heap overflow and our own health checks.
    Keep the polling worker independent of the Tab's optional MSI controller.
    """
    def part(a, b):
        return src[src.index(a):src.index(b, src.index(a))]

    code = (part("// SPDX", "// Scan test") + part("#include <stdint.h>", "#define LOG") +
            '#define LOG(...) ((void)0)\n' +
            part("namespace {", "// ---- the endpoint") +
            '#include "GaokunAthWorker.inc"\n' +
            part("void *heapAlloc", "// A line equal") +
            part("int macFile", "  static const char *const kNames") +
            '  return gaokun_ath_file(base, data, size);\n}\n' +
            part("// ---- configuration space", "// ---- the scan test") +
            part("// ---- the kernel control", "// gts8-wifi-oslog=") +
            '}\nextern "C" void sheng_wifi_wake(void) { gaokun_wifi_wake_irq(); }\n'
            'extern "C" void gaokun_wifi_msi_quiesce(void) { msiQuiesce(); }\n'
            'extern "C" void native_wifi_logf(int, const char *, ...) {}\n' +
            part('extern "C" int sheng_wifi_file(const char *name, const uint8_t **data, size_t *size) {', "// Called on") +
            part("// Called on", "  uint32_t oslog") +
            '#include "GaokunAthRun.inc"\n}\n')
    # Preserve Tab S8's single IOVA free list. Translate the CPU side of each
    # allocation to one of the ten independent, virtually disjoint WC slabs.
    sig = "uint8_t *window, uint64_t windowPa"
    require(code.count(sig) == 2, "Tab S8 window ABI drift")
    code = '#include <IOKit/IOPlatformExpert.h>\n#include "GaokunAthDma.h"\n' + code.replace(sig, "GaokunAthDma *window, uint64_t windowPa")
    for old, new in (
        # TX and MSI use one sticky wait event. A second flag costs an extra
        # empty pump after each wake and has no independent consumer here.
        ("volatile uint32_t gWake;", ""),
        ("struct { uint8_t *va; uint64_t pa;", "struct { GaokunAthDma *va; uint64_t pa;"),
        ("bool memInit(uint8_t *va, uint64_t pa, uint32_t bytes) {",
         "bool memInit(GaokunAthDma *va, uint64_t pa, uint32_t bytes) {\n"
         "  if (!va || !va->valid(pa, bytes)) return false;"),
        ("bzero(va, 4096);", "bzero(va->base[0], GaokunAthDma::msi);"),
        ("!want || want > gMem.bytes", "!want || want > GaokunAthDma::slab"),
        ("start = (b.off + align - 1) & ~(align - 1)", "start = GaokunAthDma::start(b.off, align, n)"),
        ("    const uint32_t tail = b.size - pad - n;",
         "    auto *cpu = gMem.va->at(start, n);\n    if (!cpu) return nullptr;\n"
         "    const uint32_t tail = b.size - pad - n;"),
        ("bzero(gMem.va + start, n);", "bzero(cpu, n);"),
        ("return gMem.va + start;", "return cpu;"),
        ("  if (!q || q < gMem.va || q >= gMem.va + gMem.bytes) return;\n"
         "  const uint32_t off = uint32_t(q - gMem.va);",
         "  const uint32_t off = gMem.va->offset(q, 1);\n  if (off == gMem.bytes) return;"),
        ("memMap(void *p, size_t, int)", "memMap(void *p, size_t len, int)"),
        ("  return q >= gMem.va && q < gMem.va + gMem.bytes ? gMem.pa + uint64_t(q - gMem.va) : 0;",
         "  const uint32_t off = gMem.va->offset(q, len);\n  return off < gMem.bytes ? gMem.pa + off : 0;"),
        ("void *heapAlloc(size_t n) {", "void *heapAlloc(size_t n) {\n  if (n > SIZE_MAX - 16) return nullptr;"),
        ("  const uint32_t o = cfgOffset(off), w", "  if (!v || !cfgValid(cfgOffset(off), size)) return EINVAL;\n  const uint32_t o = cfgOffset(off), w"),
        ("  const uint32_t o = cfgOffset(off), at",
         "  if (!cfgValid(cfgOffset(off), size)) return EINVAL;\n"
         "  // Keep PCIe Device Control MRRS at 512 B (code 2) instead of Ath12kWifi@61c3fac's 128 B clamp.\n"
         "  if (uint32_t(off) == 0x80000008u && size == 2 && !(v & 0x7000u)) v |= 2u << 12;\n"
         "  const uint32_t o = cfgOffset(off), at"),
    ):
        require(code.count(old) == 1, "Tab S8 adapter drift: " + old)
        code = code.replace(old, new)
    return code


def adapt_net(src):
    """Adapt Tab S8's Gts8WifiNet.cpp for gaokun3:
    1. Tap inbound Ethernet frames into /dev/bpf via bpf_tap_in() before stripping
       the 14-byte header so IPConfiguration's router ARP probe completes immediately
       instead of stalling IPv4/DNS publish for 60 s.
    2. Make APPLE80211_IOC_POWER (power=1) idempotent when the radio is already on.
       Otherwise `nw_wifi_power(1)` unconditionally calls `clear_connection(NW_STA_IDLE)`,
       dropping active associations or aborting in-flight auto-join scans on redundant
       `setairportpower en0 on` / airportd power assertions.
    3. Post APPLE80211_M_SCAN_CACHE_UPDATED (event 15) at most once per completed
       scan generation when a normal end-of-list kScanResult walk actually delivered
       at least one non-stale record (never on aged-only skips, failed BSS lookups,
       copy_out failures, or repeated reads of the same unchanged cache).
    4. Report accurate supported/active PHY modes (802.11a/b/g/n/ac) matching
       Ath12kWifi@61c3fac src/nw_sta.c negotiated HT (len>=26) and 5 GHz VHT
       (len>=12 with valid HT) rules without overstating 802.11ax.
    5. Apply any deferred pre-ready Power SET (recorded while WCN6855 firmware was
       still loading) inside sheng_wifi_net_start() before auto-join starts.
    """
    ev_old = 'enum { kEvPowerChanged = 1, kEvSsidChanged = 2, kEvBssidChanged = 3, kEvLinkChanged = 4, kEvAssocDone = 9, kEvScanDone = 10 };'
    ev_new = 'enum { kEvPowerChanged = 1, kEvSsidChanged = 2, kEvBssidChanged = 3, kEvLinkChanged = 4, kEvAssocDone = 9, kEvScanDone = 10, kEvScanCacheUpdated = 15 };'
    require(src.count(ev_old) == 1, "Tab S8 wifi-net event enum drift")

    cursor_old = 'unsigned gScanCursor, gScanning;'
    cursor_new = 'unsigned gScanCursor, gScanning, gScanCacheGen = 1, gScanNotifiedGen = 0;\nbool gScanDelivered = false, gLivePowerSet = false;'
    require(src.count(cursor_old) == 1, "Tab S8 wifi-net scan cursor decl drift")

    scan_done_old = 'void on_scan_done() { __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE); gScanCursor = 0; post_event(kEvScanDone, nullptr, 0); }'
    scan_done_new = 'void on_scan_done() { __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE); gScanCursor = 0; gScanDelivered = false; ++gScanCacheGen; post_event(kEvScanDone, nullptr, 0); }'
    require(src.count(scan_done_old) == 1, "Tab S8 wifi-net on_scan_done drift")

    scan_cached_old = 'if (scanType == kScanTypeCached && nw_wifi_bss_count() > 0) { gScanCursor = 0; gResultsShown = 24; return 0; }'
    scan_cached_new = 'if (scanType == kScanTypeCached && nw_wifi_bss_count() > 0) { gScanCursor = 0; gScanDelivered = false; gResultsShown = 24; return 0; }'
    require(src.count(scan_cached_old) == 1, "Tab S8 wifi-net cached scan cursor drift")

    scan_start_old = 'gScanning = 1; gScanCursor = 0;'
    scan_start_new = 'gScanning = 1; gScanCursor = 0; gScanDelivered = false;'
    require(src.count(scan_start_old) == 2, "Tab S8 wifi-net scan start cursor drift")

    ev_log_old = '  if (code != kEvScanDone || error) log(6, "wifi-net: event %u bytes %u -> %d", code, static_cast<unsigned>(length), error);'
    ev_log_new = '  if ((code != kEvScanDone && code != kEvScanCacheUpdated) || error) log(6, "wifi-net: event %u bytes %u -> %d", code, static_cast<unsigned>(length), error);'
    require(src.count(ev_log_old) == 1, "Tab S8 wifi-net event log drift")

    clear_old = '    case kScanCacheClear: case kLocale: case kCountryCode: case kPowerSave: case kAuthType: case kCipherKey: return 0;'
    clear_new = '    case kScanCacheClear: gScanCursor = 0; gScanDelivered = false; gScanNotifiedGen = gScanCacheGen; return 0;\n    case kLocale: case kCountryCode: case kPowerSave: case kAuthType: case kCipherKey: return 0;'
    require(src.count(clear_old) == 1, "Tab S8 wifi-net kScanCacheClear drift")

    rx_old = (
        '  mbuf_pkthdr_setlen(m, length); mbuf_pkthdr_setrcvif(m, gIf);\n'
        '  mbuf_pkthdr_setheader(m, mbuf_data(m)); mbuf_adj(m, 14);   // the stack wants the Ethernet header apart from the payload'
    )
    rx_new = (
        '  mbuf_pkthdr_setlen(m, length); mbuf_pkthdr_setrcvif(m, gIf);\n'
        '  // Deliver inbound Ethernet frames to /dev/bpf before stripping the 14-byte header:\n'
        '  // ifnet_input() does not call bpf_tap_in(), and macOS IPConfiguration\'s arp_client_detect()\n'
        '  // reads router ARP replies via /dev/bpf (without this tap, RouterARP stalls IPv4/DNS\n'
        '  // publish for 60 s). Lock-free early return when no BPF listener is attached.\n'
        '  bpf_tap_in(gIf, DLT_EN10MB, m, nullptr, 0);\n'
        '  mbuf_pkthdr_setheader(m, mbuf_data(m)); mbuf_adj(m, 14);   // the stack wants the Ethernet header apart from the payload'
    )
    require(src.count(rx_old) == 1, "Tab S8 wifi-net rx bpf_tap_in drift")
    old = (
        '    case kPower: { uint32_t in[6]; if (copy_in(rq, in, sizeof in)) return EFAULT; '
        'gUserJoin = true; gPower = in[2] != 0; log(6, "wifi-net: power set %u", in[2]); '
        'if (!gPower) disconnect_user(); nw_wifi_power(gPower); sheng_wifi_wake(); '
        'post_event(kEvPowerChanged, nullptr, 0); return 0; }'
    )
    new = (
        '    case kPower: {\n'
        '      uint32_t in[6]; if (copy_in(rq, in, sizeof in)) return EFAULT;\n'
        '      const bool want = in[2] != 0;\n'
        '      lck_mtx_lock(gLock);\n'
        '      gUserJoin = true; gLivePowerSet = true;\n'
        '      nw_wifi_status raw{}; nw_wifi_status_get(&raw);\n'
        '      if (want && gPower && raw.state != NW_STA_OFF) {\n'
        '        lck_mtx_unlock(gLock);\n'
        '        log(6, "wifi-net: power set 1 (already on, state=%u)", unsigned(raw.state));\n'
        '        post_event(kEvPowerChanged, nullptr, 0);\n'
        '        return 0;\n'
        '      }\n'
        '      gPower = want;\n'
        '      if (!gPower) disconnect_user();\n'
        '      nw_wifi_power(gPower); sheng_wifi_wake();\n'
        '      lck_mtx_unlock(gLock);\n'
        '      log(6, "wifi-net: power set %u", in[2]);\n'
        '      post_event(kEvPowerChanged, nullptr, 0); return 0;\n'
        '    }'
    )
    require(src.count(old) == 1, "Tab S8 wifi-net kPower drift")

    phy_old = '  case kPhyMode: w[0] = 1; w[1] = 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40; w[2] = st.state == NW_STA_UP ? 0x8 : 0; return copy_out(rq, w, 12);'
    phy_new = (
        '  case kPhyMode: {\n'
        '    // Match Ath12kWifi@61c3fac src/nw_sta.c negotiated PHY rules: HT requires\n'
        '    // a full 26-byte HT Capabilities IE; VHT requires HT + 5 GHz + full 12-byte\n'
        '    // VHT Capabilities IE. nw_sta.c does not negotiate HE (802.11ax) yet.\n'
        '    uint32_t active = 0;\n'
        '    if (st.state == NW_STA_UP) {\n'
        '      bool hasVht = false, hasHt = false;\n'
        '      nw_bss_info b{};\n'
        '      const int count = nw_wifi_bss_count();\n'
        '      for (int i = 0; i < count; ++i) {\n'
        '        if (!nw_wifi_bss_get(i, &b) && !memcmp(b.bssid, st.bssid, 6)) {\n'
        '          const size_t n = b.ie_len <= sizeof(b.ie) ? b.ie_len : sizeof(b.ie);\n'
        '          for (size_t pos = 0; pos + 2 <= n; ) {\n'
        '            const uint8_t id = b.ie[pos], len = b.ie[pos + 1];\n'
        '            if (pos + 2 + len > n) break;\n'
        '            if (id == 45 && len >= 26) hasHt = true;\n'
        '            else if (id == 191 && len >= 12) hasVht = true;\n'
        '            pos += 2 + len;\n'
        '          }\n'
        '          break;\n'
        '        }\n'
        '      }\n'
        '      if (hasHt && hasVht && st.freq_mhz >= 4900) active = 0x80u;\n'
        '      else if (hasHt) active = 0x10u;\n'
        '      else active = st.freq_mhz >= 4900 ? 0x2u : 0x8u;\n'
        '    }\n'
        '    w[0] = 1;\n'
        '    w[1] = 0x1u | 0x2u | 0x4u | 0x8u | 0x10u | 0x80u;\n'
        '    w[2] = active;\n'
        '    return copy_out(rq, w, 12);\n'
        '  }'
    )
    require(src.count(phy_old) == 1, "Tab S8 wifi-net kPhyMode drift")

    scan_old = (
        '  case kScanResult: {\n'
        '    // A held network that has not been heard for a minute is passed over (WifiScanPolicy.h).\n'
        '    nw_bss_info b; const int count = nw_wifi_bss_count();\n'
        '    do {\n'
        '      if (gScanCursor >= static_cast<unsigned>(count) || nw_wifi_bss_get(static_cast<int>(gScanCursor), &b)) { gScanCursor = 0; return EIO; }   // after the last record\n'
        '      gScanCursor++;\n'
        '    } while (sheng_wifi_held_stale(b.age_ms));\n'
        '    fill_result(out.res, b, rq.req_len);\n'
        '    if (gResultsShown < 24) { ++gResultsShown; log(6, "wifi-net: scan result %u: %u MHz, %d dBm, name of %u bytes", gScanCursor, b.freq_mhz, b.signal_dbm, b.ssid_len); }\n'
        '    return copy_out(rq, &out.res, sizeof out.res); }'
    )
    scan_new = (
        '  case kScanResult: {\n'
        '    // A held network that has not been heard for a minute is passed over (WifiScanPolicy.h).\n'
        '    nw_bss_info b; const int count = nw_wifi_bss_count();\n'
        '    do {\n'
        '      if (gScanCursor >= static_cast<unsigned>(count)) {\n'
        '        const bool notify = gScanDelivered && gScanNotifiedGen != gScanCacheGen;\n'
        '        gScanCursor = 0; gScanDelivered = false;\n'
        '        if (notify) { gScanNotifiedGen = gScanCacheGen; post_event(kEvScanCacheUpdated, nullptr, 0); }\n'
        '        return EIO;\n'
        '      }\n'
        '      if (nw_wifi_bss_get(static_cast<int>(gScanCursor), &b)) {\n'
        '        gScanCursor = 0; gScanDelivered = false;\n'
        '        return EIO;\n'
        '      }\n'
        '      gScanCursor++;\n'
        '    } while (sheng_wifi_held_stale(b.age_ms));\n'
        '    fill_result(out.res, b, rq.req_len);\n'
        '    if (gResultsShown < 24) { ++gResultsShown; log(6, "wifi-net: scan result %u: %u MHz, %d dBm, name of %u bytes", gScanCursor, b.freq_mhz, b.signal_dbm, b.ssid_len); }\n'
        '    const int rc = copy_out(rq, &out.res, sizeof out.res);\n'
        '    if (!rc) gScanDelivered = true;\n'
        '    return rc; }'
    )
    require(src.count(scan_old) == 1, "Tab S8 wifi-net kScanResult drift")

    attach_old = (
        '  bool attached = false;\n'
        '  for (unsigned waited = 0; !(attached = sheng_ethernet_wifi_attach(ethernet_output, request, kernelRequest)) && waited < 30000; waited += 100) IOSleep(100);\n'
        '  if (!attached) { log(3, "wifi-net: no Ethernet controller (ethernet=1) to carry the module\'s frames"); return; }\n'
        '  gIf = sheng_ethernet_ifnet();'
    )
    attach_new = (
        '  auto applyPreReadyPower = []() {\n'
        '    const int pre = gaokun_wifi_consume_preready_power();\n'
        '    if (pre < 0) return;\n'
        '    gUserJoin = true;\n'
        '    const bool want = pre != 0;\n'
        '    nw_wifi_status raw{}; nw_wifi_status_get(&raw);\n'
        '    if (want && gPower && raw.state != NW_STA_OFF) return;\n'
        '    if (!want && !gPower && raw.state == NW_STA_OFF) return;\n'
        '    gPower = want;\n'
        '    nw_wifi_power(want); sheng_wifi_wake();\n'
        '    log(6, "wifi-net: applied deferred pre-ready power %u", unsigned(want));\n'
        '  };\n'
        '  lck_mtx_lock(gLock);\n'
        '  applyPreReadyPower();\n'
        '  lck_mtx_unlock(gLock);\n'
        '  bool attached = false;\n'
        '  for (unsigned waited = 0; !(attached = sheng_ethernet_wifi_attach(ethernet_output, request, kernelRequest)) && waited < 30000; waited += 100) IOSleep(100);\n'
        '  if (!attached) { log(3, "wifi-net: no Ethernet controller (ethernet=1) to carry the module\'s frames"); return; }\n'
        '  lck_mtx_lock(gLock);\n'
        '  if (!gLivePowerSet) applyPreReadyPower();\n'
        '  else (void)gaokun_wifi_consume_preready_power();\n'
        '  lck_mtx_unlock(gLock);\n'
        '  gIf = sheng_ethernet_ifnet();'
    )
    require(src.count(attach_old) == 1, "Tab S8 wifi-net attach handover drift")

    link_old = (
        'void post_link(bool up) {\n'
        '  gLinkUpMs = up ? continuous_ms() : 0;\n'
        '  sheng_ethernet_wifi_link(up);   // the family posts the link events and sets the interface\'s flags\n'
        '}'
    )
    link_new = (
        'int gLastLinkQuality = -99;\n'
        'void update_link_quality(bool up, int rssi) {\n'
        '  if (!gIf) return;\n'
        '  int q = -2;\n'
        '  if (!gPower) q = -2;\n'
        '  else if (!up) q = -1;\n'
        '  else if (rssi == 0 || rssi >= -67) q = 100;\n'
        '  else if (rssi >= -80) q = 50;\n'
        '  else q = 20;\n'
        '  if (q == gLastLinkQuality) return;\n'
        '  if (ifnet_set_link_quality(gIf, q) == 0) gLastLinkQuality = q;\n'
        '}\n'
        'void post_link(bool up) {\n'
        '  gLinkUpMs = up ? continuous_ms() : 0;\n'
        '  sheng_ethernet_wifi_link(up);   // the family posts the link events and sets the interface\'s flags\n'
        '  if (!up) update_link_quality(false, 0);\n'
        '}'
    )
    require(src.count(link_old) == 1, "Tab S8 wifi-net post_link drift")

    conn_old = (
        '    link_event ev; memset(&ev, 0, sizeof ev); ev.rssi = st.signal_dbm; ev.noise = static_cast<uint16_t>(-95); ev.snr = st.signal_dbm > -95 ? st.signal_dbm + 95 : 0;\n'
        '    post_event(kEvLinkChanged, &ev, sizeof ev);'
    )
    conn_new = (
        '    link_event ev; memset(&ev, 0, sizeof ev); ev.rssi = st.signal_dbm; ev.noise = static_cast<uint16_t>(-95); ev.snr = st.signal_dbm > -95 ? st.signal_dbm + 95 : 0;\n'
        '    post_event(kEvLinkChanged, &ev, sizeof ev);\n'
        '    update_link_quality(true, st.signal_dbm);'
    )
    require(src.count(conn_old) == 1, "Tab S8 wifi-net on_connect_done drift")

    upd_old = (
        '  link_event event{}; event.rssi = status->signal_dbm;\n'
        '  event.noise = static_cast<uint16_t>(-95); event.snr = status->signal_dbm > -95 ? status->signal_dbm + 95 : 0;\n'
        '  post_event(kEvLinkChanged, &event, sizeof event);'
    )
    upd_new = (
        '  link_event event{}; event.rssi = status->signal_dbm;\n'
        '  event.noise = static_cast<uint16_t>(-95); event.snr = status->signal_dbm > -95 ? status->signal_dbm + 95 : 0;\n'
        '  post_event(kEvLinkChanged, &event, sizeof event);\n'
        '  update_link_quality(true, status->signal_dbm);'
    )
    require(src.count(upd_old) == 1, "Tab S8 wifi-net on_link_update drift")

    # Use the same Apple80211 notification as Tab S8's power ioctl.
    # The poller already sees a powered, idle radio unless a pre-ready power-off ran.
    return (
        'extern "C" int gaokun_wifi_consume_preready_power(void);\n'
        + src.replace(ev_old, ev_new)
             .replace(cursor_old, cursor_new)
             .replace(scan_done_old, scan_done_new)
             .replace(scan_cached_old, scan_cached_new)
             .replace(scan_start_old, scan_start_new)
             .replace(ev_log_old, ev_log_new)
             .replace(clear_old, clear_new)
             .replace(rx_old, rx_new)
             .replace(old, new)
             .replace(phy_old, phy_new)
             .replace(scan_old, scan_new)
             .replace(attach_old, attach_new)
             .replace(link_old, link_new)
             .replace(conn_old, conn_new)
             .replace(upd_old, upd_new)
        + '\nextern "C" void gaokun_wifi_power_ready(void);\n'
        + 'extern "C" void gaokun_wifi_power_ready(void) {\n'
        + '  if (gIf) post_event(kEvPowerChanged, nullptr, 0);\n}\n'
    )


def adapt_net_ps(src):
    """Wire opt-in WCN6855 WMI STA BMPS (default-OFF when gk-wifi-ps is omitted,
    opt-in via gk-wifi-ps=1 or kern.gaokun_wifi_ps_enable=1, hard kill-switch
    via gk-wifi-ps=0) into the already-adapted Gts8WifiNet.cpp:
    1. Parse gk-wifi-ps boot-arg (omitted = opt-in OFF, 1 = opt-in ON, 0 = hard
       kill-switch) on sheng_wifi_net_start() and queue initial nw_wifi_set_power_save().
    2. Wire Apple80211 kPowerSave (type 5) SET & GET using GaokunWifiPs.h (gated
       on opt-in so airportd cannot silently enable BMPS when gk-wifi-ps is omitted).
    3. Publish live BMPS status via single-publisher worker-thread IORegistry
       (GaokunWifiPs) and sysctls kern.gaokun_wifi_ps (RD summary),
       kern.gaokun_wifi_ps_enable (root RW), and kern.gaokun_wifi_ps_timeout_ms
       (root RW, strictly clamped [100..10000], rejecting 0 with EINVAL; ENODEV
       when kill-switched).
    """
    hdr_old = '#include "WifiScanPolicy.h"\n'
    hdr_new = (
        '#include "WifiScanPolicy.h"\n'
        '#include <libkern/c++/OSString.h>\n'
        '#include <sys/sysctl.h>\n'
        '#include <sys/kauth.h>\n'
        '#include <pexpert/pexpert.h>\n'
        '#include "GaokunWifiPs.h"\n'
    )
    require(src.count(hdr_old) == 1, "Tab S8 wifi-net ps header drift")

    glob_old = 'bool gScanDelivered = false, gLivePowerSet = false;'
    glob_new = (
        'bool gScanDelivered = false, gLivePowerSet = false;\n'
        'uint32_t gPsReady = 0;\n'
        'uint32_t gPsUiSeq = 1;\n'
        'gaokun_wifi_ps::Policy gPsPolicy{};\n'
        'gaokun_wifi_ps::PropertySync gPsPropSync{};\n'
        'void mark_ps_ui_dirty() {\n'
        '  __atomic_add_fetch(&gPsUiSeq, 1u, __ATOMIC_RELEASE);\n'
        '}\n'
        'extern "C" void gaokun_wifi_ps_sync_property(void);\n'
        'extern "C" void gaokun_wifi_ps_sync_property(void) {\n'
        '  if (!__atomic_load_n(&gPsReady, __ATOMIC_ACQUIRE)) return;\n'
        '  // Read both monotonic sequence tokens BEFORE snapshotting state so\n'
        '  // any concurrent producer update cannot be missed or overwritten.\n'
        '  const uint32_t hwSeq = nw_wifi_ps_seq();\n'
        '  const uint32_t uiSeq = __atomic_load_n(&gPsUiSeq, __ATOMIC_ACQUIRE);\n'
        '  if (!gPsPropSync.needsCheck(hwSeq, uiSeq)) return;\n'
        '  gaokun_wifi_ps::Policy pol{};\n'
        '  bool radioOn = false;\n'
        '  lck_mtx_lock(gLock);\n'
        '  pol = gPsPolicy;\n'
        '  radioOn = gPower;\n'
        '  lck_mtx_unlock(gLock);\n'
        '  nw_wifi_ps_status hw{};\n'
        '  nw_wifi_ps_status_get(&hw);\n'
        '  nw_wifi_status st{};\n'
        '  nw_wifi_status_get(&st);\n'
        '  char summary[gaokun_wifi_ps::kSummaryBufferBytes]{};\n'
        '  if (pol.formatSummary(summary, sizeof(summary), hw, radioOn && st.state != NW_STA_OFF, st.state == NW_STA_UP) <= 0) return;\n'
        '  if (!gPsPropSync.differs(summary)) {\n'
        '    gPsPropSync.commit(hwSeq, uiSeq, summary);\n'
        '    return;\n'
        '  }\n'
        '  if (auto *plat = IOService::getPlatform()) {\n'
        '    if (auto *s = OSString::withCString(summary)) {\n'
        '      plat->setProperty("GaokunWifiPs", s);\n'
        '      s->release();\n'
        '      gPsPropSync.commit(hwSeq, uiSeq, summary);\n'
        '    }\n'
        '  }\n'
        '}'
    )
    require(src.count(glob_old) == 1, "Tab S8 wifi-net ps globals drift")

    conn_old = '    update_link_quality(true, st.signal_dbm);\n  }\n}'
    conn_new = '    update_link_quality(true, st.signal_dbm);\n  }\n  mark_ps_ui_dirty();\n}'
    require(src.count(conn_old) == 1, "Tab S8 wifi-net ps on_connect_done drift")

    lost_old = 'void on_link_lost(int reason) {\n  log(6, "wifi-net: link lost: reason %d", reason);\n  gAssocResult = kAssocFailed;\n  post_link_down(true, reason);\n}'
    lost_new = 'void on_link_lost(int reason) {\n  log(6, "wifi-net: link lost: reason %d", reason);\n  gAssocResult = kAssocFailed;\n  post_link_down(true, reason);\n  mark_ps_ui_dirty();\n}'
    require(src.count(lost_old) == 1, "Tab S8 wifi-net ps on_link_lost drift")

    set_old = '    case kLocale: case kCountryCode: case kPowerSave: case kAuthType: case kCipherKey: return 0;'
    set_new = (
        '    case kPowerSave: {\n'
        '      uint32_t rawIn[2] = {};\n'
        '      const void *payload = nullptr;\n'
        '      if (rq.req_len > 0u) {\n'
        '        if (!rq.req_data) return EINVAL;\n'
        '        const size_t copyBytes = rq.req_len < sizeof(rawIn) ? rq.req_len : sizeof(rawIn);\n'
        '        if (copy_in(rq, rawIn, copyBytes)) return EFAULT;\n'
        '        payload = rawIn;\n'
        '      }\n'
        '      uint32_t mode = 0;\n'
        '      if (!gaokun_wifi_ps::decodeApple80211Mode(rq.req_len, payload, rq.req_val, &mode)) return EINVAL;\n'
        '      bool changed = false, modeChanged = false;\n'
        '      bool wantEn = false, ks = false;\n'
        '      uint32_t toMs = gaokun_wifi_ps::kDefaultInactivityMs;\n'
        '      lck_mtx_lock(gLock);\n'
        '      const uint32_t prevMode = gPsPolicy.effectiveAppleMode();\n'
        '      const int rc = gPsPolicy.applyAppleMode(mode, &changed);\n'
        '      modeChanged = (gPsPolicy.effectiveAppleMode() != prevMode);\n'
        '      wantEn = gPsPolicy.enabled; toMs = gPsPolicy.timeoutMs; ks = gPsPolicy.killSwitched;\n'
        '      if (!rc && changed) {\n'
        '        nw_wifi_set_power_save(wantEn ? 1 : 0, static_cast<int>(toMs));\n'
        '      }\n'
        '      lck_mtx_unlock(gLock);\n'
        '      if (!rc) {\n'
        '        if (changed || modeChanged) {\n'
        '          mark_ps_ui_dirty();\n'
        '          sheng_wifi_wake();\n'
        '        }\n'
        '        log(6, "wifi-net: powersave set %u (en=%u to=%u ks=%u)", mode, unsigned(wantEn), toMs, unsigned(ks));\n'
        '      }\n'
        '      return rc;\n'
        '    }\n'
        '    case kLocale: case kCountryCode: case kAuthType: case kCipherKey: return 0;'
    )
    require(src.count(set_old) == 1, "Tab S8 wifi-net kPowerSave SET drift")

    get_old = '  case kPowerSave: return answer_value(rq, 0);'
    get_new = (
        '  case kPowerSave: {\n'
        '    lck_mtx_lock(gLock);\n'
        '    const uint32_t mode = gPsPolicy.effectiveAppleMode();\n'
        '    lck_mtx_unlock(gLock);\n'
        '    return answer_value(rq, mode);\n'
        '  }'
    )
    require(src.count(get_old) == 1, "Tab S8 wifi-net kPowerSave GET drift")

    start_old = '  gGrp = lck_grp_alloc_init("wifi-net", LCK_GRP_ATTR_NULL); gLock = lck_mtx_alloc_init(gGrp, LCK_ATTR_NULL);\n'
    start_new = (
        '  gGrp = lck_grp_alloc_init("wifi-net", LCK_GRP_ATTR_NULL); gLock = lck_mtx_alloc_init(gGrp, LCK_ATTR_NULL);\n'
        '  {\n'
        '    uint32_t psArg = 0;\n'
        '    const bool hasPsArg = PE_parse_boot_argn("gk-wifi-ps", &psArg, sizeof psArg);\n'
        '    lck_mtx_lock(gLock);\n'
        '    gPsPolicy.init(hasPsArg, psArg);\n'
        '    const bool wantEn = gPsPolicy.enabled;\n'
        '    const uint32_t toMs = gPsPolicy.timeoutMs;\n'
        '    const bool ks = gPsPolicy.killSwitched;\n'
        '    nw_wifi_set_power_save(wantEn ? 1 : 0, static_cast<int>(toMs));\n'
        '    lck_mtx_unlock(gLock);\n'
        '    mark_ps_ui_dirty();\n'
        '    __atomic_store_n(&gPsReady, 1u, __ATOMIC_RELEASE);\n'
        '    sheng_wifi_wake();\n'
        '    log(6, "wifi-net: sta ps boot policy en=%u to=%u ks=%u", unsigned(wantEn), toMs, unsigned(ks));\n'
        '  }\n'
    )
    require(src.count(start_old) == 1, "Tab S8 wifi-net ps start init drift")

    sysctls = (
        '\nnamespace {\n'
        'int gaokun_wifi_ps_int_rw(struct sysctl_req *req, int cur, int *outNew, bool *outChanged) {\n'
        '  *outChanged = false;\n'
        '  int err = SYSCTL_OUT(req, &cur, sizeof(cur));\n'
        '  if (err || !req->newptr) return err;\n'
        '  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;\n'
        '  if (req->newlen != sizeof(cur)) return EINVAL;\n'
        '  int next = 0;\n'
        '  err = SYSCTL_IN(req, &next, sizeof(next));\n'
        '  if (err) return err;\n'
        '  *outNew = next;\n'
        '  *outChanged = true;\n'
        '  return 0;\n'
        '}\n'
        'int gaokun_wifi_ps_sysctl SYSCTL_HANDLER_ARGS {\n'
        '#pragma unused(oidp, arg1, arg2)\n'
        '  if (req->newptr) return EPERM;\n'
        '  gaokun_wifi_ps::Policy pol{};\n'
        '  nw_wifi_ps_status hw{};\n'
        '  bool radioOn = false, assoc = false;\n'
        '  if (__atomic_load_n(&gPsReady, __ATOMIC_ACQUIRE)) {\n'
        '    lck_mtx_lock(gLock);\n'
        '    pol = gPsPolicy;\n'
        '    radioOn = gPower;\n'
        '    lck_mtx_unlock(gLock);\n'
        '    nw_wifi_ps_status_get(&hw);\n'
        '    nw_wifi_status st{};\n'
        '    nw_wifi_status_get(&st);\n'
        '    radioOn = radioOn && st.state != NW_STA_OFF;\n'
        '    assoc = st.state == NW_STA_UP;\n'
        '  } else {\n'
        '    pol.enabled = false; pol.appleMode = gaokun_wifi_ps::kAppleModeOff;\n'
        '  }\n'
        '  char text[gaokun_wifi_ps::kSummaryBufferBytes]{};\n'
        '  const int n = pol.formatSummary(text, sizeof(text), hw, radioOn, assoc);\n'
        '  if (n <= 0) return EOVERFLOW;\n'
        '  return SYSCTL_OUT(req, text, static_cast<size_t>(n));\n'
        '}\n'
        'int gaokun_wifi_ps_enable_sysctl SYSCTL_HANDLER_ARGS {\n'
        '#pragma unused(oidp, arg1, arg2)\n'
        '  const bool ready = __atomic_load_n(&gPsReady, __ATOMIC_ACQUIRE) != 0;\n'
        '  int cur = 0;\n'
        '  if (ready) {\n'
        '    lck_mtx_lock(gLock);\n'
        '    cur = (!gPsPolicy.killSwitched && gPsPolicy.enabled) ? 1 : 0;\n'
        '    lck_mtx_unlock(gLock);\n'
        '  }\n'
        '  int next = 0; bool changed = false;\n'
        '  const int err = gaokun_wifi_ps_int_rw(req, cur, &next, &changed);\n'
        '  if (err || !changed) return err;\n'
        '  if (!ready) return ENODEV;\n'
        '  bool polChanged = false;\n'
        '  lck_mtx_lock(gLock);\n'
        '  const int rc = gPsPolicy.applySysctlEnable(next, &polChanged);\n'
        '  if (!rc && polChanged) {\n'
        '    nw_wifi_set_power_save(gPsPolicy.enabled ? 1 : 0, static_cast<int>(gPsPolicy.timeoutMs));\n'
        '  }\n'
        '  lck_mtx_unlock(gLock);\n'
        '  if (!rc && polChanged) {\n'
        '    mark_ps_ui_dirty();\n'
        '    sheng_wifi_wake();\n'
        '  }\n'
        '  return rc;\n'
        '}\n'
        'int gaokun_wifi_ps_timeout_sysctl SYSCTL_HANDLER_ARGS {\n'
        '#pragma unused(oidp, arg1, arg2)\n'
        '  const bool ready = __atomic_load_n(&gPsReady, __ATOMIC_ACQUIRE) != 0;\n'
        '  int cur = 0;\n'
        '  if (ready) {\n'
        '    lck_mtx_lock(gLock);\n'
        '    cur = gPsPolicy.killSwitched ? 0 : static_cast<int>(gPsPolicy.timeoutMs);\n'
        '    lck_mtx_unlock(gLock);\n'
        '  }\n'
        '  int next = 0; bool changed = false;\n'
        '  const int err = gaokun_wifi_ps_int_rw(req, cur, &next, &changed);\n'
        '  if (err || !changed) return err;\n'
        '  if (!ready) return ENODEV;\n'
        '  bool polChanged = false;\n'
        '  lck_mtx_lock(gLock);\n'
        '  const int rc = gPsPolicy.applySysctlTimeoutMs(next, &polChanged);\n'
        '  if (!rc && polChanged) {\n'
        '    nw_wifi_set_power_save(gPsPolicy.enabled ? 1 : 0, static_cast<int>(gPsPolicy.timeoutMs));\n'
        '  }\n'
        '  lck_mtx_unlock(gLock);\n'
        '  if (!rc && polChanged) {\n'
        '    mark_ps_ui_dirty();\n'
        '    sheng_wifi_wake();\n'
        '  }\n'
        '  return rc;\n'
        '}\n'
        '}  // namespace\n'
        'SYSCTL_PROC(_kern, OID_AUTO, gaokun_wifi_ps, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,\n'
        '            nullptr, 0, gaokun_wifi_ps_sysctl, "A",\n'
        '            "WCN6855 WMI STA BMPS policy and firmware status");\n'
        'SYSCTL_PROC(_kern, OID_AUTO, gaokun_wifi_ps_enable, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,\n'
        '            nullptr, 0, gaokun_wifi_ps_enable_sysctl, "I",\n'
        '            "Enable (1) or disable (0) WCN6855 WMI STA BMPS (ENODEV if gk-wifi-ps=0)");\n'
        'SYSCTL_PROC(_kern, OID_AUTO, gaokun_wifi_ps_timeout_ms, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,\n'
        '            nullptr, 0, gaokun_wifi_ps_timeout_sysctl, "I",\n'
        '            "WCN6855 WMI STA BMPS inactivity timeout in ms [100..10000]");\n'
    )
    return (
        src.replace(hdr_old, hdr_new, 1)
           .replace(glob_old, glob_new, 1)
           .replace(conn_old, conn_new, 1)
           .replace(lost_old, lost_new, 1)
           .replace(set_old, set_new, 1)
           .replace(get_old, get_new, 1)
           .replace(start_old, start_new, 1)
        + sysctls
    )


def adapt_net_scan(src):
    """Wire default-ON connected-state background scan suppression (emergency
    kill-switch gk-wifi-cscan=0, runtime rollback kern.gaokun_wifi_scan_suppress=0)
    into the already-adapted Gts8WifiNet.cpp:
    1. Suppress unsolicited periodic off-channel passive/background scans while
       strongly associated (NW_STA_UP, settled >= 15 s, RSSI > -75 dBm) via
       GaokunWifiScanPolicy.h, while preserving unassociated auto-join, weak-RSSI
       roaming, directed SSID probes, kScanCacheClear refreshes, explicit active
       UI/CoreWLAN scans (including channel-list scans such as System Settings),
       and home-channel scans.
    2. Use a dedicated leaf mutex (gScanLock) to avoid any lock-order inversion
       with gLock (e.g. kPower -> disconnect_user -> post_link), pre-allocate
       gCachedScan in sheng_wifi_net_start(), and track gHwScanning/gCachedPending
       under gScanLock so a delayed cached-scan timer can never prematurely end
       an active hardware scan or mask sheng_wifi_air_mark().
    3. Export live telemetry and root-only runtime controls via sysctls:
       kern.gaokun_wifi_scan, kern.gaokun_wifi_scan_suppress,
       kern.gaokun_wifi_scan_rssi_dbm, and kern.gaokun_wifi_scan_interval_s.
    """
    hdr_old = '#include "GaokunWifiPs.h"\n'
    hdr_new = (
        '#include "GaokunWifiPs.h"\n'
        '#include "GaokunWifiScanPolicy.h"\n'
    )
    require(src.count(hdr_old) == 1, "Tab S8 wifi-net scan header drift")

    glob_old = 'uint32_t gPsReady = 0;\n'
    glob_new = (
        'uint32_t gPsReady = 0;\n'
        'uint32_t gScanPolicyReady = 0;\n'
        'lck_mtx_t *gScanLock = nullptr;\n'
        'bool gHwScanning = false, gCachedPending = false;\n'
        'gaokun_wifi_scan::Policy gScanPolicy{};\n'
    )
    require(src.count(glob_old) == 1, "Tab S8 wifi-net scan globals drift")

    scan_done_old = (
        'void on_scan_done() { __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE); gScanCursor = 0; gScanDelivered = false; ++gScanCacheGen; post_event(kEvScanDone, nullptr, 0); }\n'
        '// A scan answered from the cache finishes after the time a short scan takes: answered at once, the daemon asks again straight away.\n'
        'thread_call_t gCachedScan;\n'
        'void cached_scan_done(thread_call_param_t, thread_call_param_t) { on_scan_done(); }'
    )
    scan_done_new = (
        'void finish_scan_done() {\n'
        '  gScanCursor = 0; gScanDelivered = false; ++gScanCacheGen;\n'
        '  post_event(kEvScanDone, nullptr, 0);\n'
        '}\n'
        'void on_scan_done() {\n'
        '  if (gScanLock) {\n'
        '    lck_mtx_lock(gScanLock);\n'
        '    gHwScanning = false; gCachedPending = false;\n'
        '    __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE);\n'
        '    lck_mtx_unlock(gScanLock);\n'
        '  } else {\n'
        '    gHwScanning = false; gCachedPending = false;\n'
        '    __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE);\n'
        '  }\n'
        '  finish_scan_done();\n'
        '}\n'
        '// A scan answered from the cache finishes after the time a short scan takes: answered at once, the daemon asks again straight away.\n'
        'thread_call_t gCachedScan;\n'
        'void cached_scan_done(thread_call_param_t, thread_call_param_t) {\n'
        '  bool fire = false;\n'
        '  if (gScanLock) {\n'
        '    lck_mtx_lock(gScanLock);\n'
        '    fire = gCachedPending && !gHwScanning;\n'
        '    if (fire) { gCachedPending = false; __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE); }\n'
        '    lck_mtx_unlock(gScanLock);\n'
        '  }\n'
        '  if (fire) finish_scan_done();\n'
        '}'
    )
    require(src.count(scan_done_old) == 1, "Tab S8 wifi-net scan done drift")

    link_old = (
        'void post_link(bool up) {\n'
        '  gLinkUpMs = up ? continuous_ms() : 0;\n'
        '  sheng_ethernet_wifi_link(up);   // the family posts the link events and sets the interface\'s flags\n'
        '  if (!up) update_link_quality(false, 0);\n'
        '}'
    )
    link_new = (
        'void post_link(bool up) {\n'
        '  const uint64_t now = up ? continuous_ms() : 0;\n'
        '  if (gScanLock) {\n'
        '    lck_mtx_lock(gScanLock);\n'
        '    gLinkUpMs = now;\n'
        '    if (!up) gScanPolicy.onLinkDown();\n'
        '    lck_mtx_unlock(gScanLock);\n'
        '  } else {\n'
        '    gLinkUpMs = now;\n'
        '  }\n'
        '  sheng_ethernet_wifi_link(up);   // the family posts the link events and sets the interface\'s flags\n'
        '  if (!up) update_link_quality(false, 0);\n'
        '}'
    )
    require(src.count(link_old) == 1, "Tab S8 wifi-net scan post_link drift")

    conn_old = '    update_link_quality(true, st.signal_dbm);\n  }\n  mark_ps_ui_dirty();\n}'
    conn_new = (
        '    update_link_quality(true, st.signal_dbm);\n'
        '    if (gScanLock) {\n'
        '      lck_mtx_lock(gScanLock);\n'
        '      gScanPolicy.onLinkUp(continuous_ms(), st.signal_dbm);\n'
        '      lck_mtx_unlock(gScanLock);\n'
        '    }\n'
        '  }\n'
        '  mark_ps_ui_dirty();\n'
        '}'
    )
    require(src.count(conn_old) == 1, "Tab S8 wifi-net scan on_connect_done drift")

    upd_old = '  update_link_quality(true, status->signal_dbm);\n}'
    upd_new = (
        '  update_link_quality(true, status->signal_dbm);\n'
        '  if (gScanLock) {\n'
        '    lck_mtx_lock(gScanLock);\n'
        '    gScanPolicy.onRssiUpdate(status->signal_dbm);\n'
        '    lck_mtx_unlock(gScanLock);\n'
        '  }\n'
        '}'
    )
    require(src.count(upd_old) == 1, "Tab S8 wifi-net scan on_link_update drift")

    clear_old = '    case kScanCacheClear: gScanCursor = 0; gScanDelivered = false; gScanNotifiedGen = gScanCacheGen; return 0;'
    clear_new = (
        '    case kScanCacheClear:\n'
        '      gScanCursor = 0; gScanDelivered = false; gScanNotifiedGen = gScanCacheGen;\n'
        '      if (gScanLock) { lck_mtx_lock(gScanLock); gScanPolicy.onCacheClear(continuous_ms()); lck_mtx_unlock(gScanLock); }\n'
        '      return 0;'
    )
    require(src.count(clear_old) == 1, "Tab S8 wifi-net scan kScanCacheClear drift")

    scan_req_old = (
        '      uint32_t ssidLength = 0, scanType = 0, frequencies = 0, mhz[SHENG_WIFI_SCAN_FREQUENCIES]; const uint8_t *ssid = nullptr;\n'
        '      if (type == kScanReq) {\n'
        '        const uint32_t copied = SHENG_WIFI_SCAN_ONE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY;\n'
        '        if (copy_in(rq, out.raw, copied)) return EFAULT;\n'
        '        memcpy(&ssidLength, out.raw + 16, 4); ssid = out.raw + 20; memcpy(&scanType, out.raw + 0x34, 4);\n'
        '        frequencies = sheng_wifi_scan_frequencies(out.raw, rq.req_len < copied ? rq.req_len : copied, SHENG_WIFI_SCAN_ONE_CHANNEL_COUNT,\n'
        '                                                  SHENG_WIFI_SCAN_ONE_CHANNELS, mhz);\n'
        '      } else {\n'
        '        // Names the networks (WifiScan.h): what airportd sends for a saved network it counts as hidden. The names stay in out.raw,\n'
        '        // behind the channels read.\n'
        '        const uint32_t copied = SHENG_WIFI_SCAN_MULTIPLE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY;\n'
        '        static_assert(0x600 >= SHENG_WIFI_SCAN_MULTIPLE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY &&\n'
        '                      0x600 + sizeof(sheng_wifi_scan_multiple) <= sizeof(Out), "parsed names fit behind the request");\n'
        '        if (copy_in(rq, out.raw, copied)) return EFAULT;\n'
        '        sheng_wifi_scan_multiple *names = reinterpret_cast<sheng_wifi_scan_multiple *>(out.raw + 0x600);\n'
        '        const uint32_t held = rq.req_len < copied ? rq.req_len : copied;\n'
        '        const int bad = sheng_wifi_scan_multiple_parse(out.raw, held, names);\n'
        '        if (!bad) frequencies = sheng_wifi_scan_frequencies(out.raw, held, SHENG_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT, SHENG_WIFI_SCAN_MULTIPLE_CHANNELS, mhz);\n'
        '        if (bad) return EINVAL;\n'
        '        scanType = names->scan_type; sheng_wifi_scan_multiple_target(names, &ssid, &ssidLength);\n'
        '      }\n'
        '      { static unsigned said; if (said++ < 16) log(6, "wifi-net: scan request: scan type %u, ssid length %u, %d networks held", scanType, ssidLength, nw_wifi_bss_count()); }\n'
        '      // The held results are asked for: the list is read from its start and no scan runs (none held yet: a scan, as for the other types).\n'
        '      if (scanType == kScanTypeCached && nw_wifi_bss_count() > 0) { gScanCursor = 0; gScanDelivered = false; gResultsShown = 24; return 0; }\n'
        '      // A join under way or a new link keeps the channel: off it the access point\'s handshake frames and the DHCP answers are missed. On\n'
        '      // a settled link the scan goes on the air unless its channels were just there (WifiScanPolicy.h). Otherwise the daemon gets the\n'
        '      // held results.\n'
        '      const uint64_t now = continuous_ms();\n'
        '      if (st.state != NW_STA_UP) gLinkUpMs = 0; else if (!gLinkUpMs) gLinkUpMs = now;\n'
        '      const sheng_wifi_link link = st.state == NW_STA_UP ? ShengWifiLinkUp : st.state >= NW_STA_AUTH ? ShengWifiLinkJoining : ShengWifiLinkNone;\n'
        '      if (!sheng_wifi_scan_on_air(&gAir, link, now - gLinkUpMs, nw_wifi_bss_count() > 0, mhz, frequencies, now)) {\n'
        '        if (!gCachedScan) gCachedScan = thread_call_allocate(cached_scan_done, nullptr);\n'
        '        static unsigned answered; if (++answered <= 8 || answered % 64 == 0) log(6, "wifi-net: scan %u while joined: answered from the cache", answered);\n'
        '        gScanning = 1; gScanCursor = 0; gScanDelivered = false; gResultsShown = 24; uint64_t at; clock_interval_to_deadline(2000, kMillisecondScale, &at); thread_call_enter_delayed(gCachedScan, at); return 0; }\n'
        '      // (a request that meets a scan under way is merged into it by the module, and its own channels may not be visited)\n'
        '      const bool merged = __atomic_load_n(&gScanning, __ATOMIC_ACQUIRE) != 0;\n'
        '      gScanning = 1; gScanCursor = 0; gScanDelivered = false; gResultsShown = link == ShengWifiLinkNone ? 0 : 24;\n'
        '      int result = nw_wifi_scan_frequencies(ssid && ssidLength && ssidLength <= 32 ? ssid : nullptr, ssid && ssidLength <= 32 ? ssidLength : 0,\n'
        '                                            frequencies ? mhz : nullptr, frequencies);\n'
        '      if (result) { __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE); return ENETDOWN; }\n'
        '      if (!merged) sheng_wifi_air_mark(&gAir, mhz, frequencies, now);\n'
        '      sheng_wifi_wake(); return 0; }'
    )
    scan_req_new = (
        '      uint32_t ssidLength = 0, scanType = 0, frequencies = 0, mhz[SHENG_WIFI_SCAN_FREQUENCIES]; const uint8_t *ssid = nullptr;\n'
        '      bool directed = false;\n'
        '      if (type == kScanReq) {\n'
        '        const uint32_t copied = SHENG_WIFI_SCAN_ONE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY;\n'
        '        if (copy_in(rq, out.raw, copied)) return EFAULT;\n'
        '        memcpy(&ssidLength, out.raw + 16, 4); ssid = out.raw + 20; memcpy(&scanType, out.raw + 0x34, 4);\n'
        '        directed = ssidLength > 0u && ssidLength <= 32u;\n'
        '        frequencies = sheng_wifi_scan_frequencies(out.raw, rq.req_len < copied ? rq.req_len : copied, SHENG_WIFI_SCAN_ONE_CHANNEL_COUNT,\n'
        '                                                  SHENG_WIFI_SCAN_ONE_CHANNELS, mhz);\n'
        '      } else {\n'
        '        // Names the networks (WifiScan.h): what airportd sends for a saved network it counts as hidden. The names stay in out.raw,\n'
        '        // behind the channels read.\n'
        '        const uint32_t copied = SHENG_WIFI_SCAN_MULTIPLE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY;\n'
        '        static_assert(0x600 >= SHENG_WIFI_SCAN_MULTIPLE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY &&\n'
        '                      0x600 + sizeof(sheng_wifi_scan_multiple) <= sizeof(Out), "parsed names fit behind the request");\n'
        '        if (copy_in(rq, out.raw, copied)) return EFAULT;\n'
        '        sheng_wifi_scan_multiple *names = reinterpret_cast<sheng_wifi_scan_multiple *>(out.raw + 0x600);\n'
        '        const uint32_t held = rq.req_len < copied ? rq.req_len : copied;\n'
        '        const int bad = sheng_wifi_scan_multiple_parse(out.raw, held, names);\n'
        '        if (!bad) frequencies = sheng_wifi_scan_frequencies(out.raw, held, SHENG_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT, SHENG_WIFI_SCAN_MULTIPLE_CHANNELS, mhz);\n'
        '        if (bad) return EINVAL;\n'
        '        scanType = names->scan_type; directed = names->named > 0u; sheng_wifi_scan_multiple_target(names, &ssid, &ssidLength);\n'
        '      }\n'
        '      const int heldCount = nw_wifi_bss_count();\n'
        '      { static unsigned said; if (said++ < 16) log(6, "wifi-net: scan request: scan type %u, ssid length %u, %d networks held", scanType, ssidLength, heldCount); }\n'
        '      // The held results are asked for: the list is read from its start and no scan runs (none held yet: a scan, as for the other types).\n'
        '      if (scanType == kScanTypeCached && heldCount > 0) { gScanCursor = 0; gScanDelivered = false; gResultsShown = 24; return 0; }\n'
        '      const uint64_t now = continuous_ms();\n'
        '      const sheng_wifi_link link = st.state == NW_STA_UP ? ShengWifiLinkUp : st.state >= NW_STA_AUTH ? ShengWifiLinkJoining : ShengWifiLinkNone;\n'
        '      gaokun_wifi_scan::Decision decision{};\n'
        '      bool fireCachedImmediate = false;\n'
        '      int scanErr = 0, queued = 0;\n'
        '      const uint8_t *scanSsid = (ssid && ssidLength && ssidLength <= 32) ? ssid : nullptr;\n'
        '      const size_t scanSsidLen = (ssid && ssidLength <= 32) ? ssidLength : 0;\n'
        '      lck_mtx_lock(gScanLock);\n'
        '      if (st.state != NW_STA_UP) gLinkUpMs = 0; else if (!gLinkUpMs) gLinkUpMs = now;\n'
        '      const uint64_t linkUpMs = (st.state == NW_STA_UP && now >= gLinkUpMs) ? (now - gLinkUpMs) : 0u;\n'
        '      const gaokun_wifi_scan::Request scanReq{scanType, directed, frequencies ? mhz : nullptr, frequencies};\n'
        '      const gaokun_wifi_scan::LinkState linkState{link, linkUpMs, st.signal_dbm, st.freq_mhz, heldCount > 0};\n'
        '      decision = gScanPolicy.decide(scanReq, linkState, gAir, now);\n'
        '      if (!decision.onAir) {\n'
        '        if (!gHwScanning) {\n'
        '          gCachedPending = true;\n'
        '          __atomic_store_n(&gScanning, 1u, __ATOMIC_RELEASE);\n'
        '          if (gCachedScan) {\n'
        '            uint64_t at; clock_interval_to_deadline(2000, kMillisecondScale, &at);\n'
        '            thread_call_enter_delayed(gCachedScan, at);\n'
        '          } else {\n'
        '            fireCachedImmediate = true;\n'
        '          }\n'
        '        }\n'
        '      } else {\n'
        '        // Strict lock DAG: gLock -> gScanLock -> {boundary_lock, thread_call_group} (both leaf spinlocks).\n'
        '        // Serialize arm/cancel and commit gAir/policy strictly when nw_mainline actually queued the scan.\n'
        '        scanErr = nw_wifi_scan_frequencies_queued(scanSsid, scanSsidLen, frequencies ? mhz : nullptr, frequencies, &queued);\n'
        '        if (!scanErr) {\n'
        '          gHwScanning = true;\n'
        '          gCachedPending = false;\n'
        '          if (gCachedScan) thread_call_cancel(gCachedScan);\n'
        '          __atomic_store_n(&gScanning, 1u, __ATOMIC_RELEASE);\n'
        '          if (queued) {\n'
        '            sheng_wifi_air_mark(&gAir, mhz, frequencies, now);\n'
        '            gScanPolicy.noteOnAirCommitted(now, decision);\n'
        '          }\n'
        '        }\n'
        '      }\n'
        '      lck_mtx_unlock(gScanLock);\n'
        '      if (!decision.onAir) {\n'
        '        static unsigned answered; if (++answered <= 8 || answered % 64 == 0) log(6, "wifi-net: scan %u while joined: answered from the cache (reason %u)", answered, unsigned(decision.reason));\n'
        '        gScanCursor = 0; gScanDelivered = false; gResultsShown = 24;\n'
        '        if (fireCachedImmediate) cached_scan_done(nullptr, nullptr);\n'
        '        return 0;\n'
        '      }\n'
        '      if (scanErr) return ENETDOWN;\n'
        '      gScanCursor = 0; gScanDelivered = false; gResultsShown = link == ShengWifiLinkNone ? 0 : 24;\n'
        '      sheng_wifi_wake(); return 0; }'
    )
    require(src.count(scan_req_old) == 1, "Tab S8 wifi-net scan kScanReq drift")

    start_old = '  gGrp = lck_grp_alloc_init("wifi-net", LCK_GRP_ATTR_NULL); gLock = lck_mtx_alloc_init(gGrp, LCK_ATTR_NULL);\n'
    start_new = (
        '  gGrp = lck_grp_alloc_init("wifi-net", LCK_GRP_ATTR_NULL); gLock = lck_mtx_alloc_init(gGrp, LCK_ATTR_NULL);\n'
        '  gScanLock = lck_mtx_alloc_init(gGrp, LCK_ATTR_NULL);\n'
        '  {\n'
        '    if (!gCachedScan) gCachedScan = thread_call_allocate(cached_scan_done, nullptr);\n'
        '    uint32_t cscanArg = 1;\n'
        '    const bool hasCscanArg = PE_parse_boot_argn("gk-wifi-cscan", &cscanArg, sizeof cscanArg);\n'
        '    lck_mtx_lock(gScanLock);\n'
        '    gScanPolicy.init(hasCscanArg, cscanArg);\n'
        '    const bool cscanEn = gScanPolicy.enabled;\n'
        '    const bool cscanKs = gScanPolicy.killSwitched;\n'
        '    const int32_t cscanThr = gScanPolicy.weakRssiDbm;\n'
        '    const uint32_t cscanIv = gScanPolicy.suppressIntervalS;\n'
        '    lck_mtx_unlock(gScanLock);\n'
        '    __atomic_store_n(&gScanPolicyReady, 1u, __ATOMIC_RELEASE);\n'
        '    log(6, "wifi-net: connected scan suppress boot policy en=%u ks=%u thr=%d iv=%u",\n'
        '        unsigned(cscanEn), unsigned(cscanKs), int(cscanThr), unsigned(cscanIv));\n'
        '  }\n'
    )
    require(src.count(start_old) == 1, "Tab S8 wifi-net scan start init drift")

    sysctls = (
        '\nnamespace {\n'
        'int gaokun_wifi_scan_sysctl SYSCTL_HANDLER_ARGS {\n'
        '#pragma unused(oidp, arg1, arg2)\n'
        '  if (req->newptr) return EPERM;\n'
        '  gaokun_wifi_scan::Policy pol{};\n'
        '  if (__atomic_load_n(&gScanPolicyReady, __ATOMIC_ACQUIRE) && gScanLock) {\n'
        '    lck_mtx_lock(gScanLock);\n'
        '    pol = gScanPolicy;\n'
        '    lck_mtx_unlock(gScanLock);\n'
        '  } else {\n'
        '    pol.enabled = false;\n'
        '  }\n'
        '  char text[gaokun_wifi_scan::kSummaryBufferBytes]{};\n'
        '  const int n = pol.formatSummary(text, sizeof(text));\n'
        '  if (n <= 0) return EOVERFLOW;\n'
        '  return SYSCTL_OUT(req, text, static_cast<size_t>(n));\n'
        '}\n'
        'int gaokun_wifi_scan_suppress_sysctl SYSCTL_HANDLER_ARGS {\n'
        '#pragma unused(oidp, arg1, arg2)\n'
        '  const bool ready = __atomic_load_n(&gScanPolicyReady, __ATOMIC_ACQUIRE) != 0 && gScanLock != nullptr;\n'
        '  int cur = 0;\n'
        '  if (ready) {\n'
        '    lck_mtx_lock(gScanLock);\n'
        '    cur = (!gScanPolicy.killSwitched && gScanPolicy.enabled) ? 1 : 0;\n'
        '    lck_mtx_unlock(gScanLock);\n'
        '  }\n'
        '  int next = 0; bool changed = false;\n'
        '  const int err = gaokun_wifi_ps_int_rw(req, cur, &next, &changed);\n'
        '  if (err || !changed) return err;\n'
        '  if (!ready) return ENODEV;\n'
        '  lck_mtx_lock(gScanLock);\n'
        '  const int rc = gScanPolicy.applySysctlSuppress(next);\n'
        '  lck_mtx_unlock(gScanLock);\n'
        '  return rc;\n'
        '}\n'
        'int gaokun_wifi_scan_rssi_sysctl SYSCTL_HANDLER_ARGS {\n'
        '#pragma unused(oidp, arg1, arg2)\n'
        '  const bool ready = __atomic_load_n(&gScanPolicyReady, __ATOMIC_ACQUIRE) != 0 && gScanLock != nullptr;\n'
        '  int cur = gaokun_wifi_scan::kDefaultWeakRssiDbm;\n'
        '  if (ready) {\n'
        '    lck_mtx_lock(gScanLock);\n'
        '    cur = gScanPolicy.weakRssiDbm;\n'
        '    lck_mtx_unlock(gScanLock);\n'
        '  }\n'
        '  int next = 0; bool changed = false;\n'
        '  const int err = gaokun_wifi_ps_int_rw(req, cur, &next, &changed);\n'
        '  if (err || !changed) return err;\n'
        '  if (!ready) return ENODEV;\n'
        '  lck_mtx_lock(gScanLock);\n'
        '  const int rc = gScanPolicy.applySysctlRssiDbm(next);\n'
        '  lck_mtx_unlock(gScanLock);\n'
        '  return rc;\n'
        '}\n'
        'int gaokun_wifi_scan_interval_sysctl SYSCTL_HANDLER_ARGS {\n'
        '#pragma unused(oidp, arg1, arg2)\n'
        '  const bool ready = __atomic_load_n(&gScanPolicyReady, __ATOMIC_ACQUIRE) != 0 && gScanLock != nullptr;\n'
        '  int cur = static_cast<int>(gaokun_wifi_scan::kDefaultSuppressIntervalS);\n'
        '  if (ready) {\n'
        '    lck_mtx_lock(gScanLock);\n'
        '    cur = static_cast<int>(gScanPolicy.suppressIntervalS);\n'
        '    lck_mtx_unlock(gScanLock);\n'
        '  }\n'
        '  int next = 0; bool changed = false;\n'
        '  const int err = gaokun_wifi_ps_int_rw(req, cur, &next, &changed);\n'
        '  if (err || !changed) return err;\n'
        '  if (!ready) return ENODEV;\n'
        '  lck_mtx_lock(gScanLock);\n'
        '  const int rc = gScanPolicy.applySysctlIntervalS(next);\n'
        '  lck_mtx_unlock(gScanLock);\n'
        '  return rc;\n'
        '}\n'
        '}  // namespace\n'
        'SYSCTL_PROC(_kern, OID_AUTO, gaokun_wifi_scan, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,\n'
        '            nullptr, 0, gaokun_wifi_scan_sysctl, "A",\n'
        '            "WCN6855 connected-state background scan suppression policy and counters");\n'
        'SYSCTL_PROC(_kern, OID_AUTO, gaokun_wifi_scan_suppress, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,\n'
        '            nullptr, 0, gaokun_wifi_scan_suppress_sysctl, "I",\n'
        '            "Enable (1) or disable (0) WCN6855 connected background scan suppression (ENODEV if gk-wifi-cscan=0)");\n'
        'SYSCTL_PROC(_kern, OID_AUTO, gaokun_wifi_scan_rssi_dbm, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,\n'
        '            nullptr, 0, gaokun_wifi_scan_rssi_sysctl, "I",\n'
        '            "WCN6855 weak-RSSI roam scan threshold in dBm [-90..-55]");\n'
        'SYSCTL_PROC(_kern, OID_AUTO, gaokun_wifi_scan_interval_s, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,\n'
        '            nullptr, 0, gaokun_wifi_scan_interval_sysctl, "I",\n'
        '            "WCN6855 strong-association background scan suppression interval in s [30..3600]");\n'
    )
    return (
        src.replace(hdr_old, hdr_new, 1)
           .replace(glob_old, glob_new, 1)
           .replace(scan_done_old, scan_done_new, 1)
           .replace(link_old, link_new, 1)
           .replace(conn_old, conn_new, 1)
           .replace(upd_old, upd_new, 1)
           .replace(clear_old, clear_new, 1)
           .replace(scan_req_old, scan_req_new, 1)
           .replace(start_old, start_new, 1)
        + sysctls
    )


def objects(tree, out, cc, includes):
    archive = OUT / "libAth11kCore.a"
    report = json.loads((OUT / "ath11k.json").read_text())
    require(report["gts8wifi"] == GTS_REV and report["module"] == MODULE_REV and
            report.get("adapt") == adapt_digest() and
            report["objects"] == 110 and not report["unresolved"] and
            report["sha256"] == hashlib.sha256(archive.read_bytes()).hexdigest(), "Rebuild ath11k-core")
    joined = out / "GaokunAthCore.o"
    # ld -r -all_load drops arm64e.kernel archive members on Xcode 27.
    # Pass every object explicitly, as in the upstream relocatable link.
    with TemporaryDirectory(dir=out) as unpack:
        sp.run(["xcrun", "ar", "-x", archive], cwd=unpack, check=True)
        objects = sorted(Path(unpack).glob("*.o"))
        require(len(objects) == report["objects"], "Incomplete core")
        sp.run(["xcrun", "ld", "-arch", "arm64e", "-r", "-platform_version", "ios",
                "27.0", "27.0",
                # XNU links __DATA,__const into read-only __DATA_CONST.
                "-rename_section", "__TEXT", "__const", "__DATA", "__const",
                "-rename_section", "__TEXT", "__cstring", "__DATA", "__const",
                "-o", joined, *objects], check=True)
        require("_nw_wifi_start" in sp.check_output(["xcrun", "nm", "-gj", "-U", joined],
                text=True).splitlines(), "Core dropped by linker")
    result = [joined]
    with TemporaryDirectory(dir=out) as td:
        tmp = Path(td)
        export(GTS, GTS_REV, tmp / "tab", *("package/" + f for f in
               ("Gts8WifiNet.cpp", "Gts8WifiStack.cpp", "WifiScan.h", "WifiScanResult.h", "WifiScanPolicy.h")))
        export(MODULE, MODULE_REV, tmp / "linux", "include")
        pkg = tmp / "tab/package"
        stack = pkg / "Gts8WifiStack.cpp"
        stack.write_text(adapt(stack.read_text()))
        net = pkg / "Gts8WifiNet.cpp"
        net.write_text(adapt_net_scan(adapt_net_ps(adapt_net(net.read_text()))))
        for src in [stack, net]:
            obj = out / (src.stem + ".o")
            cc(tree, src, obj, [*includes, f"-I{tmp}/linux/include", f"-ffile-prefix-map={tmp}=.",
                                "-Wno-sign-conversion", "-Wno-shadow"])
            result.append(obj)
    return result
