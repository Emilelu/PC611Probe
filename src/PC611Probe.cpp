// PC611Probe — SK hynix PC611 (1C5C:1639) NVMe MSI-X compatibility fix.
//
// Background:
//   IOPCIFamily pre-resolves this controller's interrupts as legacy/MSI before
//   IONVMeFamily::CreateDeviceInterrupt() asks for MSI-X.  IONVMeFamily then
//   binds to the stale entry and Identify commands time out, eventually
//   panicking on models/times where the controller is marked built-in.
//
// Behaviour:
//   * macOS 12+ (Darwin 21+, default build): call
//     IOPCIDevice::configureInterrupts(MSI-X) before anything reads
//     IOInterruptControllers/IOInterruptSpecifiers (reading those properties
//     would trigger lazy legacy resolution on Monterey and later).  If the
//     vectors were already resolved, drop the resolved marker (version-specific
//     offset) and retry, then keep only the newly appended MSI-X entry.
//   * macOS 11 Big Sur (Darwin 20, PC611_BIGSUR_BUILD=1): IOPCIDevice has no
//     configureInterrupts and IOPCIFamily eagerly allocates legacy+MSI in
//     getNubResources().  Replace the MSI allocation with MSI-X through the
//     Big Sur IOPCIMessagedInterruptController allocate/deallocate symbols.
//
// The personality only observes and returns nullptr; Apple's IONVMeFamily
// remains the actual NVMe driver.

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/version.h>
#include <stddef.h>

#ifndef PC611_BIGSUR_BUILD
#define PC611_BIGSUR_BUILD 0
#endif

#if PC611_BIGSUR_BUILD
#include <IOKit/IOPlatformExpert.h>
#endif

class PC611Probe : public IOService {
    OSDeclareDefaultStructors(PC611Probe)
public:
    IOService *probe(IOService *provider, SInt32 *score) override;
};

OSDefineMetaClassAndStructors(PC611Probe, IOService)

class PC611PCIDeviceAccess : public IOPCIDevice {
public:
    void *getExpansionData() { return reserved; }
};

namespace {

constexpr uint32_t kInterruptTypeMSIX = 0x20000;

bool isPC611(IOPCIDevice *pci) {
    if (!pci)
        return false;
    UInt32 id = pci->extendedConfigRead32(0);
    return (id & 0xffff) == 0x1c5c && (id >> 16) == 0x1639;
}

#if PC611_BIGSUR_BUILD

// Big Sur-only symbols.  The Big Sur IOPCIFamily exports the five-argument
// allocator; Monterey changed the C++ signature, so this kext is only injected
// on Darwin 20.  Weak linkage lets it load even if one symbol is unavailable.
extern "C" IOReturn pc611BigSurAllocate(void *controller, IOService *device,
    uint32_t numVectors, uint32_t msiCapability,
    uint64_t *msiAddress, uint32_t *msiData)
    __asm("__ZN32IOPCIMessagedInterruptController24allocateDeviceInterruptsEP9IOServicejjPyPj")
    __attribute__((weak_import));
extern "C" IOReturn pc611BigSurDeallocate(void *controller, IOService *device)
    __asm("__ZN32IOPCIMessagedInterruptController26deallocateDeviceInterruptsEP9IOService")
    __attribute__((weak_import));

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

    if (!pc611BigSurAllocate || !pc611BigSurDeallocate)
        return kIOReturnNotReady;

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

#endif // PC611_BIGSUR_BUILD

} // namespace

IOService *PC611Probe::probe(IOService *provider, SInt32 *score) {
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!isPC611(pci))
        return nullptr;

    const int darwinMajor = version_major;
    IOReturn result = kIOReturnUnsupported;
    bool trimmed = false;
    bool applied = false;
    const char *path = "unsupported";

#if PC611_BIGSUR_BUILD
    if (darwinMajor != 20)
        return nullptr;
    result = reallocateBigSurMSIX(pci);
    applied = (result == kIOReturnSuccess);
    path = "bigsur-msix-realloc";
#else
    if (darwinMajor < 21)
        return nullptr;

    // Do NOT read IOInterruptControllers/Specifiers before this call:
    // on Monterey+ that property read triggers lazy resolution.
    result = pci->configureInterrupts(kInterruptTypeMSIX, 1, 1, 0);
    path = "configure-msix";

    if (result == kIOReturnUnsupported) {
        uint32_t resolved = resolvedOffsetForDarwin(darwinMajor);
        UInt8 *exp = reinterpret_cast<UInt8 *>(
            static_cast<PC611PCIDeviceAccess *>(pci)->getExpansionData());
        if (exp && resolved && exp[resolved] != 0) {
            exp[resolved] = 0;
            result = pci->configureInterrupts(kInterruptTypeMSIX, 1, 1, 0);
            path = "configure-msix-retry";
        }
    }

    if (result == kIOReturnSuccess) {
        applied = true;
        trimmed = trimToLastInterruptEntry(pci);
    }
#endif

    // Safety net: if Identify ever times out again, FatalHandling terminates
    // the controller instead of panicking when the provider is not "built-in".
    pci->removeProperty("built-in");

    pci->setProperty("PC611ProbeDarwin", static_cast<unsigned long long>(darwinMajor), 32);
    pci->setProperty("PC611ProbePath", path);
    pci->setProperty("PC611ProbeResult",
        static_cast<unsigned long long>(static_cast<uint32_t>(result)), 32);
    pci->setProperty("PC611ProbeTrimmed", trimmed);
    pci->setProperty("PC611ProbeApplied", applied);
    return nullptr;
}
