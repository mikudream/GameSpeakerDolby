#!/system/bin/sh
SKIPUNZIP=1

# Dry-run support: GSD_CONF_DIR redirects persistent config (used by offline tests).
CONF_DIR="${GSD_CONF_DIR:-/data/adb/GameSpeakerDolby}"

ui_print "- Running GameSpeakerDolby capability checks..."

# 1. Architecture
ARCH_VAL="${ARCH:-}"
if [ -z "$ARCH_VAL" ]; then
    case "$(uname -m 2>/dev/null)" in
        aarch64|arm64) ARCH_VAL=arm64 ;;
        *) ARCH_VAL="$(uname -m 2>/dev/null)" ;;
    esac
fi
[ "$ARCH_VAL" = "arm64" ] || abort "Unsupported architecture: ${ARCH_VAL:-unknown} (requires arm64)."

DEV=$(getprop ro.product.device)
MODEL=$(getprop ro.product.model)
ui_print "- Device: ${MODEL:-unknown} (${DEV:-unknown}), capability-based detection"

# 2. Zygisk Next & resetprop
ZN_DIR=/data/adb/modules/zygisksu
ZN_UPD=/data/adb/modules_update/zygisksu
[ ! -e "$ZN_DIR/disable" ] && [ ! -e "$ZN_DIR/remove" ] &&
    [ ! -e "$ZN_UPD/disable" ] && [ ! -e "$ZN_UPD/remove" ] ||
    abort "Zygisk Next is disabled or pending removal. Enable Zygisk Next (Native API 4) first."

ZN_PROP="$ZN_DIR/module.prop"
[ -r "$ZN_UPD/module.prop" ] && ZN_PROP="$ZN_UPD/module.prop"
[ -r "$ZN_PROP" ] || abort "Requires Zygisk Next (Native API 4, versionCode >= 864)."
ZN_VC=$(sed -n 's/^versionCode=//p' "$ZN_PROP" 2>/dev/null | head -n 1)
case "$ZN_VC" in ''|*[!0-9]*) abort "Cannot read Zygisk Next versionCode." ;; esac
[ "$ZN_VC" -ge 864 ] || abort "Zygisk Next Native API 4 (versionCode >= 864) is required (got $ZN_VC)."

if [ ! -x /data/adb/ksu/bin/resetprop ] && ! command -v resetprop >/dev/null 2>&1; then
    abort "Missing resetprop (required to control vendor.audio.fastdolby.* props)."
fi
ui_print "- Env: arm64, Zygisk Next versionCode=$ZN_VC, resetprop=OK"

# 3. Qualcomm AudioReach HAL & hook symbol
HAL_BIN=/vendor/bin/hw/audiohalservice.qti
GSL_SO=/vendor/lib64/libar-gsl.so
ACDB_SO=/vendor/lib64/libar-acdb.so
PAL_SO=/vendor/lib64/libar-pal.so

[ -x "$HAL_BIN" ] || abort "Not a Qualcomm AudioReach device: missing $HAL_BIN"
[ -r "$GSL_SO" ] || abort "Not a Qualcomm AudioReach device: missing $GSL_SO"
[ -r "$ACDB_SO" ] || abort "Not a Qualcomm AudioReach device: missing $ACDB_SO"
[ -r "$PAL_SO" ] || abort "Not a Qualcomm AudioReach device: missing $PAL_SO"
grep -q 'acdb_ioctl' "$GSL_SO" 2>/dev/null || abort "Symbol acdb_ioctl not found in $GSL_SO"
grep -q 'acdb_ioctl' "$ACDB_SO" 2>/dev/null || abort "Symbol acdb_ioctl not found in $ACDB_SO"
ui_print "- HAL/AR libs: AudioReach & acdb_ioctl hook target verified"

# 4. Extract binaries (needed for ACDB capability inspection)
ui_print "- Extracting GameSpeakerDolby"
unzip -o "$ZIPFILE" -d "$MODPATH" >&2 || abort "Failed to extract module."
PATCHER="$MODPATH/bin/acdb_fast_patcher"
chmod 0755 "$PATCHER" "$MODPATH/bin/fastdolbyd"

# 5. Discover a speaker ACDB that carries Dolby DAP + MFC (capability scan)
kv() { printf '%s\n' "$INSPECT" | sed -n "s/^$1=//p" | head -n 1; }

STOCK_ACDB=""
INSPECT=""
CANDS="/odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb"
for d in /odm/etc/acdbdata /vendor/etc/acdbdata; do
    [ -d "$d" ] || continue
    CANDS="$CANDS $(find "$d" -maxdepth 3 -type f -name '*.acdb' 2>/dev/null | sort | tr '\n' ' ')"
done
SEEN=" "
for f in $CANDS; do
    [ -r "$f" ] || continue
    case "$SEEN" in *" $f "*) continue ;; esac
    SEEN="$SEEN$f "
    OUT=$("$PATCHER" inspect "$f" 2>/dev/null)
    RC=$?
    if [ "$RC" = "0" ]; then
        STOCK_ACDB="$f"
        INSPECT="$OUT"
        break
    fi
done
[ -n "$STOCK_ACDB" ] ||
    abort "No speaker ACDB with Dolby DAP (0x100108DB) + MFC found under /odm or /vendor acdbdata. Device unsupported."

ACDB_REL="${STOCK_ACDB#/}"
case "$ACDB_REL" in
    odm/*) OUT_ACDB="$MODPATH/$ACDB_REL" ;;
    vendor/*) OUT_ACDB="$MODPATH/system/$ACDB_REL" ;;
    *) abort "Unsupported ACDB location: $STOCK_ACDB" ;;
esac

SPK_CH=$(kv speaker_channels)
SPK_SR=$(kv speaker_sr)
SPK_BITS=$(kv speaker_bits)
POST_IN=$(kv post_mfc_in_ch)
LL_DEVPP=$(kv ll_devpp)
LL_N=$(kv ll_instances)
ULL_N=$(kv ull_instances)
MATRIX=$(kv matrix_2to4)
case "$SPK_CH" in 1|2|3|4) ;; *) abort "Invalid speaker channel count from ACDB: ${SPK_CH:-?}" ;; esac
HAS_ULL=0
[ "${ULL_N:-0}" -gt 0 ] 2>/dev/null && HAS_ULL=1

ui_print "- ACDB: $STOCK_ACDB"
ui_print "- Speaker: ${SPK_CH}ch ${SPK_SR}Hz/${SPK_BITS}bit, Dolby->MFC in=${POST_IN}ch, 2to4 matrix=${MATRIX}"
ui_print "- Graphs: LL inst=${LL_N} (devpp=${LL_DEVPP}), ULL inst=${ULL_N:-0}"

# 5b. Cross-check speaker channel count against PAL resourcemanager XML (non-fatal).
#     Prefer ODM overrides, then the SoC-platform SKU in /vendor.
PLAT=$(getprop ro.board.platform)
spk_xml_channels() {
    awk '/<out-device>/{ind=1;spk=0;uc=0;ch=""}
        ind&&/<id>PAL_DEVICE_OUT_SPEAKER<\/id>/{spk=1}
        ind&&/<usecase>/{uc=1}
        ind&&spk&&!uc&&ch==""&&/<channels>/{s=$0;gsub(/[^0-9]/,"",s);ch=s}
        /<\/out-device>/{if(spk&&ch!=""){print ch;exit} ind=0}' "$1" 2>/dev/null
}
XML_CH=""
XML_SRC=""
for x in $(find /odm/etc -maxdepth 4 -type f -name 'resourcemanager*.xml' 2>/dev/null | sort) \
         $(find "/vendor/etc/audio/sku_$PLAT" -maxdepth 1 -type f -name 'resourcemanager*.xml' 2>/dev/null | sort); do
    c=$(spk_xml_channels "$x")
    if [ -n "$c" ]; then
        XML_CH="$c"
        XML_SRC="$x"
        break
    fi
done
if [ -z "$XML_CH" ]; then
    ui_print "- Channel cross-check: ACDB=${SPK_CH}ch, XML=n/a"
elif [ "$XML_CH" = "$SPK_CH" ]; then
    ui_print "- Channel cross-check: ACDB=${SPK_CH}ch, XML=${XML_CH}ch (match, ${XML_SRC##*/})"
else
    ui_print "! Warning: ACDB=${SPK_CH}ch but XML=${XML_CH}ch (${XML_SRC##*/}); using ACDB value (DSP-side format)."
fi

# 6. Patch ACDB and self-verify
mkdir -p "${OUT_ACDB%/*}"
ui_print "- Patching ${STOCK_ACDB##*/} (speaker LL$( [ "$HAS_ULL" = 1 ] && printf ' + ULL') FAST Dolby)"
"$PATCHER" patch "$STOCK_ACDB" "$OUT_ACDB" >&2 || abort "Failed to patch $STOCK_ACDB"
ACDB_STATE=$("$PATCHER" check "$OUT_ACDB" 2>&1)
[ "$ACDB_STATE" = "patched" ] ||
    abort "Patched ACDB self-check failed (state=${ACDB_STATE:-empty})."
ui_print "- ACDB self-check: patched"

# 7. Live runtime usability probe (IDms / IPAL / volume / Dolby switch)
if [ "$(getprop sys.boot_completed)" = "1" ]; then
    PROBE=$("$MODPATH/bin/fastdolbyd" probe-dms 2>&1)
    json_val() {
        printf '%s\n' "$PROBE" | sed -n "s/.*\"$1\"[[:space:]]*:[[:space:]]*\"\{0,1\}\([^\",}]*\)\"\{0,1\}.*/\1/p" | head -n 1
    }
    DMS_OK=$(json_val dms_ok)
    DMS_ERR=$(json_val dms_error)
    DMS_N=$(json_val mapped_param_count)
    PAL_OK=$(json_val pal_online)
    VOL_OK=$(json_val vol_ok)
    DLB_ON=$(json_val dolby_implementer)
    HAL_PID=$(json_val hal_pid)

    [ "$DMS_OK" = "true" ] ||
        abort "Dolby DMS probe failed (dms_ok=${DMS_OK:-?}, err=${DMS_ERR:-unknown}). Is Dolby Atmos (DAX3) present on this ROM?"
    [ "$PAL_OK" = "true" ] ||
        abort "Qualcomm IPAL service unavailable (vendor.qti.hardware.pal.IPAL/default)."

    VOL_TAG="OK"
    if [ "$VOL_OK" != "true" ]; then
        VOL_TAG="WARN"
        ui_print "! Warning: volume query unavailable; volume sync may fall back."
    fi
    DLB_TAG="OFF"
    if [ "$DLB_ON" = "true" ]; then
        DLB_TAG="ON"
    else
        ui_print "! Warning: Dolby Atmos is currently OFF; enable it in Sound settings after reboot."
    fi
    if [ "${HAL_PID:-0}" = "0" ] || [ -z "$HAL_PID" ]; then
        ui_print "! Warning: audiohalservice.qti is not running right now (HAL_PID=${HAL_PID:-0})."
    fi
    ui_print "- Live probe: DMS=OK (${DMS_N:-0} params), PAL=OK, Volume=$VOL_TAG, Dolby=$DLB_TAG, HAL_PID=${HAL_PID:-0}"
else
    ui_print "! Warning: device not booted; skipped live IDms/IPAL probe (static checks passed)."
fi

# 8. Module conflict & coexistence scan (non-fatal)
ACDB_BASE="${STOCK_ACDB##*/}"
TUNING_FOUND=""
for TD in /data/adb/modules/*; do
    [ -d "$TD" ] || continue
    ID="${TD##*/}"
    [ "$ID" = "GameSpeakerDolby" ] && continue
    [ -f "$TD/disable" ] && continue
    [ -f "$TD/remove" ] && continue
    TNAME=$(sed -n 's/^name=//p' "$TD/module.prop" 2>/dev/null | head -n 1)
    [ -z "$TNAME" ] && TNAME="$ID"

    if [ "$ID" = "speaker_fast_dolby" ]; then
        ui_print "! Warning: legacy module speaker_fast_dolby detected - remove it to avoid conflict!"
    fi
    if find "$TD" -maxdepth 6 -type f -name "$ACDB_BASE" 2>/dev/null | grep -q .; then
        ui_print "! Warning: competing ACDB module detected: $TNAME ($ID) - mount conflict risk!"
    fi
    if find "$TD" -maxdepth 6 -type f \( -name 'dax-*.xml' -o -name 'dax_default*' \) 2>/dev/null | grep -q .; then
        if [ -z "$TUNING_FOUND" ]; then
            TUNING_FOUND="$TNAME ($ID)"
        else
            TUNING_FOUND="$TUNING_FOUND, $TNAME ($ID)"
        fi
    fi
    if [ "$ID" = "hyperaudio" ]; then
        ui_print "! Tip: HyperAudio detected - avoid adding speaker games to its sound/FAST-strip or MMAP-unlock lists."
    fi
done

if [ -n "$TUNING_FOUND" ]; then
    ui_print "- Tuning source: will mirror active Dolby tuning ($TUNING_FOUND)"
else
    ui_print "- Tuning source: no third-party DAX module found; will mirror stock system Dolby tuning"
fi

# 9. Persistent config (capabilities), permissions, and SELinux contexts
mkdir -p "$CONF_DIR"
[ -f "$CONF_DIR/enabled" ] || printf '1\n' > "$CONF_DIR/enabled"
{
    printf 'acdb_rel=%s\n' "$ACDB_REL"
    printf 'll_devpp=%s\n' "$LL_DEVPP"
    printf 'speaker_channels=%s\n' "$SPK_CH"
    printf 'speaker_sr=%s\n' "$SPK_SR"
    printf 'speaker_bits=%s\n' "$SPK_BITS"
    printf 'has_ull=%s\n' "$HAS_ULL"
    printf 'device=%s\n' "$DEV"
    printf 'model=%s\n' "$MODEL"
} > "$CONF_DIR/device.conf" || abort "Failed to write $CONF_DIR/device.conf"
ui_print "- Saved capabilities to $CONF_DIR/device.conf"

chown -R 0:0 "$MODPATH"
find "$MODPATH" -type d -exec chmod 0755 {} +
find "$MODPATH" -type f -exec chmod 0644 {} +
set_perm "$PATCHER" 0 0 0755
set_perm "$MODPATH/bin/fastdolbyd" 0 0 0755
for s in "$MODPATH"/*.sh; do
    [ -f "$s" ] && set_perm "$s" 0 0 0755
done
chcon -R u:object_r:system_file:s0 "$MODPATH/zn" "$MODPATH/bin" 2>/dev/null || :
chcon u:object_r:vendor_configs_file:s0 "$OUT_ACDB" 2>/dev/null || :

ui_print "- [OK] Capability checks passed (${SPK_CH}ch speaker) - reboot to activate."
