#!/system/bin/sh
if [ -r /dev/.GameSpeakerDolby/daemon.pid ]; then
    PID=$(cat /dev/.GameSpeakerDolby/daemon.pid 2>/dev/null)
    [ -n "$PID" ] && kill -TERM "$PID" 2>/dev/null || :
fi

RP=/data/adb/ksu/bin/resetprop
[ -x "$RP" ] || RP=resetprop
"$RP" -n vendor.audio.fastdolby.request off >/dev/null 2>&1 || :

rm -rf /data/adb/GameSpeakerDolby /dev/.GameSpeakerDolby
exit 0
