#!/system/bin/sh
SKIPUNZIP=1

# 测试支持：GSD_CONF_DIR 可重定向持久配置目录（离线测试用）。
CONF_DIR="${GSD_CONF_DIR:-/data/adb/GameSpeakerDolby}"

ui_print "- 正在运行「游戏外放杜比」环境与能力检测..."

# 1. 架构检查与设备基础信息采集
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
BRAND=$(getprop ro.product.brand)
MFR=$(getprop ro.product.manufacturer)
MIOS=$(getprop ro.mi.os.version.name)
MIUI=$(getprop ro.miui.ui.version.name)
SOC_MFR=$(getprop ro.soc.manufacturer)
SOC_MOD=$(getprop ro.soc.model)
HW=$(getprop ro.hardware)
BOOT_HW=$(getprop ro.boot.hardware)
PLAT=$(getprop ro.board.platform)
AND_VER=$(getprop ro.build.version.release)
AND_SDK=$(getprop ro.build.version.sdk)
INC_VER=$(getprop ro.build.version.incremental)

IS_XIAOMI=0
case "${BRAND}|${MFR}" in
    *[Xx][Ii][Aa][Oo][Mm][Ii]*|*[Rr][Ee][Dd][Mm][Ii]*|*[Pp][Oo][Cc][Oo]*) IS_XIAOMI=1 ;;
esac
[ -n "$MIOS" ] || [ -n "$MIUI" ] && IS_XIAOMI=1

IS_QCOM=0
case "${SOC_MFR}|${HW}|${BOOT_HW}|${SOC_MOD}" in
    *[Qq][Tt][Ii]*|*[Qq]ualcomm*|*qcom*|*[Ss][Mm][0-9]*|*[Ss][Dd][Mm][0-9]*) IS_QCOM=1 ;;
esac

ui_print "- 当前设备：${MODEL:-未知}（${DEV:-未知}），采用按能力自动检测（不限制机型）"

# 2. Zygisk 实现与 resetprop 检查（方案 B：兼容所有 Zygisk 实现，无法确认 zn_modules.txt 支持时警告放行）
ZN_LOADER=""
ZYGISK_FOUND=""
ZN_OLD=0
ZN_NYA=0
Z_SEEN="
"
for ZBASE in /data/adb/modules_update /data/adb/modules; do
    [ -d "$ZBASE" ] || continue
    for ZD in "$ZBASE"/*; do
        [ -d "$ZD" ] || continue
        ZID="${ZD##*/}"
        [ "$ZID" = "GameSpeakerDolby" ] && continue
        case "$Z_SEEN" in *"
${ZID}
"*) continue ;; esac
        Z_SEEN="${Z_SEEN}${ZID}
"
        [ -e "$ZD/disable" ] || [ -e "$ZD/remove" ] && continue
        [ -e "/data/adb/modules/$ZID/disable" ] || [ -e "/data/adb/modules/$ZID/remove" ] && continue

        ZPROP="$ZD/module.prop"
        [ -r "$ZPROP" ] || continue
        ZNAME=$(sed -n 's/^name=//p' "$ZPROP" 2>/dev/null | head -n 1)
        ZDESC=$(sed -n 's/^description=//p' "$ZPROP" 2>/dev/null | head -n 1)
        [ -z "$ZNAME" ] && ZNAME="$ZID"
        ZMETA="${ZID}|${ZNAME}|${ZDESC}"

        # 跳过常见的 Zygisk 使用方/隐藏类模块，避免误判为加载器
        case "${ZID}|${ZNAME}" in
            *[Ll][Ss][Pp]osed*|*[Ss]hamiko*|*[Tt]ricky*|*[Pp]lay[Ii]ntegrity*|*[Hh][Mm][Aa]*) continue ;;
        esac

        # 仅扫描名称/描述提及 zygisk 或 zn 的模块，避免全盘 grep
        case "$ZMETA" in
            *[Zz]ygisk*|*[Zz][Nn][Nn]ext*|*[Zz][Nn]_[Mm]odules*|*ZN*|*zn-*) ;;
            *) continue ;;
        esac

        case "${ZID}|${ZNAME}" in
            *[Nn]ya[Zz]ygisk*)
                [ -z "$ZYGISK_FOUND" ] && ZYGISK_FOUND="${ZNAME} (${ZID})"
                ZN_NYA=1
                continue
                ;;
            *[Kk]ri[Zz]ygisk*|*[Zz][Nn][Nn]ext*)
                ZN_LOADER="${ZNAME} (${ZID})"
                break 2
                ;;
        esac

        if [ "$ZID" = "zygisksu" ]; then
            ZVC=$(sed -n 's/^versionCode=//p' "$ZPROP" 2>/dev/null | head -n 1)
            case "$ZVC" in
                ''|*[!0-9]*)
                    [ -z "$ZYGISK_FOUND" ] && ZYGISK_FOUND="Zygisk Next (versionCode=?)"
                    ;;
                *)
                    if [ "$ZVC" -ge 864 ]; then
                        ZN_LOADER="Zygisk Next (versionCode=$ZVC)"
                        break 2
                    else
                        [ -z "$ZYGISK_FOUND" ] && ZYGISK_FOUND="Zygisk Next (versionCode=$ZVC)"
                        ZN_OLD=1
                    fi
                    ;;
            esac
            continue
        fi

        case "${ZID}|${ZNAME}" in
            *[Zz]ygisk[Nn]ext*)
                ZN_LOADER="${ZNAME} (${ZID})"
                break 2
                ;;
        esac

        if find "$ZD" -maxdepth 3 -type f -exec grep -a -l 'zn_modules\.txt' {} + 2>/dev/null | grep -q .; then
            ZN_LOADER="${ZNAME} (${ZID})"
            break 2
        fi

        case "${ZID}|${ZNAME}" in
            *[Rr]e[Zz]ygisk*|*[Nn]eo[Zz]ygisk*|*[Zz]ygisk*)
                [ -z "$ZYGISK_FOUND" ] && ZYGISK_FOUND="${ZNAME} (${ZID})"
                ;;
        esac
    done
done

# 若未通过模块目录匹配到，再检查 Magisk 内置 Zygisk 与运行中的 Zygisk 进程
if [ -z "$ZN_LOADER" ] && [ -z "$ZYGISK_FOUND" ]; then
    if command -v magisk >/dev/null 2>&1; then
        if magisk --sqlite "SELECT value FROM settings WHERE key='zygisk'" 2>/dev/null | grep -q 'value=1'; then
            ZYGISK_FOUND="Magisk 内置 Zygisk"
        fi
    fi
fi
if [ -z "$ZN_LOADER" ] && [ -z "$ZYGISK_FOUND" ]; then
    if ps -A 2>/dev/null | grep -qiE 'zygiskd|zn-daemon|nyazygisk|rezygisk'; then
        ZYGISK_FOUND="运行中的 Zygisk 进程"
    fi
fi

if [ -z "$ZN_LOADER" ] && [ -z "$ZYGISK_FOUND" ]; then
    abort "安装失败：未检测到任何 Zygisk 实现。本模块需要 Zygisk 环境（推荐支持 zn_modules.txt / Native API 4 的 Zygisk Next（>= 864）、KriZygisk，或普通 Zygisk + ZNNext）。"
fi

if [ ! -x /data/adb/ksu/bin/resetprop ] && [ ! -x /data/adb/ap/bin/resetprop ] && ! command -v resetprop >/dev/null 2>&1; then
    abort "安装失败：未找到 resetprop 命令（用于动态控制 vendor.audio.fastdolby.* 属性）。"
fi

if [ -n "$ZN_LOADER" ]; then
    ui_print "- 基础环境：arm64，原生注入加载器=${ZN_LOADER}，resetprop 可用"
elif [ "$ZN_NYA" = "1" ]; then
    ui_print "! 警告：检测到 ${ZYGISK_FOUND}，实测 NyaZygisk v2.7.2 目前无法向高通 vendor 音频 HAL（audiohalservice.qti）注入，重启后可能显示 HAL Hook 未挂载。"
    ui_print "! 提示：建议换用 Zygisk Next（>= 864）；若后续新版 NyaZygisk 修复了 vendor HAL 注入也可直接生效。"
elif [ "$ZN_OLD" = "1" ]; then
    ui_print "! 警告：检测到 ${ZYGISK_FOUND}，版本低于 864，Native API 4 可能不兼容。"
    ui_print "! 提示：若重启后 WebUI 显示 HAL Hook 未挂载，请升级 Zygisk Next（>= 864）或改用 KriZygisk。"
else
    ui_print "! 警告：检测到 ${ZYGISK_FOUND}，但未能确认其支持底层原生进程注入（zn_modules.txt / Native API 4），已继续安装。"
    ui_print "! 提示：普通 Zygisk（ReZygisk / NeoZygisk / Magisk 内置）若无 ZNNext 加载器，重启后 HAL Hook 将无法挂载。"
fi

# 公共解析与兼容性诊断辅助函数
kv_from() { printf '%s\n' "$1" | sed -n "s/^$2=//p" | head -n 1; }

translate_inspect_err() {
    case "$1" in
        no_speaker_dolby_dap)    echo "未找到外放杜比 DAP 模块（0x100108DB）" ;;
        no_speaker_ll_graph)     echo "未找到外放低延迟（LL / 0xA100000E）图" ;;
        bad_speaker_ll_group)    echo "外放 LL 图（0xA100000E）结构不符合预期" ;;
        unsupported_ll_topology) echo "外放 LL 快轨图拓扑不是标准 4 子图结构，暂不支持" ;;
        no_speaker_mfc)          echo "未找到杜比后级 MFC（0x07001015）声道配置模块" ;;
        malformed_sgit)          echo "ACDB 的 SGIT 区块格式异常" ;;
        missing_chunk_*)         echo "ACDB 缺少必要区块 ${1#missing_chunk_}" ;;
        invalid)                 echo "不是有效的 ACDB 文件" ;;
        ''|none)                 echo "未知原因" ;;
        *)                       echo "$1" ;;
    esac
}

spk_xml_channels() {
    awk '/<out-device>/{ind=1;spk=0;uc=0;ch=""}
        ind&&/<id>PAL_DEVICE_OUT_SPEAKER<\/id>/{spk=1}
        ind&&/<usecase>/{uc=1}
        ind&&spk&&!uc&&ch==""&&/<channels>/{s=$0;gsub(/[^0-9]/,"",s);ch=s}
        /<\/out-device>/{if(spk&&ch!=""){print ch;exit} ind=0}' "$1" 2>/dev/null
}

find_xml_speaker_ch() {
    for fx in $(find /odm/etc -maxdepth 4 -type f -name 'resourcemanager*.xml' 2>/dev/null | sort) \
              $(find "/vendor/etc/audio/sku_$PLAT" -maxdepth 1 -type f -name 'resourcemanager*.xml' 2>/dev/null | sort); do
        fc=$(spk_xml_channels "$fx")
        if [ -n "$fc" ]; then
            printf '%s|%s\n' "$fc" "$fx"
            return 0
        fi
    done
    return 1
}

elf_bits() {
    if [ ! -r "$1" ]; then
        echo "?"
        return
    fi
    if command -v od >/dev/null 2>&1; then
        eb=$(od -An -tx1 -j4 -N1 "$1" 2>/dev/null | tr -d ' \t\r\n')
        case "$eb" in
            01) echo "32bit"; return ;;
            02) echo "64bit"; return ;;
        esac
    fi
    echo "?bit"
}

check_ar_dir() {
    adir="$1"
    if [ ! -d "$adir" ]; then
        echo "目录不存在"
        return
    fi
    aout=""
    for aname in libar-gsl.so libar-acdb.so libar-pal.so; do
        short="${aname#libar-}"
        short="${short%.so}"
        ap="$adir/$aname"
        if [ -r "$ap" ]; then
            if [ "$aname" = "libar-pal.so" ]; then
                aout="${aout}${short}=Y "
            elif grep -a -q 'acdb_ioctl' "$ap" 2>/dev/null; then
                aout="${aout}${short}=Y(sym) "
            else
                aout="${aout}${short}=Y(nosym) "
            fi
        else
            aout="${aout}${short}=N "
        fi
    done
    printf '%s\n' "${aout% }"
}

run_with_to() {
    sec="$1"
    shift
    if command -v timeout >/dev/null 2>&1; then
        timeout "$sec" "$@"
    else
        "$@"
    fi
}

print_compat_diag() {
    D_REASON="$1"
    ui_print "!"
    ui_print "! 安装条件未满足，正在收集小米骁龙设备兼容性诊断信息（不含隐私数据）..."
    ui_print "========== GameSpeakerDolby 兼容性诊断 (v1.3.1) =========="
    ui_print "失败原因：${D_REASON}"
    OS_STR="${MIOS:-${MIUI:-未知}}"
    ui_print "设备：${MODEL:-未知} (${DEV:-未知}) | 品牌：${BRAND:-未知} | 系统：${OS_STR} (${INC_VER:-未知}) / Android ${AND_VER:-?} (SDK ${AND_SDK:-?})"
    ui_print "平台：soc=${SOC_MOD:-?} plat=${PLAT:-?} hw=${HW:-?} mfr=${SOC_MFR:-?}"
    ui_print "Zygisk：loader=${ZN_LOADER:-无} / detected=${ZYGISK_FOUND:-无}"

    # 音频 HAL 二进制及位数
    HAL_INFO=""
    HAL_CNT=0
    for hb in /vendor/bin/hw/*audio*; do
        [ -e "$hb" ] || continue
        HAL_CNT=$((HAL_CNT + 1))
        [ "$HAL_CNT" -le 6 ] || break
        HAL_INFO="${HAL_INFO}${hb##*/}($(elf_bits "$hb")) "
    done
    ui_print "音频HAL：${HAL_INFO:-未发现 /vendor/bin/hw/*audio*}"

    # 运行中的音频/杜比进程
    PROC_INFO=""
    if [ "$(getprop sys.boot_completed)" = "1" ]; then
        PROC_INFO=$(ps -A 2>/dev/null | awk 'tolower($0) ~ /audio|dolby/ && $0 !~ /awk/ {n++; if (n<=8) printf "%s(%s) ", $NF, $2}')
    fi
    ui_print "运行进程：${PROC_INFO:-无/未开机}"

    # AudioReach 动态库（64/32位）
    ui_print "AR库(64位)：$(check_ar_dir /vendor/lib64)"
    ui_print "AR库(32位)：$(check_ar_dir /vendor/lib)"

    # AIDL 服务（service list）
    if [ "$(getprop sys.boot_completed)" = "1" ]; then
        SVC_INFO=$(run_with_to 2 service list 2>/dev/null | grep -iE 'dolby|pal' | head -n 8 | awk '{printf "%s ", $2}')
        ui_print "AIDL服务：${SVC_INFO:-未发现 dolby/pal 服务}"
    else
        ui_print "AIDL服务：跳过（未开机）"
    fi

    # VINTF manifest 声明（可发现 HIDL/AIDL 接口）
    VINTF_INFO=$(grep -hiEo 'vendor\.(dolby|qti\.hardware\.pal)[^<" ]*' \
        /vendor/etc/vintf/manifest*.xml /vendor/etc/vintf/manifest/*.xml \
        /odm/etc/vintf/manifest*.xml /odm/etc/vintf/manifest/*.xml 2>/dev/null | \
        sort -u | head -n 8 | tr '\n' ' ')
    ui_print "VINTF声明：${VINTF_INFO:-未发现 dolby/pal 声明}"

    # 若尚未解压诊断二进制，临时解出以便执行 ACDB inspect 与在线探测
    D_PATCHER="$MODPATH/bin/acdb_fast_patcher"
    D_DAEMON="$MODPATH/bin/fastdolbyd"
    if [ ! -x "$D_PATCHER" ] && [ -r "$ZIPFILE" ]; then
        unzip -oq "$ZIPFILE" 'bin/acdb_fast_patcher' -d "$MODPATH" 2>/dev/null || :
        [ -f "$D_PATCHER" ] && chmod 0755 "$D_PATCHER" 2>/dev/null || :
    fi
    if [ ! -x "$D_DAEMON" ] && [ "$(getprop sys.boot_completed)" = "1" ] && [ -r "$ZIPFILE" ]; then
        unzip -oq "$ZIPFILE" 'bin/fastdolbyd' -d "$MODPATH" 2>/dev/null || :
        [ -f "$D_DAEMON" ] && chmod 0755 "$D_DAEMON" 2>/dev/null || :
    fi

    # ACDB 扫描（最多 8 个）
    D_LIST="$MODPATH/.diag_acdb"
    : > "$D_LIST" 2>/dev/null || :
    for dd in /odm/etc/acdbdata /vendor/etc/acdbdata; do
        [ -d "$dd" ] || continue
        find "$dd" -maxdepth 3 -type f -name '*.acdb' 2>/dev/null | sort >> "$D_LIST"
    done
    D_ACDB_N=0
    if [ -r "$D_LIST" ]; then
        while IFS= read -r df; do
            [ -n "$df" ] && [ -r "$df" ] || continue
            D_ACDB_N=$((D_ACDB_N + 1))
            [ "$D_ACDB_N" -le 8 ] || break
            DSZ=$(wc -c < "$df" 2>/dev/null | tr -d ' \t\r\n')
            if [ -x "$D_PATCHER" ]; then
                DOUT=$("$D_PATCHER" inspect "$df" 2>/dev/null)
                ui_print "ACDB[${D_ACDB_N}]：${df} (${DSZ:-?}B) | dolby=$(kv_from "$DOUT" dolby_found) mfc=$(kv_from "$DOUT" post_mfc_found) ch=$(kv_from "$DOUT" speaker_channels) ll=$(kv_from "$DOUT" ll_instances) ull=$(kv_from "$DOUT" ull_instances) devpp=$(kv_from "$DOUT" ll_devpp) state=$(kv_from "$DOUT" state) err=$(kv_from "$DOUT" error)"
            else
                ui_print "ACDB[${D_ACDB_N}]：${df} (${DSZ:-?}B)"
            fi
        done < "$D_LIST"
        rm -f "$D_LIST" 2>/dev/null || :
    fi
    [ "$D_ACDB_N" -eq 0 ] && ui_print "ACDB扫描：未在 /odm 或 /vendor acdbdata 下发现 .acdb"

    # 在线 DMS / IPAL 探测（优先复用已有 $PROBE）
    if [ "$(getprop sys.boot_completed)" = "1" ]; then
        D_PROBE="${PROBE:-}"
        if [ -z "$D_PROBE" ] && [ -x "$D_DAEMON" ]; then
            D_PROBE=$(run_with_to 3 "$D_DAEMON" probe-dms 2>&1)
        fi
        if [ -n "$D_PROBE" ]; then
            dpv() { printf '%s\n' "$D_PROBE" | sed -n "s/.*\"$1\"[[:space:]]*:[[:space:]]*\"\{0,1\}\([^\",}]*\)\"\{0,1\}.*/\1/p" | head -n 1; }
            ui_print "在线探测：dms=$(dpv dms_ok)/$(dpv dms_error) params=$(dpv mapped_param_count) pal=$(dpv pal_online) vol=$(dpv vol_ok) dolby=$(dpv dolby_implementer) hal_pid=$(dpv hal_pid)"
        else
            ui_print "在线探测：不可用"
        fi
    fi

    # XML 外放声道与音效实现者
    D_XML=$(find_xml_speaker_ch)
    D_IMPL=$(settings get global effect_implementer 2>/dev/null)
    D_PIMPL=$(getprop persist.vendor.audio.effectimplenter)
    if [ -n "$D_XML" ]; then
        ui_print "XML外放声道：${D_XML%%|*}ch (${D_XML#*|}) | impl=${D_IMPL:-空} / prop=${D_PIMPL:-空}"
    else
        ui_print "XML外放声道：未找到 | impl=${D_IMPL:-空} / prop=${D_PIMPL:-空}"
    fi
    ui_print "========== 诊断结束（请截图或点击右上角保存日志反馈） =========="
}

abort_with_diag() {
    if [ "$IS_XIAOMI" = "1" ] && [ "$IS_QCOM" = "1" ]; then
        print_compat_diag "$1"
    fi
    abort "$1"
}

# 3. 高通 AudioReach HAL 与 Hook 符号检查
HAL_BIN=/vendor/bin/hw/audiohalservice.qti
GSL_SO=/vendor/lib64/libar-gsl.so
ACDB_SO=/vendor/lib64/libar-acdb.so
PAL_SO=/vendor/lib64/libar-pal.so

[ -x "$HAL_BIN" ] ||
    abort_with_diag "安装失败：未找到高通 AudioReach 音频服务（$HAL_BIN）。本模块目前仅支持 AIDL 版高通 AudioReach 平台（部分 8 Gen 2/3 机型使用 HIDL 音频服务，暂未适配）。"
[ -r "$GSL_SO" ] ||
    abort_with_diag "安装失败：缺少高通 AudioReach 运行库 $GSL_SO，当前系统架构暂不受支持。"
[ -r "$ACDB_SO" ] ||
    abort_with_diag "安装失败：缺少高通 AudioReach 运行库 $ACDB_SO，当前系统架构暂不受支持。"
[ -r "$PAL_SO" ] ||
    abort_with_diag "安装失败：缺少高通 AudioReach 运行库 $PAL_SO，当前系统架构暂不受支持。"
grep -a -q 'acdb_ioctl' "$GSL_SO" 2>/dev/null ||
    abort_with_diag "安装失败：在 $GSL_SO 中未找到 acdb_ioctl 符号，无法安装 HAL Hook。"
grep -a -q 'acdb_ioctl' "$ACDB_SO" 2>/dev/null ||
    abort_with_diag "安装失败：在 $ACDB_SO 中未找到 acdb_ioctl 符号，无法安装 HAL Hook。"
ui_print "- 音频栈校验：已确认高通 AudioReach 服务及 acdb_ioctl Hook 目标"

# 4. 解压模块文件（需要先解压以调用 acdb_fast_patcher 进行能力解析）
ui_print "- 正在解压「游戏外放杜比」模块文件..."
unzip -o "$ZIPFILE" -d "$MODPATH" >&2 ||
    abort "安装失败：解压模块压缩包失败，请检查存储空间是否充足或安装包是否损坏。"
PATCHER="$MODPATH/bin/acdb_fast_patcher"
chmod 0755 "$PATCHER" "$MODPATH/bin/fastdolbyd"

# 5. 自动发现包含外放 Dolby DAP + 后级 MFC 的 ACDB 文件
kv() { kv_from "$INSPECT" "$1"; }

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
        abort_with_diag "安装失败：在 /odm/etc/acdbdata 与 /vendor/etc/acdbdata 下未找到任何 .acdb 校准文件，当前设备不受支持。"
    fi
    ui_print "! 已扫描 ${SCANNED_N} 个 ACDB 文件，均不符合外放杜比要求："
    printf '%b' "$REJECT_LOG" | while IFS= read -r line; do
        [ -n "$line" ] && ui_print "$line"
    done
    abort_with_diag "安装失败：未找到同时包含外放杜比 DAP（0x100108DB）与后级 MFC 的 ACDB 文件，当前设备暂不支持。"
fi

ACDB_REL="${STOCK_ACDB#/}"
case "$ACDB_REL" in
    odm/*|vendor/*) ;;
    *) abort_with_diag "安装失败：检测到不受支持的 ACDB 路径「$STOCK_ACDB」（仅支持 /odm/* 或 /vendor/*）。" ;;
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
    *) abort_with_diag "安装失败：从 ACDB 解析到的外放声道数异常（值：${SPK_CH:-空}，仅支持 1～4 声道）。" ;;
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
XML_PAIR=$(find_xml_speaker_ch)
XML_CH="${XML_PAIR%%|*}"
XML_SRC="${XML_PAIR#*|}"
if [ -z "$XML_PAIR" ]; then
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
    abort_with_diag "安装失败：修补 ACDB 文件 $PATCH_INPUT 失败，请查看上方错误输出。"
ACDB_STATE=$("$PATCHER" check "$OUT_ACDB" 2>&1)
[ "$ACDB_STATE" = "patched" ] ||
    abort_with_diag "安装失败：修补后的 ACDB 自检未通过（状态：${ACDB_STATE:-空}）。"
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

PROBE=""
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
        abort_with_diag "安装失败：杜比 DMS 实时探测未通过（${DMS_ERR_CN}，错误码：${DMS_ERR:-unknown}）。请确认当前系统内置并启用了杜比全景声（DAX3）。"
    fi
    [ "$PAL_OK" = "true" ] ||
        abort_with_diag "安装失败：高通 IPAL 服务不可用（vendor.qti.hardware.pal.IPAL/default），无法向 DSP 同步调音参数。"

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
check_primary_xml_strip() {
    awk '
    function trim(s) {
        sub(/^[ \t\r\n]+/, "", s)
        sub(/[ \t\r\n]+$/, "", s)
        return s
    }
    function attr_val(t, k,   p, s, q, e) {
        s = t
        while (length(s) > 0) {
            p = index(s, k)
            if (p == 0) return ""
            left = (p == 1) ? " " : substr(s, p - 1, 1)
            s = substr(s, p + length(k))
            if (left !~ /[ \t\r\n]/) continue
            sub(/^[ \t\r\n]+/, "", s)
            if (substr(s, 1, 1) != "=") continue
            s = substr(s, 2)
            sub(/^[ \t\r\n]+/, "", s)
            q = substr(s, 1, 1)
            if (q != "\"" && q != "\047") continue
            s = substr(s, 2)
            e = index(s, q)
            if (e == 0) return ""
            return trim(substr(s, 1, e - 1))
        }
        return ""
    }
    function norm_flags(f,   s) {
        s = f
        gsub(/[|,\t\r\n]+/, " ", s)
        return " " trim(s) " "
    }
    function has_flag(nf, fl) {
        return index(nf, " " fl " ") > 0
    }
    function process_tag(tag,   role, name, flags, nf, hf, hr, hp) {
        role = attr_val(tag, "role")
        if (role == "sink") return
        name = attr_val(tag, "name")
        flags = attr_val(tag, "flags")
        nf = norm_flags(flags)
        hf = has_flag(nf, "FAST") || has_flag(nf, "AUDIO_OUTPUT_FLAG_FAST")
        hr = has_flag(nf, "RAW") || has_flag(nf, "AUDIO_OUTPUT_FLAG_RAW")
        hp = has_flag(nf, "PRIMARY") || has_flag(nf, "AUDIO_OUTPUT_FLAG_PRIMARY")
        if (hf) any_fast = 1
        if (hr) any_raw = 1
        if (name == "low_latency_out") {
            found_ll = 1; found_ll_exact = 1; ll_fast = hf; ll_flags = flags
        } else if (!found_ll_exact && hp) {
            found_ll = 1; ll_fast = hf; ll_flags = flags
        }
        if (name == "raw_out") {
            found_raw = 1; raw_fast = hf; raw_raw = hr; raw_flags = flags
        }
    }
    BEGIN { in_c = 0; in_t = 0; tag = ""; found_ll = 0; found_ll_exact = 0; found_raw = 0; any_fast = 0; any_raw = 0 }
    {
        line = $0
        while (length(line) > 0) {
            if (in_c) {
                ce = index(line, "-->")
                if (ce == 0) { line = ""; break }
                line = substr(line, ce + 3)
                in_c = 0
                continue
            }
            cs = index(line, "<!--")
            if (cs > 0) {
                seg = substr(line, 1, cs - 1)
                rest = substr(line, cs + 4)
                ce = index(rest, "-->")
                if (ce > 0) {
                    line = seg substr(rest, ce + 3)
                    continue
                } else {
                    line = seg
                    in_c = 1
                }
            }
            if (in_t) {
                gt = index(line, ">")
                if (gt > 0) {
                    tag = tag " " substr(line, 1, gt - 1)
                    process_tag(tag)
                    tag = ""; in_t = 0
                    line = substr(line, gt + 1)
                    continue
                } else {
                    tag = tag " " line
                    line = ""
                    break
                }
            }
            mp = index(line, "<mixPort")
            if (mp == 0) { line = ""; break }
            nxt = substr(line, mp + 8, 1)
            line = substr(line, mp + 8)
            if (nxt != "" && nxt !~ /[ \t\r\n]/) continue
            in_t = 1; tag = ""
        }
    }
    END {
        msg = ""
        if (found_ll && !ll_fast) {
            msg = "low_latency_out 缺少 FAST (flags=\"" ll_flags "\")"
        } else if (!found_ll && !any_fast) {
            msg = "无含 FAST 的输出 mixPort"
        }
        if (found_raw && (!raw_fast || !raw_raw)) {
            miss = (!raw_fast && !raw_raw) ? "FAST+RAW" : (!raw_fast ? "FAST" : "RAW")
            if (msg != "") msg = msg "；"
            msg = msg "raw_out 缺少 " miss " (flags=\"" raw_flags "\")"
        } else if (!found_raw && !any_raw) {
            if (msg != "") msg = msg "；"
            msg = msg "缺少含 RAW 的输出 mixPort"
        }
        if (msg != "") print msg
    }' "$1" 2>/dev/null
}

ACDB_BASE="${STOCK_ACDB##*/}"
TUNING_FOUND=""
ANY_PRIMARY_STRIP=0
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
    HAS_AAUDIO=0
    HAS_PRIMARY_STRIP=0
    if find "$TD" -maxdepth 6 -type f -name 'libaaudio_internal*.so' 2>/dev/null | grep -q .; then
        HAS_AAUDIO=1
        ui_print "! 警告：检测到模块 $TNAME（$ID）替换了 libaaudio_internal*.so，可能解锁 MMAP_NOIRQ 并绕过外放杜比！"
    fi
    PX_LIST="$MODPATH/.px_list"
    find "$TD" -maxdepth 6 -type f -name 'audio_module_config_primary.xml' 2>/dev/null > "$PX_LIST"
    while IFS= read -r PXF; do
        [ -n "$PXF" ] && [ -r "$PXF" ] || continue
        STRIP_MSG=$(check_primary_xml_strip "$PXF")
        if [ -n "$STRIP_MSG" ]; then
            HAS_PRIMARY_STRIP=1
            ANY_PRIMARY_STRIP=1
            ui_print "! 警告：检测到模块 $TNAME（$ID）的 audio_module_config_primary.xml 已剥离快轨（$STRIP_MSG）！"
        fi
    done < "$PX_LIST"
    rm -f "$PX_LIST"
    if find "$TD" -maxdepth 6 -type f \( -name 'dax-*.xml' -o -name 'dax_default*' \) 2>/dev/null | grep -q .; then
        if [ -z "$TUNING_FOUND" ]; then
            TUNING_FOUND="$TNAME（$ID）"
        else
            TUNING_FOUND="$TUNING_FOUND、$TNAME（$ID）"
        fi
    fi
    if [ "$ID" = "hyperaudio" ] && [ "$HAS_AAUDIO" = "0" ] && [ "$HAS_PRIMARY_STRIP" = "0" ]; then
        ui_print "! 提示：检测到 HyperAudio，请勿将外放游戏加入其「剥离 FAST」或「AAudio MMAP 解锁」名单。"
    fi
done

if [ "$ANY_PRIMARY_STRIP" = "0" ]; then
    LIVE_PX="/odm/etc/audio/audio_module_config_primary.xml"
    [ -r "$LIVE_PX" ] || LIVE_PX="/vendor/etc/audio/audio_module_config_primary.xml"
    if [ -r "$LIVE_PX" ]; then
        LIVE_STRIP=$(check_primary_xml_strip "$LIVE_PX")
        if [ -n "$LIVE_STRIP" ]; then
            ui_print "! 警告：当前生效的 $LIVE_PX 已剥离快轨（$LIVE_STRIP）！"
        fi
    fi
fi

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
