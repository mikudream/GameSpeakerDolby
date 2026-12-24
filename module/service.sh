#!/system/bin/sh
MODDIR=${0%/*}
[ ! -e "$MODDIR/disable" ] && [ ! -e "$MODDIR/remove" ] || exit 0

mkdir -p -m 0755 /dev/.GameSpeakerDolby
mkdir -p -m 0755 /data/adb/GameSpeakerDolby

count=0
while [ "$(getprop sys.boot_completed)" != "1" ] && [ "$count" -lt 120 ]; do
    sleep 1
    count=$((count + 1))
done
sleep 2

[ ! -e "$MODDIR/disable" ] && [ ! -e "$MODDIR/remove" ] || exit 0
[ -x "$MODDIR/bin/fastdolbyd" ] || exit 1

nohup "$MODDIR/bin/fastdolbyd" daemon >/dev/null 2>&1 &
exit 0
