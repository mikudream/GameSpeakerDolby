/*
 * fastdolbyd.cpp
 *
 * Lightweight zero-tuning Dolby DMS -> Qualcomm PAL1 FAST sync daemon & CLI.
 * Reads active Dolby tuning live from vendor.dolby.dms.IDms/default (compatible
 * with k90pm_audio_plus or any other module modifying DAX/dax-default.xml) and
 * mirrors changed parameters into the speaker PAL1 MiDolbyFast DSP graph
 * (TAG 0x0c00fa53) via vendor.qti.hardware.pal.IPAL/default.
 *
 * Subcommands:
 *   fastdolbyd daemon
 *   fastdolbyd probe-dms
 *   fastdolbyd status
 *   fastdolbyd enable
 *   fastdolbyd disable
 *   fastdolbyd resync
 */

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#define LOG_TAG "SpeakerFastDolbyD"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace {

constexpr const char *kCfgDir         = "/data/adb/GameSpeakerDolby";
constexpr const char *kEnabledFile    = "/data/adb/GameSpeakerDolby/enabled";
constexpr const char *kRunDir         = "/dev/.GameSpeakerDolby";
constexpr const char *kStatusFile     = "/dev/.GameSpeakerDolby/status.json";
constexpr const char *kStatusTmp      = "/dev/.GameSpeakerDolby/status.json.tmp";
constexpr const char *kLockFile       = "/dev/.GameSpeakerDolby/daemon.lock";
constexpr const char *kPidFile        = "/dev/.GameSpeakerDolby/daemon.pid";
constexpr const char *kModRoot        = "/data/adb/modules/GameSpeakerDolby";
constexpr const char *kDeviceConf     = "/data/adb/GameSpeakerDolby/device.conf";
constexpr const char *kDefaultAcdbRel = "odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb";
constexpr const char *kRequestProp    = "vendor.audio.fastdolby.request";
constexpr const char *kLlDevppProp    = "vendor.audio.fastdolby.ll_devpp";
constexpr const char *kHasUllProp     = "vendor.audio.fastdolby.has_ull";
constexpr const char *kHalStateProp   = "vendor.audio.fastdolby.hal_state";
constexpr const char *kResetpropBin   = "/data/adb/ksu/bin/resetprop";
constexpr const char *kApResetpropBin = "/data/adb/ap/bin/resetprop";

constexpr const char *kDmsService     = "vendor.dolby.dms.IDms/default";
constexpr const char *kDmsDesc        = "vendor.dolby.dms.IDms";
constexpr const char *kPalService     = "vendor.qti.hardware.pal.IPAL/default";
constexpr const char *kPalDesc        = "vendor.qti.hardware.pal.IPAL";
constexpr const char *kPalCustomName  = "PAL_CUSTOM_PARAM_AR_UI_EFFECT";

constexpr uint32_t kTagDolby          = 0x0C00FA53u;
constexpr uint32_t kTagMiSound        = 0x0C000001u;
constexpr uint32_t kPidDolbyEnable    = 0x08001026u;
constexpr uint32_t kPidDolbyVol       = 0x00010728u;
constexpr uint32_t kPidMiSoundEnable  = 0x1000A101u;

constexpr int32_t kPalTxGet           = 35;
constexpr int32_t kPalTxSet           = 36;
constexpr int32_t kPalStreamLowLatency = 1;
constexpr int32_t kPalStreamUltraLowLatency = 19;
constexpr uint32_t kPalBufSize        = 0x9D8u; /* 2520 bytes */
constexpr size_t kPalMaxWords         = 0x26Eu; /* 622 uint32 words */

constexpr uint32_t kGroupGlobal       = 0x40000000u;
constexpr uint32_t kGroupSpeaker      = 0x00000002u;
constexpr uint32_t kAudioDeviceSpk    = 0x00000002u;

struct DmsParamMap {
    uint32_t fourcc;
    uint32_t dsp_pid;
    uint32_t expected_words;
    uint8_t is_bool;
};

/* Complete 84-entry FourCC -> Dolby DAP DSP PID mapping table verified from myron. */
constexpr DmsParamMap kDmsMap[] = {
    {0x6e6f6276u, 0x00010727u,   1, 1}, /* vbon */
    {0x67726276u, 0x00010730u,   1, 0}, /* vbrg */
    {0x6d686276u, 0x00010731u,   9, 0}, /* vbhm */
    {0x67626276u, 0x00010732u,   1, 0}, /* vbbg */
    {0x62686276u, 0x00010733u,   6, 0}, /* vbhb */
    {0x786d6276u, 0x00010734u,   2, 0}, /* vbmx */
    {0x74636276u, 0x00010735u,   7, 0}, /* vbct */
    {0x6e6f676eu, 0x00010736u,   1, 1}, /* ngon */
    {0x006d7668u, 0x00010737u,   1, 0}, /* hvm  */
    {0x6e6f6564u, 0x00010738u,   1, 1}, /* deon */
    {0x00616564u, 0x00010739u,   1, 0}, /* dea  */
    {0x00646564u, 0x0001073au,   1, 0}, /* ded  */
    {0x636c7664u, 0x0001073bu,   1, 1}, /* dvlc */
    {0x656c7664u, 0x0001073cu,   1, 1}, /* dvle */
    {0x616c7664u, 0x0001073du,   1, 0}, /* dvla */
    {0x696c7664u, 0x0001073eu,   1, 0}, /* dvli */
    {0x6f6c7664u, 0x0001073fu,   1, 0}, /* dvlo */
    {0x656d7664u, 0x00010740u,   1, 1}, /* dvme */
    {0x636d7664u, 0x00010741u,   1, 0}, /* dvmc */
    {0x63727668u, 0x00010742u,   8, 0}, /* hvrc */
    {0x6e6f6569u, 0x00010743u,   1, 1}, /* ieon */
    {0x64737376u, 0x00010744u,   1, 0}, /* vssd */
    {0x65737672u, 0x00010745u,   1, 1}, /* rvse */
    {0x61737672u, 0x00010746u,   1, 0}, /* rvsa */
    {0x006d7673u, 0x00010747u,   1, 0}, /* svm  */
    {0x6e6f6567u, 0x00010748u,   1, 1}, /* geon */
    {0x63727673u, 0x00010749u,   8, 0}, /* svrc */
    {0x62737661u, 0x0001074au,   1, 0}, /* avsb */
    {0x61726c68u, 0x0001074bu,   1, 0}, /* hlra */
    {0x61666473u, 0x0001074cu,   1, 0}, /* sdfa */
    {0x65737372u, 0x0001074eu,   1, 1}, /* rsse */
    {0x61737372u, 0x0001074fu,  26, 0}, /* rssa */
    {0x706c7064u, 0x00010750u,   1, 0}, /* dplp */
    {0x6562766du, 0x00010751u,   1, 1}, /* mvbe */
    {0x6e6f7068u, 0x00010752u,   1, 1}, /* hpon */
    {0x77747068u, 0x00010753u,   1, 0}, /* hptw */
    {0x74617068u, 0x00010754u,   1, 0}, /* hpat */
    {0x61617068u, 0x00010755u,   1, 0}, /* hpaa */
    {0x72617068u, 0x00010756u,   1, 0}, /* hpar */
    {0x00626d76u, 0x00010757u,   1, 0}, /* vmb  */
    {0x6e6f6f61u, 0x00010759u,   1, 1}, /* aoon */
    {0x65646d62u, 0x0001075au,   1, 1}, /* bmde */
    {0x74646d62u, 0x0001075bu,  80, 0}, /* bmdt */
    {0x62737673u, 0x0001075cu,   1, 0}, /* svsb */
    {0x61737264u, 0x0001075du,   1, 0}, /* drsa */
    {0x61687264u, 0x0001075eu,   1, 0}, /* drha */
    {0x67636276u, 0x0001075fu,   2, 0}, /* vbcg */
    {0x6e6f6668u, 0x00010760u,   1, 1}, /* hfon */
    {0x66636668u, 0x00010761u,   1, 0}, /* hfcf */
    {0x656f7364u, 0x00010762u,   1, 1}, /* dsoe */
    {0x73647261u, 0x00010763u,   1, 0}, /* ards */
    {0x646f7261u, 0x00010764u,   1, 0}, /* arod */
    {0x70747261u, 0x00010765u,   1, 0}, /* artp */
    {0x00626c70u, 0x00010768u,   1, 0}, /* plb  */
    {0x00616569u, 0x0001076au,   1, 0}, /* iea  */
    {0x6e6f6563u, 0x000108dfu,   1, 1}, /* ceon */
    {0x74716563u, 0x000108e0u, 622, 0}, /* ceqt */
    {0x61736664u, 0x000108e1u,   1, 0}, /* dfsa */
    {0x00617364u, 0x000108e2u,   1, 0}, /* dsa  */
    {0x61736864u, 0x000108e3u,   1, 0}, /* dhsa */
    {0x00627364u, 0x000108e4u,   1, 0}, /* dsb  */
    {0x6565696du, 0x000108e5u,   1, 1}, /* miee */
    {0x656c646du, 0x000108e6u,   1, 1}, /* mdle */
    {0x6565646du, 0x000108e7u,   1, 1}, /* mdee */
    {0x6563736du, 0x000108e8u,   1, 1}, /* msce */
    {0x6576616du, 0x000108e9u,   1, 1}, /* mave */
    {0x73626569u, 0x000108eau,  41, 0}, /* iebs */
    {0x73626567u, 0x000108ebu,  41, 0}, /* gebs */
    {0x73626f61u, 0x000108ecu, 102, 0}, /* aobs */
    {0x6d666864u, 0x000108edu,   1, 0}, /* dhfm */
    {0x6e6f6562u, 0x000108eeu,   1, 1}, /* beon */
    {0x00626562u, 0x000108efu,   1, 0}, /* beb  */
    {0x66636562u, 0x000108f0u,   1, 0}, /* becf */
    {0x00776562u, 0x000108f1u,   1, 0}, /* bew  */
    {0x6e6f7261u, 0x000108f4u,   1, 1}, /* aron */
    {0x73627261u, 0x000108f5u,  81, 0}, /* arbs */
    {0x61737261u, 0x000108f6u,   5, 0}, /* arsa */
    {0x65647261u, 0x000108f7u,   1, 1}, /* arde */
    {0x006d6276u, 0x000108f8u,   1, 0}, /* vbm  */
    {0x66736276u, 0x000108f9u,   2, 0}, /* vbsf */
    {0x676f6276u, 0x000108fau,   1, 0}, /* vbog */
    {0x67736276u, 0x000108fbu,   1, 0}, /* vbsg */
    {0x67686276u, 0x000108fcu,   3, 0}, /* vbhg */
    {0x666d6276u, 0x000108fdu,   2, 0}, /* vbmf */
};

volatile sig_atomic_t g_stop = 0;
volatile sig_atomic_t g_resync = 0;

void handle_signal(int sig) {
    if (sig == SIGUSR1) {
        g_resync = 1;
    } else {
        g_stop = 1;
    }
}

/* ---------- Binder helpers ---------- */

void *dummy_on_create(void *) { return nullptr; }
void dummy_on_destroy(void *) {}
binder_status_t dummy_on_transact(AIBinder *, transaction_code_t, const AParcel *, AParcel *) {
    return STATUS_UNKNOWN_TRANSACTION;
}

AIBinder *get_service_binder(const char *instance, const char *descriptor) {
    using CheckSvcFn = AIBinder *(*)(const char *);
    static CheckSvcFn check_svc = []() -> CheckSvcFn {
        void *h = dlopen("libbinder_ndk.so", RTLD_NOLOAD);
        if (!h) h = dlopen("libbinder_ndk.so", RTLD_NOW);
        return h ? reinterpret_cast<CheckSvcFn>(dlsym(h, "AServiceManager_checkService")) : nullptr;
    }();
    if (!check_svc) return nullptr;
    AIBinder *binder = check_svc(instance);
    if (!binder) return nullptr;
    // Cache AIBinder_Class per descriptor; NDK has no destroy API and define leaks on repeat calls.
    static std::map<std::string, AIBinder_Class *> class_cache;
    AIBinder_Class *cls = nullptr;
    auto it = class_cache.find(descriptor);
    if (it != class_cache.end()) {
        cls = it->second;
    } else {
        cls = AIBinder_Class_define(descriptor, dummy_on_create, dummy_on_destroy, dummy_on_transact);
        if (cls) class_cache.emplace(descriptor, cls);
    }
    if (!cls || !AIBinder_associateClass(binder, cls)) {
        AIBinder_decStrong(binder);
        return nullptr;
    }
    return binder;
}

bool vec_byte_alloc(void *data, int32_t len, int8_t **out_buf) {
    auto *vec = static_cast<std::vector<uint8_t> *>(data);
    if (len < 0) return false;
    vec->resize(static_cast<size_t>(len));
    *out_buf = len > 0 ? reinterpret_cast<int8_t *>(vec->data()) : nullptr;
    return true;
}

/* ---------- Utility helpers ---------- */

std::string read_text_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return {};
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        out.append(buf, n);
    }
    fclose(f);
    return out;
}

bool write_file_atomic(const char *path, const char *tmp, const std::string &content, mode_t mode) {
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return false;
    ssize_t w = write(fd, content.data(), content.size());
    close(fd);
    if (w != static_cast<ssize_t>(content.size())) {
        unlink(tmp);
        return false;
    }
    return rename(tmp, path) == 0;
}

bool is_enabled() {
    std::string s = read_text_file(kEnabledFile);
    if (s.empty()) return true; /* default enabled */
    return s[0] != '0';
}

bool write_enabled(bool en) {
    mkdir(kCfgDir, 0755);
    std::string tmp = std::string(kEnabledFile) + ".tmp";
    return write_file_atomic(kEnabledFile, tmp.c_str(), en ? "1\n" : "0\n", 0644);
}

std::string run_cmd_line(const char *cmd) {
    FILE *p = popen(cmd, "r");
    if (!p) return {};
    char buf[256] = {0};
    if (fgets(buf, sizeof(buf), p)) {
        size_t l = strlen(buf);
        while (l > 0 && (buf[l - 1] == '\n' || buf[l - 1] == '\r')) buf[--l] = '\0';
    }
    pclose(p);
    return buf;
}

std::string get_prop_str(const char *name) {
    char val[PROP_VALUE_MAX] = {0};
    __system_property_get(name, val);
    return val;
}

bool is_safe_prop_val(const std::string &v) {
    if (v.empty() || v.size() > 64) return false;
    for (char c : v) {
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') || c == '_' || c == '.' || c == '-';
        if (!ok) return false;
    }
    return true;
}

bool is_valid_devpp(const std::string &v) {
    if (v.size() != 10) return false;
    if (v[0] != '0' || (v[1] != 'x' && v[1] != 'X')) return false;
    if ((v[2] != 'a' && v[2] != 'A') || (v[3] != 'c' && v[3] != 'C')) return false;
    for (size_t i = 4; i < 10; i++) {
        char c = v[i];
        bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!hex) return false;
    }
    return true;
}

const char *find_resetprop() {
    if (access(kResetpropBin, X_OK) == 0) return kResetpropBin;
    if (access(kApResetpropBin, X_OK) == 0) return kApResetpropBin;
    return "resetprop";
}

bool set_prop_safe(const char *name, const std::string &val) {
    if (!is_safe_prop_val(val)) return false;
    if (get_prop_str(name) == val) return true;
    std::string cmd = std::string(find_resetprop()) + " -n " + name + " " + val + " >/dev/null 2>&1";
    system(cmd.c_str());
    return get_prop_str(name) == val;
}

bool set_request_prop(const char *val) {
    return set_prop_safe(kRequestProp, val ? val : "");
}

int get_hal_pid() {
    static int cached_pid = 0;
    if (cached_pid > 1) {
        char path[64], exe[128] = {0};
        snprintf(path, sizeof(path), "/proc/%d/exe", cached_pid);
        ssize_t n = readlink(path, exe, sizeof(exe) - 1);
        if (n > 0) {
            exe[n] = '\0';
            if (strcmp(exe, "/vendor/bin/hw/audiohalservice.qti") == 0) {
                return cached_pid;
            }
        }
        cached_pid = 0;
    }
    std::string s = run_cmd_line("pidof audiohalservice.qti 2>/dev/null");
    cached_pid = s.empty() ? 0 : atoi(s.c_str());
    return cached_pid;
}

struct HalState {
    int pid = 0;
    int hook_ready = 0;
    uint32_t selector = 0;
    uint64_t hits = 0;
};

HalState read_hal_state() {
    HalState hs{};
    std::string txt = get_prop_str(kHalStateProp);
    if (txt.empty()) return hs;
    int pid = 0, ready = 0;
    unsigned int sel = 0;
    unsigned long long hits = 0;
    if (sscanf(txt.c_str(), "pid=%d,ready=%d,sel=0x%x,hits=%llu", &pid, &ready, &sel, &hits) == 4) {
        hs.pid = pid;
        hs.hook_ready = ready;
        hs.selector = sel;
        hs.hits = hits;
    }
    return hs;
}

struct DeviceConf {
    std::string acdb_rel = kDefaultAcdbRel;
    std::string acdb_mod = "acdb/patched.acdb";
    std::string ll_devpp = "0xac000100";
    int speaker_channels = 0;
    bool has_ull = true;
};

/* Capability config written by customize.sh at install time. */
DeviceConf load_device_conf() {
    DeviceConf dc;
    std::string txt = read_text_file(kDeviceConf);
    size_t pos = 0;
    while (pos < txt.size()) {
        size_t nl = txt.find('\n', pos);
        if (nl == std::string::npos) nl = txt.size();
        std::string line = txt.substr(pos, nl - pos);
        pos = nl + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        size_t eq = line.find('=');
        if (eq == std::string::npos || line[0] == '#') continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "acdb_rel" && !v.empty() && v.find("..") == std::string::npos && v[0] != '/') {
            dc.acdb_rel = v;
        } else if (k == "acdb_mod" && !v.empty() && v.find("..") == std::string::npos && v[0] != '/') {
            dc.acdb_mod = v;
        } else if (k == "ll_devpp" && is_valid_devpp(v)) {
            dc.ll_devpp = v;
        } else if (k == "speaker_channels") {
            dc.speaker_channels = atoi(v.c_str());
        } else if (k == "has_ull") {
            dc.has_ull = (v != "0");
        }
    }
    return dc;
}

DeviceConf g_dc;

void set_prop_if_changed(const char *name, const std::string &val) {
    set_prop_safe(name, val);
}

bool acdb_matches_module(bool force_check = false) {
    // Prefer self-mounted private path (acdb/patched.acdb), fall back to legacy overlay paths.
    std::string mod_path = std::string(kModRoot) + "/" + g_dc.acdb_mod;
    if (access(mod_path.c_str(), R_OK) != 0) {
        std::string legacy_rel = (g_dc.acdb_rel.compare(0, 7, "vendor/") == 0)
                                     ? "system/" + g_dc.acdb_rel
                                     : g_dc.acdb_rel;
        mod_path = std::string(kModRoot) + "/" + legacy_rel;
    }
    std::string live_path = "/" + g_dc.acdb_rel;

    struct stat sm{}, sl{};
    if (stat(mod_path.c_str(), &sm) != 0 || stat(live_path.c_str(), &sl) != 0) {
        return false;
    }
    // Bind mount active: identical device + inode, O(1) without reading multi-MB files.
    if (sm.st_dev == sl.st_dev && sm.st_ino == sl.st_ino && sm.st_size > 0) {
        return true;
    }
    if (sm.st_size <= 0 || sm.st_size != sl.st_size) {
        return false;
    }

    static bool has_cache = false, cached_same = false;
    static std::string c_mod, c_live;
    static dev_t c_mdev = 0, c_ldev = 0;
    static ino_t c_mino = 0, c_lino = 0;
    static off_t c_size = 0;
    static time_t c_mmtime = 0, c_lmtime = 0;
    if (!force_check && has_cache && c_mod == mod_path && c_live == live_path &&
        c_mdev == sm.st_dev && c_mino == sm.st_ino && c_ldev == sl.st_dev &&
        c_lino == sl.st_ino && c_size == sm.st_size &&
        c_mmtime == sm.st_mtime && c_lmtime == sl.st_mtime) {
        return cached_same;
    }

    FILE *a = fopen(mod_path.c_str(), "rb");
    FILE *b = fopen(live_path.c_str(), "rb");
    if (!a || !b) {
        if (a) fclose(a);
        if (b) fclose(b);
        return false;
    }
    bool same = true;
    uint8_t ba[4096], bb[4096];
    size_t ra, rb;
    while ((ra = fread(ba, 1, sizeof(ba), a)) > 0) {
        rb = fread(bb, 1, sizeof(bb), b);
        if (ra != rb || memcmp(ba, bb, ra) != 0) {
            same = false;
            break;
        }
    }
    fclose(a);
    fclose(b);

    has_cache = true;
    cached_same = same;
    c_mod = mod_path; c_live = live_path;
    c_mdev = sm.st_dev; c_mino = sm.st_ino;
    c_ldev = sl.st_dev; c_lino = sl.st_ino;
    c_size = sm.st_size;
    c_mmtime = sm.st_mtime; c_lmtime = sl.st_mtime;
    return same;
}

bool is_dolby_implementer(bool force = false) {
    static int tick_cnt = 0;
    static bool cached = true;
    if (!force && tick_cnt > 0) {
        tick_cnt--;
        return cached;
    }
    tick_cnt = 2; /* refresh every ~4-6s during daemon loop */
    std::string impl = run_cmd_line("settings get global effect_implementer 2>/dev/null");
    if (impl == "dolby") return (cached = true);
    if (impl == "none" || impl == "misound" || impl == "harmankardon") return (cached = false);
    std::string p = get_prop_str("persist.vendor.audio.effectimplenter");
    if (p == "dolby" || p.empty()) return (cached = true);
    return (cached = false);
}

/* ---------- AudioSystem dlopen helpers (route + volume) ---------- */

struct AudioSysApi {
    bool loaded = false;
    void *handle = nullptr;
    void *sym_get_vol_idx = nullptr;
    void *sym_get_vol_db = nullptr;

    void ensure_loaded() {
        if (loaded) return;
        loaded = true;
        handle = dlopen("libaudioclient.so", RTLD_NOW);
        if (!handle) return;
        sym_get_vol_idx = dlsym(handle, "_ZN7android11AudioSystem20getStreamVolumeIndexE19audio_stream_type_tPi15audio_devices_t");
        sym_get_vol_db  = dlsym(handle, "_ZN7android11AudioSystem17getStreamVolumeDBE19audio_stream_type_ti15audio_devices_t");
    }
};

AudioSysApi g_as;

/* Convert speaker music volume to Dolby Q12.4 gain (exact formula from 0x29ac0). */
bool get_speaker_dolby_vol(int32_t *out_q12_4, float *out_db) {
    g_as.ensure_loaded();
    if (!g_as.sym_get_vol_idx || !g_as.sym_get_vol_db) return false;
    using GetIdxFn = int (*)(int stream, int *index, uint32_t device);
    using GetDbFn = float (*)(int stream, int index, uint32_t device);
    auto get_idx = reinterpret_cast<GetIdxFn>(g_as.sym_get_vol_idx);
    auto get_db = reinterpret_cast<GetDbFn>(g_as.sym_get_vol_db);

    int idx = -1;
    if (get_idx(3 /* MUSIC */, &idx, kAudioDeviceSpk) != 0 || idx < 0) return false;
    float db = get_db(3 /* MUSIC */, idx, kAudioDeviceSpk);
    if (out_db) *out_db = db;

    int32_t q12_4;
    if (db <= 0.0f) {
        float lin = expf(db * 0.115129001f);
        uint32_t q24 = static_cast<uint32_t>(lin * 16777216.0f);
        float fq = static_cast<float>(q24) / 16777216.0f;
        if (fq <= 3.1623e-7f) {
            q12_4 = -2080; /* -130 dB floor */
        } else {
            q12_4 = static_cast<int32_t>(20.0f * log10f(fq) * 16.0f);
        }
    } else {
        q12_4 = 0;
    }
    *out_q12_4 = q12_4;
    return true;
}

struct FlingerState {
    std::string route = "unknown";
    bool idle = true;
    bool ll_media = false;
    bool ll_ring_or_call = false;
    bool ll_non_media_active = false;
    bool ull_media = false;
    bool ull_ring_or_call = false;
    bool ull_non_media_active = false;
};

/* Parse AudioFlinger once for both route and active fast-thread track stream types. */
FlingerState inspect_audio_flinger() {
    FlingerState fs;
    FILE *p = popen("dumpsys -t 2 media.audio_flinger 2>/dev/null", "r");
    if (!p) return fs;

    char line[1024];
    bool in_out = false, active = false, is_ll = false, is_ull = false, in_tracks = false;
    bool saw_any = false, saw_speaker = false, saw_other = false;
    bool th_media = false, th_ring_call = false, th_non_media = false;

    auto flush_thread = [&]() {
        if (!in_out) return;
        if (is_ull) {
            if (th_media) fs.ull_media = true;
            if (th_ring_call) fs.ull_ring_or_call = true;
            if (th_non_media) fs.ull_non_media_active = true;
        } else if (is_ll) {
            if (th_media) fs.ll_media = true;
            if (th_ring_call) fs.ll_ring_or_call = true;
            if (th_non_media) fs.ll_non_media_active = true;
        }
        in_out = false;
        active = false;
        is_ll = false;
        is_ull = false;
        in_tracks = false;
        th_media = false;
        th_ring_call = false;
        th_non_media = false;
    };

    while (fgets(line, sizeof(line), p)) {
        if (strncmp(line, "Output thread ", 14) == 0) {
            flush_thread();
            in_out = true;
            continue;
        }
        if (strncmp(line, "Input thread ", 13) == 0 ||
            strncmp(line, "Global session", 14) == 0 ||
            strncmp(line, "Historical Thread Log", 21) == 0) {
            flush_thread();
            continue;
        }
        if (!in_out) continue;

        if (strstr(line, "Standby: no")) {
            active = true;
            saw_any = true;
        } else if (active && strstr(line, "Output devices:")) {
            if (strstr(line, "AUDIO_DEVICE_OUT_SPEAKER") &&
                !strstr(line, "HEADSET") && !strstr(line, "HEADPHONE") &&
                !strstr(line, "BLUETOOTH") && !strstr(line, "USB")) {
                saw_speaker = true;
            } else {
                saw_other = true;
            }
        } else if (strstr(line, "AudioStreamOut:") && strstr(line, "AUDIO_OUTPUT_FLAG_FAST")) {
            if (strstr(line, "AUDIO_OUTPUT_FLAG_RAW")) {
                is_ull = true;
                is_ll = false;
            } else {
                is_ll = true;
                is_ull = false;
            }
        } else if (strstr(line, "Tracks of which ")) {
            in_tracks = true;
            continue;
        } else if (in_tracks) {
            if (line[0] == '\n' || line[0] == '\r' ||
                strstr(line, "Effect Chains") || strstr(line, "In buffer") ||
                strstr(line, "Local log") || strstr(line, "AudioMixer tracks") ||
                strstr(line, "FastMixer") || strstr(line, "Hal stream dump")) {
                in_tracks = false;
                continue;
            }
            if (strstr(line, "Client(pid/uid)")) continue;
            if (!strstr(line, " yes ")) continue;
            const char *hx = strstr(line, " 0x");
            if (!hx) continue;
            unsigned int fl = 0, fmt = 0, chm = 0, usg = 0;
            int sr = 0, st = -1, ct = 0;
            if (sscanf(hx + 1, "0x%x %x %x %d %d %x %d",
                       &fl, &fmt, &chm, &sr, &st, &usg, &ct) == 7) {
                bool is_media = (st == 3 || usg == 1u || usg == 0xEu);
                bool is_ring_call = (st == 0 || st == 2 || st == 4 ||
                                     usg == 2u || usg == 4u || usg == 6u);
                if (is_media) th_media = true;
                if (is_ring_call) th_ring_call = true;
                if (!is_media && !is_ring_call) th_non_media = true;
            }
        }
    }
    flush_thread();
    pclose(p);

    fs.idle = !saw_any;
    if (!saw_any) fs.route = "speaker";
    else if (saw_other) fs.route = "other";
    else if (saw_speaker) fs.route = "speaker";
    else fs.route = "unknown";
    return fs;
}

/* Only query dumpsys audio when flinger is idle to avoid redundant IPC every 2s. */
std::string detect_route_policy_aware(FlingerState *out_fs = nullptr) {
    FlingerState fs = inspect_audio_flinger();
    std::string r = fs.route;
    if (r != "other" && fs.idle) {
        FILE *p = popen("dumpsys -t 2 audio 2>/dev/null | grep -m1 'Devices:'", "r");
        if (p) {
            char line[256] = {0};
            if (fgets(line, sizeof(line), p)) {
                if (strstr(line, "bt_a2dp") || strstr(line, "usb_headset") ||
                    strstr(line, "wired_head") || strstr(line, "ble_headset")) {
                    r = "other";
                    fs.route = "other";
                }
            }
            pclose(p);
        }
    }
    if (out_fs) *out_fs = fs;
    return r;
}

/* ---------- IDms GSDP query & parser ---------- */

struct DspParam {
    uint32_t dsp_pid;
    std::vector<uint32_t> words;
};

struct DmsSnapshot {
    bool ok = false;
    std::string error;
    uint32_t raw_bytes = 0;
    int32_t num_groups = 0;
    size_t raw_param_count = 0;
    std::vector<DspParam> params;
    uint64_t hash = 0;
};

uint64_t fnv1a_update(uint64_t h, const void *data, size_t n) {
    const auto *p = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

DmsSnapshot query_dms_snapshot() {
    DmsSnapshot snap;
    AIBinder *dms = get_service_binder(kDmsService, kDmsDesc);
    if (!dms) {
        snap.error = "idms_unavailable";
        return snap;
    }

    AParcel *in = nullptr;
    AParcel *out = nullptr;
    AStatus *status = nullptr;
    std::vector<uint8_t> reply;

    if (AIBinder_prepareTransaction(dms, &in) != STATUS_OK || !in) {
        snap.error = "idms_prepare_failed";
        goto done;
    }
    {
        const int8_t req8[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        if (AParcel_writeInt32(in, 0x47534450) != STATUS_OK ||
            AParcel_writeByteArray(in, req8, sizeof(req8)) != STATUS_OK) {
            snap.error = "idms_write_failed";
            goto done;
        }
    }
    if (AIBinder_transact(dms, 2, &in, &out, 0) != STATUS_OK || !out) {
        snap.error = "idms_transact_failed";
        goto done;
    }
    if (AParcel_readStatusHeader(out, &status) != STATUS_OK || !status || !AStatus_isOk(status)) {
        snap.error = "idms_status_error";
        goto done;
    }
    if (AParcel_readByteArray(out, &reply, vec_byte_alloc) != STATUS_OK) {
        snap.error = "idms_read_failed";
        goto done;
    }

    snap.raw_bytes = static_cast<uint32_t>(reply.size());
    if (reply.size() < 16 || (reply.size() % 4) != 0) {
        snap.error = "idms_short_reply";
        goto done;
    }

    {
        const size_t nwords = reply.size() / 4;
        const auto *w = reinterpret_cast<const int32_t *>(reply.data());
        if (w[0] != 1 || w[1] != 1 || w[2] == -1 || w[3] < 1) {
            snap.error = "idms_bad_header";
            goto done;
        }
        snap.num_groups = w[3];

        std::map<uint32_t, std::vector<uint32_t>> global_map;
        std::map<uint32_t, std::vector<uint32_t>> spk_map;

        size_t pos = 4;
        for (int32_t g = 0; g < w[3]; g++) {
            if (pos + 2 > nwords) {
                snap.error = "idms_truncated_group";
                goto done;
            }
            uint32_t gid = static_cast<uint32_t>(w[pos]);
            int32_t nparams = w[pos + 1];
            pos += 2;
            if (nparams < 0) {
                snap.error = "idms_bad_param_count";
                goto done;
            }
            auto *dst = (gid == kGroupGlobal) ? &global_map :
                        (gid == kGroupSpeaker) ? &spk_map : nullptr;
            for (int32_t p = 0; p < nparams; p++) {
                if (pos + 3 > nwords) {
                    snap.error = "idms_truncated_param";
                    goto done;
                }
                uint32_t fcc = static_cast<uint32_t>(w[pos]);
                int32_t cnt = w[pos + 2];
                pos += 3;
                if (cnt < 0 || pos + static_cast<size_t>(cnt) > nwords) {
                    snap.error = "idms_truncated_values";
                    goto done;
                }
                if (dst) {
                    std::vector<uint32_t> vals(static_cast<size_t>(cnt));
                    if (cnt > 0) {
                        memcpy(vals.data(), &w[pos], static_cast<size_t>(cnt) * 4);
                    }
                    (*dst)[fcc] = std::move(vals);
                }
                pos += static_cast<size_t>(cnt);
            }
        }

        if (pos != nwords) {
            snap.error = "idms_trailing_bytes";
            goto done;
        }
        snap.raw_param_count = global_map.size() + spk_map.size();

        auto lookup = [&](uint32_t fcc) -> const std::vector<uint32_t> * {
            auto it = spk_map.find(fcc);
            if (it != spk_map.end()) return &it->second;
            it = global_map.find(fcc);
            if (it != global_map.end()) return &it->second;
            return nullptr;
        };

        const auto *ieon = lookup(0x6e6f6569u); /* 'ieon' */
        bool ieon_off = (!ieon || ieon->empty() || (*ieon)[0] == 0);

        uint64_t hash = 14695981039346656037ULL;
        for (const auto &m : kDmsMap) {
            const auto *vals = lookup(m.fourcc);
            if (!vals) {
                if (m.fourcc == 0x73626569u && ieon_off) continue; /* iebs optional when ieon=0 */
                snap.error = "idms_missing_mapped_param";
                goto done;
            }
            if (vals->size() != m.expected_words) {
                snap.error = "idms_shape_mismatch";
                goto done;
            }
            DspParam dp;
            dp.dsp_pid = m.dsp_pid;
            dp.words = *vals;
            if (m.is_bool && !dp.words.empty()) dp.words[0] = dp.words[0] ? 1u : 0u;
            hash = fnv1a_update(hash, &dp.dsp_pid, 4);
            hash = fnv1a_update(hash, dp.words.data(), dp.words.size() * 4);
            snap.params.push_back(std::move(dp));
        }
        snap.hash = hash;
        snap.ok = true;
    }

done:
    if (status) AStatus_delete(status);
    if (in) AParcel_delete(in);
    if (out) AParcel_delete(out);
    AIBinder_decStrong(dms);
    return snap;
}

/* ---------- IPAL custom param GET/SET ---------- */

int pal_custom_transact(AIBinder *pal, int32_t stream_type, uint8_t buf[kPalBufSize], bool is_set, std::vector<uint8_t> *reply) {
    AParcel *in = nullptr;
    AParcel *out = nullptr;
    AStatus *status = nullptr;
    int rc = -1;

    uint32_t buf_len = 0;
    memcpy(&buf_len, buf + 0x9D4, 4);
    if (buf_len == 0 || buf_len > 0x9D4u) return -2;

    if (AIBinder_prepareTransaction(pal, &in) != STATUS_OK || !in) goto done;

    {
        char16_t name64[64] = {};
        size_t nlen = strlen(kPalCustomName);
        if (nlen >= sizeof(name64)) nlen = sizeof(name64) - 1;
        memcpy(name64, kPalCustomName, nlen + 1);

        if (AParcel_writeInt32(in, 1) != STATUS_OK ||
            AParcel_writeInt32(in, 24) != STATUS_OK ||
            AParcel_writeInt32(in, stream_type) != STATUS_OK ||
            AParcel_writeInt32(in, 3) != STATUS_OK ||
            AParcel_writeInt32(in, 0) != STATUS_OK ||
            AParcel_writeInt32(in, 0) != STATUS_OK ||
            AParcel_writeBool(in, false) != STATUS_OK ||
            AParcel_writeCharArray(in, name64, 64) != STATUS_OK ||
            AParcel_writeByteArray(in, reinterpret_cast<const int8_t *>(buf), static_cast<int32_t>(buf_len)) != STATUS_OK) {
            goto done;
        }
        if (is_set) {
            if (AParcel_writeInt32(in, static_cast<int32_t>(buf_len)) != STATUS_OK) goto done;
        }
    }

    {
        int32_t code = is_set ? kPalTxSet : kPalTxGet;
        if (AIBinder_transact(pal, code, &in, &out, 0x10000000u) != STATUS_OK || !out) goto done;
    }
    if (AParcel_readStatusHeader(out, &status) != STATUS_OK || !status) goto done;
    if (!AStatus_isOk(status)) {
        int32_t err = AStatus_getServiceSpecificError(status);
        rc = err ? err : AStatus_getStatus(status);
        goto done;
    }
    if (is_set) {
        rc = 0;
    } else if (reply) {
        if (AParcel_readByteArray(out, reply, vec_byte_alloc) == STATUS_OK) rc = 0;
    }

done:
    if (status) AStatus_delete(status);
    if (in) AParcel_delete(in);
    if (out) AParcel_delete(out);
    return rc;
}

bool pal_get_u32_array(AIBinder *pal, int32_t stream_type, uint32_t tag, uint32_t pid, size_t nwords, std::vector<uint32_t> *out) {
    if (nwords > kPalMaxWords) return false;
    uint8_t buf[kPalBufSize];
    memset(buf, 0, sizeof(buf));
    uint32_t inner = (static_cast<uint32_t>(nwords) << 2) | 4u;
    uint32_t w0 = inner + 0x10u;
    uint32_t w2 = tag;
    uint32_t w3 = inner + 4u;
    uint32_t w4 = pid;
    uint32_t blen = inner + 0x18u;
    memcpy(buf + 0x00, &w0, 4);
    memcpy(buf + 0x08, &w2, 4);
    memcpy(buf + 0x0C, &w3, 4);
    memcpy(buf + 0x10, &w4, 4);
    memcpy(buf + 0x9D4, &blen, 4);

    std::vector<uint8_t> reply;
    if (pal_custom_transact(pal, stream_type, buf, false, &reply) != 0) return false;
    if (reply.size() < 0x14u + nwords * 4u) return false;
    if (out) {
        out->resize(nwords);
        if (nwords > 0) memcpy(out->data(), reply.data() + 0x14, nwords * 4);
    }
    return true;
}

bool pal_set_u32_array(AIBinder *pal, int32_t stream_type, uint32_t tag, uint32_t pid, const uint32_t *words, size_t nwords) {
    if (nwords > kPalMaxWords) return false;
    uint8_t buf[kPalBufSize];
    memset(buf, 0, sizeof(buf));
    uint32_t bytes = static_cast<uint32_t>(nwords) << 2;
    uint32_t w0 = bytes + 0x10u;
    uint32_t w2 = tag;
    uint32_t w3 = bytes + 4u;
    uint32_t w4 = pid;
    uint32_t blen = bytes + 0x14u;
    memcpy(buf + 0x00, &w0, 4);
    memcpy(buf + 0x08, &w2, 4);
    memcpy(buf + 0x0C, &w3, 4);
    memcpy(buf + 0x10, &w4, 4);
    memcpy(buf + 0x9D4, &blen, 4);
    if (nwords > 0) memcpy(buf + 0x14, words, bytes);
    return pal_custom_transact(pal, stream_type, buf, true, nullptr) == 0;
}

/* ---------- Daemon state & JSON status ---------- */

struct DaemonState {
    std::string phase = "init";
    std::string last_error;
    std::string route = "unknown";
    bool enabled = true;
    bool dolby_active = false;
    bool acdb_ok = false;
    bool pal_online = false;
    bool dms_online = false;
    int hal_pid = 0;
    HalState hal;
    uint32_t param_count = 0;
    uint32_t last_updated_params = 0;
    uint64_t tuning_hash = 0;
    uint64_t applied_hash = 0;
    uint64_t applied_hash_ll = 0;
    uint64_t applied_hash_ull = 0;
    std::string active_streams = "none";
    int32_t vol_q12_4 = 0;
    float vol_db = 0.0f;
    bool misound_saved = false;
    uint32_t misound_prev = 0;
    uint64_t sync_count = 0;
    int64_t updated_at = 0;
};

std::string json_escape(const std::string &s) {
    std::string out;
    for (char c : s) {
        if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
        else if (c == '\n') out += "\\n";
        else out.push_back(c);
    }
    return out;
}

std::string format_status_json(const DaemonState &st) {
    char buf[1536];
    snprintf(buf, sizeof(buf),
             "{\n"
             "  \"phase\": \"%s\",\n"
             "  \"enabled\": %s,\n"
             "  \"dolby_active\": %s,\n"
             "  \"route\": \"%s\",\n"
             "  \"acdb_ok\": %s,\n"
             "  \"speaker_channels\": %d,\n"
             "  \"ll_devpp\": \"%s\",\n"
             "  \"has_ull\": %s,\n"
             "  \"dms_online\": %s,\n"
             "  \"pal_online\": %s,\n"
             "  \"hal_pid\": %d,\n"
             "  \"hal_hook_ready\": %s,\n"
             "  \"hal_selector\": \"0x%x\",\n"
             "  \"hal_hits\": %llu,\n"
             "  \"param_count\": %u,\n"
             "  \"last_updated_params\": %u,\n"
             "  \"tuning_hash\": \"%016llx\",\n"
             "  \"applied_hash\": \"%016llx\",\n"
             "  \"active_streams\": \"%s\",\n"
             "  \"vol_db\": %.2f,\n"
             "  \"vol_q12_4\": %d,\n"
             "  \"sync_count\": %llu,\n"
             "  \"request_prop\": \"%s\",\n"
             "  \"last_error\": \"%s\",\n"
             "  \"updated_at\": %lld\n"
             "}\n",
             json_escape(st.phase).c_str(),
             st.enabled ? "true" : "false",
             st.dolby_active ? "true" : "false",
             json_escape(st.route).c_str(),
             st.acdb_ok ? "true" : "false",
             g_dc.speaker_channels,
             json_escape(g_dc.ll_devpp).c_str(),
             g_dc.has_ull ? "true" : "false",
             st.dms_online ? "true" : "false",
             st.pal_online ? "true" : "false",
             st.hal_pid,
             (st.hal.hook_ready == 1 && st.hal.pid == st.hal_pid && st.hal_pid > 0) ? "true" : "false",
             st.hal.selector,
             static_cast<unsigned long long>(st.hal.hits),
             st.param_count,
             st.last_updated_params,
             static_cast<unsigned long long>(st.tuning_hash),
             static_cast<unsigned long long>(st.applied_hash),
             json_escape(st.active_streams).c_str(),
             st.vol_db,
             st.vol_q12_4,
             static_cast<unsigned long long>(st.sync_count),
             json_escape(get_prop_str(kRequestProp)).c_str(),
             json_escape(st.last_error).c_str(),
             static_cast<long long>(st.updated_at));
    return buf;
}

void publish_status(DaemonState &st) {
    st.updated_at = static_cast<int64_t>(time(nullptr));
    mkdir(kRunDir, 0755);
    write_file_atomic(kStatusFile, kStatusTmp, format_status_json(st), 0644);
}

void restore_dolby_off(DaemonState &st) {
    AIBinder *pal = get_service_binder(kPalService, kPalDesc);
    if (pal) {
        std::vector<int32_t> streams = {kPalStreamLowLatency};
        if (g_dc.has_ull) streams.push_back(kPalStreamUltraLowLatency);
        for (int32_t stype : streams) {
            std::vector<uint32_t> cur;
            if (pal_get_u32_array(pal, stype, kTagDolby, kPidDolbyEnable, 1, &cur) && cur[0] != 0) {
                uint32_t zero = 0;
                pal_set_u32_array(pal, stype, kTagDolby, kPidDolbyEnable, &zero, 1);
            }
        }
        if (st.misound_saved) {
            pal_set_u32_array(pal, kPalStreamLowLatency, kTagMiSound, kPidMiSoundEnable, &st.misound_prev, 1);
            st.misound_saved = false;
        }
        AIBinder_decStrong(pal);
    }
    st.applied_hash = 0;
    st.applied_hash_ll = 0;
    st.applied_hash_ull = 0;
    st.active_streams = "none";
    st.last_updated_params = 0;
}

bool sync_stream(AIBinder *pal, int32_t stream_type, bool disable_misound,
                 const DmsSnapshot &snap, DaemonState &st, bool force_resync,
                 uint64_t &applied_hash_slot, uint32_t *out_updated, bool *out_enable_failed) {
    std::vector<uint32_t> en_val;
    if (!pal_get_u32_array(pal, stream_type, kTagDolby, kPidDolbyEnable, 1, &en_val)) {
        applied_hash_slot = 0;
        return false;
    }

    if (disable_misound) {
        std::vector<uint32_t> mi_val;
        if (pal_get_u32_array(pal, stream_type, kTagMiSound, kPidMiSoundEnable, 1, &mi_val)) {
            if (!st.misound_saved) {
                st.misound_prev = mi_val[0];
                st.misound_saved = true;
            }
            if (mi_val[0] != 0) {
                uint32_t zero = 0;
                pal_set_u32_array(pal, stream_type, kTagMiSound, kPidMiSoundEnable, &zero, 1);
            }
        }
    }

    uint32_t updated = 0;
    bool need_sync = force_resync || (applied_hash_slot != snap.hash) || (en_val[0] == 0);
    if (need_sync) {
        for (const auto &p : snap.params) {
            std::vector<uint32_t> cur;
            bool same = false;
            if (!force_resync && pal_get_u32_array(pal, stream_type, kTagDolby, p.dsp_pid, p.words.size(), &cur)) {
                if (cur == p.words) same = true;
            }
            if (!same) {
                if (pal_set_u32_array(pal, stream_type, kTagDolby, p.dsp_pid, p.words.data(), p.words.size())) {
                    updated++;
                }
            }
        }
    }

    std::vector<uint32_t> cur_vol;
    uint32_t target_vol = static_cast<uint32_t>(st.vol_q12_4);
    if (pal_get_u32_array(pal, stream_type, kTagDolby, kPidDolbyVol, 1, &cur_vol) && cur_vol[0] != target_vol) {
        if (pal_set_u32_array(pal, stream_type, kTagDolby, kPidDolbyVol, &target_vol, 1)) updated++;
    }

    if (en_val[0] != 1u) {
        uint32_t one = 1u;
        if (!pal_set_u32_array(pal, stream_type, kTagDolby, kPidDolbyEnable, &one, 1)) {
            if (out_enable_failed) *out_enable_failed = true;
            return true;
        }
        updated++;
    }

    applied_hash_slot = snap.hash;
    if (out_updated) *out_updated += updated;
    return true;
}

void disable_stream_dolby(AIBinder *pal, int32_t stream_type, bool restore_misound,
                          DaemonState &st, uint64_t &applied_hash_slot) {
    if (applied_hash_slot == 0) return;
    std::vector<uint32_t> cur;
    if (pal_get_u32_array(pal, stream_type, kTagDolby, kPidDolbyEnable, 1, &cur) && cur[0] != 0) {
        uint32_t zero = 0;
        pal_set_u32_array(pal, stream_type, kTagDolby, kPidDolbyEnable, &zero, 1);
    }
    if (restore_misound && st.misound_saved) {
        pal_set_u32_array(pal, kPalStreamLowLatency, kTagMiSound, kPidMiSoundEnable, &st.misound_prev, 1);
        st.misound_saved = false;
    }
    applied_hash_slot = 0;
}

void reconcile_tick(DaemonState &st, bool force_resync) {
    st.last_error.clear();
    g_dc = load_device_conf();
    set_prop_if_changed(kLlDevppProp, g_dc.ll_devpp);
    set_prop_if_changed(kHasUllProp, g_dc.has_ull ? "1" : "0");
    st.enabled = is_enabled();
    st.dolby_active = is_dolby_implementer(force_resync);
    FlingerState fs;
    st.route = detect_route_policy_aware(&fs);
    st.acdb_ok = acdb_matches_module(force_resync);
    st.hal_pid = get_hal_pid();
    st.hal = read_hal_state();
    st.vol_db = 0.0f;
    get_speaker_dolby_vol(&st.vol_q12_4, &st.vol_db);

    if (!st.enabled) {
        restore_dolby_off(st);
        set_request_prop("off");
        st.phase = "disabled";
        publish_status(st);
        return;
    }

    if (!st.acdb_ok) {
        set_request_prop("off");
        st.phase = "error";
        st.last_error = "acdb_mismatch_or_missing";
        publish_status(st);
        return;
    }

    if (!st.dolby_active) {
        restore_dolby_off(st);
        set_request_prop("off");
        st.phase = "dolby_inactive";
        publish_status(st);
        return;
    }

    if (st.route == "other") {
        restore_dolby_off(st);
        set_request_prop("off");
        st.phase = "non_speaker";
        publish_status(st);
        return;
    }

    /* Request HAL to select MiDolbyFast (0x7f11/0x7f12) for speaker PAL1 queries. */
    set_request_prop("dolby");

    /* Only enable Dolby when an active media/game track is present and no ring/alarm/call is active. */
    bool allow_ll = fs.ll_media && !fs.ll_ring_or_call;
    bool allow_ull = g_dc.has_ull && fs.ull_media && !fs.ull_ring_or_call;
    if (!allow_ll && !allow_ull) {
        if (st.applied_hash_ll != 0 || st.applied_hash_ull != 0) {
            restore_dolby_off(st);
        }
        st.active_streams = "none";
        st.applied_hash = 0;
        st.last_updated_params = 0;
        st.phase = (fs.ll_ring_or_call || fs.ll_non_media_active ||
                    fs.ull_ring_or_call || fs.ull_non_media_active)
                       ? "non_media_bypass"
                       : "waiting_stream";
        publish_status(st);
        return;
    }

    /* Pull live Dolby tuning from IDms/default. */
    DmsSnapshot snap = query_dms_snapshot();
    st.dms_online = snap.ok;
    if (!snap.ok) {
        st.phase = "error";
        st.last_error = snap.error;
        publish_status(st);
        return;
    }
    st.param_count = static_cast<uint32_t>(snap.params.size());
    st.tuning_hash = snap.hash;

    /* Connect to IPAL and check if speaker FAST Dolby graph is currently open. */
    AIBinder *pal = get_service_binder(kPalService, kPalDesc);
    if (!pal) {
        st.pal_online = false;
        st.phase = "error";
        st.last_error = "pal_unavailable";
        publish_status(st);
        return;
    }
    st.pal_online = true;

    uint32_t total_updated = 0;
    bool enable_failed = false;
    bool ll_active = false;
    if (allow_ll) {
        ll_active = sync_stream(pal, kPalStreamLowLatency, true, snap, st, force_resync,
                                st.applied_hash_ll, &total_updated, &enable_failed);
    } else {
        disable_stream_dolby(pal, kPalStreamLowLatency, true, st, st.applied_hash_ll);
    }
    bool ull_active = false;
    if (allow_ull) {
        ull_active = sync_stream(pal, kPalStreamUltraLowLatency, false, snap, st, force_resync,
                                 st.applied_hash_ull, &total_updated, &enable_failed);
    } else if (g_dc.has_ull) {
        disable_stream_dolby(pal, kPalStreamUltraLowLatency, false, st, st.applied_hash_ull);
    }
    AIBinder_decStrong(pal);

    if (!ll_active && !ull_active) {
        st.active_streams = "none";
        st.applied_hash = 0;
        st.phase = "waiting_stream";
        publish_status(st);
        return;
    }

    st.active_streams = (ll_active && ull_active) ? "ll+ull" : (ll_active ? "ll" : "ull");
    if (enable_failed) {
        st.phase = "error";
        st.last_error = "pal_enable_failed";
        publish_status(st);
        return;
    }

    st.applied_hash = snap.hash;
    st.last_updated_params = total_updated;
    if (total_updated > 0) st.sync_count++;
    st.phase = "synced";
    publish_status(st);
}

int cmd_daemon() {
    mkdir(kRunDir, 0755);
    mkdir(kCfgDir, 0755);
    int lock_fd = open(kLockFile, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lock_fd < 0 || flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        fprintf(stderr, "fastdolbyd: daemon already running\n");
        return 0;
    }
    char pid_buf[32];
    int plen = snprintf(pid_buf, sizeof(pid_buf), "%d\n", static_cast<int>(getpid()));
    write_file_atomic(kPidFile, (std::string(kPidFile) + ".tmp").c_str(),
                      std::string(pid_buf, static_cast<size_t>(plen)), 0644);

    signal(SIGTERM, handle_signal);
    signal(SIGINT, handle_signal);
    signal(SIGUSR1, handle_signal);

    DaemonState st;
    LOGI("fastdolbyd daemon started (pid=%d)", static_cast<int>(getpid()));
    bool force = true;
    while (!g_stop) {
        if (g_resync) {
            g_resync = 0;
            force = true;
        }
        reconcile_tick(st, force);
        force = false;
        for (int i = 0; i < 20 && !g_stop && !g_resync; i++) {
            usleep(100 * 1000);
        }
    }

    restore_dolby_off(st);
    set_request_prop("off");
    st.phase = "stopped";
    publish_status(st);
    unlink(kPidFile);
    close(lock_fd);
    return 0;
}

void signal_daemon() {
    std::string pid_s = read_text_file(kPidFile);
    if (pid_s.empty()) return;
    int pid = atoi(pid_s.c_str());
    if (pid > 1) kill(pid, SIGUSR1);
}

int cmd_probe_dms() {
    DmsSnapshot snap = query_dms_snapshot();
    int32_t q12_4 = 0;
    float db = 0.0f;
    bool vol_ok = get_speaker_dolby_vol(&q12_4, &db);
    std::string route = detect_route_policy_aware();
    AIBinder *pal = get_service_binder(kPalService, kPalDesc);
    bool pal_ok = (pal != nullptr);
    if (pal) AIBinder_decStrong(pal);

    printf("{\n"
           "  \"dms_ok\": %s,\n"
           "  \"dms_error\": \"%s\",\n"
           "  \"raw_bytes\": %u,\n"
           "  \"num_groups\": %d,\n"
           "  \"raw_param_count\": %zu,\n"
           "  \"mapped_param_count\": %zu,\n"
           "  \"tuning_hash\": \"%016llx\",\n"
           "  \"pal_online\": %s,\n"
           "  \"route\": \"%s\",\n"
           "  \"vol_ok\": %s,\n"
           "  \"vol_db\": %.2f,\n"
           "  \"vol_q12_4\": %d,\n"
           "  \"dolby_implementer\": %s,\n"
           "  \"hal_pid\": %d\n"
           "}\n",
           snap.ok ? "true" : "false",
           json_escape(snap.error).c_str(),
           snap.raw_bytes,
           snap.num_groups,
           snap.raw_param_count,
           snap.params.size(),
           static_cast<unsigned long long>(snap.hash),
           pal_ok ? "true" : "false",
           json_escape(route).c_str(),
           vol_ok ? "true" : "false",
           db,
           q12_4,
           is_dolby_implementer(true) ? "true" : "false",
           get_hal_pid());
    return snap.ok ? 0 : 1;
}

std::string compact_json_oneline(const std::string &src) {
    std::string out;
    out.reserve(src.size() + 1);
    bool in_str = false;
    bool escape = false;
    for (char c : src) {
        if (in_str) {
            if (escape) {
                out.push_back(c);
                escape = false;
            } else if (c == '\\') {
                out.push_back(c);
                escape = true;
            } else if (c == '"') {
                out.push_back(c);
                in_str = false;
            } else if (c == '\n' || c == '\r') {
                out += "\\n";
            } else {
                out.push_back(c);
            }
        } else {
            if (c == '"') {
                out.push_back(c);
                in_str = true;
            } else if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
                out.push_back(c);
            }
        }
    }
    out.push_back('\n');
    return out;
}

int cmd_status(bool oneline) {
    std::string out = read_text_file(kStatusFile);
    if (out.empty()) {
        g_dc = load_device_conf();
        DaemonState st;
        st.enabled = is_enabled();
        st.dolby_active = is_dolby_implementer(true);
        st.route = detect_route_policy_aware();
        st.acdb_ok = acdb_matches_module(true);
        st.hal_pid = get_hal_pid();
        st.hal = read_hal_state();
        st.phase = st.enabled ? "daemon_not_running" : "disabled";
        get_speaker_dolby_vol(&st.vol_q12_4, &st.vol_db);
        out = format_status_json(st);
    }
    if (oneline) {
        out = compact_json_oneline(out);
    }
    printf("%s", out.c_str());
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    bool oneline = false;
    const char *cmd = nullptr;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--oneline") == 0) {
            oneline = true;
        } else if (!cmd) {
            cmd = argv[i];
        } else {
            fprintf(stderr, "Unexpected argument: %s\n", argv[i]);
            return 2;
        }
    }
    if (!cmd) {
        fprintf(stderr, "Usage: %s <daemon|probe-dms|status|enable|disable|resync> [--oneline]\n", argv[0]);
        return 2;
    }
    if (strcmp(cmd, "daemon") == 0) return cmd_daemon();
    if (strcmp(cmd, "probe-dms") == 0) return cmd_probe_dms();
    if (strcmp(cmd, "status") == 0) return cmd_status(oneline);
    if (strcmp(cmd, "enable") == 0) {
        if (!write_enabled(true)) return 1;
        signal_daemon();
        usleep(400 * 1000);
        return cmd_status(oneline);
    }
    if (strcmp(cmd, "disable") == 0) {
        if (!write_enabled(false)) return 1;
        signal_daemon();
        usleep(400 * 1000);
        return cmd_status(oneline);
    }
    if (strcmp(cmd, "resync") == 0) {
        signal_daemon();
        usleep(500 * 1000);
        return cmd_status(oneline);
    }
    fprintf(stderr, "Unknown command: %s\n", cmd);
    return 2;
}
