#include <mach/kmod.h>

#define STRINGIFY_INNER(x) #x
#define STRINGIFY(x) STRINGIFY_INNER(x)

extern kern_return_t _start(kmod_info_t *info, void *data);
extern kern_return_t _stop(kmod_info_t *info, void *data);

static kern_return_t PC611ProbeLegacy_kern_start(kmod_info_t *info, void *data) { return KERN_SUCCESS; }
static kern_return_t PC611ProbeLegacy_kern_stop(kmod_info_t *info, void *data) { return KERN_SUCCESS; }

KMOD_EXPLICIT_DECL(com.emilelu.PC611ProbeLegacy, STRINGIFY(MODULE_VERSION), _start, _stop)

kmod_start_func_t *_realmain = PC611ProbeLegacy_kern_start;
kmod_stop_func_t *_antimain = PC611ProbeLegacy_kern_stop;
