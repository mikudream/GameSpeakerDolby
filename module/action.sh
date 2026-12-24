#!/system/bin/sh
MODDIR=${0%/*}
BIN="$MODDIR/bin/fastdolbyd"
[ -x "$BIN" ] || { echo "fastdolbyd missing"; exit 1; }

CUR="1"
[ -r /data/adb/GameSpeakerDolby/enabled ] && CUR=$(cat /data/adb/GameSpeakerDolby/enabled 2>/dev/null)

if [ "$CUR" = "0" ]; then
    echo "Enabling GameSpeakerDolby..."
    "$BIN" enable
else
    echo "Disabling GameSpeakerDolby..."
    "$BIN" disable
fi
