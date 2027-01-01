// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunDpProvider.h"
#include "GaokunDpDpu.h"
#include "GaokunDpStream.h"
#include "GaokunDpLink.h"

namespace GaokunDp {

// The published timing IDs are dense, whereas the broker retains the sink's
// EDID order (which can contain many unsupported rates between QHD and FHD).
inline bool dpFhd60(const DpDisplayMode &m) {
    return !m.interlaced && m.width==1920 && m.height==1080 &&
           m.hTotal==2200 && m.vTotal==1125 && m.pixelClockKHz==148500 &&
           m.hFrontPorch==88 && m.hSyncWidth==44 && m.hBackPorch==148 &&
           m.vFrontPorch==4 && m.vSyncWidth==5 && m.vBackPorch==36 &&
           m.refreshMilliHz==60000 && m.hSyncPositive && m.vSyncPositive;
}

inline bool dpFindFhd60(const DpEdidReadResult &edid,DpDisplayMode &out) {
    if (!edidReadOk(edid) || !edid.info.valid) return false;
    DpModeList list{};
    if (!dpBuildModeList(edid,false,list)) return false;
    for (unsigned i=0;i<list.count;++i) {
        if (dpFhd60(list.modes[i])) {out=list.modes[i];return true;}
    }
    return false;
}

struct DesktopTimings {
    uint8_t brokerIndex[2]{};
    uint8_t count=0;
    bool choose(const DpModeList &list,const DpTimingElement *els,uint8_t n,bool canRetime) {
        count=0;
        if (!els || !n || n!=list.count || n>kDpDisplayMaxModes) return false;
        for (uint8_t i=0;i<n;++i) {
            if (els[i].score!=kExtActiveScore) continue;
            if (count || !list.modes[i].refreshMilliHz) return false;
            brokerIndex[count++]=i;
        }
        if (!count) return false;
        const auto &first=list.modes[brokerIndex[0]];
        if (canRetime && first.width==2560 && first.height==1440 &&
            first.refreshMilliHz>=59000 && first.refreshMilliHz<=61000 &&
            !first.interlaced && dpModeFitsLink(first,kDpRateHbrKbps,4,24)) {
            for (uint8_t i=0;i<n;++i) {
                if (dpFhd60(list.modes[i])) {brokerIndex[count++]=i;break;}
            }
        }
        return true;
    }
    bool find(uint32_t id,uint8_t &idx) const {
        if (id<kExtTimingBase || id-kExtTimingBase>=count) return false;
        idx=brokerIndex[id-kExtTimingBase];return true;
    }
};

enum class RetimeResult : uint8_t { Ok, Invalid, Busy, Restored, Lost };

// Only a native BGRA session supplies a live controller. The DP worker owns
// it through stopFetch(), the framebuffer work loop serializes mode changes
// with copies, drain and disconnect. No lock is held while entering IOKit.
struct DesktopControl {
    void *ctx=nullptr;
    RetimeResult (*change)(void *,const DpDisplayMode &,const DpDisplayMode &)=nullptr;
};

class DpRetimer {
    DpDpuPipe &pipe_;
    DpStream &stream_;
    const MmioBus &bus_;
    uint32_t addr_, pitch_, rate_, gate_=0, failed_=0;
    uint8_t lanes_;
    bool (*current_)();
    bool (*healthy_)();
    bool stop() {
        // CTL2 must latch the detach while the old video clock still runs.
        if (pipe_.stop()!=DpDpuError::Ok) return false;
        stream_.stop();
        return true;
    }
    bool start(const DpDisplayMode &m) {
        if (!current_()) return false;
        DpDpuResult prep{};
        const auto err=dpFhd60(m)
            ? pipe_.prepareLinear(m,addr_,pitch_,&prep,false)
            : pipe_.preparePackedTrial(m,addr_,pitch_,prep,false);
        if (err!=DpDpuError::Ok || !current_()) return false;
        if (stream_.program(m,rate_,lanes_)!=DpStreamError::Ok || !current_()) return false;
        // kickoff checks timing enable, dimensions, readbacks, a real frame
        // advance and the independent internal panel guard before committing.
        return pipe_.kickoff()==DpDpuError::Ok && current_() && healthy_();
    }
    RetimeResult lost() {
        __atomic_store_n(&failed_,1u,__ATOMIC_RELEASE);
        return RetimeResult::Lost;
    }
    RetimeResult reprogram(const DpDisplayMode &old,const DpDisplayMode &next) {
        const auto &hw=pipe_.last();
        if (!pipe_.active() || hw.width!=old.width || hw.height!=old.height ||
            hw.strideBytes!=pitch_ || hw.iova!=addr_ || !current_() || !healthy_())
            return RetimeResult::Invalid;
        if (!stop()) return lost();
        if (start(next)) return RetimeResult::Ok;
        // A partial prepare can still reference the pinned slot. Never release
        // or overwrite it on a failed stop. Don't start a vanished connector.
        if (!stop() || !current_() || !healthy_() || !start(old)) return lost();
        return RetimeResult::Restored;
    }
public:
    DpRetimer(DpDpuPipe &pipe,DpStream &stream,const MmioBus &bus,
              uint32_t addr,uint32_t pitch,uint32_t rate,uint8_t lanes,
              bool (*current)(), bool (*healthy)())
        :pipe_(pipe),stream_(stream),bus_(bus),addr_(addr),pitch_(pitch),rate_(rate),
         lanes_(lanes),current_(current),healthy_(healthy) {}
    bool failed() const { return __atomic_load_n(&failed_,__ATOMIC_ACQUIRE)!=0; }
    bool sample(uint32_t &fc) {
        uint32_t idle=0;
        if (!__atomic_compare_exchange_n(&gate_,&idle,1u,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))
            return false;
        if (!failed()) fc=bus_.read32(bus_.ctx,bus_.port->dpuIntfBase+0xacu);
        __atomic_store_n(&gate_,0u,__ATOMIC_RELEASE);
        return !failed() && fc!=kMmioReadInvalid;
    }
    RetimeResult change(const DpDisplayMode &old,const DpDisplayMode &next) {
        auto valid=[&](const DpDisplayMode &m) {
            return (dpFhd60(m) || (m.width==2560 && m.height==1440 && !m.interlaced &&
                   m.refreshMilliHz>=59000 && m.refreshMilliHz<=61000)) &&
                   dpModeFitsLink(m,rate_,lanes_,24);
        };
        if (failed() || !current_ || !healthy_ || !addr_ || pitch_!=10240 ||
            rate_!=kDpRateHbrKbps || lanes_!=4 || !valid(old) || !valid(next) ||
            old.width==next.width) return RetimeResult::Invalid;
        // The other user holds this gate for a single frame-counter read,
        // never across a work-loop action or a sleep.
        for (unsigned i=0;i<20u;++i) {
            uint32_t idle=0;
            if (__atomic_compare_exchange_n(&gate_,&idle,2u,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
                const auto rc=reprogram(old,next);
                __atomic_store_n(&gate_,0u,__ATOMIC_RELEASE);
                return rc;
            }
            if (idle==2u) break;
            bus_.delayUs(bus_.ctx,10u);
        }
        return RetimeResult::Busy;
    }
    DesktopControl control() {
        return {this,[](void *ctx,const DpDisplayMode &old,const DpDisplayMode &next) {
            return static_cast<DpRetimer *>(ctx)->change(old,next);
        }};
    }
};
} // namespace GaokunDp
