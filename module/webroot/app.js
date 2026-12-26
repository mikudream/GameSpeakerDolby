(function () {
  const BIN = "/data/adb/modules/GameSpeakerDolby/bin/fastdolbyd";
  let busy = false;
  let diagBusy = false;
  let lastDiagReport = "";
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
    $("toggle-rt").checked = !!st.rt_enabled;
    $("sub-rt").textContent = st.rt_enabled
      ? ("已启用 · 当前提升 " + (st.rt_active_count ?? 0) + " 线程" +
         ((st.rt_failed_count ?? 0) > 0 ? (" · 失败 " + st.rt_failed_count) : ""))
      : "默认关闭；开启后仅在同步活跃时提升音频线程优先级";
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

  function diagLevelMeta(lv) {
    if (lv === "ok") return ["正常", "badge-ok"];
    if (lv === "warn") return ["存在提醒", "badge-warn"];
    if (lv === "err") return ["发现异常", "badge-err"];
    return ["未知", "badge-idle"];
  }

  function renderDiagnose(d) {
    const [badgeTxt, badgeCls] = diagLevelMeta(d.summary_level);
    const badge = $("diag-badge");
    badge.textContent = badgeTxt;
    badge.className = "badge " + badgeCls;

    $("val-tuning-src").textContent = d.tuning_source || "系统自带杜比调音";

    const list = $("diag-checks");
    list.innerHTML = "";
    const checks = Array.isArray(d.checks) ? d.checks : [];
    if (checks.length === 0) {
      const li = document.createElement("li");
      li.className = "diag-empty";
      li.textContent = "未返回诊断项";
      list.appendChild(li);
    } else {
      for (const item of checks) {
        const li = document.createElement("li");
        li.className = "diag-item";

        const dot = document.createElement("span");
        const lv = (item.level === "ok" || item.level === "warn" || item.level === "err") ? item.level : "idle";
        dot.className = "diag-dot diag-dot-" + lv;

        const body = document.createElement("div");
        body.className = "diag-body";

        const lbl = document.createElement("div");
        lbl.className = "diag-label";
        lbl.textContent = item.label || item.id || "检查项";

        const detail = document.createElement("div");
        detail.className = "diag-detail";
        detail.textContent = item.detail || "";

        body.appendChild(lbl);
        body.appendChild(detail);
        li.appendChild(dot);
        li.appendChild(body);
        list.appendChild(li);
      }
    }

    lastDiagReport = d.report || "";
    $("diag-report").textContent = lastDiagReport || "无纯文本报告";
  }

  async function runDiagnose() {
    if (diagBusy) return;
    diagBusy = true;
    const btn = $("btn-diag");
    btn.disabled = true;
    btn.textContent = "诊断中...";
    try {
      const res = await ksuExec(BIN + " diagnose --json --oneline");
      if (res.stdout && res.stdout.trim().startsWith("{")) {
        renderDiagnose(JSON.parse(res.stdout));
      } else {
        const badge = $("diag-badge");
        badge.textContent = "诊断失败";
        badge.className = "badge badge-err";
        $("diag-report").textContent = res.stderr || res.stdout || ("exit " + res.errno);
      }
    } catch (e) {
      const badge = $("diag-badge");
      badge.textContent = "诊断失败";
      badge.className = "badge badge-err";
      $("diag-report").textContent = String(e.message || e);
    } finally {
      diagBusy = false;
      btn.disabled = false;
      btn.textContent = "运行诊断";
    }
  }

  function fallbackCopy(text) {
    const ta = document.createElement("textarea");
    ta.value = text;
    ta.setAttribute("readonly", "readonly");
    ta.style.position = "fixed";
    ta.style.left = "-9999px";
    document.body.appendChild(ta);
    ta.select();
    let ok = false;
    try { ok = document.execCommand("copy"); } catch (_) { ok = false; }
    document.body.removeChild(ta);
    return ok;
  }

  async function copyDiagReport() {
    const text = lastDiagReport || $("diag-report").textContent || "";
    if (!text) return;
    const btn = $("btn-copy-diag");
    let ok = false;
    if (navigator.clipboard && typeof navigator.clipboard.writeText === "function") {
      try {
        await navigator.clipboard.writeText(text);
        ok = true;
      } catch (_) {
        ok = fallbackCopy(text);
      }
    } else {
      ok = fallbackCopy(text);
    }
    btn.textContent = ok ? "已复制" : "复制失败";
    setTimeout(() => { btn.textContent = "复制诊断报告"; }, 1800);
  }

  async function runAction(arg) {
    if (busy) return;
    busy = true;
    $("btn-resync").disabled = true;
    $("btn-refresh").disabled = true;
    $("toggle-enabled").disabled = true;
    $("toggle-rt").disabled = true;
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
      $("toggle-rt").disabled = false;
    }
  }

  $("toggle-enabled").addEventListener("change", (ev) => {
    runAction(ev.target.checked ? "enable" : "disable");
  });
  $("toggle-rt").addEventListener("change", (ev) => {
    runAction(ev.target.checked ? "rt-enable" : "rt-disable");
  });
  $("btn-resync").addEventListener("click", () => runAction("resync"));
  $("btn-refresh").addEventListener("click", () => runAction("status"));
  $("btn-diag").addEventListener("click", () => runDiagnose());
  $("btn-copy-diag").addEventListener("click", () => copyDiagReport());

  runAction("status").finally(() => { runDiagnose(); });
  timer = setInterval(() => {
    if (!document.hidden && !busy) runAction("status");
  }, 3000);
  window.addEventListener("beforeunload", () => { if (timer) clearInterval(timer); });
})();
