#!/system/bin/sh
# Self-mount patched ACDB independently of any KernelSU/Magisk metamodule.
# Called from both post-fs-data.sh and post-mount.sh (both run before audiohalservice.qti).

MODDIR=${0%/*}
STAGE="${1:-unknown}"

[ ! -e "$MODDIR/disable" ] && [ ! -e "$MODDIR/remove" ] || exit 0

CONF_DIR=/data/adb/GameSpeakerDolby
CONF="$CONF_DIR/device.conf"
RUN_DIR=/dev/.GameSpeakerDolby
LOG="$RUN_DIR/mount.log"

mkdir -p -m 0755 "$RUN_DIR"
log_msg() {
    printf '[%s][%s] %s\n' "$(date '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo 0)" "$STAGE" "$1" >> "$LOG" 2>/dev/null || :
}

conf_get() { sed -n "s/^$1=//p" "$CONF" 2>/dev/null | head -n 1; }

ACDB_REL=$(conf_get acdb_rel)
case "$ACDB_REL" in
    ''|/*|*..*) ACDB_REL=odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb ;;
esac

ACDB_MOD_REL=$(conf_get acdb_mod)
case "$ACDB_MOD_REL" in
    ''|/*|*..*) ACDB_MOD_REL=acdb/patched.acdb ;;
esac

ACDB_DST="/$ACDB_REL"
ACDB_SRC="$MODDIR/$ACDB_MOD_REL"

# Backward compatibility if upgrading without re-running customize.sh
if [ ! -r "$ACDB_SRC" ]; then
    case "$ACDB_REL" in
        vendor/*) LEGACY_SRC="$MODDIR/system/$ACDB_REL" ;;
        *) LEGACY_SRC="$MODDIR/$ACDB_REL" ;;
    esac
    if [ -r "$LEGACY_SRC" ]; then
        ACDB_SRC="$LEGACY_SRC"
    else
        log_msg "ERROR: source ACDB missing ($ACDB_SRC)"
        exit 1
    fi
fi

if [ ! -e "$ACDB_DST" ]; then
    log_msg "ERROR: target ACDB does not exist ($ACDB_DST)"
    exit 1
fi

files_equal() {
    if command -v cmp >/dev/null 2>&1; then
        cmp -s "$1" "$2" 2>/dev/null
        return $?
    fi
    SZ1=$(wc -c < "$1" 2>/dev/null)
    SZ2=$(wc -c < "$2" 2>/dev/null)
    [ -n "$SZ1" ] && [ "$SZ1" = "$SZ2" ] || return 1
    PATCHER="$MODDIR/bin/acdb_fast_patcher"
    if [ -x "$PATCHER" ]; then
        [ "$("$PATCHER" check "$2" 2>/dev/null)" = "patched" ]
        return $?
    fi
    return 1
}

# Idempotent guard: avoid stacking duplicate bind mounts across stages.
if files_equal "$ACDB_SRC" "$ACDB_DST"; then
    log_msg "OK: already active ($ACDB_DST matches $ACDB_SRC)"
    exit 0
fi

# Mirror target ACDB SELinux context before bind-mounting.
CTX=""
if command -v stat >/dev/null 2>&1; then
    CTX=$(stat -c %C "$ACDB_DST" 2>/dev/null)
fi
case "$CTX" in
    ''|'?'|'*'|*error*)
        CTX=$(ls -Zd "$ACDB_DST" 2>/dev/null | awk '{print $1}')
        ;;
esac
case "$CTX" in
    u:object_r:*:s0*) ;;
    *) CTX="u:object_r:vendor_configs_file:s0" ;;
esac

chown 0:0 "$ACDB_SRC" 2>/dev/null || :
chmod 0644 "$ACDB_SRC" 2>/dev/null || :
chcon "$CTX" "$ACDB_SRC" 2>/dev/null || :

# Ensure mount runs in PID 1's global mount namespace when needed.
USE_NSENTER=0
if command -v nsenter >/dev/null 2>&1 && [ -r /proc/self/ns/mnt ] && [ -r /proc/1/ns/mnt ]; then
    NS_SELF=$(readlink /proc/self/ns/mnt 2>/dev/null)
    NS_INIT=$(readlink /proc/1/ns/mnt 2>/dev/null)
    if [ -n "$NS_SELF" ] && [ -n "$NS_INIT" ] && [ "$NS_SELF" != "$NS_INIT" ]; then
        USE_NSENTER=1
    fi
fi

BB=""
for p in /data/adb/ksu/bin/busybox /data/adb/magisk/busybox /data/adb/ap/bin/busybox; do
    if [ -x "$p" ]; then
        BB="$p"
        break
    fi
done

run_mount() {
    if [ "$USE_NSENTER" = "1" ]; then
        nsenter -t 1 -m -- "$@"
    else
        "$@"
    fi
}

MERR=""
MERR=$(run_mount mount -o bind "$ACDB_SRC" "$ACDB_DST" 2>&1)
MRC=$?
if [ "$MRC" -ne 0 ] && [ -n "$BB" ]; then
    MERR2=$(run_mount "$BB" mount -o bind "$ACDB_SRC" "$ACDB_DST" 2>&1)
    MRC=$?
    MERR="$MERR | busybox: $MERR2"
fi

if [ "$MRC" -ne 0 ]; then
    log_msg "ERROR: bind mount failed (rc=$MRC, nsenter=$USE_NSENTER, ctx=$CTX): $MERR"
    exit "$MRC"
fi

run_mount mount -o remount,ro,bind "$ACDB_DST" >/dev/null 2>&1 || \
    { [ -n "$BB" ] && run_mount "$BB" mount -o remount,ro,bind "$ACDB_DST" >/dev/null 2>&1; } || :

if files_equal "$ACDB_SRC" "$ACDB_DST"; then
    log_msg "OK: mounted ($ACDB_SRC -> $ACDB_DST, ctx=$CTX, nsenter=$USE_NSENTER)"
    exit 0
fi

log_msg "ERROR: post-mount verification failed ($ACDB_SRC -> $ACDB_DST, ctx=$CTX, nsenter=$USE_NSENTER)"
exit 1
