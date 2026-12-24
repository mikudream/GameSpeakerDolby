#!/system/bin/sh
SKIPUNZIP=1

ui_print "- Running GameSpeakerDolby preflight checks..."

# 1. Architecture & device check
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
ui_print "- Device: ${MODEL:-unknown} (${DEV:-unknown})"
[ "$DEV" = "myron" ] || abort "This module requires myron (Redmi K90 Pro Max); detected: ${DEV:-unknown}."

# 2. Zygisk Next & resetprop check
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
    abort "Missing resetprop (required to control vendor.audio.fastdolby.request)."
fi
ui_print "- Env: arm64, Zygisk Next versionCode=$ZN_VC, resetprop=OK"

# 3. Qualcomm AudioReach HAL & symbol check
HAL_BIN=/vendor/bin/hw/audiohalservice.qti
GSL_SO=/vendor/lib64/libar-gsl.so
ACDB_SO=/vendor/lib64/libar-acdb.so
PAL_SO=/vendor/lib64/libar-pal.so
STOCK_ACDB=/odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb

[ -x "$HAL_BIN" ] || abort "Missing executable $HAL_BIN"
[ -r "$GSL_SO" ] || abort "Missing $GSL_SO"
[ -r "$ACDB_SO" ] || abort "Missing $ACDB_SO"
[ -r "$PAL_SO" ] || abort "Missing $PAL_SO"
[ -r "$STOCK_ACDB" ] || abort "Missing $STOCK_ACDB"

grep -q 'acdb_ioctl' "$GSL_SO" 2>/dev/null || abort "Symbol acdb_ioctl not found in $GSL_SO"
grep -q 'acdb_ioctl' "$ACDB_SO" 2>/dev/null || abort "Symbol acdb_ioctl not found in $ACDB_SO"
ui_print "- HAL/AR libs: AudioReach & acdb_ioctl hook target verified"

# 4. Extract, patch ACDB, and self-verify patched ACDB (both LL 4-key & ULL 3-key)
ui_print "- Extracting GameSpeakerDolby"
unzip -o "$ZIPFILE" -d "$MODPATH" >&2 || abort "Failed to extract module."
chmod 0755 "$MODPATH/bin/acdb_fast_patcher" "$MODPATH/bin/fastdolbyd"

mkdir -p "$MODPATH/odm/etc/acdbdata/Mi"
OUT_ACDB="$MODPATH/odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb"
ui_print "- Patching Mi_acdb_cal.acdb (speaker LL + ULL MiDolbyFast)"
"$MODPATH/bin/acdb_fast_patcher" patch "$STOCK_ACDB" "$OUT_ACDB" ||
    abort "Failed to patch Mi_acdb_cal.acdb"

ACDB_STATE=$("$MODPATH/bin/acdb_fast_patcher" check "$OUT_ACDB" 2>&1)
[ "$ACDB_STATE" = "patched" ] ||
    abort "Patched ACDB self-check failed (state=${ACDB_STATE:-empty})."
ui_print "- ACDB self-check: patched (LL 4-key + ULL 3-key OK)"

# 5. Live runtime usability probe (IDms / IPAL / volume / Dolby switch)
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
        abort "Dolby DMS probe failed (dms_ok=${DMS_OK:-?}, err=${DMS_ERR:-unknown}). Is Dolby Atmos present on this ROM?"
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
        ui_print "! Warning: Dolby Atmos is currently OFF; enable Dolby Atmos in system Sound settings after reboot."
    fi
    if [ "${HAL_PID:-0}" = "0" ] || [ -z "$HAL_PID" ]; then
        ui_print "! Warning: audiohalservice.qti is not running right now (HAL_PID=${HAL_PID:-0})."
    fi
    ui_print "- Live probe: DMS=OK (${DMS_N:-0} params), PAL=OK, Volume=$VOL_TAG, Dolby=$DLB_TAG, HAL_PID=${HAL_PID:-0}"
else
    ui_print "! Warning: device not booted; skipped live IDms/IPAL probe (static checks passed)."
fi

# 6. Module conflict & coexistence scan (non-fatal)
TUNING_FOUND=""
for TD in /data/adb/modules/*; do
    [ -d "$TD" ] || continue
    ID="${TD##*/}"
    [ "$ID" = "GameSpeakerDolby" ] && continue
    [ -f "$TD/disable" ] && continue
    [ -f "$TD/remove" ] && continue
    TNAME=$(sed -n 's/^name=//p' "$TD/module.prop" 2>/dev/null | head -n 1)
    [ -z "$TNAME" ] && TNAME="$ID"

    # Warn if legacy speaker_fast_dolby is still installed
    if [ "$ID" = "speaker_fast_dolby" ]; then
        ui_print "! Warning: legacy module speaker_fast_dolby detected — remove it to avoid conflict!"
    fi

    # Check competing Mi_acdb_cal.acdb mount
    if find "$TD" -maxdepth 6 -type f -name 'Mi_acdb_cal.acdb' 2>/dev/null | grep -q .; then
        ui_print "! Warning: competing ACDB module detected: $TNAME ($ID) — mount conflict risk!"
    fi

    # Check compatible third-party DAX/Dolby tuning modules
    if find "$TD" -maxdepth 6 -type f \( -name 'dax-*.xml' -o -name 'dax_default*' \) 2>/dev/null | grep -q .; then
        if [ -z "$TUNING_FOUND" ]; then
            TUNING_FOUND="$TNAME ($ID)"
        else
            TUNING_FOUND="$TUNING_FOUND, $TNAME ($ID)"
        fi
    fi

    # Check HyperAudio coexistence reminder
    if [ "$ID" = "hyperaudio" ]; then
        ui_print "! Tip: HyperAudio detected — avoid adding speaker games to its sound/FAST-strip or MMAP-unlock lists."
    fi
done

if [ -n "$TUNING_FOUND" ]; then
    ui_print "- Tuning source: will mirror active Dolby tuning ($TUNING_FOUND)"
else
    ui_print "- Tuning source: no third-party DAX module found; will mirror stock system Dolby tuning"
fi

# 7. Persistent config, permissions, and SELinux contexts
mkdir -p /data/adb/GameSpeakerDolby
[ -f /data/adb/GameSpeakerDolby/enabled ] || printf '1\n' > /data/adb/GameSpeakerDolby/enabled

chown -R 0:0 "$MODPATH"
find "$MODPATH" -type d -exec chmod 0755 {} +
find "$MODPATH" -type f -exec chmod 0644 {} +
set_perm "$MODPATH/bin/acdb_fast_patcher" 0 0 0755
set_perm "$MODPATH/bin/fastdolbyd" 0 0 0755
for s in "$MODPATH"/*.sh; do
    [ -f "$s" ] && set_perm "$s" 0 0 0755
done
chcon -R u:object_r:system_file:s0 "$MODPATH/zn" "$MODPATH/bin" 2>/dev/null || :
chcon u:object_r:vendor_configs_file:s0 "$OUT_ACDB" 2>/dev/null || :

ui_print "- [OK] Preflight passed — reboot to activate."
