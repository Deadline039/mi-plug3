const $ = (id) => document.getElementById(id);
let currentRelay = false;
let settingsLoaded = false;
let currentRange = '1h';
let devTimeTs = 0;
let devTimeSynced = false;

function fmtDateTime(epochSec) {
  const d = new Date(epochSec * 1000);
  const p = (x) => String(x).padStart(2, '0');
  return `${d.getFullYear()}-${p(d.getMonth() + 1)}-${p(d.getDate())} ${p(d.getHours())}:${p(d.getMinutes())}:${p(d.getSeconds())}`;
}

function updateLiveClock() {
  const txt = devTimeSynced && devTimeTs > 0 ? fmtDateTime(devTimeTs) : '未对时';
  const lt = $('liveTime');
  if (lt) lt.textContent = txt;
  const st = $('schedTime');
  if (st) st.textContent = txt;
}

function toast(msg, ms = 2200) {
  const el = $('toast');
  el.textContent = msg;
  el.classList.remove('hidden');
  clearTimeout(window._t);
  window._t = setTimeout(() => el.classList.add('hidden'), ms);
}

function fmtUptime(sec) {
  const d = Math.floor(sec / 86400);
  const h = Math.floor((sec % 86400) / 3600);
  const m = Math.floor((sec % 3600) / 60);
  const s = sec % 60;
  return (d ? d + '天 ' : '') + String(h).padStart(2, '0') + ':' + String(m).padStart(2, '0') + ':' + String(s).padStart(2, '0');
}

document.querySelectorAll('.tab').forEach((btn) => {
  btn.addEventListener('click', () => {
    document.querySelectorAll('.tab').forEach((b) => b.classList.remove('active'));
    document.querySelectorAll('.tab-panel').forEach((p) => p.classList.remove('active'));
    btn.classList.add('active');
    $('tab-' + btn.dataset.tab).classList.add('active');
    if (btn.dataset.tab === 'chart') loadHistory();
    if (btn.dataset.tab === 'sched') loadSchedule();
    if (btn.dataset.tab === 'wifi') scanWifi();
    if (btn.dataset.tab === 'settings' && !settingsLoaded) loadSettings();
  });
});

$('otaFile').addEventListener('change', (e) => {
  const f = e.target.files[0];
  $('otaFileLabel').textContent = f ? `${f.name} (${(f.size / 1024).toFixed(1)} KB)` : '点击选择固件文件 (.bin)';
});

async function api(url, opts) {
  const res = await fetch(url, opts);
  if (!res.ok) throw new Error('HTTP ' + res.status);
  return res.json();
}

function applyRelayUI(on) {
  currentRelay = !!on;
  $('relayBtn').classList.toggle('on', currentRelay);
  $('relayBtn').classList.toggle('off', !currentRelay);
  $('relayState').textContent = currentRelay ? '已开启' : '已关闭';
}

async function pollStatus() {
  try {
    const d = await api('/api/status');
    applyRelayUI(d.relay);
    $('valVolt').textContent = (d.voltage || 0).toFixed(1);
    $('valCurr').textContent = (d.current || 0).toFixed(3);
    $('valPower').textContent = (d.power || 0).toFixed(1);
    $('valFreq').textContent = (d.freq || 0).toFixed(2);
    $('valEnergy').textContent = (d.energy || 0).toFixed(3);
    $('valTemp').textContent = (d.temp || 0).toFixed(1);
    $('uptimeText').textContent = fmtUptime(d.uptime || 0);
    $('fwVer').textContent = d.fw_ver || '--';
    $('buildTime').textContent = d.build_time || '--';
    devTimeSynced = !!d.time_synced;
    if (d.time_ts) devTimeTs = d.time_ts;
    updateLiveClock();
    const mqOk = !!d.mqtt_ok;
    const mqDash = $('mqttDashState');
    if (mqDash) mqDash.textContent = mqOk ? '已连接' : '未连接';
    const mqBadge = $('mqttBadge');
    if (mqBadge) {
      mqBadge.textContent = mqOk ? '已连接' : '未连接';
      mqBadge.className = mqOk ? 'badge ok' : 'badge';
    }

    const badge = $('wifiBadge');
    if (d.wifi_state === 'connected') {
      badge.textContent = '已联网';
      badge.className = 'badge ok';
      $('ipText').textContent = d.sta_ip || '';
      $('rssiText').textContent = (d.rssi || 0) + ' dBm';
      $('wifiCurrent').textContent = `已连接 ${d.sta_ssid} (${d.sta_ip})`;
    } else if (d.ap_active) {
      badge.textContent = '热点配网';
      badge.className = 'badge ap';
      $('ipText').textContent = '192.168.4.1';
      $('rssiText').textContent = 'AP';
      $('wifiCurrent').textContent = `热点模式：${d.ap_ssid}`;
    } else {
      badge.textContent = '连接中';
      badge.className = 'badge';
      $('ipText').textContent = '--';
      $('rssiText').textContent = '--';
      $('wifiCurrent').textContent = `正在连接 ${d.sta_ssid || '...'}`;
    }

    if (d.fault) {
      $('faultBanner').classList.remove('hidden');
      $('faultText').textContent = d.fault;
    } else {
      $('faultBanner').classList.add('hidden');
    }
  } catch (e) {
    $('wifiBadge').textContent = '离线';
    $('wifiBadge').className = 'badge';
  }
}

async function toggleRelay() {
  try {
    const next = currentRelay ? 0 : 1;
    const d = await api('/api/relay?state=' + next, { method: 'POST' });
    applyRelayUI(d.relay);
  } catch (e) {
    toast('切换失败: ' + e.message);
  }
}

async function clearFault() {
  try {
    await api('/api/fault/clear', { method: 'POST' });
    toast('已解除告警');
    pollStatus();
  } catch (e) {
    toast('操作失败');
  }
}

async function scanWifi() {
  const list = $('wifiList');
  list.innerHTML = '<div class="card-sub">正在扫描周边 2.4G Wi-Fi...</div>';
  try {
    const aps = await api('/api/wifi/scan');
    if (!aps.length) {
      list.innerHTML = '<div class="card-sub">未扫描到 Wi-Fi</div>';
      return;
    }
    list.innerHTML = '';
    aps.forEach((ap) => {
      const div = document.createElement('div');
      div.className = 'wifi-item';
      div.innerHTML = `<span>${ap.ssid}${ap.auth ? ' 🔒' : ''}</span><span class="wifi-rssi">${ap.rssi} dBm</span>`;
      div.onclick = () => {
        $('wifiSsid').value = ap.ssid;
        $('wifiPass').focus();
      };
      list.appendChild(div);
    });
  } catch (e) {
    list.innerHTML = '<div class="card-sub">扫描失败，请重试</div>';
  }
}

async function connectWifi() {
  const ssid = $('wifiSsid').value.trim();
  const password = $('wifiPass').value;
  if (!ssid) return toast('请输入 Wi-Fi 名称');
  try {
    await api('/api/wifi/connect', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ ssid, password }),
    });
    toast('已保存，正在尝试连接 ' + ssid, 3500);
  } catch (e) {
    toast('保存失败: ' + e.message);
  }
}

async function resetWifi() {
  if (!confirm('确定清除已保存的 Wi-Fi 凭据并进入热点配网模式吗？')) return;
  try {
    await api('/api/wifi/reset', { method: 'POST' });
    toast('已清除凭据，请重新连接 MiPlug3 热点');
  } catch (e) {
    toast('操作失败');
  }
}

async function loadSettings() {
  try {
    const s = await api('/api/settings');
    $('setPwrMode').value = String(s.pwr_mode ?? 2);
    $('setLedMuted').checked = !!s.led_muted;
    $('setOvpEn').checked = !!s.ovp_enable;
    $('setMaxP').value = s.max_power_w ?? 2500;
    $('setOtpEn').checked = !!s.otp_enable;
    $('setMaxT').value = s.max_temp_c ?? 75;
    $('setLowPEn').checked = !!s.low_p_enable;
    $('setLowPW').value = s.low_p_w ?? 2.0;
    $('setLowPDelay').value = s.low_p_delay_s ?? 60;
    $('setVScale').value = s.v_scale ?? 1.0;
    $('setIScale').value = s.i_scale ?? 1.0;
    $('setPScale').value = s.p_scale ?? 1.0;
    $('setAuthEn').checked = !!s.auth_enable;
    $('setAuthUser').value = s.auth_user || 'admin';
    $('setAuthPass').value = '';
    $('setMqttEn').checked = !!s.mqtt_enable;
    $('setMqttHost').value = s.mqtt_host || '';
    $('setMqttPort').value = s.mqtt_port || 1883;
    $('setMqttPrefix').value = s.mqtt_prefix || 'miplug3';
    $('setMqttUser').value = s.mqtt_user || '';
    $('setMqttPass').value = '';
    settingsLoaded = true;
  } catch (e) {
    toast('读取设置失败');
  }
}

async function saveSettings() {
  const body = {
    pwr_mode: parseInt($('setPwrMode').value, 10),
    led_muted: $('setLedMuted').checked,
    ovp_enable: $('setOvpEn').checked,
    max_power_w: parseFloat($('setMaxP').value) || 2500,
    otp_enable: $('setOtpEn').checked,
    max_temp_c: parseFloat($('setMaxT').value) || 75,
    low_p_enable: $('setLowPEn').checked,
    low_p_w: parseFloat($('setLowPW').value) || 2.0,
    low_p_delay_s: parseInt($('setLowPDelay').value, 10) || 60,
    v_scale: parseFloat($('setVScale').value) || 1.0,
    i_scale: parseFloat($('setIScale').value) || 1.0,
    p_scale: parseFloat($('setPScale').value) || 1.0,
    auth_enable: $('setAuthEn').checked,
    auth_user: $('setAuthUser').value.trim() || 'admin',
    auth_pass: $('setAuthPass').value,
    mqtt_enable: $('setMqttEn').checked,
    mqtt_host: $('setMqttHost').value.trim(),
    mqtt_port: parseInt($('setMqttPort').value, 10) || 1883,
    mqtt_prefix: $('setMqttPrefix').value.trim() || 'miplug3',
    mqtt_user: $('setMqttUser').value.trim(),
    mqtt_pass: $('setMqttPass').value,
  };
  try {
    await api('/api/settings', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(body),
    });
    toast('设置已保存');
    $('setAuthPass').value = '';
    $('setMqttPass').value = '';
  } catch (e) {
    toast('保存失败: ' + e.message);
  }
}

async function resetEnergy() {
  if (!confirm('确定将累计用电量清零吗？')) return;
  try {
    await api('/api/energy/reset', { method: 'POST' });
    toast('累计电量已清零');
    pollStatus();
  } catch (e) {
    toast('操作失败');
  }
}

async function resetHomeKit() {
  if (!confirm('确定清除 HomeKit 配对信息吗？')) return;
  try {
    await api('/api/homekit/reset', { method: 'POST' });
    toast('HomeKit 配对已重置');
  } catch (e) {
    toast('操作失败');
  }
}

function startOta() {
  const f = $('otaFile').files[0];
  if (!f) return toast('请先选择 .bin 固件文件');
  const xhr = new XMLHttpRequest();
  $('otaProgWrap').classList.remove('hidden');
  $('otaMsg').textContent = '正在上传...';
  xhr.open('POST', '/api/ota', true);
  xhr.upload.onprogress = (e) => {
    if (e.lengthComputable) {
      const pct = Math.round((e.loaded / e.total) * 100);
      $('otaProgBar').style.width = pct + '%';
      $('otaMsg').textContent = `上传中 ${pct}%`;
    }
  };
  xhr.onload = () => {
    if (xhr.status === 200) {
      $('otaMsg').textContent = '升级成功，设备即将重启...';
      toast('OTA 成功，正在重启', 4000);
    } else {
      $('otaMsg').textContent = '升级失败: ' + xhr.responseText;
    }
  };
  xhr.onerror = () => { $('otaMsg').textContent = '网络错误，上传中断'; };
  xhr.send(f);
}

function selectRange(r) {
  currentRange = r;
  document.querySelectorAll('.seg').forEach((b) => b.classList.toggle('active', b.dataset.range === r));
  const label = r === '1h' ? '-60分钟' : (r === '1d' ? '-24小时' : (r === '7d' ? '-7天' : '-30天'));
  document.querySelectorAll('.axis-start').forEach((el) => { el.textContent = label; });
  loadHistory();
}

function idxToRelLabel(idx, total) {
  const back = total - 1 - idx;
  if (back <= 0) return '现在';
  if (currentRange === '1h') return `-${back}分钟`;
  if (currentRange === '1d') return `-${back}小时`;
  if (currentRange === '7d') return `-${back * 6}小时`;
  return `-${back}天`;
}

function renderPowerChart(vals) {
  const svg = $('powerChart');
  const W = 360, H = 120, padT = 12, padB = 8;
  const maxV = Math.max(10, ...vals) * 1.12;
  const n = vals.length || 1;
  const stepX = n > 1 ? W / (n - 1) : W;

  const pts = vals.map((v, i) => {
    const x = i * stepX;
    const y = H - padB - ((v / maxV) * (H - padT - padB));
    return [x, y];
  });
  const line = pts.map((p, i) => `${i === 0 ? 'M' : 'L'}${p[0].toFixed(1)},${p[1].toFixed(1)}`).join(' ');
  const area = `${line} L${W},${H} L0,${H} Z`;
  const midY = (padT + H - padB) / 2;

  $('powerMax').textContent = maxV.toFixed(0) + ' W';
  svg.innerHTML =
    `<defs><linearGradient id="pg" x1="0" y1="0" x2="0" y2="1">` +
    `<stop offset="0%" stop-color="#2563eb" stop-opacity="0.32"/>` +
    `<stop offset="100%" stop-color="#2563eb" stop-opacity="0.02"/>` +
    `</linearGradient></defs>` +
    `<line x1="0" y1="${midY}" x2="${W}" y2="${midY}" stroke="currentColor" stroke-opacity="0.1" stroke-dasharray="3,3"/>` +
    `<path d="${area}" fill="url(#pg)"/>` +
    `<path d="${line}" fill="none" stroke="#2563eb" stroke-width="2" stroke-linejoin="round" vector-effect="non-scaling-stroke"/>`;

  const cursor = $('powerCursor');
  const dot = $('powerDot');
  svg.onmousemove = svg.ontouchmove = (e) => {
    const rect = svg.getBoundingClientRect();
    const cx = (e.touches ? e.touches[0].clientX : e.clientX) - rect.left;
    const idx = Math.max(0, Math.min(n - 1, Math.round((cx / rect.width) * (n - 1))));
    const px = n > 1 ? (idx / (n - 1)) * 100 : 50;
    const py = (pts[idx][1] / H) * 100;
    cursor.style.left = px + '%';
    cursor.classList.remove('hidden');
    dot.style.left = px + '%';
    dot.style.top = py + '%';
    dot.classList.remove('hidden');
    $('powerHover').textContent = `${idxToRelLabel(idx, n)} · ${vals[idx].toFixed(1)} W`;
  };
  svg.onmouseleave = svg.ontouchend = () => {
    $('powerHover').textContent = '';
    cursor.classList.add('hidden');
    dot.classList.add('hidden');
  };
}

function renderEnergyChart(vals) {
  const svg = $('energyChart');
  const W = 360, H = 120, padT = 12, padB = 4;
  const maxV = Math.max(0.5, ...vals) * 1.15;
  const n = vals.length || 1;
  const slot = W / n;
  const bw = Math.max(1.5, slot - 1.5);

  $('energyMax').textContent = maxV.toFixed(1) + ' Wh';
  let bars = '';
  vals.forEach((v, i) => {
    const h = Math.max(v > 0 ? 2 : 0, (v / maxV) * (H - padT - padB));
    const x = i * slot + (slot - bw) / 2;
    const y = H - padB - h;
    bars += `<rect x="${x.toFixed(1)}" y="${y.toFixed(1)}" width="${bw.toFixed(1)}" height="${h.toFixed(1)}" rx="1.5" fill="#16a34a" fill-opacity="0.82"/>`;
  });
  svg.innerHTML = bars;

  const cursor = $('energyCursor');
  svg.onmousemove = svg.ontouchmove = (e) => {
    const rect = svg.getBoundingClientRect();
    const cx = (e.touches ? e.touches[0].clientX : e.clientX) - rect.left;
    const idx = Math.max(0, Math.min(n - 1, Math.floor((cx / rect.width) * n)));
    const px = ((idx + 0.5) / n) * 100;
    cursor.style.left = px + '%';
    cursor.classList.remove('hidden');
    $('energyHover').textContent = `${idxToRelLabel(idx, n)} · ${vals[idx].toFixed(2)} Wh`;
  };
  svg.onmouseleave = svg.ontouchend = () => {
    $('energyHover').textContent = '';
    cursor.classList.add('hidden');
  };
}

let schedRules = [];

function renderRules() {
  const list = $('ruleList');
  if (!schedRules.length) {
    list.innerHTML = '<div class="card-sub">暂无定时规则，点击右上角「+ 添加规则」创建</div>';
    return;
  }
  list.innerHTML = '';
  schedRules.forEach((r, i) => {
    const div = document.createElement('div');
    div.className = 'rule-item';
    div.innerHTML =
      `<div class="rule-row">` +
      `<input type="checkbox" ${r.enabled ? 'checked' : ''} onchange="schedRules[${i}].enabled=this.checked">` +
      `<input type="text" class="cron-in" value="${r.cron}" placeholder="0 8 * * *" oninput="schedRules[${i}].cron=this.value">` +
      `<select onchange="schedRules[${i}].action_on=(this.value==='1')">` +
      `<option value="1" ${r.action_on ? 'selected' : ''}>打开</option>` +
      `<option value="0" ${!r.action_on ? 'selected' : ''}>关闭</option>` +
      `</select>` +
      `<button class="btn-small" onclick="delRule(${i})">删</button>` +
      `</div>` +
      `<input type="text" value="${r.name || ''}" placeholder="备注名称（如：早上开灯）" oninput="schedRules[${i}].name=this.value">`;
    list.appendChild(div);
  });
}

function addRule() {
  if (schedRules.length >= 8) return toast('最多支持 8 条定时规则');
  schedRules.push({ enabled: true, action_on: true, cron: '0 8 * * *', name: '' });
  renderRules();
}

function delRule(i) {
  schedRules.splice(i, 1);
  renderRules();
}

async function loadSchedule() {
  try {
    const d = await api('/api/schedule');
    devTimeSynced = !!d.synced;
    if (d.time_ts) devTimeTs = d.time_ts;
    updateLiveClock();
    const b = $('ntpBadge');
    b.textContent = d.synced ? '已对时' : '未对时';
    b.className = d.synced ? 'badge ok' : 'badge ap';
    $('autoNtp').checked = d.auto_ntp !== false;
    $('ntpServer').value = d.ntp_server || 'ntp.aliyun.com';
    $('unsyncedAct').value = String(d.unsynced_action ?? 0);
    schedRules = Array.isArray(d.rules) ? d.rules : [];
    renderRules();
  } catch (e) {
    toast('读取定时配置失败');
  }
}

async function saveSchedule() {
  const payload = {
    auto_ntp: $('autoNtp').checked,
    ntp_server: $('ntpServer').value.trim() || 'ntp.aliyun.com',
    unsynced_action: parseInt($('unsyncedAct').value, 10) || 0,
    rules: schedRules.map((r) => ({
      enabled: !!r.enabled,
      action_on: !!r.action_on,
      cron: (r.cron || '').trim(),
      name: (r.name || '').trim(),
    })).filter((r) => r.cron.length > 0),
  };
  try {
    await api('/api/schedule', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(payload),
    });
    toast('定时设置已保存');
    loadSchedule();
  } catch (e) {
    toast('保存失败，请检查 Cron 格式（5 段）');
  }
}

async function syncNtpNow() {
  try {
    await api('/api/time/ntp', { method: 'POST' });
    toast('已发起 NTP 对时，请稍候 2~3 秒');
    setTimeout(loadSchedule, 2500);
  } catch (e) {
    toast('对时请求失败');
  }
}

async function syncBrowserTime() {
  const epoch = Math.floor(Date.now() / 1000);
  try {
    await api('/api/time/set', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ epoch }),
    });
    toast('已同步本机时间');
    loadSchedule();
    pollStatus();
  } catch (e) {
    toast('校时失败: ' + e.message);
  }
}

async function setManualTime() {
  const val = $('manualTime').value;
  if (!val) return toast('请先选择日期和时间');
  const epoch = Math.floor(new Date(val).getTime() / 1000);
  if (!epoch || Number.isNaN(epoch)) return toast('时间格式无效');
  try {
    await api('/api/time/set', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ epoch }),
    });
    toast('已手动设置设备时间');
    loadSchedule();
    pollStatus();
  } catch (e) {
    toast('设置失败: ' + e.message);
  }
}

async function loadHistory() {
  try {
    const h = await api('/api/history?range=' + currentRange);
    $('statPeak').textContent = (h.peak_w || 0).toFixed(1);
    $('statAvg').textContent = (h.avg_w || 0).toFixed(1);
    const wh = h.total_wh || 0;
    $('statWh').textContent = wh >= 1000 ? `${(wh / 1000).toFixed(3)} k` : wh.toFixed(2);
    renderPowerChart(h.power || []);
    renderEnergyChart(h.energy || []);
  } catch (e) {}
}

async function factoryReset() {
  if (!confirm('确定恢复出厂设置吗？将清除 Wi-Fi、设置、电量与历史曲线并重启！')) return;
  try {
    await api('/api/factory_reset', { method: 'POST' });
    toast('正在恢复出厂设置并重启，请稍后连接 MiPlug3 热点...', 5000);
  } catch (e) {
    toast('操作失败: ' + e.message);
  }
}

pollStatus();
loadHistory();
setInterval(() => {
  if (devTimeSynced && devTimeTs > 0) {
    devTimeTs++;
    updateLiveClock();
  }
}, 1000);
setInterval(pollStatus, 2000);
setInterval(loadHistory, 15000);
