// SPDX-License-Identifier: BSD-2-Clause-Patent
// Experimental single-mode companion to NativeLegacyDisplay. The board
// worker owns the linear pipe, the two pinned mappings and the producer fence.
// See UniXNU-sheng package/{LegacyDisplayProbe,ShengExternalDisplay}.cpp.
#include "GaokunDpDesktop.h"
#include "GaokunDpNativeProperties.h"
#ifndef GK_DP_PROPERTY_TEST
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/OSKextLib.h>
#include "NativeLegacyRequest.h"
#include "OriginalLegacyFramebufferABI.h"
#endif

extern "C" {
IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
uint64_t native_legacy_surface_width(OSObject *);
uint64_t native_legacy_surface_height(OSObject *);
uint64_t native_legacy_surface_stride(OSObject *);
uint32_t native_legacy_surface_format(OSObject *);
uint32_t native_legacy_surface_planes(OSObject *);
void native_legacy_vsync_notify(void *,uint64_t,uint64_t,uint64_t);
void native_legacy_hotplug_notify(void *,uint64_t);
bool native_legacy_set_refresh_properties(void *);
IOReturn native_legacy_relbufinfo_notify_dispatch(void *,uint32_t,uint64_t,uint64_t);
__attribute__((noreturn)) void native_legacy_backend_guard(unsigned,void *,void *);
}

namespace {
using namespace GaokunDp;
struct DesktopState {
    DpDesktop *session;
    OSDictionary *properties;
    DpDisplayMode mode;
    uint32_t timing;
    uint32_t dpi;
    char uuid[37];
};
static DesktopState staged{};
static constexpr const char *displayKeys[] = {
    "IOMFBUUID","NativeDisplayEDID","DisplayAttributes","Transport","ColorElements",
    "TimingElements","IOMFBMaxSrcPixels","IOMFBScalingLimits","IOMFBNumLayers"
};
static bool setElement(OSObject *element,uint64_t id,uint32_t score) {
    // Constants checked against the pinned GopFramebuffer during staging.
    auto *base=reinterpret_cast<uint8_t *>(element);
    memcpy(base+kDpIoavElementIdOffset,&id,sizeof(id));
    memcpy(base+kDpIoavElementScoreOffset,&score,sizeof(score));
    return true;
}
}

// No inner-panel singleton, built-in display parameters or inherited GOP
// presenter. All calls after first attach are made on this service's gate.
class GaokunExternalDisplay final : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(GaokunExternalDisplay)
    uint32_t width=0,height=0,timing=0,dpi=0,epoch=0;
    uint64_t interval=0,lastFrame=0,latchedAfter=0;
    GaokunDp::DpDesktop *session=nullptr;
    const OriginalLegacySwapRequest *inFlight=nullptr;
    bool online=false,submitting=false;
    char uuid[37]{};
    IOService *childDisplay=nullptr;

    static void attachChildDisplayThread(void *ctx, wait_result_t) {
        auto *self=static_cast<GaokunExternalDisplay *>(ctx);
        const OSReturn loaded=OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
        OSObject *obj=(loaded==kOSReturnSuccess || loaded==kOSKextReturnStartStopError)
            ? OSMetaClass::allocClassWithName("IODisplay") : nullptr;
        IOService *disp=OSDynamicCast(IOService,obj);
        OSData *edid=OSDynamicCast(OSData,self->getProperty("NativeDisplayEDID"));
        bool attached=false;
        if (disp && edid && edid->getLength()>=128u && disp->init()) {
            const uint8_t *b=static_cast<const uint8_t *>(edid->getBytesNoCopy());
            disp->setProperty("IODisplayEDID",edid);
            disp->setProperty("DisplayVendorID",
                              static_cast<unsigned long long>((b[8]<<8)|b[9]),32);
            disp->setProperty("DisplayProductID",
                              static_cast<unsigned long long>(b[10]|(b[11]<<8)),32);
            disp->setName("ExternalDisplay");
            attached=disp->attach(self);
            if (attached) {
                disp->retain();
                self->childDisplay=disp;
            }
        }
        OSSafeReleaseNULL(obj);
        self->release();
        thread_terminate(current_thread());
    }

    OSObject *surfaceOf(const OriginalLegacySwapRequest *request) const {
        if (!request) return nullptr;
        const auto *p=reinterpret_cast<const uint8_t *>(request);
        auto word=[p](unsigned off){ uint32_t n=0;memcpy(&n,p+off,4);return n; };
        OSObject *layers[4]={};
        memcpy(layers,p+kRequestSurfaces,sizeof(layers));
        auto *surface=layers[0];
        if (!surface || layers[1] || layers[2] || layers[3] || !surface->metaCast("IOSurface") ||
            !native_legacy_single_layer_state(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8)) ||
            word(kRequestDims)!=width || word(kRequestDims+4)!=height ||
            word(kRequestOptions) || word(kRequestOptions+4) || word(kRequestOptions+8)) return nullptr;
        const unsigned rects[]={kRequestRect0,kRequestRect1};
        for (auto off:rects) if (word(off) || word(off+4) ||
            word(off+8)!=width || word(off+12)!=height) return nullptr;
        if (native_legacy_surface_format(surface)!=GaokunDp::kDpPixelFormatBgra8888 ||
            native_legacy_surface_planes(surface)!=0 ||
            native_legacy_surface_width(surface)<width ||
            native_legacy_surface_height(surface)<height) return nullptr;
        auto *mem=native_legacy_surface_descriptor(surface);
        const auto pitch=native_legacy_surface_stride(surface);
        if (!mem || pitch>UINT32_MAX || pitch<width*4u || (pitch&3u) ||
            pitch*(height-1u)+width*4u>mem->getLength()) return nullptr;
        return surface;
    }
    void drain() {
        online=false;epoch=0;inFlight=nullptr;
        // Never report a cancelled frame as shown.
        for (unsigned i=0;i<64;++i) {
            const auto *r=pendingSwapRequest();
            if (!r || !activateOnlyPendingSwap(r)) break;
            IOMobileFramebufferLegacy::completeCurrentSwap();
        }
    }
public:
    bool sameSink(const DesktopState &s) const {
        return !online && !pendingSwapRequest() && !strcmp(s.uuid,uuid) &&
            width==s.mode.width && height==s.mode.height && timing==s.timing &&
            s.session==session;
    }
    bool isMainDisplay() override {return false;}
    bool startHardware() override {
        if (!staged.session || !staged.properties || !staged.mode.refreshMilliHz) return false;
        session=staged.session; width=staged.mode.width;height=staged.mode.height;
        timing=staged.timing;dpi=staged.dpi;
        memcpy(uuid,staged.uuid,sizeof(uuid));
        online=false;submitting=false;epoch=0;inFlight=nullptr;lastFrame=0;childDisplay=nullptr;
        nanoseconds_to_absolutetime(1000000000000ull/staged.mode.refreshMilliHz,&interval);
        installBootDimensions(width,height);
        setProperty("DisplayWidth",width,32);
        setProperty("DisplayHeight",height,32);
        setProperty("DPTimingModeId",timing,32);
        if (!installDefaultSurface(width,height) || !setProperty("external",kOSBooleanTrue)) return false;
        for (const char *key:displayKeys) {
            auto *item=staged.properties->getObject(key);
            if (!item || !setProperty(key,item)) return false;
        }
        native_legacy_hotplug_notify(this,0);
        retain();
        thread_t th=nullptr;
        if (kernel_thread_start(&GaokunExternalDisplay::attachChildDisplayThread,this,&th)==KERN_SUCCESS && th)
            thread_deallocate(th);
        else
            release();
        return true;
    }
    bool start(IOService *parent) override {
        if (!IOMobileFramebufferLegacy::start(parent)) return false;
        if (!session || !getWorkLoop()) {IOMobileFramebufferLegacy::stop(parent);return false;}
        OriginalLegacyStateRequest state={0,1,0,1,1,{}};
        applyStateRequest(&state,false);
        return true;
    }
    void stop(IOService *parent) override {
        if (childDisplay) {
            childDisplay->detach(this);
            OSSafeReleaseNULL(childDisplay);
        }
        drain();session=nullptr;
        IOMobileFramebufferLegacy::stop(parent);
    }
    void signal(bool plugged) {
        if (plugged==online || !session) return;
        if (plugged) {
            epoch=session->token();
            if (!epoch) return;
            online=true;lastFrame=0;
            native_legacy_set_refresh_properties(this);
        } else drain();
        native_legacy_hotplug_notify(this,plugged?1:0);
    }
    bool validateSwap(const OriginalLegacySwapRequest *r) override {
        return online && session && epoch==session->token() && surfaceOf(r);
    }
    void kickSwapQueue() override {
        if (submitting || inFlight || !online || !session || epoch!=session->token()) return;
        const auto *r=pendingSwapRequest();
        auto *s=surfaceOf(r);
        if (!s || !session->ready(s)) return;
        submitting=true;
        auto *descriptor=native_legacy_surface_descriptor(s);
        auto *view=descriptor?descriptor->map(kIOMapAnywhere|kIOMapReadOnly):nullptr;
        if (view && view->getVirtualAddress() &&
            session->present(epoch,s,uint32_t(native_legacy_surface_stride(s)),
                reinterpret_cast<const uint8_t *>(view->getVirtualAddress()),
                view->getLength(),mach_absolute_time())) {
            inFlight=r;
            latchedAfter=mach_absolute_time();
        }
        OSSafeReleaseNULL(view);
        submitting=false;
    }
    bool frame(uint32_t token,uint64_t abs,uint64_t cont) {
        if (!online || !token || token!=epoch || !session || token!=session->token() ||
            abs<=lastFrame || (inFlight && abs<=latchedAfter)) return false;
        if (!session->frame(token,abs)) return false;
        lastFrame=abs;
        if (inFlight) {
            if (!activateOnlyPendingSwap(inFlight)) return false;
            inFlight=nullptr;
            IOMobileFramebufferLegacy::completeCurrentSwap();
        }
        native_legacy_vsync_notify(this,abs,cont,interval);
        kickSwapQueue();
        return true;
    }
    bool cancelSwapsAfterTimeout() override {
        const bool connected=online;
        drain();
        if (connected) native_legacy_hotplug_notify(this,0);
        return true;
    }
    IOReturn collectCompletionReports(uint32_t swap,void *,uint32_t *,uint32_t) override {
        if (!online || !lastFrame || !swap) return kIOReturnUnsupported;
        return native_legacy_relbufinfo_notify_dispatch(this,swap,lastFrame,lastFrame);
    }
    IOReturn setDigitalOutMode(uint32_t color,uint32_t tid) override {
        return color==GaokunDp::kExtColorId && timing==tid?kIOReturnSuccess:kIOReturnUnsupported;
    }
    IOReturn getDotPitch(uint32_t *p) override {
        if (!p) return kIOReturnBadArgument;
        *p=dpi;return kIOReturnSuccess;
    }
    bool getRefreshAttributes(uint64_t *words,bool fixed) override {
        if (!words || !interval || !IOMobileFramebufferLegacy::getRefreshAttributes(words,fixed)) return false;
        words[0]=(1000ull<<32)/staged.mode.refreshMilliHz;words[1]=interval;
        if (fixed) {words[2]=words[0];words[3]=words[1];}
        return true;
    }
    IOReturn supportedFrameInfo(uint32_t,uint32_t *count,char *,uint32_t *mask) override {
        if (count) *count=0;
        if (mask) *mask=0;
        return kIOReturnUnsupported;
    }
    bool finfoSupportIOSharedQueue() override {return false;}
    IOReturn setFrameInfoNotificationState(void *,bool enable) override {
        return enable?kIOReturnUnsupported:kIOReturnSuccess;
    }
    IOReturn doSwapInfoNotify(void *,const void *) override {return kIOReturnUnsupported;}
    IOReturn setNotifyTagMaskGated(uint32_t,void *,uint32_t) override {return kIOReturnUnsupported;}
    IOReturn factoryPortal(void *,task_t) override {return kIOReturnUnsupported;}
    IOReturn executeFactoryConfigurations() override {return kIOReturnUnsupported;}
    IOReturn notifyCrcReady(uint32_t) override {return kIOReturnUnsupported;}
    IOReturn setDisplayDevice(uint32_t) override {return kIOReturnSuccess;}
    IOReturn setGammaTable(void *) override {return kIOReturnUnsupported;}
    IOReturn setColorRemapMode(uint32_t v) override {return v?kIOReturnUnsupported:kIOReturnSuccess;}
    IOReturn getColorRemapMode(uint32_t *v) override {
        if (!v) return kIOReturnBadArgument;
        *v=0;return kIOReturnSuccess;
    }
    IOReturn swapSetColorMatrix(void *,uint32_t,uint32_t) override {return kIOReturnSuccess;}
#define LEAF(n) __attribute__((noreturn,noinline)) void opaque##n() override {native_legacy_backend_guard(n,this,__builtin_return_address(0));}
    NATIVE_LEGACY_LEAVES(LEAF)
#undef LEAF
};
OSDefineMetaClassAndStructors(GaokunExternalDisplay,IOMobileFramebufferLegacy)

extern "C" IOService *gaokun_external_display_allocate(void) {
    return new GaokunExternalDisplay;
}

namespace {
static GaokunExternalDisplay *external;
static IOService *externalNub;
static bool stage(void *,const DpModeList &list,const DpTimingElement *els,
                  uint8_t count,const char *uuid,const DpEdidReadResult *edid) {
    if (!edid || !els || !uuid || count!=1 || !list.modes[0].refreshMilliHz) return false;
    DesktopState next{};
    next.session=staged.session;
    next.mode=list.modes[0];next.timing=els[0].timingId;
    memcpy(next.uuid,uuid,sizeof(next.uuid));
    const uint32_t cm=edid->info.widthCm;
    next.dpi=cm?(uint32_t(next.mode.width)*254u+cm*50u)/(cm*100u):96u;
    if (external) {
        // Keep registration stable across cable bounce. A new sink needs a
        // complete mode/property replacement, not a partial live update.
        if (!external->sameSink(next) || next.mode.refreshMilliHz!=staged.mode.refreshMilliHz)
            return false;
        auto *old=OSDynamicCast(OSData,external->getProperty("NativeDisplayEDID"));
        const size_t bytes=size_t(edid->blocksRead)*kEdidBlockBytes;
        return old && bytes && bytes<=sizeof(edid->raw) && old->getLength()==bytes &&
            !memcmp(old->getBytesNoCopy(),edid->raw,bytes);
    }
    next.properties=dpNativeProperties(list,els,count,uuid,*edid,setElement);
    if (!next.properties) return false;
    OSSafeReleaseNULL(staged.properties);
    staged=next;
    return true;
}
static bool publish(void *,bool add) {
    // The service is retained for the lifetime of this boot. DpExtProvider
    // treats false as a failed withdrawal and would abort shutdown; ack the
    // request instead (node/service removal is handled by driver teardown).
    if (!add) return true;
    if (external) return external->sameSink(staged);
    if (!staged.properties || !staged.session || !staged.session->token()) return false;
    IOService *parent=IOService::getResourceService();
    if (!parent) return false;
    IORegistryEntry *duplicate=IORegistryEntry::fromPath("/arm-io/dispext0",gIODTPlane);
    if (duplicate) {duplicate->release();return false;}
    IORegistryEntry *arm=IORegistryEntry::fromPath("/arm-io",gIODTPlane);
    if (!arm) return false;
    IOService *nub=new IOService;
    auto *fb=new GaokunExternalDisplay;
    const char type[]="ext-display-subsystem";
    OSData *kind=OSData::withBytes(type,sizeof(type));
    bool attached=false,running=false,linked=false,child=false,ok=false;
    do {
        if (!kind || !nub || !fb || !nub->init() || !fb->init()) break;
        nub->setName("GaokunExternalFramebuffer");
        if (!nub->setProperty("device_type",kind) || !nub->setProperty("external",kOSBooleanTrue)) break;
        if (!(attached=nub->attach(parent)) || !(running=nub->start(parent))) break;
        nub->setName("dispext0",gIODTPlane);
        if (!(linked=nub->attachToParent(arm,gIODTPlane))) break;
        SInt32 score=0;
        if (fb->probe(nub,&score)!=fb || !(child=fb->attach(nub)) || !fb->start(nub)) break;
        externalNub=nub;external=fb;
        ok=true;
    } while(false);
    if (!ok) {
        if (child) fb->detach(nub);
        if (linked) nub->detachFromParent(arm,gIODTPlane);
        if (running) nub->stop(parent);
        if (attached) nub->detach(parent);
        OSSafeReleaseNULL(fb);
        OSSafeReleaseNULL(nub);
    }
    OSSafeReleaseNULL(kind);
    arm->release();
    return ok;
}
static void notify(void *,bool connected) {
    if (external) external->signal(connected);
}
struct Action {
    enum Kind {Connect,Frame,Stop,Finish} kind;
    const NativeDesktopInput *input;
    uint32_t token;
    uint64_t abs,cont;
    bool result;
};
static IOReturn action(OSObject *,void *arg,void *,void *,void *) {
    auto &a=*static_cast<Action *>(arg);
    auto *session=staged.session;
    if (!session) return kIOReturnNotReady;
    switch (a.kind) {
        case Action::Connect: {
            const auto &in=*a.input;
            a.result=session->connect(*in.edid,in.index,in.front,in.back,in.ctx,in.sync);
            OSSafeReleaseNULL(staged.properties);
            break;
        }
        case Action::Frame:
            a.result=external && external->frame(a.token,a.abs,a.cont);
            break;
        case Action::Stop:
            a.result=session->stopFetch();
            break;
        case Action::Finish:
            a.result=session->finishDisconnect();
            break;
    }
    return kIOReturnSuccess;
}
static bool dispatch(Action &a) {
    if (!external) return action(nullptr,&a,nullptr,nullptr,nullptr)==kIOReturnSuccess && a.result;
    auto *loop=external->getWorkLoop();
    return loop && loop->runAction(action,external,&a)==kIOReturnSuccess && a.result;
}
} // namespace

namespace GaokunDp {
DesktopHooks nativeDesktopHooks(void *ctx,bool (*ready)(void *,void *)) {
    return {ctx,stage,publish,notify,ready};
}
bool nativeDesktopConnect(DpDesktop &d,const NativeDesktopInput &input) {
    if (!input.edid || (staged.session && staged.session!=&d)) return false;
    staged.session=&d;
    Action a{Action::Connect,&input,0,0,0,false};
    const bool ok=dispatch(a);
    if (!ok && !external && !d.blocked()) staged.session=nullptr;
    return ok;
}
bool nativeDesktopFrame(uint32_t token,uint64_t abs,uint64_t cont) {
    Action a{Action::Frame,nullptr,token,abs,cont,false};return dispatch(a);
}
bool nativeDesktopStopFetch() {
    Action a{Action::Stop,nullptr,0,0,0,false};return dispatch(a);
}
bool nativeDesktopFinishDisconnect() {
    Action a{Action::Finish,nullptr,0,0,0,false};return dispatch(a);
}
} // namespace GaokunDp
