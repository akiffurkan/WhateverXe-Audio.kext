// WhateverXe-Audio (WXEA): HDMI and DisplayPort audio + native MCCS volume/mute control
// for Intel Display 13+ / Xe / TGL / ADL / RPL / Arc GPUs using WhateverXe on macOS Sequoia & Tahoe.

#include <Headers/plugin_start.hpp>
#include <Headers/kern_api.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IONotifier.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <mach/kmod.h>
#include <stdarg.h>
#include <sys/sysctl.h>

static const char *kHdaControllerPath[] {
    "/System/Library/Extensions/AppleHDA.kext/Contents/PlugIns/AppleHDAController.kext/Contents/MacOS/AppleHDAController"
};
static const char *kAppleHdaPath[] {
    "/System/Library/Extensions/AppleHDA.kext/Contents/MacOS/AppleHDA"
};
static KernelPatcher::KextInfo kKexts[] {
    { "com.apple.driver.AppleHDAController", kHdaControllerPath, arrsize(kHdaControllerPath), {true}, {}, KernelPatcher::KextInfo::Unloaded },
    { "com.apple.driver.AppleHDA", kAppleHdaPath, arrsize(kAppleHdaPath), {true}, {}, KernelPatcher::KextInfo::Unloaded },
};

static uint32_t readU32(IORegistryEntry *e, const char *key) {
    if (!e) return 0xFFFFFFFF;
    if (auto n = OSDynamicCast(OSNumber, e->getProperty(key)))
        return n->unsigned32BitValue();
    auto d = OSDynamicCast(OSData, e->getProperty(key));
    if (!d || d->getLength() < 2) return 0xFFFFFFFF;
    uint32_t v = 0;
    memcpy(&v, d->getBytesNoCopy(), d->getLength() < 4 ? d->getLength() : 4);
    return v;
}

static void setDataU32(IORegistryEntry *e, const char *key, uint32_t val) {
    if (!e) return;
    if (OSData *d = OSData::withBytes(&val, sizeof(val))) {
        e->setProperty(key, d);
        d->release();
    }
}

static char gReport[2048];
SYSCTL_STRING(_debug, OID_AUTO, wxea, CTLFLAG_RD | CTLFLAG_KERN, gReport, sizeof(gReport), "WhateverXe HD Audio status");
static void report(const char *, const char *fmt, ...) {
    char line[160]; va_list ap; va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
    SYSLOG("wxea", "%s", line);
    size_t used = strlen(gReport), need = strlen(line) + 3;
    if (used + need >= sizeof(gReport)) { gReport[0] = 0; used = 0; }
    snprintf(gReport + used, sizeof(gReport) - used, "%s%s", used ? " | " : "", line);
}

static IOService *gIntelController = nullptr;
static uint32_t gLastCodecInfo[4] = { 0, 0, 0, 0 };
static void *gNotifiedFb[8] = {};

static bool isIntelFramebuffer(IORegistryEntry *fb) {
    if (!fb) return false;
    const char *cls = fb->getMetaClass() ? fb->getMetaClass()->getClassName() : "";
    return strcmp(cls, "AppleIntelFramebuffer") == 0 || strcmp(fb->getName(), "AppleIntelFramebuffer") == 0;
}

static void applyFbProps(IORegistryEntry *fb, uint32_t depIdx) {
    if (!fb || depIdx >= 4) return;
    uint8_t p = (uint8_t)(4 + depIdx);
    uint8_t c = (uint8_t)(8 + depIdx);
    uint32_t codecInfo = ((uint32_t)p << 16) | ((uint32_t)c << 8) | 0x00u;
    if (!fb->getProperty("connector-type"))
        setDataU32(fb, "connector-type", 0x00000800u);
    if (!fb->getProperty("av-signal-type"))
        setDataU32(fb, "av-signal-type", 0x00000008u);
    if (!fb->getProperty("audio-codec-info"))
        setDataU32(fb, "audio-codec-info", codecInfo);
    if (gLastCodecInfo[depIdx] != codecInfo) {
        gLastCodecInfo[depIdx] = codecInfo;
        report("fb", "fb%u props checked on %s codec-info=0x%06x", depIdx, fb->getName(), codecInfo);
    }
}

static void setupIntelFramebufferProps() {
    OSDictionary *match = IOService::serviceMatching("IOFramebuffer");
    if (!match) return;
    OSIterator *it = IOService::getMatchingServices(match);
    match->release();
    if (!it) return;
    while (auto o = it->getNextObject()) {
        auto fb = OSDynamicCast(IOService, o);
        if (!fb || !isIntelFramebuffer(fb)) continue;
        uint32_t depIdx = readU32(fb, "IOFBDependentIndex");
        if (depIdx < 4) {
            applyFbProps(fb, depIdx);
        }
    }
    it->release();
}

static IOService *findAppleDisplayChild(IORegistryEntry *entry, int depth = 0) {
    if (!entry || depth > 5) return nullptr;
    if (strcmp(entry->getName(), "AppleDisplay") == 0 || entry->metaCast("AppleDisplay"))
        return OSDynamicCast(IOService, entry);
    OSIterator *it = entry->getChildIterator(gIOServicePlane);
    if (!it) return nullptr;
    IOService *found = nullptr;
    while (auto o = it->getNextObject()) {
        if (auto child = OSDynamicCast(IORegistryEntry, o)) {
            found = findAppleDisplayChild(child, depth + 1);
            if (found) break;
        }
    }
    it->release();
    return found;
}

static mach_vm_address_t orgProbe, orgStart, orgGfxMatchedHandler, orgReadyToSendFBMsg;
static mach_vm_address_t orgUnsolictedCachePinSense, orgHandleValidEDID;
static mach_vm_address_t orgInitSupportMCCS, orgMccsGetVol, orgMccsSetVol, orgMccsGetMute, orgMccsSetMute, orgClipOutputSamples;
using t_framebufferEventGate = IOReturn (*)(void *self, void *ref, void *fb, int event, void *info);
static t_framebufferEventGate fnFramebufferEventGate = nullptr;
static void *fnIntialiseMCCSControls = nullptr;

// Track AppleHDAEngineOutputDP instances for software PCM volume/mute scaling
static void *gDpEngines[8] = {};
static void registerDpEngine(void *eng) {
    if (!eng) return;
    for (size_t i = 0; i < arrsize(gDpEngines); i++) {
        if (gDpEngines[i] == eng) return;
        if (!gDpEngines[i]) { gDpEngines[i] = eng; return; }
    }
}
static bool isDpEngine(void *eng) {
    for (size_t i = 0; i < arrsize(gDpEngines); i++) {
        if (gDpEngines[i] == eng) return true;
    }
    return false;
}

static void wrapInitializeSupportForMCCS(void *param0, void *param1) {
    void *self = param1 ? param1 : param0;
    if (!self) return;
    registerDpEngine(self);
    uint8_t *b = (uint8_t *)self;
    b[0x450] = 1; // Volume control enabled
    b[0x451] = 0; // Speaker select disabled
    b[0x452] = 0; // Balance disabled
    b[0x453] = 1; // Mute control enabled
    if (b[0x454] == 0 || b[0x454] == 0xff) {
        b[0x454] = 0xfe; // Default 100% volume (254)
    }
    *(void **)(b + 0x470) = b + 0x470;
    *(void **)(b + 0x478) = b + 0x470;

    int rc = -1;
    if (fnIntialiseMCCSControls) {
        using t_getWl = void *(*)(void *);
        using t_runAction = IOReturn (*)(void *, void *, void *, void *, void *, void *, void *);
        void *wl = ((t_getWl)((*(uintptr_t **)self)[0x688 / 8]))(self);
        if (wl) {
            rc = ((t_runAction)((*(uintptr_t **)wl)[0x1a0 / 8]))(
                wl, fnIntialiseMCCSControls, self, nullptr, nullptr, nullptr, nullptr
            );
        }
    }
    report("vol", "MCCS virtual volume init rc=0x%x vol=%u", rc, b[0x454]);
    if (rc == 0) {
        using t_release = void (*)(void *);
        ((t_release)((*(uintptr_t **)self)[0x28 / 8]))(self);
    }
}

static IOReturn wrapMccsGetVol(void *self, uint32_t, uint8_t *outVol) {
    uint8_t v = self ? *((uint8_t *)self + 0x454) : 0xfe;
    if (v == 0 || v == 0xff) v = 0xfe;
    if (outVol) *outVol = v;
    return kIOReturnSuccess;
}

static IOReturn wrapMccsSetVol(void *self, uint32_t, uint8_t vol) {
    if (self) *((uint8_t *)self + 0x454) = vol;
    return kIOReturnSuccess;
}

static IOReturn wrapMccsGetMute(void *self, uint32_t, bool *outMute) {
    if (outMute) *outMute = self ? (*((uint8_t *)self + 0x455) != 0) : false;
    return kIOReturnSuccess;
}

static IOReturn wrapMccsSetMute(void *self, uint32_t, bool mute) {
    if (self) *((uint8_t *)self + 0x455) = mute ? 1 : 0;
    return kIOReturnSuccess;
}

static IOReturn wrapClipOutputSamples(void *self, const void *mixBuf, void *sampleBuf,
                                      uint32_t firstSampleFrame, uint32_t numSampleFrames,
                                      const void *streamFormat, void *audioStream) {
    IOReturn r = FunctionCast(wrapClipOutputSamples, orgClipOutputSamples)(
        self, mixBuf, sampleBuf, firstSampleFrame, numSampleFrames, streamFormat, audioStream
    );
    if (r == kIOReturnSuccess && self && sampleBuf && streamFormat && numSampleFrames > 0 && isDpEngine(self)) {
        uint8_t *b = (uint8_t *)self;
        uint8_t vol = b[0x454];
        uint8_t muted = b[0x455];
        uint32_t numChannels = *(const uint32_t *)streamFormat;
        uint8_t bitWidth = *((const uint8_t *)streamFormat + 0x0d);
        if (numChannels > 0 && numChannels <= 8) {
            size_t startSample = (size_t)firstSampleFrame * numChannels;
            size_t totalSamples = (size_t)numSampleFrames * numChannels;
            if (muted || vol <= 1) {
                if (bitWidth == 16) {
                    memset((int16_t *)sampleBuf + startSample, 0, totalSamples * sizeof(int16_t));
                } else if (bitWidth == 32) {
                    memset((int32_t *)sampleBuf + startSample, 0, totalSamples * sizeof(int32_t));
                }
            } else if (vol < 0xfe) {
                uint32_t lin = ((uint32_t)vol * 256u) / 254u;
                uint32_t scale = (lin * lin * lin) >> 8;
                if (bitWidth == 16) {
                    int16_t *p = (int16_t *)sampleBuf + startSample;
                    for (size_t i = 0; i < totalSamples; i++) {
                        p[i] = (int16_t)(((int32_t)p[i] * (int32_t)scale) >> 16);
                    }
                } else if (bitWidth == 32) {
                    int32_t *p = (int32_t *)sampleBuf + startSample;
                    for (size_t i = 0; i < totalSamples; i++) {
                        p[i] = (int32_t)(((int64_t)p[i] * (int64_t)scale) >> 16);
                    }
                }
            }
        }
    }
    return r;
}

static void triggerIntelFramebufferEvents(void *self, const char *tag) {
    if (!self || self != gIntelController || !fnFramebufferEventGate) return;
    uint8_t rdy = *((uint8_t *)self + 0xed0);
    if (!rdy) return;
    for (int i = 0; i < 8; i++) {
        uint8_t *assoc = (uint8_t *)self + 0xf08 + i * 0x1a8;
        void *fb = *(void **)(assoc + 0x00);
        void *sink = *(void **)(assoc + 0x18);
        uint32_t headIdx = *(uint32_t *)(assoc + 0x28);
        if (fb && !sink && gNotifiedFb[i] != fb) {
            gNotifiedFb[i] = fb;
            IOReturn gr = fnFramebufferEventGate(self, (void *)(uintptr_t)headIdx, fb, 2, nullptr);
            sink = *(void **)(assoc + 0x18);
            uint8_t pin = *(assoc + 0x147);
            uint8_t conv = *(assoc + 0x148);
            report("fbgate", "%s[%d] head=0x%x rdy=%u -> 0x%x sink=%d pin=%u conv=%u",
                   tag, i, headIdx, rdy, gr, sink != nullptr, pin, conv);
        }
    }
}

static bool isIntelAudio(IOService *p) {
    auto pci = OSDynamicCast(IOPCIDevice, p);
    return pci && (readU32(pci, "vendor-id") & 0xFFFF) == 0x8086 && (readU32(pci, "class-code") & 0xFFFF00) == 0x040300;
}

static IOService *wrapProbe(IOService *self, IOService *provider, SInt32 *score) {
    auto r = FunctionCast(wrapProbe, orgProbe)(self, provider, score);
    if (isIntelAudio(provider)) {
        if (r) gIntelController = self;
        report("probe", "probe %s -> %s", provider->getName(), r ? "accepted" : "REFUSED");
    }
    return r;
}

static bool wrapStart(IOService *self, IOService *provider) {
    bool isIntel = isIntelAudio(provider);
    if (isIntel) {
        gIntelController = self;
        setupIntelFramebufferProps();
    }
    bool r = FunctionCast(wrapStart, orgStart)(self, provider);
    if (isIntel) {
        report("start", "start %s -> %s", provider->getName(), r ? "ok" : "FAILED");
        if (r) {
            IOService *gpu = nullptr;
            if (auto parent = provider->getParentEntry(gIOServicePlane))
                if (auto it = parent->getChildIterator(gIOServicePlane)) {
                    while (auto o = it->getNextObject()) {
                        auto pci = OSDynamicCast(IOPCIDevice, o);
                        if (pci && (readU32(pci, "vendor-id") & 0xFFFF) == 0x8086 && (readU32(pci, "class-code") & 0xFF0000) == 0x030000) {
                            gpu = pci;
                            break;
                        }
                    }
                    it->release();
                }
            IOReturn m = gpu ? self->message(0xE3FF8000, gpu, nullptr) : kIOReturnNotFound;
            report("link", "graphics link announce via %s -> 0x%x", gpu ? gpu->getName() : "(no GPU found)", m);
        }
    }
    return r;
}

static void wrapGfxMatchedHandler(void *self, void *ref, IOService *service, IONotifier *notifier) {
    for (IORegistryEntry *p = service; p; p = p->getParentEntry(gIOServicePlane)) {
        uint32_t depIdx = readU32(p, "IOFBDependentIndex");
        if (depIdx < 4 && isIntelFramebuffer(p)) {
            applyFbProps(p, depIdx);
            break;
        }
    }
    setupIntelFramebufferProps();
    if (self && notifier && *(IONotifier **)((uint8_t *)self + 0x1c48) == nullptr) {
        *(IONotifier **)((uint8_t *)self + 0x1c48) = notifier;
    }
    FunctionCast(wrapGfxMatchedHandler, orgGfxMatchedHandler)(self, ref, service, notifier);
    if (self == gIntelController) {
        void *firstFb = *(void **)((uint8_t *)self + 0xf08);
        report("gfx", "gfxMatch %s fb0=%d", service ? service->getName() : "?", firstFb != nullptr);
        if (firstFb) {
            triggerIntelFramebufferEvents(self, "gfx");
        }
    }
}

static IOReturn wrapReadyToSendFBMsg(IOService *self) {
    if (self == gIntelController) {
        setupIntelFramebufferProps();
        void *firstFb = *(void **)((uint8_t *)self + 0xf08);
        IONotifier *gfxNotifier = *(IONotifier **)((uint8_t *)self + 0x1c48);
        if (!firstFb && gfxNotifier && orgGfxMatchedHandler) {
            if (OSDictionary *match = IOService::serviceMatching("IOFramebuffer")) {
                if (OSIterator *it = IOService::getMatchingServices(match)) {
                    while (auto o = it->getNextObject()) {
                        auto fb = OSDynamicCast(IOService, o);
                        if (!fb || !isIntelFramebuffer(fb)) continue;
                        if (readU32(fb, "IOFBDependentIndex") < 4) {
                            if (IOService *disp = findAppleDisplayChild(fb)) {
                                FunctionCast(wrapGfxMatchedHandler, orgGfxMatchedHandler)(self, nullptr, disp, gfxNotifier);
                            }
                        }
                    }
                    it->release();
                }
                match->release();
            }
        }
    }
    IOReturn r = FunctionCast(wrapReadyToSendFBMsg, orgReadyToSendFBMsg)(self);
    if (self == gIntelController) {
        triggerIntelFramebufferEvents(self, "rdy");
    }
    return r;
}

static IOReturn wrapUnsolictedCachePinSense(void *widget) {
    IOReturn r = FunctionCast(wrapUnsolictedCachePinSense, orgUnsolictedCachePinSense)(widget);
    if (widget) {
        uint32_t wtype = *(uint32_t *)((uint8_t *)widget + 0x20);
        if (wtype == 4) {
            uint32_t hwSense = *(uint32_t *)((uint8_t *)widget + 0x114);
            if ((hwSense & 0x80000000u) == 0) {
                *(uint32_t *)((uint8_t *)widget + 0x114) = hwSense | 0x80000000u;
            }
        }
    }
    return r;
}

static IOReturn wrapHandleValidEDID(void *driver, void *headAssoc) {
    uint8_t pin = headAssoc ? *((uint8_t *)headAssoc + 0x147) : 0;
    uint8_t conv = headAssoc ? *((uint8_t *)headAssoc + 0x148) : 0;
    uint32_t avSig = headAssoc ? *(uint32_t *)((uint8_t *)headAssoc + 0x138) : 0;
    IOReturn r = FunctionCast(wrapHandleValidEDID, orgHandleValidEDID)(driver, headAssoc);
    void *sink = headAssoc ? *(void **)((uint8_t *)headAssoc + 0x18) : nullptr;
    report("edid", "handleValidEDID pin=%u conv=%u sig=0x%x -> 0x%x sink=%d", pin, conv, avSig, r, sink != nullptr);
    return r;
}

static void onKextLoaded(void *, KernelPatcher &patcher, size_t index, mach_vm_address_t, size_t) {
    if (index == kKexts[1].loadIndex) {
        report("wxea-applehda", "AppleHDA loaded (index %lu)", (unsigned long)index);
        fnIntialiseMCCSControls = reinterpret_cast<void *>(
            patcher.solveSymbol(index, "__ZN22AppleHDAEngineOutputDP21intialiseMCCSControlsEv")
        );
        patcher.clearError();
        KernelPatcher::RouteRequest hdaRoutes[] {
            { "__ZN14AppleHDAWidget23unsolictedCachePinSenseEv", wrapUnsolictedCachePinSense, orgUnsolictedCachePinSense },
            { "__ZN21AppleHDAHDMI_DPDriver15handleValidEDIDEP27HDAGFXHeadAssociationStruct", wrapHandleValidEDID, orgHandleValidEDID },
            { "__ZN22AppleHDAEngineOutputDP24initializeSupportForMCCSEPvS0_", wrapInitializeSupportForMCCS, orgInitSupportMCCS },
            { "__ZN22AppleHDAEngineOutputDP27mccsGetCurrentSpeakerVolumeEjPh", wrapMccsGetVol, orgMccsGetVol },
            { "__ZN22AppleHDAEngineOutputDP27mccsSetCurrentSpeakerVolumeEjh", wrapMccsSetVol, orgMccsSetVol },
            { "__ZN22AppleHDAEngineOutputDP25mccsGetCurrentSpeakerMuteEjPb", wrapMccsGetMute, orgMccsGetMute },
            { "__ZN22AppleHDAEngineOutputDP25mccsSetCurrentSpeakerMuteEjb", wrapMccsSetMute, orgMccsSetMute },
            { "__ZN14AppleHDAEngine17clipOutputSamplesEPKvPvjjPK20_IOAudioStreamFormatP13IOAudioStream", wrapClipOutputSamples, orgClipOutputSamples },
        };
        if (!patcher.routeMultiple(index, hdaRoutes, arrsize(hdaRoutes)))
            report("route-hda", "could not wrap AppleHDA symbols (err %d)", patcher.getError());
        patcher.clearError();
        return;
    }
    if (index != kKexts[0].loadIndex) return;
    report("wxea-controller", "AppleHDAController loaded (index %lu)", (unsigned long)index);
    fnFramebufferEventGate = reinterpret_cast<t_framebufferEventGate>(
        patcher.solveSymbol(index, "__ZN18AppleHDAController20framebufferEventGateEPvP13IOFramebufferiS0_")
    );
    patcher.clearError();
    KernelPatcher::RouteRequest routes[] {
        { "__ZN18AppleHDAController5probeEP9IOServicePi", wrapProbe, orgProbe },
        { "__ZN18AppleHDAController5startEP9IOService", wrapStart, orgStart },
        { "__ZN18AppleHDAController17gfxMatchedHandlerEPvP9IOServiceP10IONotifier", wrapGfxMatchedHandler, orgGfxMatchedHandler },
        { "__ZN18AppleHDAController16readyToSendFBMsgEv", wrapReadyToSendFBMsg, orgReadyToSendFBMsg },
    };
    if (!patcher.routeMultiple(index, routes, arrsize(routes)))
        report("route", "could not wrap controller symbols (patcher error %d)", patcher.getError());
    patcher.clearError();
}

static void pluginStart() {
    sysctl_register_oid(&sysctl__debug_wxea);
    report("wxea-started", "waiting for AppleHDA");
    lilu.onKextLoadForce(kKexts, arrsize(kKexts), onKextLoaded);
}

static const char *bootargOff[] { "-wxeaoff" };
static const char *bootargDebug[] { "-wxeadbg" };
static const char *bootargBeta[] { "-wxeabeta" };

PluginConfiguration ADDPR(config) {
    xStringify(PRODUCT_NAME),
    parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal | LiluAPI::AllowInstallerRecovery | LiluAPI::AllowSafeMode,
    bootargOff, arrsize(bootargOff),
    bootargDebug, arrsize(bootargDebug),
    bootargBeta, arrsize(bootargBeta),
    KernelVersion::Sequoia, KernelVersion::Tahoe,
    pluginStart
};

extern "C" kern_return_t WXEA_kern_start(kmod_info_t *, void *);
extern "C" kern_return_t WXEA_kern_stop(kmod_info_t *, void *);
extern "C" { KMOD_EXPLICIT_DECL(com.akiffurkan.WhateverXeAudio, "1.0.0", WXEA_kern_start, WXEA_kern_stop) }
