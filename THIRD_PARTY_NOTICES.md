# Third-party notices

PC611Probe contains or derives from the following third-party work.

## hrx114514x/PC711Probe

- Source: https://github.com/hrx114514x/PC711Probe
- License: PolyForm Noncommercial 1.0.0 (v1.2.0 and later; v1.0.0 was BSD-3-Clause)
- Required Notice: Copyright 2026 hrx114514x.
- What was used:
  - The `IONVMeController::CreateDeviceInterrupt` runtime route as a fallback
    after the early PCI probe (Darwin 21–24), including the legacy function
    prologue pattern used to locate the pre-Darwin-23 implementation and the
    `0x191` controller flag byte / `0x10` legacy MSI-X path bit cleared on
    Darwin 23–24.
  - The Big Sur MSI→MSI-X reallocation approach (`IOPCIMessagedInterruptController`
    `allocateDeviceInterrupts` / `deallocateDeviceInterrupts` and the
    `IOPCIDeviceExpansionData` MSI state layout), independently written here
    against Apple's open-source IOPCIFamily-370/428 headers and verified against
    PC711Probe's published implementation.
- This repository is distributed under PolyForm Noncommercial 1.0.0 to remain
  compatible with that license. See `LICENSE`.

## Lilu

- Source: https://github.com/acidanthera/Lilu
- License: BSD-3-Clause (see `Vendor/Lilu/LICENSE.txt`)
- Files vendored under `Vendor/Lilu/`: public plugin headers
  (`Lilu/Headers/*.hpp`, `hde32.h`, `hde64.h`, `capstone/*`) and
  `Lilu/Library/plugin_start.cpp`. No Lilu binary is included; the built kext
  links against an installed `as.vit9696.Lilu` (1.6.1+).

## Apple open-source headers

`IOPCIFamily` and `xnu` headers are used from the local macOS SDK at build
time. No Apple binaries or kernel collections are included in this repository.
