#!/system/bin/sh
if [ -r /dev/.GameSpeakerDolby/daemon.pid ]; then
    PID=$(cat /dev/.GameSpeakerDolby/daemon.pid 2>/dev/null)
    [ -n "$PID" ] && kill -TERM "$PID" 2>/dev/null || :
fi

RP=resetprop
for p in /data/adb/ksu/bin/resetprop /data/adb/ap/bin/resetprop; do
    if [ -x "$p" ]; then
        RP="$p"
        break
    fi
done
"$RP" -n vendor.audio.fastdolby.request off >/dev/null 2>&1 || :
"$RP" -n vendor.audio.fastdolby.ll_devpp 0xac000100 >/dev/null 2>&1 || :
"$RP" -n vendor.audio.fastdolby.has_ull 0 >/dev/null 2>&1 || :

rm -rf /data/adb/GameSpeakerDolby /dev/.GameSpeakerDolby
exit 0
