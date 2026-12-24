#!/system/bin/sh
MODDIR=${0%/*}
[ ! -e "$MODDIR/disable" ] && [ ! -e "$MODDIR/remove" ] || exit 0

mkdir -p -m 0755 /dev/.GameSpeakerDolby
mkdir -p -m 0755 /data/adb/GameSpeakerDolby
chcon u:object_r:vendor_configs_file:s0 "$MODDIR/odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb" 2>/dev/null || :

RP=/data/adb/ksu/bin/resetprop
[ -x "$RP" ] || RP=resetprop

REQ=dolby
if [ -r /data/adb/GameSpeakerDolby/enabled ] && [ "$(cat /data/adb/GameSpeakerDolby/enabled 2>/dev/null)" = "0" ]; then
    REQ=off
fi
"$RP" -n vendor.audio.fastdolby.request "$REQ" >/dev/null 2>&1 || :
exit 0
