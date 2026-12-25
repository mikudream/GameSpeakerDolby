#!/system/bin/sh
SKIPUNZIP=1

# 测试支持：GSD_CONF_DIR 可重定向持久配置目录（离线测试用）。
CONF_DIR="${GSD_CONF_DIR:-/data/adb/GameSpeakerDolby}"

ui_print "- 正在运行「游戏外放杜比」环境与能力检测..."

# 1. 架构检查
ARCH_VAL="${ARCH:-}"
if [ -z "$ARCH_VAL" ]; then
    case "$(uname -m 2>/dev/null)" in
        aarch64|arm64) ARCH_VAL=arm64 ;;
        *) ARCH_VAL="$(uname -m 2>/dev/null)" ;;
    esac
fi
[ "$ARCH_VAL" = "arm64" ] ||
    abort "安装失败：不支持的 CPU 架构「${ARCH_VAL:-未知}」（本模块仅支持 arm64 / aarch64 设备）。"

DEV=$(getprop ro.product.device)
MODEL=$(getprop ro.product.model)
ui_print "- 当前设备：${MODEL:-未知}（${DEV:-未知}），采用按能力自动检测（不限制机型）"

# 2. Zygisk Next 与 resetprop 检查
ZN_DIR=/data/adb/modules/zygisksu
ZN_UPD=/data/adb/modules_update/zygisksu
[ ! -e "$ZN_DIR/disable" ] && [ ! -e "$ZN_DIR/remove" ] &&
    [ ! -e "$ZN_UPD/disable" ] && [ ! -e "$ZN_UPD/remove" ] ||
    abort "安装失败：检测到 Zygisk Next 已被禁用或标记卸载。请先启用 Zygisk Next（Native API 4）后重试。"

ZN_PROP="$ZN_DIR/module.prop"
[ -r "$ZN_UPD/module.prop" ] && ZN_PROP="$ZN_UPD/module.prop"
[ -r "$ZN_PROP" ] ||
    abort "安装失败：未检测到 Zygisk Next 模块。请先安装 Zygisk Next（要求 Native API 4，versionCode >= 864）。"
ZN_VC=$(sed -n 's/^versionCode=//p' "$ZN_PROP" 2>/dev/null | head -n 1)
case "$ZN_VC" in
    ''|*[!0-9]*)
        abort "安装失败：无法读取 Zygisk Next 的版本号（versionCode），请确认 Zygisk Next 安装完整。"
        ;;
esac
[ "$ZN_VC" -ge 864 ] ||
    abort "安装失败：Zygisk Next 版本过低（当前 versionCode=$ZN_VC），本模块需要 Native API 4（versionCode >= 864）。"

if [ ! -x /data/adb/ksu/bin/resetprop ] && [ ! -x /data/adb/ap/bin/resetprop ] && ! command -v resetprop >/dev/null 2>&1; then
    abort "安装失败：未找到 resetprop 命令（用于动态控制 vendor.audio.fastdolby.* 属性）。"
fi
ui_print "- 基础环境：arm64，Zygisk Next versionCode=$ZN_VC，resetprop 可用"

# 3. 高通 AudioReach HAL 与 Hook 符号检查
HAL_BIN=/vendor/bin/hw/audiohalservice.qti
GSL_SO=/vendor/lib64/libar-gsl.so
ACDB_SO=/vendor/lib64/libar-acdb.so
PAL_SO=/vendor/lib64/libar-pal.so

[ -x "$HAL_BIN" ] ||
    abort "安装失败：未找到高通 AudioReach 音频服务（$HAL_BIN）。本模块仅支持高通 AudioReach 平台（不支持联发科/麒麟/Exynos/老 QDSP6）。"
[ -r "$GSL_SO" ] ||
    abort "安装失败：缺少高通 AudioReach 运行库 $GSL_SO，当前系统架构不受支持。"
[ -r "$ACDB_SO" ] ||
    abort "安装失败：缺少高通 AudioReach 运行库 $ACDB_SO，当前系统架构不受支持。"
[ -r "$PAL_SO" ] ||
    abort "安装失败：缺少高通 AudioReach 运行库 $PAL_SO，当前系统架构不受支持。"
grep -a -q 'acdb_ioctl' "$GSL_SO" 2>/dev/null ||
    abort "安装失败：在 $GSL_SO 中未找到 acdb_ioctl 符号，无法安装 HAL Hook。"
grep -a -q 'acdb_ioctl' "$ACDB_SO" 2>/dev/null ||
    abort "安装失败：在 $ACDB_SO 中未找到 acdb_ioctl 符号，无法安装 HAL Hook。"
ui_print "- 音频栈校验：已确认高通 AudioReach 服务及 acdb_ioctl Hook 目标"

# 4. 解压模块文件（需要先解压以调用 acdb_fast_patcher 进行能力解析）
ui_print "- 正在解压「游戏外放杜比」模块文件..."
unzip -o "$ZIPFILE" -d "$MODPATH" >&2 ||
    abort "安装失败：解压模块压缩包失败，请检查存储空间是否充足或安装包是否损坏。"
PATCHER="$MODPATH/bin/acdb_fast_patcher"
chmod 0755 "$PATCHER" "$MODPATH/bin/fastdolbyd"

# 5. 自动发现包含外放 Dolby DAP + 后级 MFC 的 ACDB 文件
kv() { printf '%s\n' "$INSPECT" | sed -n "s/^$1=//p" | head -n 1; }
kv_from() { printf '%s\n' "$1" | sed -n "s/^$2=//p" | head -n 1; }

translate_inspect_err() {
    case "$1" in
        no_speaker_dolby_dap)    echo "未找到外放杜比 DAP 模块（0x100108DB）" ;;
        no_speaker_ll_graph)     echo "未找到外放低延迟（LL / 0xA100000E）图" ;;
        bad_speaker_ll_group)    echo "外放 LL 图（0xA100000E）结构不符合预期" ;;
        unsupported_ll_topology) echo "外放 LL 快轨图拓扑不是标准 4 子图结构，暂不支持" ;;
        no_speaker_mfc)          echo "未找到杜比后级 MFC（0x07001015）声道配置模块" ;;
        malformed_sgit)       echo "ACDB 的 SGIT 区块格式异常" ;;
        missing_chunk_*)      echo "ACDB 缺少必要区块 ${1#missing_chunk_}" ;;
        invalid)              echo "不是有效的 ACDB 文件" ;;
        ''|none)              echo "未知原因" ;;
        *)                    echo "$1" ;;
    esac
}

STOCK_ACDB=""
INSPECT=""
CAND_LIST="$MODPATH/.acdb_cands"
: > "$CAND_LIST"
printf '%s\n' "/odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb" >> "$CAND_LIST"
for d in /odm/etc/acdbdata /vendor/etc/acdbdata; do
    [ -d "$d" ] || continue
    find "$d" -maxdepth 3 -type f -name '*.acdb' 2>/dev/null | sort >> "$CAND_LIST"
done

SEEN="
"
SCANNED_N=0
REJECT_LOG=""
while IFS= read -r f; do
    [ -n "$f" ] && [ -r "$f" ] || continue
    REAL_F="$f"
    if command -v readlink >/dev/null 2>&1; then
        RF=$(readlink -f "$f" 2>/dev/null)
        [ -n "$RF" ] && REAL_F="$RF"
    fi
    case "$SEEN" in *"
${REAL_F}
"*) continue ;; esac
    SEEN="${SEEN}${REAL_F}
"
    SCANNED_N=$((SCANNED_N + 1))
    OUT=$("$PATCHER" inspect "$REAL_F" 2>/dev/null)
    RC=$?
    if [ "$RC" = "0" ]; then
        STOCK_ACDB="$REAL_F"
        INSPECT="$OUT"
        break
    fi
    ERR_CODE=$(kv_from "$OUT" error)
    [ -z "$ERR_CODE" ] && ERR_CODE=$(kv_from "$OUT" state)
    ERR_CN=$(translate_inspect_err "$ERR_CODE")
    REJECT_LOG="${REJECT_LOG}  · ${REAL_F}：${ERR_CN}\n"
done < "$CAND_LIST"
rm -f "$CAND_LIST"

if [ -z "$STOCK_ACDB" ]; then
    if [ "$SCANNED_N" -eq 0 ]; then
        abort "安装失败：在 /odm/etc/acdbdata 与 /vendor/etc/acdbdata 下未找到任何 .acdb 校准文件，当前设备不受支持。"
    fi
    ui_print "! 已扫描 ${SCANNED_N} 个 ACDB 文件，均不符合外放杜比要求："
    printf '%b' "$REJECT_LOG" | while IFS= read -r line; do
        [ -n "$line" ] && ui_print "$line"
    done
    abort "安装失败：未找到同时包含外放杜比 DAP（0x100108DB）与后级 MFC 的 ACDB 文件，当前设备暂不支持。"
fi

ACDB_REL="${STOCK_ACDB#/}"
case "$ACDB_REL" in
    odm/*|vendor/*) ;;
    *) abort "安装失败：检测到不受支持的 ACDB 路径「$STOCK_ACDB」（仅支持 /odm/* 或 /vendor/*）。" ;;
esac

SPK_CH=$(kv speaker_channels)
SPK_SR=$(kv speaker_sr)
SPK_BITS=$(kv speaker_bits)
POST_IN=$(kv post_mfc_in_ch)
LL_DEVPP=$(kv ll_devpp)
LL_N=$(kv ll_instances)
ULL_N=$(kv ull_instances)
MATRIX=$(kv matrix_2to4)
case "$SPK_CH" in
    1|2|3|4) ;;
    *) abort "安装失败：从 ACDB 解析到的外放声道数异常（值：${SPK_CH:-空}，仅支持 1～4 声道）。" ;;
esac
HAS_ULL=0
[ "${ULL_N:-0}" -gt 0 ] 2>/dev/null && HAS_ULL=1
if [ "$MATRIX" = "1" ]; then
    MATRIX_CN="开启（杜比后级为 4 声道输入）"
else
    MATRIX_CN="关闭（保留原厂矩阵）"
fi

ui_print "- 目标 ACDB：$STOCK_ACDB"
ui_print "- 外放参数：${SPK_CH} 声道 / ${SPK_SR}Hz / ${SPK_BITS}bit（杜比→MFC 输入 ${POST_IN} 声道，2→4 矩阵：${MATRIX_CN}）"
ui_print "- 快轨拓扑：LL（FAST|PRIMARY）实例=${LL_N}（devpp=${LL_DEVPP}），ULL（FAST|RAW）实例=${ULL_N:-0}"

# 5b. 与 PAL resourcemanager XML 交叉校验外放声道数（非致命提示）
#     优先读取 /odm 覆盖配置，其次读取当前芯片平台 SKU 下的 /vendor 配置。
PLAT=$(getprop ro.board.platform)
spk_xml_channels() {
    awk '/<out-device>/{ind=1;spk=0;uc=0;ch=""}
        ind&&/<id>PAL_DEVICE_OUT_SPEAKER<\/id>/{spk=1}
        ind&&/<usecase>/{uc=1}
        ind&&spk&&!uc&&ch==""&&/<channels>/{s=$0;gsub(/[^0-9]/,"",s);ch=s}
        /<\/out-device>/{if(spk&&ch!=""){print ch;exit} ind=0}' "$1" 2>/dev/null
}
XML_CH=""
XML_SRC=""
for x in $(find /odm/etc -maxdepth 4 -type f -name 'resourcemanager*.xml' 2>/dev/null | sort) \
         $(find "/vendor/etc/audio/sku_$PLAT" -maxdepth 1 -type f -name 'resourcemanager*.xml' 2>/dev/null | sort); do
    c=$(spk_xml_channels "$x")
    if [ -n "$c" ]; then
        XML_CH="$c"
        XML_SRC="$x"
        break
    fi
done
if [ -z "$XML_CH" ]; then
    ui_print "- 声道交叉校验：ACDB=${SPK_CH} 声道，XML 未找到外放定义（已忽略）"
elif [ "$XML_CH" = "$SPK_CH" ]; then
    ui_print "- 声道交叉校验：ACDB=${SPK_CH} 声道，XML=${XML_CH} 声道（一致，来源 ${XML_SRC##*/}）"
else
    ui_print "! 提示：ACDB 为 ${SPK_CH} 声道，但 XML（${XML_SRC##*/}）为 ${XML_CH} 声道；将以 DSP 侧 ACDB 为准。"
fi

# 6. 生成补丁后 ACDB 至模块私有目录（不依赖元模块，由模块自身 mount -o bind 挂载）
#    首次遇到原厂 ACDB 时备份一份到 $CONF_DIR/stock_acdb.bak，便于未来升级重新修补。
mkdir -p "$CONF_DIR" || abort "安装失败：无法创建配置目录 $CONF_DIR。"
ACDB_MOD_REL="acdb/patched.acdb"
OUT_ACDB="$MODPATH/$ACDB_MOD_REL"
mkdir -p "${OUT_ACDB%/*}" || abort "安装失败：无法创建目录 ${OUT_ACDB%/*}。"

STOCK_STATE=$(kv state)
STOCK_BAK="$CONF_DIR/stock_acdb.bak"
PREV_REL=""
[ -r "$CONF_DIR/device.conf" ] && PREV_REL=$(sed -n 's/^acdb_rel=//p' "$CONF_DIR/device.conf" 2>/dev/null | head -n 1)
PATCH_INPUT="$STOCK_ACDB"
if [ "$STOCK_STATE" = "stock" ]; then
    cp -f "$STOCK_ACDB" "$STOCK_BAK" 2>/dev/null && chmod 0644 "$STOCK_BAK" 2>/dev/null || :
elif [ "$STOCK_STATE" = "patched" ] && [ -r "$STOCK_BAK" ] && [ "$PREV_REL" = "$ACDB_REL" ]; then
    BAK_OUT=$("$PATCHER" inspect "$STOCK_BAK" 2>/dev/null)
    if [ "$?" = "0" ] && [ "$(kv_from "$BAK_OUT" state)" = "stock" ]; then
        PATCH_INPUT="$STOCK_BAK"
        ui_print "- 检测到原厂 ACDB 备份，将基于原厂文件重新生成补丁..."
    fi
fi

TRACK_DESC="LL"
[ "$HAS_ULL" = "1" ] && TRACK_DESC="LL + ULL"
ui_print "- 正在修补 ${STOCK_ACDB##*/}（挂入外放 ${TRACK_DESC} 杜比快轨，独立挂载模式）..."
"$PATCHER" patch "$PATCH_INPUT" "$OUT_ACDB" >&2 ||
    abort "安装失败：修补 ACDB 文件 $PATCH_INPUT 失败，请查看上方错误输出。"
ACDB_STATE=$("$PATCHER" check "$OUT_ACDB" 2>&1)
[ "$ACDB_STATE" = "patched" ] ||
    abort "安装失败：修补后的 ACDB 自检未通过（状态：${ACDB_STATE:-空}）。"
ui_print "- ACDB 自检：通过（patched）"

# 7. 运行时服务在线探测（IDms / IPAL / 音量 / 杜比开关）
translate_dms_err() {
    case "$1" in
        idms_unavailable)          echo "未找到杜比 IDms 服务（vendor.dolby.dms.IDms/default），当前 ROM 可能未内置杜比 DAX3" ;;
        idms_prepare_failed)       echo "准备 IDms Binder 事务失败" ;;
        idms_write_failed)         echo "写入 IDms 请求参数失败" ;;
        idms_transact_failed)      echo "调用 IDms Binder 接口失败（服务可能未就绪或权限受限）" ;;
        idms_status_error)         echo "IDms 返回错误状态" ;;
        idms_read_failed)          echo "读取 IDms 返回数据失败" ;;
        idms_short_reply)          echo "IDms 返回数据长度异常" ;;
        idms_bad_header)           echo "IDms 返回数据头格式不匹配（可能是非标准 DAX 实现）" ;;
        idms_missing_mapped_param) echo "IDms 缺少模块映射所需的杜比参数" ;;
        idms_shape_mismatch)       echo "IDms 参数长度与预期不一致（DAX 版本可能不同）" ;;
        ''|unknown)                echo "未知错误" ;;
        *)                         echo "$1" ;;
    esac
}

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

    if [ "$DMS_OK" != "true" ]; then
        DMS_ERR_CN=$(translate_dms_err "$DMS_ERR")
        abort "安装失败：杜比 DMS 实时探测未通过（${DMS_ERR_CN}，错误码：${DMS_ERR:-unknown}）。请确认当前系统内置并启用了杜比全景声（DAX3）。"
    fi
    [ "$PAL_OK" = "true" ] ||
        abort "安装失败：高通 IPAL 服务不可用（vendor.qti.hardware.pal.IPAL/default），无法向 DSP 同步调音参数。"

    VOL_TAG="正常"
    if [ "$VOL_OK" != "true" ]; then
        VOL_TAG="警告"
        ui_print "! 提示：当前无法查询外放音量，运行时音量同步可能回退。"
    fi
    DLB_TAG="已关闭"
    if [ "$DLB_ON" = "true" ]; then
        DLB_TAG="已开启"
    else
        ui_print "! 提示：系统杜比全景声当前处于关闭状态，重启后请在「声音与振动」中开启。"
    fi
    if [ "${HAL_PID:-0}" = "0" ] || [ -z "$HAL_PID" ]; then
        ui_print "! 提示：audiohalservice.qti 当前未运行（HAL_PID=${HAL_PID:-0}）。"
    fi
    ui_print "- 在线探测：DMS=正常（${DMS_N:-0} 项参数），PAL=正常，音量=${VOL_TAG}，杜比开关=${DLB_TAG}，HAL_PID=${HAL_PID:-0}"
else
    ui_print "! 提示：设备尚未完成开机，已跳过 IDms/IPAL 在线探测（静态能力校验已通过）。"
fi

# 8. 模块冲突与共存扫描（仅提示，不中断安装）
ACDB_BASE="${STOCK_ACDB##*/}"
TUNING_FOUND=""
for TD in /data/adb/modules/*; do
    [ -d "$TD" ] || continue
    ID="${TD##*/}"
    [ "$ID" = "GameSpeakerDolby" ] && continue
    [ -f "$TD/disable" ] && continue
    [ -f "$TD/remove" ] && continue
    TNAME=$(sed -n 's/^name=//p' "$TD/module.prop" 2>/dev/null | head -n 1)
    [ -z "$TNAME" ] && TNAME="$ID"

    if [ "$ID" = "speaker_fast_dolby" ]; then
        ui_print "! 警告：检测到旧版模块 speaker_fast_dolby，请卸载旧模块以免冲突！"
    fi
    if find "$TD" -maxdepth 6 -type f -name "$ACDB_BASE" 2>/dev/null | grep -q .; then
        ui_print "! 警告：检测到其他修改 ${ACDB_BASE} 的模块：$TNAME（$ID），可能存在挂载覆盖冲突！"
    fi
    if find "$TD" -maxdepth 6 -type f \( -name 'dax-*.xml' -o -name 'dax_default*' \) 2>/dev/null | grep -q .; then
        if [ -z "$TUNING_FOUND" ]; then
            TUNING_FOUND="$TNAME（$ID）"
        else
            TUNING_FOUND="$TUNING_FOUND、$TNAME（$ID）"
        fi
    fi
    if [ "$ID" = "hyperaudio" ]; then
        ui_print "! 提示：检测到 HyperAudio，请勿将外放游戏加入其「剥离 FAST」或「AAudio MMAP 解锁」名单。"
    fi
done

if [ -n "$TUNING_FOUND" ]; then
    ui_print "- 调音来源：将实时镜像生效的杜比调音（检测到：$TUNING_FOUND）"
else
    ui_print "- 调音来源：未检测到第三方 DAX 模块，将实时镜像系统自带杜比调音"
fi

# 9. 保存能力配置、设置权限并镜像原厂 ACDB 的 SELinux 上下文
mkdir -p "$CONF_DIR" || abort "安装失败：无法创建配置目录 $CONF_DIR。"
[ -f "$CONF_DIR/enabled" ] || printf '1\n' > "$CONF_DIR/enabled"
{
    printf 'acdb_rel=%s\n' "$ACDB_REL"
    printf 'acdb_mod=%s\n' "$ACDB_MOD_REL"
    printf 'll_devpp=%s\n' "$LL_DEVPP"
    printf 'speaker_channels=%s\n' "$SPK_CH"
    printf 'speaker_sr=%s\n' "$SPK_SR"
    printf 'speaker_bits=%s\n' "$SPK_BITS"
    printf 'has_ull=%s\n' "$HAS_ULL"
    printf 'device=%s\n' "$DEV"
    printf 'model=%s\n' "$MODEL"
} > "$CONF_DIR/device.conf" || abort "安装失败：无法写入能力配置文件 $CONF_DIR/device.conf。"
ui_print "- 已保存能力配置：$CONF_DIR/device.conf"

chown -R 0:0 "$MODPATH"
find "$MODPATH" -type d -exec chmod 0755 {} +
find "$MODPATH" -type f -exec chmod 0644 {} +
chown 0:0 "$PATCHER" "$MODPATH/bin/fastdolbyd" && chmod 0755 "$PATCHER" "$MODPATH/bin/fastdolbyd"
for s in "$MODPATH"/*.sh; do
    [ -f "$s" ] && chown 0:0 "$s" && chmod 0755 "$s"
done

# 镜像目标 ACDB 文件的 SELinux 上下文（兼容 odm 与 vendor 分区差异）
TARGET_CTX=""
if command -v stat >/dev/null 2>&1; then
    TARGET_CTX=$(stat -c %C "$STOCK_ACDB" 2>/dev/null)
fi
case "$TARGET_CTX" in
    ''|'?'|'*'|*error*)
        TARGET_CTX=$(ls -Zd "$STOCK_ACDB" 2>/dev/null | awk '{print $1}')
        ;;
esac
case "$TARGET_CTX" in
    u:object_r:*:s0*) ;;
    *) TARGET_CTX="u:object_r:vendor_configs_file:s0" ;;
esac
chcon -R u:object_r:system_file:s0 "$MODPATH/zn" "$MODPATH/bin" 2>/dev/null || :
chcon "$TARGET_CTX" "$OUT_ACDB" 2>/dev/null || :
ui_print "- 挂载模式：独立挂载（skip_mount + post-fs-data / post-mount 双重 bind），不依赖元模块"
ui_print "- [完成] 全部能力检测通过（${SPK_CH} 声道外放），请重启设备生效！"
