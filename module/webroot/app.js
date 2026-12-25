(function () {
  const BIN = "/data/adb/modules/GameSpeakerDolby/bin/fastdolbyd";
  let busy = false;
  let timer = null;

  const $ = (id) => document.getElementById(id);

  function ksuExec(cmd) {
    return new Promise((resolve, reject) => {
      if (typeof ksu === "undefined" || typeof ksu.exec !== "function") {
        reject(new Error("ksu.exec unavailable"));
        return;
      }
      const cb = "sfd_cb_" + Date.now() + "_" + Math.floor(Math.random() * 10000);
      window[cb] = (errno, stdout, stderr) => {
        delete window[cb];
        resolve({ errno, stdout: stdout || "", stderr: stderr || "" });
      };
      try {
        ksu.exec(cmd, "{}", cb);
      } catch (e) {
        delete window[cb];
        reject(e);
      }
    });
  }

  function phaseMeta(phase) {
    switch (phase) {
      case "synced": return ["已同步", "badge-ok"];
      case "waiting_stream": return ["等待外放快轨流", "badge-warn"];
      case "non_media_bypass": return ["非媒体轨旁路", "badge-idle"];
      case "non_speaker": return ["非外放路由", "badge-idle"];
      case "dolby_inactive": return ["杜比未启用", "badge-idle"];
      case "disabled": return ["已停用", "badge-idle"];
      case "daemon_not_running": return ["守护未运行", "badge-warn"];
      case "error": return ["异常", "badge-err"];
      default: return [phase || "未知", "badge-idle"];
    }
  }

  function routeText(r) {
    if (r === "speaker") return "外放";
    if (r === "other") return "耳机/蓝牙/USB";
    return "未知";
  }

  function render(st) {
    const [text, cls] = phaseMeta(st.phase);
    const badge = $("phase-badge");
    badge.textContent = text;
    badge.className = "badge " + cls;

    $("toggle-enabled").checked = !!st.enabled;
    $("val-hal").textContent = st.hal_hook_ready ? "已挂载" : "未挂载";
    $("sub-hal").textContent = "PID " + (st.hal_pid || "-");
    $("val-acdb").textContent = st.acdb_ok ? "已就绪" : "异常";
    $("sub-acdb").textContent = (st.speaker_channels ? st.speaker_channels + " 声道外放 · " : "") + "prop=" + (st.request_prop || "-");
    $("val-route").textContent = routeText(st.route);
    $("sub-route").textContent = "Dolby " + (st.dolby_active ? "ON" : "OFF");
    $("val-hits").textContent = String(st.hal_hits ?? 0);
    const streamMap = { ll: "LL", ull: "ULL", "ll+ull": "LL+ULL", none: "空闲" };
    const streamTxt = streamMap[st.active_streams] || st.active_streams || "空闲";
    $("sub-hits").textContent = "sel=" + (st.hal_selector || "0x0") + " · 轨: " + streamTxt;
    $("val-params").textContent = st.dms_online ? (st.param_count + " 项") : "离线";
    $("sub-params").textContent = "更新 " + (st.last_updated_params ?? 0) + " / 同步 " + (st.sync_count ?? 0);
    $("val-vol").textContent = (typeof st.vol_db === "number" ? st.vol_db.toFixed(1) : "-") + " dB";
    $("sub-vol").textContent = "Q12.4 " + (st.vol_q12_4 ?? "-");
    $("val-hash").textContent = st.tuning_hash || "-";
    $("val-applied-hash").textContent = st.applied_hash || "-";

    const errBox = $("err-box");
    if (st.last_error) {
      const errMap = {
        acdb_mismatch_or_missing: "ACDB 挂载未生效或文件不一致（请查看 /dev/.GameSpeakerDolby/mount.log）",
        pal_unavailable: "高通 IPAL 服务不可用",
        idms_unavailable: "杜比 IDms 服务不可用",
        pal_enable_failed: "向 DSP 启用杜比快轨失败",
      };
      const friendly = errMap[st.last_error];
      errBox.textContent = friendly ? ("错误: " + friendly + " (" + st.last_error + ")") : ("错误: " + st.last_error);
      errBox.classList.remove("hidden");
    } else {
      errBox.classList.add("hidden");
    }
    $("raw-json").textContent = JSON.stringify(st, null, 2);
  }

  async function runAction(arg) {
    if (busy) return;
    busy = true;
    $("btn-resync").disabled = true;
    $("btn-refresh").disabled = true;
    $("toggle-enabled").disabled = true;
    try {
      const res = await ksuExec(BIN + " " + arg + " --oneline");
      if (res.stdout && res.stdout.trim().startsWith("{")) {
        render(JSON.parse(res.stdout));
      } else {
        $("err-box").textContent = res.stderr || res.stdout || ("exit " + res.errno);
        $("err-box").classList.remove("hidden");
      }
    } catch (e) {
      $("err-box").textContent = String(e.message || e);
      $("err-box").classList.remove("hidden");
    } finally {
      busy = false;
      $("btn-resync").disabled = false;
      $("btn-refresh").disabled = false;
      $("toggle-enabled").disabled = false;
    }
  }

  $("toggle-enabled").addEventListener("change", (ev) => {
    runAction(ev.target.checked ? "enable" : "disable");
  });
  $("btn-resync").addEventListener("click", () => runAction("resync"));
  $("btn-refresh").addEventListener("click", () => runAction("status"));

  runAction("status");
  timer = setInterval(() => {
    if (!document.hidden && !busy) runAction("status");
  }, 3000);
  window.addEventListener("beforeunload", () => { if (timer) clearInterval(timer); });
})();
