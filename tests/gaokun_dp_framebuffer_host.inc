// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synchronous IOKit stand-ins. Compile and exercise the actual external
// framebuffer callbacks; real IOMFB ABI checks still require the arm64 build.
#include <cstdlib>
using IOReturn=int; using SInt32=int; using OSReturn=int;
using wait_result_t=int; using thread_t=void *; using task_t=void *;
using addr64_t=uint64_t;
enum { kIOReturnSuccess, kIOReturnNotReady, kIOReturnBusy, kIOReturnUnsupported,
       kIOReturnBadArgument,kIOReturnIOError };
enum { kIOPMDeviceUsable=1, kIOPMPowerOn=2, kIOMapAnywhere=1, kIOMapReadOnly=2,
       kIOMapCopybackCache=4, kOSReturnSuccess=0, kOSKextReturnStartStopError=1,
       KERN_SUCCESS=0, gIODTPlane=1 };
#define OSDeclareDefaultStructors(X)
#define OSDefineMetaClassAndStructors(X,Y)
#define NATIVE_LEGACY_LEAVES(X)
#define OSSafeReleaseNULL(x) do { if(x) (x)->release(); (x)=nullptr; } while(0)
#define OSDynamicCast(T,x) static_cast<T *>(x)
static OSObject *testTrue(){static OSObject t;return &t;}
#define kOSBooleanTrue testTrue()
static void IOLog(const char *,...) {}
static void IOSleep(unsigned) {}
static void *IOMalloc(size_t n) {return std::malloc(n);}
static void IOFree(void *p,size_t) {std::free(p);}
static uint64_t fakeTime=1000;
static uint64_t mach_absolute_time(){return ++fakeTime;}
static void nanoseconds_to_absolutetime(uint64_t ns,uint64_t *out){*out=ns;}
static unsigned testProfile=3;
static bool PE_parse_boot_argn(const char *key,unsigned *v,size_t) {
    if (std::strcmp(key,"gk-dp-probe")) return false;
    *v=testProfile;return true;
}
static int kernel_thread_start(void(*f)(void*,int),void *ctx,thread_t *th){
    *th=ctx;f(ctx,0);return 0;
}
static void thread_deallocate(thread_t){}
static thread_t current_thread(){return nullptr;}
static void thread_terminate(thread_t){}
static int OSKextLoadKextWithIdentifier(const char *){return kOSReturnSuccess;}
namespace native_half { constexpr uint16_t kEncoded[256]{},kLinear[256]{}; }
struct IOWorkLoop {
    using Action=IOReturn(*)(OSObject *,void *,void *,void *,void *);
    IOReturn runAction(Action a,OSObject *owner,void *ctx){
        return a(owner,ctx,nullptr,nullptr,nullptr);
    }
};
struct IOPMPowerState {unsigned s0,s1,s2,s3,s4,s5,s6,s7,s8,s9,s10,s11;};
struct IORegistryEntry:OSObject {
    static IORegistryEntry *fromPath(const char *path,int){
        return std::strcmp(path,"/arm-io")==0?new IORegistryEntry:nullptr;
    }
};
struct IOService:IORegistryEntry {
    IOWorkLoop loop;
    std::map<std::string,uint64_t> nums;
    bool init(){return true;}
    void setName(const char *,int=0){}
    bool setProperty(const char *key,OSObject *o){return o && setObject(key,o);}
    bool setProperty(const char *,const char *s){return s && *s;}
    bool setProperty(const char *key,uint64_t v,unsigned){nums[key]=v;return true;}
    OSObject *getProperty(const char *key){return getObject(key);}
    IOService *probe(IOService *,SInt32 *){return this;}
    bool attach(IOService *){return true;}
    void detach(IOService *){}
    bool attachToParent(IORegistryEntry *,int){return true;}
    void detachFromParent(IORegistryEntry *,int){}
    virtual bool start(IOService *){return true;}
    virtual void stop(IOService *){}
    IOWorkLoop *getWorkLoop(){return &loop;}
    static IOService *getResourceService(){static IOService parent;return &parent;}
    void PMinit(){}
    void joinPMtree(IOService *){}
    IOReturn registerPowerDriver(IOService *,IOPMPowerState *,unsigned){return kIOReturnSuccess;}
    void changePowerStateToPriv(unsigned){}
};
struct OSMetaClass { static OSObject *allocClassWithName(const char *){return new IOService;} };
struct IOMemoryMap:OSObject {
    uintptr_t getVirtualAddress() const{return uintptr_t(bytes.data());}
};
static unsigned sw=2560,sh=1440;
struct IOMemoryDescriptor:OSObject {
    IOMemoryMap *map(unsigned){auto *m=new IOMemoryMap; m->bytes.resize(getLength(),0x8c);return m;}
};
static IOMemoryDescriptor &testMemory(){static IOMemoryDescriptor m;return m;}
static std::vector<unsigned> notices;
extern "C" {
void flush_dcache64(addr64_t,unsigned,int){}
bool gaokun_desktop_live(){return true;}
bool native_adreno_fences(uint32_t *a,uint32_t *b){*a=*b=0;return true;}
IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *){return &testMemory();}
uint64_t native_legacy_surface_width(OSObject *){return sw;}
uint64_t native_legacy_surface_height(OSObject *){return sh;}
uint64_t native_legacy_surface_stride(OSObject *){return sw*4u;}
uint32_t native_legacy_surface_format(OSObject *){return kDpPixelFormatBgra8888;}
uint32_t native_legacy_surface_planes(OSObject *){return 0;}
void native_legacy_vsync_notify(void *,uint64_t,uint64_t,uint64_t){}
void native_legacy_hotplug_notify(void *,uint64_t v){notices.push_back(unsigned(v));}
bool native_legacy_set_refresh_properties(void *){return true;}
IOReturn native_legacy_relbufinfo_notify_dispatch(void *,uint32_t,uint64_t,uint64_t){return 0;}
[[noreturn]] void native_legacy_backend_guard(unsigned,void *,void *){std::abort();}
}
enum { kRequestSurfaces=0,kRequestMasks=32,kRequestOptions=48,kRequestDims=64,
       kRequestRect0=80,kRequestRect1=96 };
struct OriginalLegacySwapRequest {uint8_t data[128]{};};
struct OriginalLegacyStateRequest {unsigned a,b,c,d,e,f[2];};
static bool native_legacy_single_layer_state(unsigned a,unsigned b,unsigned c){return a==1 && !b && !c;}
struct IOMobileFramebufferLegacy:IOService {
    const OriginalLegacySwapRequest *pending=nullptr;
    uint32_t bootW=0,bootH=0;
    void installBootDimensions(unsigned w,unsigned h){bootW=w;bootH=h;}
    bool installDefaultSurface(unsigned w,unsigned h){return w==2560 && h==1440;}
    void applyStateRequest(OriginalLegacyStateRequest *,bool){}
    const OriginalLegacySwapRequest *pendingSwapRequest(){return pending;}
    bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *p){return p && p==pending;}
    void completeCurrentSwap(){pending=nullptr;}
    virtual bool startHardware(){return false;}
    bool start(IOService *) override{return startHardware();}
    virtual bool getRefreshAttributes(uint64_t *,bool){return true;}
};
#define override
#include "GaokunExternalDisplay.cpp"
#undef override

static void testExternalModeCallbacks() {
    std::printf("[R42: real framebuffer callbacks with synchronous IOKit fakes]\n");
    allocFail=-1;
    testProfile=1;
    gaokun_dp_register_offline();
    CHECK(!external);
    testProfile=3;
    gaokun_dp_register_offline();
    auto *fb=external;
    CHECK(fb && !fb->isMainDisplay());
    if (!fb) return;
    gaokun_dp_register_offline();
    CHECK_EQ(external,fb);
    CHECK(notices.size()==1 && notices.front()==0);
    CHECK(!fb->getProperty("NativeDisplayEDID") && !fb->getProperty("TimingElements"));
    CHECK_EQ(fb->setDigitalOutMode(200,2001),kIOReturnNotReady);
    R42Rig rig(kDpPortC1);
    DpDesktop desk(rig.pipe,nativeDesktopHooks(nullptr,deskReadyHook),DpDisplayLimits{});
    NativeDesktopInput in{&rig.edid,0,rig.slot,rig.slot,nullptr,r42Sync,true,rig.changer.control()};
    CHECK(nativeDesktopConnect(desk,in));
    const uint32_t epoch=desk.token();
    CHECK(epoch!=0 && notices.size()==2 && notices.back()==1);
    auto *ts=fb->getProperty("TimingElements");
    CHECK(ts && ts->children.size()==2);
    CHECK_EQ(fb->bootW,2560u);
    CHECK_EQ(fb->setDigitalOutMode(201,2001),kIOReturnBadArgument);
    CHECK_EQ(fb->setDigitalOutMode(200,2002),kIOReturnBadArgument);
    CHECK_EQ(fb->setDigitalOutMode(200,2000),kIOReturnSuccess);
    CHECK_EQ(fb->snapshot().switches,0u);
    DesktopActivity a{};
    CHECK(nativeDesktopFrame(epoch,++fakeTime,0,&a));
    OSObject surface;
    auto *obj=&surface;
    OriginalLegacySwapRequest req{};
    auto makeRequest=[&](unsigned w,unsigned h) {
        sw=w;sh=h;
        testMemory().bytes.resize(sw*sh*4u);
        std::memcpy(req.data,&obj,sizeof(obj));
        auto word=[&](unsigned off,uint32_t v){std::memcpy(req.data+off,&v,4);};
        word(kRequestMasks,1);
        word(kRequestDims,w);word(kRequestDims+4,h);
        for (auto off:{kRequestRect0,kRequestRect1}) {word(off+8,w);word(off+12,h);}
    };
    makeRequest(2560,1440);
    CHECK(fb->validateSwap(&req));
    fb->pending=&req;fb->kickSwapQueue();
    CHECK(desk.pending());
    CHECK_EQ(fb->setDigitalOutMode(200,2001),kIOReturnSuccess);
    CHECK(!desk.pending() && !fb->pendingSwapRequest());
    CHECK_EQ(fb->snapshot().cancelled,1u);
    CHECK_EQ(fb->snapshot().completed,0u);
    CHECK_EQ(fb->bootW,1920u);
    CHECK_EQ(fb->bootH,1080u);
    CHECK_EQ(fb->nums["DPTimingModeId"],2001u);
    CHECK(!fb->validateSwap(&req));
    makeRequest(1920,1080);
    CHECK(fb->validateSwap(&req));
    fb->pending=&req;fb->kickSwapQueue();
    CHECK(desk.pending());
    CHECK(nativeDesktopFrame(epoch,++fakeTime,0,&a));
    CHECK_EQ(a.completed,1u);CHECK_EQ(a.width,1920u);CHECK_EQ(a.height,1080u);
    CHECK_EQ(a.timing,2001u);CHECK_EQ(a.switches,1u);
    uint64_t words[4]{};
    CHECK(fb->getRefreshAttributes(words,true));
    CHECK_EQ(words[1],1000000000u/60u);
    CHECK_EQ(words[3],words[1]);
    rig.hw.pixelFailures=1;
    CHECK_EQ(fb->setDigitalOutMode(200,2000),kIOReturnIOError);
    CHECK_EQ(fb->bootW,1920u);CHECK_EQ(fb->snapshot().failures,1u);
    CHECK_EQ(fb->setDigitalOutMode(200,2000),kIOReturnSuccess);
    CHECK_EQ(fb->bootW,2560u);CHECK_EQ(fb->bootH,1440u);
    CHECK_EQ(fb->snapshot().switches,2u);
    CHECK_EQ(notices.size(),2u); // no fabricated hotplug during modeset
    CHECK(nativeDesktopStopFetch());rig.stream.stop();
    CHECK(nativeDesktopFinishDisconnect());
    CHECK_EQ(notices.back(),0u);
    CHECK_EQ(fb->setDigitalOutMode(200,2000),kIOReturnNotReady);
    CHECK(!nativeDesktopFrame(epoch,++fakeTime,0,&a));
    // Reuse the exact same service for a sink without any FHD support.
    DpDpuResult prep{};
    CHECK_EQ(rig.pipe.preparePackedTrial(rig.q,rig.addr,rig.stride,prep,false),DpDpuError::Ok);
    CHECK_EQ(rig.stream.program(rig.q,rig.rate,4),DpStreamError::Ok);
    CHECK_EQ(rig.pipe.kickoff(),DpDpuError::Ok);
    rig.edid=r42Edid(false);
    CHECK(nativeDesktopConnect(desk,in));
    CHECK(desk.token()!=epoch && fb==external);
    ts=fb->getProperty("TimingElements");
    CHECK(ts && ts->children.size()==1);
    CHECK_EQ(fb->setDigitalOutMode(200,2001),kIOReturnBadArgument);
    CHECK(!nativeDesktopFrame(epoch,++fakeTime,0,&a));
    CHECK(nativeDesktopStopFetch());rig.stream.stop();
    CHECK(nativeDesktopFinishDisconnect());
    CHECK_EQ(notices.size(),5u);
    fb->stop(externalNub);
    OSSafeReleaseNULL(external);
    OSSafeReleaseNULL(externalNub);
    desktop=nullptr;
}
