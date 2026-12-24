#!/system/bin/sh
MODDIR=${0%/*}
[ ! -e "$MODDIR/disable" ] && [ ! -e "$MODDIR/remove" ] || exit 0

CONF_DIR=/data/adb/GameSpeakerDolby
CONF="$CONF_DIR/device.conf"
mkdir -p -m 0755 /dev/.GameSpeakerDolby
mkdir -p -m 0755 "$CONF_DIR"

conf_get() { sed -n "s/^$1=//p" "$CONF" 2>/dev/null | head -n 1; }

ACDB_REL=$(conf_get acdb_rel)
case "$ACDB_REL" in
    ''|/*|*..*) ACDB_REL=odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb ;;
esac
case "$ACDB_REL" in
    vendor/*) ACDB_MOD="$MODDIR/system/$ACDB_REL" ;;
    *) ACDB_MOD="$MODDIR/$ACDB_REL" ;;
esac
LL_DEVPP=$(conf_get ll_devpp)
case "$LL_DEVPP" in
    0x[aA][cC]??????) ;;
    *) LL_DEVPP=0xac000100 ;;
esac

chcon u:object_r:vendor_configs_file:s0 "$ACDB_MOD" 2>/dev/null || :

RP=/data/adb/ksu/bin/resetprop
[ -x "$RP" ] || RP=resetprop

"$RP" -n vendor.audio.fastdolby.ll_devpp "$LL_DEVPP" >/dev/null 2>&1 || :

REQ=dolby
if [ -r "$CONF_DIR/enabled" ] && [ "$(cat "$CONF_DIR/enabled" 2>/dev/null)" = "0" ]; then
    REQ=off
fi
"$RP" -n vendor.audio.fastdolby.request "$REQ" >/dev/null 2>&1 || :
exit 0
