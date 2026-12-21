// PC611Probe — SK hynix PC611 (1C5C:1639) NVMe MSI-X compatibility fix.
//
// Background:
//   IOPCIFamily pre-resolves this controller's interrupts as legacy/MSI before
//   IONVMeFamily::CreateDeviceInterrupt() asks for MSI-X.  IONVMeFamily then
//   binds to the stale entry and Identify commands time out, eventually
//   panicking on models/times where the controller is marked built-in.
//
// Behaviour:
//   * macOS 12+ (Darwin 21+, default build): request MSI-X early via the
//     PC611EarlyMSIX PCI personality, and additionally install a Lilu route on
//     IONVMeController::CreateDeviceInterrupt (Darwin 21-24) as a last-chance
//     fallback.  The early probe also calls configureInterrupts() before any
//     property read (reading IOInterruptControllers/Specifiers would trigger
//     lazy legacy resolution on Monterey+); if the vectors were already
//     resolved, the version-specific interruptVectorsResolved byte is cleared
//     and the request retried, then only the newly appended MSI-X entry is kept.
//   * macOS 11 Big Sur (Darwin 20, PC611_BIGSUR_BUILD=1): IOPCIDevice has no
//     configureInterrupts and IOPCIFamily eagerly allocates legacy+MSI in
//     getNubResources().  Replace the MSI allocation with MSI-X through the
//     Big Sur IOPCIMessagedInterruptController allocate/deallocate symbols.
//
// The personalities only observe and return nullptr; Apple's IONVMeFamily
// remains the actual NVMe driver.
//
// The runtime route follows the approach of hrx114514x/PC711Probe
// (PolyForm Noncommercial 1.0.0).  See THIRD_PARTY_NOTICES.md.

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/version.h>
#include <stddef.h>

#ifndef PC611_BIGSUR_BUILD
#define PC611_BIGSUR_BUILD 0
#endif

#if PC611_BIGSUR_BUILD
#include <IOKit/IOPlatformExpert.h>
#else
#include <Headers/kern_api.hpp>
#include <Headers/kern_patcher.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/kern_nvram.hpp>
#include <Headers/plugin_start.hpp>
#endif

class PC611EarlyMSIX : public IOService {
    OSDeclareDefaultStructors(PC611EarlyMSIX)
public:
    IOService *probe(IOService *provider, SInt32 *score) override;
};

OSDefineMetaClassAndStructors(PC611EarlyMSIX, IOService)

class PC611PCIDeviceAccess : public IOPCIDevice {
public:
    void *getExpansionData() { return reserved; }
};

namespace {

constexpr uint32_t kInterruptTypeMSIX = 0x20000;

bool isApplied(IOPCIDevice *pci) {
    OSBoolean *v = OSDynamicCast(OSBoolean, pci->getProperty("PC611ProbeApplied"));
    return v && v->isTrue();
}

bool isPC611(IOPCIDevice *pci) {
    if (!pci)
        return false;
    UInt32 id = pci->extendedConfigRead32(0);
    return (id & 0xffff) == 0x1c5c && (id >> 16) == 0x1639;
}

#if !PC611_BIGSUR_BUILD
constexpr const char *kNvramStateKey { "PC611ProbeState" };
constexpr const char *kNvramPrevKey  { "PC611ProbePrev" };
constexpr const char *kNvramLogBegin { "PC611ProbeLogBegin" };

bool gPrevSaved = false;

// Keep NVRAM writes synchronous and minimal.  NVStorage::sync() must NOT be
// called from this early kext-load / probe context: it page-faults on macOS 26.
// The plain variable write is persisted by IODTNVRAM without an explicit sync.
void nvWriteState(const char *state) {
    NVStorage nv;
    if (!nv.init())
        return;
    if (!gPrevSaved) {
        uint32_t sz = 0;
        uint8_t *old = nv.read(kNvramStateKey, sz, NVStorage::OptRaw);
        if (old && sz > 0)
            nv.write(kNvramPrevKey, old, sz, NVStorage::OptRaw);
        if (old)
            Buffer::deleter(old);
        gPrevSaved = true;
    }
    nv.write(kNvramStateKey, reinterpret_cast<const uint8_t *>(state),
        static_cast<uint32_t>(strlen(state)), NVStorage::OptRaw);
    nv.deinit();
}
#endif

#if PC611_BIGSUR_BUILD

// Big Sur-only symbols.  IOPCIFamily-370/428 exports the five-argument
// allocator; Monterey changed the C++ signature, so this variant is gated to
// Darwin 20 in its Info.plist/config entry.  Strong references are required:
// OpenCore prelinked injection rejects weak-imported kext symbols.
extern "C" IOReturn pc611BigSurAllocate(void *controller, IOService *device,
    uint32_t numVectors, uint32_t msiCapability,
    uint64_t *msiAddress, uint32_t *msiData)
    __asm("__ZN32IOPCIMessagedInterruptController24allocateDeviceInterruptsEP9IOServicejjPyPj");
extern "C" IOReturn pc611BigSurDeallocate(void *controller, IOService *device)
    __asm("__ZN32IOPCIMessagedInterruptController26deallocateDeviceInterruptsEP9IOService");

// IOPCIDeviceExpansionData layout for macOS 11 (IOPCIFamily-370/428).
struct PC611BigSurMSIState {
    uint8_t  reserved0[28];
    uint16_t msiCapability;
    uint16_t msiControl;
    uint16_t msiPhysVectorCount;
    uint16_t msiVectorCount;
    uint8_t  msiMode;
    uint8_t  msiEnable;
    uint8_t  reserved1[2];
    uint64_t msiTable;
    uint64_t msiPBA;
    void    *msiVectors;
};
static_assert(offsetof(PC611BigSurMSIState, msiCapability) == 0x1c,
    "Big Sur msiCapability offset");
static_assert(offsetof(PC611BigSurMSIState, msiMode) == 0x24,
    "Big Sur msiMode offset");
static_assert(offsetof(PC611BigSurMSIState, msiTable) == 0x28,
    "Big Sur msiTable offset");

// Big Sur path: deallocate the eagerly allocated legacy/MSI vectors, reset the
// private MSI state to MSI-X, and ask IOPCIMessagedInterruptController to
// allocate one MSI-X vector.
IOReturn reallocateBigSurMSIX(IOPCIDevice *pci) {
    if (pci->getProperty("PC611ProbeBigSurReallocated"))
        return kIOReturnSuccess;

    IOByteCount msixCapability = 0;
    pci->extendedFindPCICapability(kIOPCIMSIXCapability, &msixCapability);
    if (!msixCapability)
        return kIOReturnUnsupported;

    OSArray *controllers = OSDynamicCast(OSArray, pci->getProperty(gIOInterruptControllersKey));
    OSArray *specifiers = OSDynamicCast(OSArray, pci->getProperty(gIOInterruptSpecifiersKey));
    if (!controllers || !specifiers ||
        controllers->getCount() != specifiers->getCount())
        return kIOReturnNotReady;

    void *messagedController = nullptr;
    const OSSymbol *messagedName = nullptr;
    for (unsigned int i = 0; i < controllers->getCount(); i++) {
        OSSymbol *name = OSDynamicCast(OSSymbol, controllers->getObject(i));
        if (!name)
            continue;
        IOInterruptController *controller =
            IOService::getPlatform()->lookUpInterruptController(name);
        if (controller && controller->metaCast("IOPCIMessagedInterruptController")) {
            messagedController = controller;
            messagedName = name;
            break;
        }
    }
    if (!messagedController || !messagedName)
        return kIOReturnNotReady;

    PC611BigSurMSIState *state = reinterpret_cast<PC611BigSurMSIState *>(
        static_cast<PC611PCIDeviceAccess *>(pci)->getExpansionData());
    if (!state || !state->msiCapability)
        return kIOReturnNotReady;

    const uint16_t oldCapability = state->msiCapability;
    const uint8_t oldMode = state->msiMode;

    IOReturn ret = pc611BigSurDeallocate(messagedController, pci);
    if (ret != kIOReturnSuccess)
        return ret;

    // Drop the old messaged-controller entries, keep legacy (io-apic) ones.
    OSArray *retainedControllers = OSArray::withCapacity(controllers->getCount());
    OSArray *retainedSpecifiers = OSArray::withCapacity(specifiers->getCount());
    if (!retainedControllers || !retainedSpecifiers) {
        if (retainedControllers) retainedControllers->release();
        if (retainedSpecifiers) retainedSpecifiers->release();
        return kIOReturnNoMemory;
    }
    for (unsigned int i = 0; i < controllers->getCount(); i++) {
        OSObject *controllerName = controllers->getObject(i);
        OSObject *specifier = specifiers->getObject(i);
        if (!controllerName || !specifier || controllerName->isEqualTo(messagedName))
            continue;
        retainedControllers->setObject(controllerName);
        retainedSpecifiers->setObject(specifier);
    }
    pci->setProperty(gIOInterruptControllersKey, retainedControllers);
    pci->setProperty(gIOInterruptSpecifiersKey, retainedSpecifiers);
    retainedControllers->release();
    retainedSpecifiers->release();

    state->msiCapability = static_cast<uint16_t>(msixCapability);
    state->msiControl = 0;
    state->msiPhysVectorCount = 0;
    state->msiVectorCount = 0;
    state->msiMode = 0x01; // kMSIX
    state->msiEnable = 0;
    state->msiTable = 0;
    state->msiPBA = 0;
    state->msiVectors = nullptr;

    ret = pc611BigSurAllocate(messagedController, pci, 0,
        static_cast<uint32_t>(msixCapability), nullptr, nullptr);
    pci->setProperty("PC611ProbeBigSurAllocationResult",
        static_cast<unsigned long long>(static_cast<uint32_t>(ret)), 32);

    if (ret == kIOReturnSuccess) {
        pci->setProperty("PC611ProbeBigSurReallocated", true);
        return ret;
    }

    // Restore the original MSI allocation if MSI-X allocation failed.
    state->msiCapability = oldCapability;
    state->msiControl = 0;
    state->msiPhysVectorCount = 0;
    state->msiVectorCount = 0;
    state->msiMode = oldMode;
    state->msiEnable = 0;
    state->msiTable = 0;
    state->msiPBA = 0;
    state->msiVectors = nullptr;
    pc611BigSurAllocate(messagedController, pci, 0, oldCapability, nullptr, nullptr);
    return ret;
}

#else // !PC611_BIGSUR_BUILD

// interruptVectorsResolved offsets from Apple's open-source IOPCIFamily
// headers (and verified against the macOS 26.7.4 binary).
uint32_t resolvedOffsetForDarwin(int major) {
    if (major >= 24) return 0x120; // Sequoia / Tahoe (IOPCIFamily-664/681/726+)
    if (major >= 21) return 0x108; // Monterey / Ventura / Sonoma (484/594/617)
    return 0;
}

// Keep only the last (just appended) controller/specifier pair after a retry.
bool trimToLastInterruptEntry(IOPCIDevice *pci) {
    OSArray *ctrls = OSDynamicCast(OSArray, pci->getProperty(gIOInterruptControllersKey));
    OSArray *specs = OSDynamicCast(OSArray, pci->getProperty(gIOInterruptSpecifiersKey));
    if (!ctrls || !specs || ctrls->getCount() <= 1 ||
        ctrls->getCount() != specs->getCount())
        return false;

    OSArray *newCtrls = OSArray::withCapacity(1);
    OSArray *newSpecs = OSArray::withCapacity(1);
    if (!newCtrls || !newSpecs) {
        if (newCtrls) newCtrls->release();
        if (newSpecs) newSpecs->release();
        return false;
    }
    newCtrls->setObject(ctrls->getObject(ctrls->getCount() - 1));
    newSpecs->setObject(specs->getObject(specs->getCount() - 1));
    pci->setProperty(gIOInterruptControllersKey, newCtrls);
    pci->setProperty(gIOInterruptSpecifiersKey, newSpecs);
    newCtrls->release();
    newSpecs->release();
    return true;
}

// Request MSI-X, retry once after clearing a stale resolved marker, and trim
// the interrupt arrays to the newly appended entry.
IOReturn applyModernMSIX(IOPCIDevice *pci, bool fromRoute) {
    const int darwinMajor = version_major;
    if (darwinMajor < 21)
        return kIOReturnUnsupported;

    if (isApplied(pci))
        return kIOReturnSuccess;

    IOReturn result = pci->configureInterrupts(kInterruptTypeMSIX, 1, 1, 0);
    const char *path = fromRoute ? "route-configure-msix" : "configure-msix";

    if (result == kIOReturnUnsupported) {
        uint32_t resolved = resolvedOffsetForDarwin(darwinMajor);
        UInt8 *exp = reinterpret_cast<UInt8 *>(
            static_cast<PC611PCIDeviceAccess *>(pci)->getExpansionData());
        if (exp && resolved && exp[resolved] != 0) {
            exp[resolved] = 0;
            result = pci->configureInterrupts(kInterruptTypeMSIX, 1, 1, 0);
            path = fromRoute ? "route-configure-msix-retry" : "configure-msix-retry";
        }
    }

    bool trimmed = false;
    if (result == kIOReturnSuccess)
        trimmed = trimToLastInterruptEntry(pci);

    pci->setProperty("PC611ProbeDarwin", static_cast<unsigned long long>(darwinMajor), 32);
    pci->setProperty("PC611ProbePath", path);
    pci->setProperty("PC611ProbeResult",
        static_cast<unsigned long long>(static_cast<uint32_t>(result)), 32);
    pci->setProperty("PC611ProbeTrimmed", trimmed);
    pci->setProperty("PC611ProbeApplied", result == kIOReturnSuccess);
    return result;
}

// ---- Lilu runtime fallback (Darwin 21-24) -------------------------------

using CreateDeviceInterrupt = IOFilterInterruptEventSource *(*)(void *controller,
    IOInterruptEventAction action, IOFilterInterruptAction filter,
    IOService *provider);

CreateDeviceInterrupt originalCreateDeviceInterrupt = nullptr;

// CreateDeviceInterrupt is exported on Darwin 23-24 but stripped from the
// Darwin 20-22 symbol table.  This stable function prologue identifies the
// older implementation without tying the route to a fixed load address.
constexpr uint8_t kLegacyCreateDeviceInterruptPattern[] {
    0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56,
    0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xEC,
    0x18, 0x49, 0x89, 0xCD, 0x49, 0x89, 0xD6, 0x49,
    0x89, 0xF7, 0x49, 0x89, 0xFC, 0x48, 0x8D, 0x55,
    0xD4, 0xC7, 0x02, 0x00, 0x00, 0x00, 0x00, 0x48,
    0x8B, 0x01
};

constexpr const char *kCreateDeviceInterruptSymbol {
    "__ZN16IONVMeController21CreateDeviceInterruptEPFvP8OSObjectP22IOInterruptEventSourceiEPFbS1_P28IOFilterInterruptEventSourceEP9IOService"
};

const char *nvmeKextPath {
    "/System/Library/Extensions/IONVMeFamily.kext/Contents/MacOS/IONVMeFamily"
};

KernelPatcher::KextInfo nvmeKextInfo {
    "com.apple.iokit.IONVMeFamily",
    &nvmeKextPath,
    1,
    {true},
    {},
    KernelPatcher::KextInfo::Unloaded
};

IOFilterInterruptEventSource *wrapCreateDeviceInterrupt(
        void *controllerPointer, IOInterruptEventAction action,
        IOFilterInterruptAction filter, IOService *provider) {
    static uint32_t routeHits = 0;
    if (ADDPR(selfInstance)) {
        ADDPR(selfInstance)->setProperty("PC611ProbeRouteHits",
            static_cast<unsigned long long>(++routeHits), 32);
    }
    auto controller = reinterpret_cast<IOService *>(controllerPointer);
    IOPCIDevice *pci = nullptr;
    if (controller)
        pci = OSDynamicCast(IOPCIDevice, controller->getProvider());

    if (!isPC611(pci)) {
        return originalCreateDeviceInterrupt ?
            originalCreateDeviceInterrupt(controllerPointer, action, filter, provider) : nullptr;
    }

    // Early probe already handled the normal case; only act when it did not.
    // Remove built-in again even if early probe was skipped, so a failure can
    // only deactivate the controller instead of panicking in FatalHandling.
    pci->removeProperty("built-in");

    if (!isApplied(pci)) {
        IOLog("PC611Probe: early probe missed, applying MSI-X in runtime route\n");
        const IOReturn result = applyModernMSIX(pci, true);
        pci->setProperty("PC611ProbeRouteResult",
            static_cast<unsigned long long>(static_cast<uint32_t>(result)), 32);
    }

    // Safety net for Darwin 25: CheckProviderProperties may already have set
    // the built-in bit (byte 0x190 bit 0x10) before this route runs, or may run
    // after this call.  Remove the property above and clear the bit here so an
    // Identify timeout can only deactivate the controller, never panic.
    if (version_major >= 25) {
        auto flags = reinterpret_cast<volatile uint8_t *>(controllerPointer) + 0x190;
        const uint8_t before = *flags;
        *flags = static_cast<uint8_t>(before & ~0x10);
        pci->setProperty("PC611ProbeBuiltInFlagBefore",
            static_cast<unsigned long long>(before), 8);
        pci->setProperty("PC611ProbeBuiltInFlagAfter",
            static_cast<unsigned long long>(*flags), 8);
        IOLog("PC611Probe: route target applied=%d builtin=%02x->%02x\n",
            isApplied(pci) ? 1 : 0, before, *flags);
        {
            char state[64];
            snprintf(state, sizeof(state), "R d%d a%d b%02x>%02x",
                version_major, isApplied(pci) ? 1 : 0, before, *flags);
            nvWriteState(state);
        }
    }

    auto eventSource = originalCreateDeviceInterrupt ?
        originalCreateDeviceInterrupt(controllerPointer, action, filter, provider) : nullptr;

    // Sonoma/Sequoia (Darwin 23-24) still have the legacy MSI-X path bit in
    // IONVMeController.  Clear it after creating the event source.  Darwin 25
    // removed this path, so do not touch the byte there.
    if (version_major >= 23 && version_major <= 24) {
        auto flags = reinterpret_cast<volatile uint8_t *>(controllerPointer) + 0x191;
        const uint8_t before = *flags;
        *flags = static_cast<uint8_t>(before & ~0x10);
        pci->setProperty("PC611ProbeLegacyFlagBefore",
            static_cast<unsigned long long>(before), 8);
        pci->setProperty("PC611ProbeLegacyFlagAfter",
            static_cast<unsigned long long>(*flags), 8);
    }
    pci->setProperty("PC611ProbeEventSourceCreated", eventSource != nullptr);
    return eventSource;
}

void processNVMeKext(void *, KernelPatcher &patcher, size_t index,
        mach_vm_address_t address, size_t size) {
    if (index != nvmeKextInfo.loadIndex)
        return;

    const int major = version_major;
    // Runtime fallback for Darwin 21+ (CreateDeviceInterrupt is exported on
    // Darwin 23+, located by pattern on 21-22).  It acts only if the early
    // probe did not manage to resolve MSI-X first.
    if (major < 21)
        return;

    KernelPatcher::RouteRequest request {
        nullptr, wrapCreateDeviceInterrupt, originalCreateDeviceInterrupt
    };

    if (major >= 23) {
        request.symbol = kCreateDeviceInterruptSymbol;
    } else {
        size_t offset = 0;
        if (!KernelPatcher::findPattern(kLegacyCreateDeviceInterruptPattern,
                nullptr, sizeof(kLegacyCreateDeviceInterruptPattern),
                reinterpret_cast<const void *>(address), size, &offset)) {
            IOLog("PC611Probe: failed to locate legacy CreateDeviceInterrupt\n");
            return;
        }
        request.from = address + offset;
    }

    if (!patcher.routeMultiple(index, &request, 1)) {
        IOLog("PC611Probe: failed to install runtime route (darwin=%d)\n", major);
        return;
    }
    IOLog("PC611Probe: runtime route installed (darwin=%d)\n", major);
    {
        char state[48];
        snprintf(state, sizeof(state), "I d%d", major);
        nvWriteState(state);
    }
    if (ADDPR(selfInstance))
        ADDPR(selfInstance)->setProperty("PC611ProbeRouteInstalled", true);
}

#endif // PC611_BIGSUR_BUILD

} // namespace

IOService *PC611EarlyMSIX::probe(IOService *provider, SInt32 *score) {
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!isPC611(pci))
        return nullptr;

    const int darwinMajor = version_major;

#if PC611_BIGSUR_BUILD
    if (darwinMajor != 20)
        return nullptr;

    IOReturn result = reallocateBigSurMSIX(pci);
    const char *path = "bigsur-msix-realloc";

    pci->removeProperty("built-in");
    pci->setProperty("PC611ProbeDarwin", static_cast<unsigned long long>(darwinMajor), 32);
    pci->setProperty("PC611ProbePath", path);
    pci->setProperty("PC611ProbeResult",
        static_cast<unsigned long long>(static_cast<uint32_t>(result)), 32);
    pci->setProperty("PC611ProbeTrimmed", false);
    pci->setProperty("PC611ProbeApplied", result == kIOReturnSuccess);
#else
    if (darwinMajor < 21)
        return nullptr;

    pci->removeProperty("built-in");
    if (darwinMajor >= 25) {
        // Tahoe: do not configure MSI-X from the PCI probe context.  Doing so
        // can race the shared IOPCIMessagedInterruptController while other PCI
        // devices (the second NVMe, XHCI) are still resolving interrupts,
        // which shows up as all of them timing out.  The Lilu route below
        // runs at IONVMeController::CreateDeviceInterrupt and applies MSI-X
        // just in time, before the original method calls configureInterrupts.
        IOLog("PC611Probe: early probe darwin=%d deferring MSI-X to runtime route\n", darwinMajor);
        pci->setProperty("PC611ProbeDarwin", static_cast<unsigned long long>(darwinMajor), 32);
        pci->setProperty("PC611ProbePath", "deferred-to-route");
        pci->setProperty("PC611ProbeApplied", false);
        nvWriteState("E d25 deferred");
        return nullptr;
    }
    IOReturn result = applyModernMSIX(pci, false);
    IOLog("PC611Probe: early probe darwin=%d result=0x%x applied=%d\n", darwinMajor,
        static_cast<uint32_t>(result), result == kIOReturnSuccess ? 1 : 0);
    {
        char state[64];
        snprintf(state, sizeof(state), "E d%d r%x a%d",
            darwinMajor, static_cast<uint32_t>(result), result == kIOReturnSuccess ? 1 : 0);
        nvWriteState(state);
    }
    if (!pci->getProperty("PC611ProbeDarwin"))
        pci->setProperty("PC611ProbeDarwin", static_cast<unsigned long long>(darwinMajor), 32);
    pci->setProperty("PC611ProbeResult",
        static_cast<unsigned long long>(static_cast<uint32_t>(result)), 32);
    pci->setProperty("PC611ProbeApplied", result == kIOReturnSuccess);
#endif
    return nullptr;
}

#if !PC611_BIGSUR_BUILD

const char *bootargOff[] { "-pc611poff" };
const char *bootargDebug[] { "-pc611pdbg" };

PluginConfiguration ADDPR(config) {
    xStringify(PRODUCT_NAME),
    parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal | LiluAPI::AllowInstallerRecovery,
    bootargOff,
    arrsize(bootargOff),
    bootargDebug,
    arrsize(bootargDebug),
    nullptr,
    0,
    KernelVersion::Monterey,
    KernelVersion::Tahoe,
    []() {
        lilu.onKextLoad(&nvmeKextInfo, 1, processNVMeKext, nullptr);
    }
};

#endif // !PC611_BIGSUR_BUILD
