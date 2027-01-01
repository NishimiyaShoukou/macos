// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by test_gaokun_dp_bringup.py after its existing bus emulators.
static DpEdidReadResult r42Edid(bool cta, bool alternateDtd=false) {
    DpEdidReadResult e{};
    auto bytes=glueEdid1440();
    std::memcpy(e.raw,bytes.data(),128);
    auto checksum=[](uint8_t *p) {
        p[127]=0;
        for (unsigned i=0;i<127;++i) p[127]=uint8_t(p[127]-p[i]);
    };
    // Distinguish EDID ordering from public timing ids. 720p is deliberately
    // first in the extension. VIC 31 is 1080p50 and must never be selected.
    if (cta) {
        e.raw[126]=1;
        auto *p=e.raw+128;
        p[0]=2;p[1]=3;p[2]=8;p[4]=0x43;p[5]=4;p[6]=31;p[7]=16;
        checksum(p);
    }
    if (alternateDtd) glueDtd(e.raw+90,14850,1920,280,1080,45,88,44,4,5);
    checksum(e.raw);
    e.blocksRead=cta?2:1;
    e.transport=DpAuxStatus::Ok;
    e.parse=parseEdid(e.raw,size_t(e.blocksRead)*128u,e.info);
    CHECK(edidReadOk(e) && e.info.valid);
    return e;
}

struct R42Bus {
    MockRegs dpu;
    MockLinkHw link;
    const DpPortMap &port;
    int pixelFailures=0;
    explicit R42Bus(const DpPortMap &p):port(p) { seedDsiState(dpu); }
    static uint32_t read(void *ctx,uint32_t a) {
        auto &b=*static_cast<R42Bus *>(ctx);
        if (a>=0x0ae01000u && a<0x0ae6f000u) return b.dpu.read32(a);
        if (a==0x0af00000u+b.port.dispccPixel0CmdRcg+4u && b.pixelFailures) {
            --b.pixelFailures;
            return kMmioReadInvalid;
        }
        return b.link.read32(a);
    }
    static void write(void *ctx,uint32_t a,uint32_t v) {
        auto &b=*static_cast<R42Bus *>(ctx);
        if (a>=0x0ae01000u && a<0x0ae6f000u) {b.dpu.write32(a,v); return;}
        b.link.write32(a,v);
        const auto l=b.port.dpLinkBase;
        const auto irq=b.port.dpAhbBase+kDpAhbIntrStatus2;
        if (a==l+kDpLinkStateCtrl) {
            b.link.regs[l+kDpLinkMainlinkReady]=v?0xffu:0u;
            if (v&0x80u) b.link.regs[irq]|=1u;
            if (v&0x100u) b.link.regs[irq]|=8u;
        }
        if (a==irq && (v&2u)) b.link.regs[irq]&=~1u;
    }
    static void delay(void *,uint32_t) {}
    MmioBus bus() {return MmioBus{this,read,write,delay,&port};}
};

static bool r42Valid=true;
static unsigned r42Polls=0,r42DisconnectAt=0;
static bool r42Current(){return r42Valid && (!r42DisconnectAt || ++r42Polls<r42DisconnectAt);}
static bool r42Healthy(){return true;}
static bool r42Sync(void *,const DpScanSlot &,size_t){return true;}

struct R42Rig {
    static constexpr uint32_t rate=kDpRateHbrKbps, addr=0xc8200000u, stride=10240u;
    R42Bus hw;
    MmioBus bus;
    DpDpuPipe pipe;
    DpCtrl ctrl;
    DpStream stream;
    DpRetimer changer;
    DpEdidReadResult edid;
    DpDisplayMode q{},f{};
    std::vector<uint8_t> buf;
    DpScanSlot slot;
    explicit R42Rig(const DpPortMap &p,bool dtd=false)
        :hw(p),bus(hw.bus()),pipe(bus),ctrl(bus,p),stream(bus,p,ctrl),
         changer(pipe,stream,bus,addr,stride,rate,4,r42Current,r42Healthy),
         edid(r42Edid(!dtd,dtd)),buf(stride*1440u),slot{buf.data(),buf.size(),addr,stride,false} {
        r42Valid=true; r42Polls=0;r42DisconnectAt=0;
        CHECK(dpQhdTrialMode(edid,q));
        CHECK(dpFindFhd60(edid,f));
        CHECK(pipe.selectPort(p));
        CHECK(ctrl.enableMainlink());
        DpDpuResult prep{};
        CHECK_EQ(pipe.preparePackedTrial(q,addr,stride,prep,false),DpDpuError::Ok);
        CHECK_EQ(stream.program(q,rate,4),DpStreamError::Ok);
        CHECK_EQ(pipe.kickoff(),DpDpuError::Ok);
    }
    void geometry(const DpDisplayMode &m) {
        const auto &p=hw.port;
        const uint32_t sz=uint32_t(m.height)<<16 | m.width;
        const auto &r=pipe.last();
        CHECK(pipe.active() && r.guardOk && !r.twoLm);
        CHECK_EQ(r.width,m.width);
        CHECK_EQ(r.height,m.height);
        CHECK_EQ(r.iova,addr);
        CHECK_EQ(r.strideBytes,stride);
        CHECK_EQ(hw.dpu.regs[kDpDpuVig2Base+kSsppSrcSize],sz);
        CHECK_EQ(hw.dpu.regs[kDpDpuLm2Base+kLmOutSize],sz);
        CHECK_EQ(hw.link.regs[p.dpLinkBase+kDpLinkActiveHorVer],sz);
        CHECK_EQ(hw.link.regs[p.dpLinkBase+kDpLinkMsaHorVer],(uint32_t(m.vTotal)<<16)|m.hTotal);
        const auto pixel=0x0af00000u+p.dispccPixel0CmdRcg;
        uint32_t mv=0,nv=0,dv=0;
        CHECK(dpPixelClockMnd(rate,m.pixelClockKHz,mv,nv,dv));
        CHECK_EQ(hw.link.regs[pixel+8u],mv);
        CHECK_EQ(hw.link.regs[pixel+12u],nv);
        CHECK_EQ(hw.link.regs[pixel+16u],dv);
        CHECK_EQ((hw.link.regs[pixel+4u]>>8)&7u,p.port?4u:2u);
        const auto &other=p.port?kDpPortC0:kDpPortC1;
        CHECK(hw.link.regs.count(other.dpLinkBase+kDpLinkActiveHorVer)==0);
        CHECK(hw.link.regs.count(0x0af00000u+other.dispccPixel0CmdRcg+4u)==0);
        uint32_t fc=0;
        CHECK(changer.sample(fc) && fc>0);
    }
};

static void testLiveModes() {
    std::printf("[R42: two ports, native modes, rollback, stale frames, disconnect]\n");
    DpDisplayMode f{};
    CHECK(!dpFindFhd60(r42Edid(false),f));
    CHECK(dpFindFhd60(r42Edid(true),f));
    CHECK(dpFindFhd60(r42Edid(false,true),f));
    f.hSyncPositive=false; CHECK(!dpFhd60(f));
    CHECK(dpCtaVicMode(31,f)); CHECK(!dpFhd60(f));
    auto invalid=r42Edid(false);invalid.info.modeCount=255u;
    CHECK(!dpFindFhd60(invalid,f));
    for (const DpPortMap *port:{&kDpPortC0,&kDpPortC1}) {
        R42Rig rig(*port,port->port!=0u);
        rig.geometry(rig.q);
        const auto &e=rig.edid;
        DpModeList modes{};
        CHECK(dpBuildModeList(e,false,modes));
        DpTimingElement els[kDpDisplayMaxModes]{};
        for (uint8_t i=0;i<modes.count;++i)
            CHECK(dpBuildTimingElement(modes.modes[i],i,modes.preferredIndex,els[i]));
        DesktopTimings ids{};
        CHECK(ids.choose(modes,els,modes.count,false));
        CHECK_EQ(ids.count,1);
        CHECK(ids.choose(modes,els,modes.count,true));
        CHECK_EQ(ids.count,2);
        uint8_t qi=0,fi=0;
        CHECK(!ids.find(0u,fi) && !ids.find(2002u,fi));
        CHECK(ids.find(2000u,qi) && ids.find(2001u,fi));
        CHECK(dpFhd60(modes.modes[fi]));
        if (!port->port) CHECK(fi>1u);
        BridgeEvents ev;
        DesktopHooks h{&ev,deskStage,deskPublish,deskNotify,deskReadyHook};
        DpDesktop desk(rig.pipe,h,DpDisplayLimits{});
        CHECK(desk.connect(e,0,rig.slot,rig.slot,nullptr,r42Sync,true,rig.changer.control()));
        const uint32_t token=desk.token();
        CHECK(token && desk.dynamic() && desk.canRetime(fi));
        DpDisplayMode actual{};
        CHECK(desk.mode(fi,actual) && dpFhd60(actual));
        std::vector<uint8_t> src(rig.buf.size(),0x51);
        CHECK(desk.present(token,&ev,10240u,src.data(),src.size(),8));
        CHECK_EQ(desk.retime(fi),RetimeResult::Busy);
        desk.cancelPendingSwap();
        CHECK(!desk.pending());
        CHECK_EQ(desk.retime(255),RetimeResult::Invalid);
        for (unsigned i=0;i<3;++i) {
            CHECK_EQ(desk.retime(fi),RetimeResult::Ok);
            rig.geometry(rig.f);
            CHECK_EQ(desk.token(),token);
            const auto writes=rig.hw.dpu.writes.size();
            CHECK_EQ(desk.retime(fi),RetimeResult::Ok);
            CHECK_EQ(rig.hw.dpu.writes.size(),writes);
            const auto row=7680u,bytes=row*1080u;
            src[bytes-1]=0x47;
            CHECK(!desk.present(token,&ev,row,src.data(),bytes-1,20+i*40u));
            CHECK(desk.present(token,&ev,row,src.data(),bytes,20+i*40u));
            CHECK(desk.frame(token,30+i*40u));
            CHECK_EQ(rig.buf[1079u*10240u+row-1],0x47);
            if (i==0u) {
                // The compositor can also hand us an RGhA (half float)
                // surface. Only the 1920 active pixels per row may change.
                std::vector<uint64_t> half(1920u*1080u,0x0000000300020001ull);
                std::vector<uint8_t> lut(32768u);
                lut[1]=0x11;lut[2]=0x22;lut[3]=0x33;
                auto *data=reinterpret_cast<const uint8_t *>(half.data());
                rig.buf[row]=0x6d;
                CHECK(desk.presentHalf(token,&ev,15360u,data,half.size()*8u,31,lut.data()));
                CHECK(desk.frame(token,32));
                CHECK_EQ(bgraAt(rig.buf,10240u,1919,1079),0xff112233u);
                CHECK_EQ(rig.buf[row],0x6d);
            }
            CHECK_EQ(desk.retime(qi),RetimeResult::Ok);
            rig.geometry(rig.q);
            CHECK(!desk.present(token,&ev,row,src.data(),bytes,40+i*40u));
            CHECK(desk.present(token,&ev,10240u,src.data(),src.size(),40+i*40u));
            CHECK(desk.frame(token,50+i*40u));
        }
        // Failed pixel program must restore the old QHD controller state
        // without a fake mode commit or a new display identity.
        rig.hw.pixelFailures=1;
        CHECK_EQ(desk.retime(fi),RetimeResult::Restored);
        rig.geometry(rig.q);
        CHECK(!rig.changer.failed());
        CHECK(desk.present(token,&ev,10240u,src.data(),src.size(),190));
        CHECK(desk.frame(token,200));
        CHECK_EQ(ev.hot1,1);
        r42Valid=false;
        CHECK_EQ(desk.retime(fi),RetimeResult::Invalid);
        CHECK(desk.stopFetch());
        CHECK(!desk.dynamic() && !desk.canRetime(fi));
        rig.stream.stop();
        CHECK(desk.finishDisconnect());
        CHECK_EQ(ev.hot0,1);
        CHECK(!desk.present(token,&ev,10240u,src.data(),src.size(),101));
    }
    {
        R42Rig rig(kDpPortC1);
        r42DisconnectAt=3; // after prepare, before enabling the next stream
        CHECK_EQ(rig.changer.change(rig.q,rig.f),RetimeResult::Lost);
        CHECK(rig.changer.failed());
        CHECK(!rig.pipe.active());
    }
    {
        R42Rig rig(kDpPortC1);
        rig.hw.pixelFailures=2;
        CHECK_EQ(rig.changer.change(rig.q,rig.f),RetimeResult::Lost);
        CHECK(rig.changer.failed());
        CHECK_EQ(rig.changer.change(rig.q,rig.f),RetimeResult::Invalid);
        uint32_t fc=0;CHECK(!rig.changer.sample(fc));
    }
    {
        R42Rig rig(kDpPortC0);
        rig.hw.dpu.stuck=true;rig.hw.dpu.resetWorks=false;
        const auto before=rig.hw.link.writes.size();
        CHECK_EQ(rig.changer.change(rig.q,rig.f),RetimeResult::Lost);
        CHECK_EQ(rig.hw.link.writes.size(),before); // retain pixel clock while blocked
        CHECK(rig.changer.failed());
    }
    for (uint32_t owned:{0u,1u}) {
        R42Bus hw(kDpPortC1);
        auto bus=hw.bus();
        DpCtrl ctrl(bus,hw.port);
        DpStream stream(bus,hw.port,ctrl);
        const uint32_t branch=0x0af00000u+hw.port.dispccPixel0Cbcr;
        hw.link.regs[branch]=0x80000020u|owned;
        CHECK_EQ(stream.program(dpMode1080p60(),kDpRateHbrKbps,4),DpStreamError::PixelClockFailed);
        CHECK_EQ(hw.link.regs[branch],0x80000020u|owned);
    }
}
