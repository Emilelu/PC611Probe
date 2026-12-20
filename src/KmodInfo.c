#include <mach/kmod.h>

#define STRINGIFY_INNER(x) #x
#define STRINGIFY(x) STRINGIFY_INNER(x)

// Provided by Vendor/Lilu/Library/plugin_start.cpp (ADDPR(kern_start/stop)).
extern kern_return_t PC611Probe_kern_start(kmod_info_t *info, void *data);
extern kern_return_t PC611Probe_kern_stop(kmod_info_t *info, void *data);
extern kern_return_t _start(kmod_info_t *info, void *data);
extern kern_return_t _stop(kmod_info_t *info, void *data);

KMOD_EXPLICIT_DECL(com.emilelu.PC611Probe, STRINGIFY(MODULE_VERSION), _start, _stop)

kmod_start_func_t *_realmain = PC611Probe_kern_start;
kmod_stop_func_t *_antimain = PC611Probe_kern_stop;
