#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZYGISK_NEXT_API_VERSION_4 4

struct ZygiskNextAPI {
    /* +0x00 */ int (*pltHook)(void *base_addr, const char *symbol, void *hook_fn, void **orig_fn);
    /* +0x08 */ int (*inlineHook)(void *target, void *hook_fn, void **orig_fn);
    /* +0x10 */ int (*inlineUnhook)(void *target);
    /* +0x18 */ void *(*newSymbolResolver)(const char *module_name, void *base_addr);
    /* +0x20 */ void (*freeSymbolResolver)(void *resolver);
    /* +0x28 */ void *reserved_28;
    /* +0x30 */ void *(*symbolLookup)(void *resolver, const char *symbol, bool prefix, size_t *size);
};

#ifdef __cplusplus
static_assert(offsetof(ZygiskNextAPI, pltHook) == 0x00, "pltHook offset mismatch");
static_assert(offsetof(ZygiskNextAPI, newSymbolResolver) == 0x18, "newSymbolResolver offset mismatch");
static_assert(offsetof(ZygiskNextAPI, freeSymbolResolver) == 0x20, "freeSymbolResolver offset mismatch");
static_assert(offsetof(ZygiskNextAPI, symbolLookup) == 0x30, "symbolLookup offset mismatch");
#endif

struct ZygiskNextModule {
    uint64_t api_version;
    void (*onModuleLoaded)(void *self_handle, const struct ZygiskNextAPI *api);
};

#ifdef __cplusplus
}
#endif
