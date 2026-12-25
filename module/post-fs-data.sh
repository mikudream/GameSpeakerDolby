#!/system/bin/sh
MODDIR=${0%/*}
[ ! -e "$MODDIR/disable" ] && [ ! -e "$MODDIR/remove" ] || exit 0

CONF_DIR=/data/adb/GameSpeakerDolby
CONF="$CONF_DIR/device.conf"
mkdir -p -m 0755 /dev/.GameSpeakerDolby
mkdir -p -m 0755 "$CONF_DIR"

conf_get() { sed -n "s/^$1=//p" "$CONF" 2>/dev/null | head -n 1; }

LL_DEVPP=$(conf_get ll_devpp)
case "$LL_DEVPP" in
    0[xX][aA][cC][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F]) ;;
    *) LL_DEVPP=0xac000100 ;;
esac

HAS_ULL=$(conf_get has_ull)
case "$HAS_ULL" in
    0|1) ;;
    *) HAS_ULL=1 ;;
esac

sh "$MODDIR/mount_acdb.sh" post-fs-data

RP=resetprop
for p in /data/adb/ksu/bin/resetprop /data/adb/ap/bin/resetprop; do
    if [ -x "$p" ]; then
        RP="$p"
        break
    fi
done

"$RP" -n vendor.audio.fastdolby.ll_devpp "$LL_DEVPP" >/dev/null 2>&1 || :
"$RP" -n vendor.audio.fastdolby.has_ull "$HAS_ULL" >/dev/null 2>&1 || :

REQ=dolby
if [ -r "$CONF_DIR/enabled" ] && [ "$(cat "$CONF_DIR/enabled" 2>/dev/null)" = "0" ]; then
    REQ=off
fi
"$RP" -n vendor.audio.fastdolby.request "$REQ" >/dev/null 2>&1 || :
exit 0
