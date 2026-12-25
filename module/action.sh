#!/system/bin/sh
MODDIR=${0%/*}
BIN="$MODDIR/bin/fastdolbyd"
[ -x "$BIN" ] || { echo "fastdolbyd 缺失"; exit 1; }

CUR="1"
[ -r /data/adb/GameSpeakerDolby/enabled ] && CUR=$(cat /data/adb/GameSpeakerDolby/enabled 2>/dev/null)

if [ "$CUR" = "0" ]; then
    echo "正在启用游戏外放杜比..."
    "$BIN" enable
else
    echo "正在停用游戏外放杜比..."
    "$BIN" disable
fi
