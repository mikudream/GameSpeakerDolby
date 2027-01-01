#include "zn_api.h"

#include <android/log.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#define LOG_TAG "SpeakerFastDolbyHAL"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace {

constexpr const char *kTargetExe = "/vendor/bin/hw/audiohalservice.qti";
constexpr const char *kGslLib = "/vendor/lib64/libar-gsl.so";
constexpr const char *kAcdbLib = "/vendor/lib64/libar-acdb.so";
constexpr const char *kRequestProp = "vendor.audio.fastdolby.request";
constexpr const char *kHalStateProp = "vendor.audio.fastdolby.hal_state";
constexpr const char *kLlDevppProp = "vendor.audio.fastdolby.ll_devpp";
constexpr const char *kHasUllProp = "vendor.audio.fastdolby.has_ull";

constexpr uint32_t kKeyStream   = 0xA1000000u;
constexpr uint32_t kKeyDevice   = 0xA2000000u;
constexpr uint32_t kKeyInstance = 0xAB000000u;
constexpr uint32_t kKeyVolume   = 0xAC000000u;

constexpr uint32_t kValPal1     = 0xA100000Eu;
constexpr uint32_t kValPalUll   = 0xA1000011u;
constexpr uint32_t kValSpeaker  = 0xA2000001u;
constexpr uint32_t kValVolDef   = 0xAC000100u; /* fallback when ll_devpp prop is unset */

constexpr uint32_t kDolbyFastOffset = 0x7F10u;

using AcdbIoctlFn = int (*)(uint32_t cmd, const void *req, uint32_t req_sz,
                            void *rsp, uint32_t rsp_sz);

struct __attribute__((packed)) AcdbGraphKeyVector {
    uint32_t num_keys;
    const uint32_t *kv_pairs;
};

static_assert(sizeof(AcdbGraphKeyVector) == 12, "AcdbGraphKeyVector must be 12 bytes packed");

std::atomic<const ZygiskNextAPI *> g_zn_api{nullptr};
std::atomic<AcdbIoctlFn> g_orig_acdb_ioctl{nullptr};
std::atomic<uint32_t> g_selector{0};
std::atomic<uint64_t> g_hits{0};
std::atomic<int> g_hook_ready{0};
std::atomic<const char *> g_stage{"init"};
std::atomic<bool> g_watcher_started{false};
std::atomic<uint32_t> g_ll_devpp{kValVolDef};
std::atomic<int> g_has_ull{1};
std::atomic<uint32_t> g_fallback_logs{0};

void refresh_ll_devpp() {
    char val[PROP_VALUE_MAX] = {0};
    if (__system_property_get(kLlDevppProp, val) <= 0) return;
    char *end = nullptr;
    unsigned long v = strtoul(val, &end, 0);
    if (end == val || (v & 0xFF000000ul) != (kKeyVolume & 0xFF000000ul)) return;
    uint32_t prev = g_ll_devpp.exchange(static_cast<uint32_t>(v), std::memory_order_acq_rel);
    if (prev != static_cast<uint32_t>(v)) {
        LOGI("ll_devpp updated: 0x%x -> 0x%lx", prev, v);
    }
}

void refresh_config_props() {
    refresh_ll_devpp();
    char ull[PROP_VALUE_MAX] = {0};
    if (__system_property_get(kHasUllProp, ull) > 0) {
        int next = (strcmp(ull, "0") == 0) ? 0 : 1;
        int prev = g_has_ull.exchange(next, std::memory_order_acq_rel);
        if (prev != next) {
            LOGI("has_ull updated: %d -> %d", prev, next);
        }
    }
}

void *find_module_base_maps(const char *exact_path) {
    FILE *fp = fopen("/proc/self/maps", "r");
    if (!fp) return nullptr;

    char line[1024];
    bool found = false;
    uintptr_t min_addr = 0;

    while (fgets(line, sizeof(line), fp)) {
        char *slash = strchr(line, '/');
        if (!slash) continue;

        size_t len = strlen(slash);
        while (len > 0 && (slash[len - 1] == '\n' || slash[len - 1] == '\r')) {
            slash[--len] = '\0';
        }
        if (strcmp(slash, exact_path) != 0) continue;

        char *endp = nullptr;
        unsigned long long start = strtoull(line, &endp, 16);
        if (endp == line || *endp != '-') continue;

        uintptr_t addr = static_cast<uintptr_t>(start);
        if (!found || addr < min_addr) {
            min_addr = addr;
            found = true;
        }
    }

    fclose(fp);
    return found ? reinterpret_cast<void *>(min_addr) : nullptr;
}

bool is_target_process() {
    char exe[128] = {0};
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0) return false;
    exe[n] = '\0';
    return strcmp(exe, kTargetExe) == 0;
}

uint32_t selector_from_request(const char *val) {
    if (val && strcmp(val, "dolby") == 0) return kDolbyFastOffset;
    return 0;
}

void write_hal_state() {
    const char *st = g_stage.load(std::memory_order_acquire);
    if (!st) st = "unknown";
    char buf[96];
    int len = snprintf(buf, sizeof(buf),
                       "pid=%d,ready=%d,sel=0x%x,hits=%llu,st=%s",
                       static_cast<int>(getpid()),
                       g_hook_ready.load(std::memory_order_acquire),
                       g_selector.load(std::memory_order_acquire),
                       static_cast<unsigned long long>(g_hits.load(std::memory_order_relaxed)),
                       st);
    if (len > 0) {
        __system_property_set(kHalStateProp, buf);
    }
}

/* Lock-free shared-memory read so g_selector never stays stale if resetprop -n skips futex wake. */
uint32_t sync_selector_from_prop() {
    char val[PROP_VALUE_MAX] = {0};
    __system_property_get(kRequestProp, val);
    uint32_t next = selector_from_request(val);
    uint32_t prev = g_selector.exchange(next, std::memory_order_acq_rel);
    if (next != prev) {
        refresh_config_props();
        LOGI("selector updated: 0x%x -> 0x%x (prop='%s')", prev, next, val);
        write_hal_state();
    }
    return next;
}

void record_hit() {
    uint64_t h = g_hits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (h <= 16 || (h & 7u) == 0) {
        write_hal_state();
    }
}

/* Clone a 4-key speaker PAL1 (LL) or 3-key speaker ULL GKV and add `selector` to AB000000 (instance 1 or 2). */
bool remap_gkv(const AcdbGraphKeyVector *in, uint32_t selector,
               uint32_t out_kv[8], AcdbGraphKeyVector *out_vec) {
    if (!in || selector == 0 || !in->kv_pairs) return false;

    if (in->num_keys == 4) {
        uint32_t mask = 0;
        int inst_idx = -1;
        memcpy(out_kv, in->kv_pairs, 8 * sizeof(uint32_t));

        for (int i = 0; i < 4; i++) {
            uint32_t key = out_kv[i * 2];
            uint32_t val = out_kv[i * 2 + 1];
            if (key == kKeyStream && val == kValPal1) {
                mask |= 1u;
            } else if (key == kKeyDevice && val == kValSpeaker) {
                mask |= 2u;
            } else if (key == kKeyInstance && (val == 1u || val == 2u)) {
                mask |= 4u;
                inst_idx = i * 2 + 1;
            } else if (key == kKeyVolume && val == g_ll_devpp.load(std::memory_order_acquire)) {
                mask |= 8u;
            } else {
                return false;
            }
        }

        if (mask != 0xFu || inst_idx < 0) return false;
        out_kv[inst_idx] += selector;
        out_vec->num_keys = 4;
        out_vec->kv_pairs = out_kv;
        return true;
    }

    if (in->num_keys == 3) {
        if (g_has_ull.load(std::memory_order_acquire) == 0) return false;
        uint32_t mask = 0;
        int inst_idx = -1;
        memcpy(out_kv, in->kv_pairs, 6 * sizeof(uint32_t));

        for (int i = 0; i < 3; i++) {
            uint32_t key = out_kv[i * 2];
            uint32_t val = out_kv[i * 2 + 1];
            if (key == kKeyStream && val == kValPalUll) {
                mask |= 1u;
            } else if (key == kKeyDevice && val == kValSpeaker) {
                mask |= 2u;
            } else if (key == kKeyInstance && (val == 1u || val == 2u)) {
                mask |= 4u;
                inst_idx = i * 2 + 1;
            } else {
                return false;
            }
        }

        if (mask != 0x7u || inst_idx < 0) return false;
        out_kv[inst_idx] += selector;
        out_vec->num_keys = 3;
        out_vec->kv_pairs = out_kv;
        return true;
    }

    return false;
}

int call_remapped_or_fallback(AcdbIoctlFn orig, uint32_t cmd,
                              const void *remapped_req, const void *orig_req,
                              uint32_t req_sz, void *rsp, uint32_t rsp_sz) {
    int rc = orig(cmd, remapped_req, req_sz, rsp, rsp_sz);
    if (rc == 0) {
        record_hit();
        return 0;
    }
    uint32_t n = g_fallback_logs.fetch_add(1, std::memory_order_relaxed);
    if (n < 8) {
        LOGW("remapped acdb_ioctl cmd=0x%x failed (rc=%d), falling back to stock GKV", cmd, rc);
    }
    return orig(cmd, orig_req, req_sz, rsp, rsp_sz);
}

int hook_acdb_ioctl(uint32_t cmd, const void *req, uint32_t req_sz,
                    void *rsp, uint32_t rsp_sz) {
    AcdbIoctlFn orig = g_orig_acdb_ioctl.load(std::memory_order_acquire);
    if (!orig) return -1;

    uint32_t sel = sync_selector_from_prop();
    if (!req || sel == 0) {
        return orig(cmd, req, req_sz, rsp, rsp_sz);
    }

    uint32_t remapped_kv[8];
    AcdbGraphKeyVector remapped_vec{};

    switch (cmd) {
        case 0xACDB0001u:
        case 0xACDB0014u:
        case 0xACDB0017u:
        case 0xACDB0021u: {
            if (req_sz == 12u) {
                AcdbGraphKeyVector copy{};
                memcpy(&copy, req, sizeof(copy));
                if (remap_gkv(&copy, sel, remapped_kv, &remapped_vec)) {
                    return call_remapped_or_fallback(orig, cmd, &remapped_vec, req, req_sz, rsp, rsp_sz);
                }
            }
            break;
        }
        case 0xACDB0002u: {
            if (req_sz == 24u) {
                uint8_t buf[24];
                memcpy(buf, req, sizeof(buf));
                AcdbGraphKeyVector copy{};
                memcpy(&copy, buf + 12, sizeof(copy));
                if (remap_gkv(&copy, sel, remapped_kv, &remapped_vec)) {
                    memcpy(buf + 12, &remapped_vec, sizeof(remapped_vec));
                    return call_remapped_or_fallback(orig, cmd, buf, req, req_sz, rsp, rsp_sz);
                }
            }
            break;
        }
        case 0xACDB000Cu:
        case 0xACDB0018u:
        case 0xACDB0019u:
        case 0xACDB001Au: {
            uint32_t expected = (cmd == 0xACDB000Cu || cmd == 0xACDB0018u) ? 36u : 40u;
            if (req_sz == expected) {
                uint8_t buf[40];
                memcpy(buf, req, req_sz);
                AcdbGraphKeyVector copy{};
                memcpy(&copy, buf, sizeof(copy));
                if (remap_gkv(&copy, sel, remapped_kv, &remapped_vec)) {
                    memcpy(buf, &remapped_vec, sizeof(remapped_vec));
                    return call_remapped_or_fallback(orig, cmd, buf, req, req_sz, rsp, rsp_sz);
                }
            }
            break;
        }
        case 0xACDB0013u: {
            if (req_sz == 8u) {
                const AcdbGraphKeyVector *ptr = nullptr;
                memcpy(&ptr, req, sizeof(ptr));
                if (ptr) {
                    AcdbGraphKeyVector copy{};
                    memcpy(&copy, ptr, sizeof(copy));
                    if (remap_gkv(&copy, sel, remapped_kv, &remapped_vec)) {
                        const AcdbGraphKeyVector *new_ptr = &remapped_vec;
                        return call_remapped_or_fallback(orig, cmd, &new_ptr, req, req_sz, rsp, rsp_sz);
                    }
                }
            }
            break;
        }
        default:
            break;
    }

    return orig(cmd, req, req_sz, rsp, rsp_sz);
}

bool try_install_hook() {
    if (g_hook_ready.load(std::memory_order_acquire) == 1) return true;
    const ZygiskNextAPI *api = g_zn_api.load(std::memory_order_acquire);
    if (!api || !api->pltHook || !api->newSymbolResolver ||
        !api->freeSymbolResolver || !api->symbolLookup) {
        g_stage.store("api_missing", std::memory_order_release);
        return false;
    }

    void *gsl_base = find_module_base_maps(kGslLib);
    if (!gsl_base) {
        g_stage.store("wait_gsl", std::memory_order_release);
        return false;
    }

    void *acdb_base = find_module_base_maps(kAcdbLib);
    if (!acdb_base) {
        g_stage.store("wait_acdb", std::memory_order_release);
        return false;
    }

    void *resolver = api->newSymbolResolver(kAcdbLib, acdb_base);
    if (!resolver) {
        g_stage.store("resolver_null", std::memory_order_release);
        return false;
    }

    size_t sym_sz = 0;
    void *orig_sym = api->symbolLookup(resolver, "acdb_ioctl", false, &sym_sz);
    api->freeSymbolResolver(resolver);
    if (!orig_sym) {
        g_stage.store("sym_null", std::memory_order_release);
        LOGW("failed to resolve acdb_ioctl from %s (base=%p)", kAcdbLib, acdb_base);
        return false;
    }

    /* Set original trampoline target before installing the PLT hook. */
    g_orig_acdb_ioctl.store(reinterpret_cast<AcdbIoctlFn>(orig_sym), std::memory_order_release);

    refresh_config_props();
    char initial[PROP_VALUE_MAX] = {0};
    __system_property_get(kRequestProp, initial);
    g_selector.store(selector_from_request(initial), std::memory_order_release);

    void *prev_slot = nullptr;
    int rc = api->pltHook(gsl_base, "acdb_ioctl",
                          reinterpret_cast<void *>(&hook_acdb_ioctl), &prev_slot);
    if (rc != 0) {
        LOGW("pltHook acdb_ioctl failed: %d", rc);
        g_hook_ready.store(0, std::memory_order_release);
        g_stage.store("plthook_err", std::memory_order_release);
        write_hal_state();
        return false;
    }
    if (prev_slot && prev_slot != reinterpret_cast<void *>(&hook_acdb_ioctl)) {
        g_orig_acdb_ioctl.store(reinterpret_cast<AcdbIoctlFn>(prev_slot), std::memory_order_release);
    }

    g_hook_ready.store(1, std::memory_order_release);
    g_stage.store("ready", std::memory_order_release);
    LOGI("acdb_ioctl PLT hook installed in PID %d (gsl=%p acdb=%p orig=%p sel=0x%x)",
         static_cast<int>(getpid()), gsl_base, acdb_base, orig_sym,
         g_selector.load(std::memory_order_acquire));
    write_hal_state();
    return true;
}

void read_prop_cb(void *cookie, const char * /*name*/, const char *value, uint32_t serial) {
    *static_cast<uint32_t *>(cookie) = serial;
    refresh_config_props();
    uint32_t next = selector_from_request(value);
    uint32_t prev = g_selector.exchange(next, std::memory_order_acq_rel);
    if (next != prev) {
        LOGI("selector updated: 0x%x -> 0x%x (prop='%s')", prev, next, value ? value : "");
        write_hal_state();
    }
}

void *watcher_thread(void * /*arg*/) {
    /* Retry hook installation every 50 ms until libar-gsl.so and libar-acdb.so are mapped. */
    const char *last_stage = nullptr;
    while (g_hook_ready.load(std::memory_order_acquire) == 0) {
        if (try_install_hook()) break;
        const char *cur_stage = g_stage.load(std::memory_order_acquire);
        if (cur_stage != last_stage) {
            last_stage = cur_stage;
            write_hal_state();
        }
        usleep(50 * 1000);
    }

    uint32_t last_serial = 0;
    const prop_info *pi = __system_property_find(kRequestProp);
    if (pi) {
        __system_property_read_callback(pi, read_prop_cb, &last_serial);
    }
    write_hal_state();

    for (;;) {
        if (!pi) {
            usleep(500 * 1000);
            pi = __system_property_find(kRequestProp);
            if (pi) {
                __system_property_read_callback(pi, read_prop_cb, &last_serial);
            }
            sync_selector_from_prop();
            continue;
        }
        uint32_t new_serial = 0;
        struct timespec ts = {1, 0};
        __system_property_wait(pi, last_serial, &new_serial, &ts);
        __system_property_read_callback(pi, read_prop_cb, &last_serial);
        sync_selector_from_prop();
    }
    return nullptr;
}

void start_watcher() {
    bool expected = false;
    if (!g_watcher_started.compare_exchange_strong(expected, true)) return;
    pthread_t tid;
    if (pthread_create(&tid, nullptr, watcher_thread, nullptr) == 0) {
        pthread_detach(tid);
    }
}

void on_module_loaded(void * /*self_handle*/, const ZygiskNextAPI *api) {
    if (!api || !api->pltHook || !api->newSymbolResolver ||
        !api->freeSymbolResolver || !api->symbolLookup) return;
    if (!is_target_process()) return;

    refresh_config_props();
    char initial[PROP_VALUE_MAX] = {0};
    __system_property_get(kRequestProp, initial);
    g_selector.store(selector_from_request(initial), std::memory_order_release);

    refresh_config_props();
    g_zn_api.store(api, std::memory_order_release);
    try_install_hook();
    write_hal_state();
    start_watcher();
}

} // namespace

extern "C" __attribute__((visibility("default")))
ZygiskNextModule zn_module = {
    .api_version = ZYGISK_NEXT_API_VERSION_4,
    .onModuleLoaded = on_module_loaded,
};
