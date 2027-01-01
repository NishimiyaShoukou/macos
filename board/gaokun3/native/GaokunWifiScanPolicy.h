// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure freestanding WCN6855 connected-state background scan suppression policy.
//
// While strongly associated (NW_STA_UP, settled >= 15 s, valid RSSI above the
// roam trigger threshold), macOS background clients (locationd, sharingd,
// airportd maintenance) issue periodic unnamed off-channel scan requests every
// ~7-20 s. Each off-channel dwell stalls interactive traffic by 50-150+ ms.
//
// This policy answers unsolicited periodic background scans from the held BSS
// cache while preserving 100% of:
//   - Unassociated scanning, initial boot auto-join, and disconnect auto-rejoin
//   - Joining and 15 s post-link-up EAPOL/DHCP settle protection
//   - Low-RSSI / weak-link roaming (<= -75 dBm with +3 dBm hysteresis; unknown
//     or invalid RSSI fails safe to baseline 20 s policy)
//   - Directed SSID scans (hidden networks, Join Other Network, named probes)
//   - Explicit cache-clear refreshes (kScanCacheClear within 10 s)
//   - Explicit active UI / CoreWLAN live scans (scanType == 1, including
//     channel-list scans such as System Settings -> Wi-Fi, subject to baseline
//     20 s per-channel anti-storm cooldown)
//   - Home-channel-only scans (zero off-channel radio dwell)
//   - Emergency boot-arg kill-switch (gk-wifi-cscan=0) and runtime rollback
//     (sysctl kern.gaokun_wifi_scan_suppress=0)
#ifndef GAOKUN_WIFI_SCAN_POLICY_H
#define GAOKUN_WIFI_SCAN_POLICY_H

#include <stddef.h>
#include <stdint.h>

#ifndef SHENG_WIFI_SCAN_POLICY_H
#include "WifiScanPolicy.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Implemented by libAth11kCore.a (nw_mainline.c via adapt_mainline_scan).
// Sets *out_queued = 1 iff a scan request was actually queued into ui.operation
// (0 on coalesced scan_waiting, ACK-only scan_ack_pending, or error).
int nw_wifi_scan_frequencies_queued(const uint8_t *ssid, size_t length,
                                    const uint32_t *mhz, size_t count,
                                    int *out_queued);

#ifdef __cplusplus
}

#ifdef KERNEL
#include <sys/errno.h>
#include <sys/systm.h>
#include <string.h>
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#endif

namespace gaokun_wifi_scan {

constexpr uint32_t kScanTypeUnspecified = 0u;
constexpr uint32_t kScanTypeActive = 1u;
constexpr uint32_t kScanTypePassive = 2u;
constexpr uint32_t kScanTypeCached = 3u;
constexpr uint32_t kScanTypeBackground = 4u;

// Matches macOS CoreWiFi roam trigger (kMacRoamTriggerDbm = -75 dBm) and
// nw_mainline_signal_update()'s 3 dBm reporting step.
constexpr int32_t kDefaultWeakRssiDbm = -75;
constexpr int32_t kMinWeakRssiDbm = -90;
constexpr int32_t kMaxWeakRssiDbm = -55;
constexpr int32_t kRssiHysteresisDbm = 3;

constexpr uint32_t kDefaultSuppressIntervalS = 300u;
constexpr uint32_t kMinSuppressIntervalS = 30u;
constexpr uint32_t kMaxSuppressIntervalS = 3600u;

constexpr uint64_t kCacheClearWindowMs = 10000ull;
constexpr size_t kSummaryBufferBytes = 192u;

inline bool isValidRssi(int32_t rssiDbm) {
    return rssiDbm >= -127 && rssiDbm < 0;
}

enum class Reason : uint8_t {
    BaselineAllow = 0,
    BaselineCache = 1,
    AllowUnassoc = 2,
    CacheJoiningOrSettle = 3,
    AllowWeakOrUnknownRssi = 4,
    CacheWeakRecent = 5,
    AllowDirected = 6,
    AllowCacheCleared = 7,
    AllowHomeChannel = 8,
    CacheHomeRecent = 9,
    AllowActiveScan = 10,
    CacheActiveRecent = 11,
    SuppressPassiveOrBg = 12,
    SuppressStrongInterval = 13,
    AllowStrongRefresh = 14,
};

struct Request {
    uint32_t scanType = kScanTypeUnspecified;
    bool directed = false;
    const uint32_t *mhz = nullptr;
    size_t freqCount = 0u;
};

struct LinkState {
    enum sheng_wifi_link link = ShengWifiLinkNone;
    uint64_t linkUpMs = 0u;
    int32_t rssiDbm = 0;
    uint32_t homeFreqMhz = 0u;
    bool held = false;
};

struct Decision {
    bool onAir = false;
    Reason reason = Reason::BaselineCache;
    bool consumeCacheClear = false;
    bool markLastOnAir = false;
};

struct Policy {
    bool killSwitched = false;
    bool enabled = true;
    int32_t weakRssiDbm = kDefaultWeakRssiDbm;
    uint32_t suppressIntervalS = kDefaultSuppressIntervalS;

    bool rssiWeak = false;
    int32_t lastRssiDbm = 0;
    bool hasLastOnAir = false;
    uint64_t lastOnAirMs = 0u;
    bool cacheClearPending = false;
    uint64_t cacheClearedAtMs = 0u;

    uint32_t onAirCount = 0u;
    uint32_t suppressedCount = 0u;
    uint32_t directedAllowedCount = 0u;
    uint32_t activeAllowedCount = 0u;
    uint32_t cacheClearAllowedCount = 0u;
    uint32_t weakAllowedCount = 0u;
    uint32_t unassocAllowedCount = 0u;
    uint32_t lastScanType = 0u;
    uint32_t lastFreqCount = 0u;

    // Default-ON (0 B daily boot-args delta):
    //   - omitted or gk-wifi-cscan=1: enabled=true, killSwitched=false
    //   - gk-wifi-cscan=0: hard emergency kill-switch (ENODEV on sysctl writes;
    //     falls back verbatim to upstream sheng_wifi_scan_on_air()).
    void init(bool bootArgPresent, uint32_t bootArgValue) {
        killSwitched = bootArgPresent && bootArgValue == 0u;
        enabled = !killSwitched;
        weakRssiDbm = kDefaultWeakRssiDbm;
        suppressIntervalS = kDefaultSuppressIntervalS;
        rssiWeak = false;
        lastRssiDbm = 0;
        hasLastOnAir = false;
        lastOnAirMs = 0u;
        cacheClearPending = false;
        cacheClearedAtMs = 0u;
        onAirCount = 0u;
        suppressedCount = 0u;
        directedAllowedCount = 0u;
        activeAllowedCount = 0u;
        cacheClearAllowedCount = 0u;
        weakAllowedCount = 0u;
        unassocAllowedCount = 0u;
        lastScanType = 0u;
        lastFreqCount = 0u;
    }

    void updateRssiState(int32_t rssiDbm) {
        if (!isValidRssi(rssiDbm)) {
            lastRssiDbm = 0;
            return;
        }
        lastRssiDbm = rssiDbm;
        if (rssiDbm <= weakRssiDbm) {
            if (!rssiWeak) {
                rssiWeak = true;
                hasLastOnAir = false;
            }
        } else if (rssiWeak && rssiDbm >= weakRssiDbm + kRssiHysteresisDbm) {
            rssiWeak = false;
        }
    }

    void onLinkUp(uint64_t nowMs, int32_t rssiDbm) {
        rssiWeak = false;
        lastRssiDbm = 0;
        hasLastOnAir = true;
        lastOnAirMs = nowMs;
        cacheClearPending = false;
        cacheClearedAtMs = 0u;
        updateRssiState(rssiDbm);
    }

    void onLinkDown() {
        rssiWeak = false;
        lastRssiDbm = 0;
        hasLastOnAir = false;
        lastOnAirMs = 0u;
        cacheClearPending = false;
        cacheClearedAtMs = 0u;
    }

    void onRssiUpdate(int32_t rssiDbm) {
        updateRssiState(rssiDbm);
    }

    void onCacheClear(uint64_t nowMs) {
        cacheClearPending = true;
        cacheClearedAtMs = nowMs;
    }

    bool isCacheClearFresh(uint64_t nowMs) const {
        return cacheClearPending && nowMs >= cacheClearedAtMs &&
               (nowMs - cacheClearedAtMs) <= kCacheClearWindowMs;
    }

    Decision decide(const Request &req, const LinkState &link,
                    const struct sheng_wifi_air &air, uint64_t nowMs) {
        lastScanType = req.scanType;
        lastFreqCount = static_cast<uint32_t>(req.freqCount);

        const bool baselineOnAir = sheng_wifi_scan_on_air(
            &air, link.link, link.linkUpMs, link.held,
            req.mhz, req.freqCount, nowMs);

        // 1. Emergency kill-switch or runtime disable: verbatim baseline policy.
        if (killSwitched || !enabled) {
            return Decision{
                baselineOnAir,
                baselineOnAir ? Reason::BaselineAllow : Reason::BaselineCache,
                false,
                baselineOnAir,
            };
        }

        // 2. Unassociated or empty BSS cache: always scan on air.
        if (link.link == ShengWifiLinkNone || !link.held) {
            return Decision{true, Reason::AllowUnassoc, false, false};
        }

        // 3. Joining or link-settle guard: keep channel for EAPOL/DHCP.
        if (link.link == ShengWifiLinkJoining || link.linkUpMs < SHENG_WIFI_LINK_SETTLE_MS) {
            return Decision{false, Reason::CacheJoiningOrSettle, false, false};
        }

        // 4. Weak or unknown RSSI: fail-safe to baseline 20 s roam cadence.
        updateRssiState(link.rssiDbm);
        if (!isValidRssi(link.rssiDbm) || rssiWeak) {
            return Decision{
                baselineOnAir,
                baselineOnAir ? Reason::AllowWeakOrUnknownRssi : Reason::CacheWeakRecent,
                false,
                baselineOnAir,
            };
        }

        // 5. Directed SSID scan (hidden network / Join Other Network / named probe):
        //    always allow on air even if a recent wildcard scan ran.
        if (req.directed) {
            return Decision{true, Reason::AllowDirected, false, false};
        }

        // 6. Explicit kScanCacheClear within 10 s: allow on-air refresh once.
        if (isCacheClearFresh(nowMs)) {
            return Decision{true, Reason::AllowCacheCleared, true, true};
        }

        // 7. Home-channel-only scan: zero off-channel radio dwell.
        if (req.freqCount == 1u && req.mhz != nullptr &&
            link.homeFreqMhz != 0u && req.mhz[0] == link.homeFreqMhz) {
            return Decision{
                baselineOnAir,
                baselineOnAir ? Reason::AllowHomeChannel : Reason::CacheHomeRecent,
                false,
                false,
            };
        }

        // 8. Explicit active scan (scanType == 1: System Settings -> Wi-Fi,
        //    Control Center menu, CoreWLAN live scans — both full-band freqCount==0
        //    and band-list sweeps such as 5 GHz 9-ch / 2.4 GHz 11-ch):
        //    allow subject to baseline 20 s per-channel anti-storm cooldown.
        if (req.scanType == kScanTypeActive) {
            return Decision{
                baselineOnAir,
                baselineOnAir ? Reason::AllowActiveScan : Reason::CacheActiveRecent,
                false,
                baselineOnAir,
            };
        }

        // 9. Unsolicited passive (2), background (4), or unspecified (0) unnamed
        //    off-channel scans while strongly associated: suppress within
        //    suppressIntervalS (default 300 s, seeded at link-up and every on-air scan).
        const bool isPassiveOrBg =
            (req.scanType == kScanTypePassive || req.scanType == kScanTypeBackground);
        const Reason suppressReason =
            isPassiveOrBg ? Reason::SuppressPassiveOrBg : Reason::SuppressStrongInterval;
        const uint64_t suppressWindowMs = static_cast<uint64_t>(suppressIntervalS) * 1000ull;
        if (hasLastOnAir && nowMs >= lastOnAirMs && (nowMs - lastOnAirMs) < suppressWindowMs) {
            ++suppressedCount;
            return Decision{false, suppressReason, false, false};
        }
        if (!baselineOnAir) {
            ++suppressedCount;
            return Decision{false, suppressReason, false, false};
        }
        return Decision{true, Reason::AllowStrongRefresh, false, true};
    }

    // Commit state & telemetry only after nw_wifi_scan_frequencies() succeeds.
    void noteOnAirCommitted(uint64_t nowMs, const Decision &d) {
        if (!d.onAir) return;
        ++onAirCount;
        switch (d.reason) {
        case Reason::AllowUnassoc:
            ++unassocAllowedCount;
            break;
        case Reason::AllowWeakOrUnknownRssi:
            ++weakAllowedCount;
            break;
        case Reason::AllowDirected:
            ++directedAllowedCount;
            break;
        case Reason::AllowCacheCleared:
            ++cacheClearAllowedCount;
            break;
        case Reason::AllowActiveScan:
            ++activeAllowedCount;
            break;
        default:
            break;
        }
        if (d.consumeCacheClear) {
            cacheClearPending = false;
            cacheClearedAtMs = 0u;
        }
        if (d.markLastOnAir) {
            hasLastOnAir = true;
            lastOnAirMs = nowMs;
        }
    }

    int applySysctlSuppress(int32_t val) {
        if (killSwitched) return ENODEV;
        if (val != 0 && val != 1) return EINVAL;
        enabled = (val != 0);
        return 0;
    }

    int applySysctlRssiDbm(int32_t val) {
        if (killSwitched) return ENODEV;
        if (val < kMinWeakRssiDbm || val > kMaxWeakRssiDbm) return EINVAL;
        weakRssiDbm = val;
        if (isValidRssi(lastRssiDbm)) {
            if (lastRssiDbm <= weakRssiDbm) {
                if (!rssiWeak) {
                    rssiWeak = true;
                    hasLastOnAir = false;
                }
            } else if (lastRssiDbm >= weakRssiDbm + kRssiHysteresisDbm) {
                rssiWeak = false;
            }
        }
        return 0;
    }

    int applySysctlIntervalS(int32_t val) {
        if (killSwitched) return ENODEV;
        if (val < static_cast<int32_t>(kMinSuppressIntervalS) ||
            val > static_cast<int32_t>(kMaxSuppressIntervalS)) {
            return EINVAL;
        }
        suppressIntervalS = static_cast<uint32_t>(val);
        return 0;
    }

    int formatSummary(char *buf, size_t cap) const {
        if (!buf || cap == 0u) return -1;
        const int n = snprintf(
            buf, cap,
            "ks=%u en=%u weak=%u rssi=%d thr=%d iv=%u onair=%u supp=%u dir=%u act=%u clr=%u wkok=%u un=%u lt=%u lf=%u",
            static_cast<unsigned>(killSwitched ? 1u : 0u),
            static_cast<unsigned>(enabled ? 1u : 0u),
            static_cast<unsigned>(rssiWeak ? 1u : 0u),
            static_cast<int>(lastRssiDbm),
            static_cast<int>(weakRssiDbm),
            static_cast<unsigned>(suppressIntervalS),
            static_cast<unsigned>(onAirCount),
            static_cast<unsigned>(suppressedCount),
            static_cast<unsigned>(directedAllowedCount),
            static_cast<unsigned>(activeAllowedCount),
            static_cast<unsigned>(cacheClearAllowedCount),
            static_cast<unsigned>(weakAllowedCount),
            static_cast<unsigned>(unassocAllowedCount),
            static_cast<unsigned>(lastScanType),
            static_cast<unsigned>(lastFreqCount));
        if (n < 0 || static_cast<size_t>(n) >= cap) return -1;
        return n + 1;
    }
};

}  // namespace gaokun_wifi_scan

#endif  // __cplusplus
#endif  // GAOKUN_WIFI_SCAN_POLICY_H
