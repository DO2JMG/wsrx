let activeTab = 'log';
let lastSpectrum = null;
let lastPeaks = null;
let peakHitboxes = [];
let lastPlotMeta = null;
let activeChannelFreqs = [];
let activeChannelDetails = [];
let spectrumAxisMinP = null;
let spectrumAxisMaxP = null;

let sondeMap = null;
let sondeMapLayers = new Map();
let sondeMapPredictionLayers = new Map();
let sondeMapLaunchLayers = new Map();
let sondeMapBurstLayers = new Map();
let sondeMapBoundsFitted = false;
let lastMapRefresh = 0;
let lastSondesData = [];
let mapAzElSerial = null;
let mapAzElInterval = null;
const MAP_HOURS = 12;
const MAP_REFRESH_MS = 10000;
const PREDICTION_COLOR = '#385b80';

const SONDE_FRESH_MAX_AGE_SEC = 180;

const MAP_LIVE_ONLY_KEY = 'wettersonde-map-live-only';
let mapLiveOnly = false;
try { mapLiveOnly = localStorage.getItem(MAP_LIVE_ONLY_KEY) === '1'; } catch (e) {}

const THEME_KEY = 'wettersonde-theme';

function getThemeColor(varName, fallback) {
  const v = getComputedStyle(document.documentElement).getPropertyValue(varName).trim();
  return v || fallback;
}

function applyTheme(theme) {
  document.documentElement.setAttribute('data-theme', theme);
  const btn = document.getElementById('themeToggle');
  if (btn) btn.textContent = theme === 'light' ? ' Day' : ' Night';
  try { localStorage.setItem(THEME_KEY, theme); } catch (e) {}
  if (lastSpectrum) drawSpectrum(lastSpectrum, lastPeaks);
  if (radarInterval) radarDrawFrame();
}

function initTheme() {
  let theme = 'dark';
  try {
    const saved = localStorage.getItem(THEME_KEY);
    if (saved === 'light' || saved === 'dark') {
      theme = saved;
    } else if (window.matchMedia && window.matchMedia('(prefers-color-scheme: light)').matches) {
      theme = 'light';
    }
  } catch (e) {}
  applyTheme(theme);
}

function toggleTheme() {
  const current = document.documentElement.getAttribute('data-theme') === 'light' ? 'light' : 'dark';
  applyTheme(current === 'light' ? 'dark' : 'light');
}

function iniValue(text, section, key) {
  if (!text) return null;
  const lines = String(text).split(/\r?\n/);
  let inSection = section === null;
  for (const rawLine of lines) {
    const line = rawLine.trim();
    if (!line || line.startsWith(';') || line.startsWith('#')) continue;
    const sectionMatch = line.match(/^\[(.+)\]$/);
    if (sectionMatch) {
      inSection = sectionMatch[1].trim().toLowerCase() === String(section).toLowerCase();
      continue;
    }
    if (!inSection) continue;
    const eq = line.indexOf('=');
    if (eq === -1) continue;
    const k = line.slice(0, eq).trim().toLowerCase();
    if (k === key.toLowerCase()) {
      return line.slice(eq + 1).trim();
    }
  }
  return null;
}

async function getJson(url) {
  const r = await fetch(url, { cache: 'no-store' });
  return await r.json();
}

async function getText(url) {
  const r = await fetch(url, { cache: 'no-store' });
  return await r.text();
}

function setText(id, value) {
  document.getElementById(id).textContent = value;
}

function setHtml(id, value) {
  document.getElementById(id).innerHTML = value;
}

function resizeCanvas(canvas, minW, minH) {
  const rect = canvas.getBoundingClientRect();
  const dpr = window.devicePixelRatio || 1;
  const w = Math.max(minW, Math.floor(rect.width * dpr));
  const h = Math.max(minH, Math.floor(rect.height * dpr));
  if (canvas.width !== w || canvas.height !== h) {
    canvas.width = w;
    canvas.height = h;
  }
  return { w, h, dpr };
}

function drawActiveChannelMarkers(ctx, freqs, minF, maxF, padL, padT, plotW, plotH, dpr) {
  if (!Array.isArray(freqs) || !freqs.length) return;
  const yBase = padT + plotH;
  const redFill = getThemeColor('--plot-channel-marker', '#d25a3a');
  const redStroke = getThemeColor('--plot-channel-marker-border', '#7f321e');
  const blueFill = getThemeColor('--plot-channel-fixed', '#3b82d6');
  const blueStroke = getThemeColor('--plot-channel-fixed-border', '#1d4f8f');
  const greenFill = getThemeColor('--plot-channel-rx', '#2fa84f');
  const greenStroke = getThemeColor('--plot-channel-rx-border', '#1b6b31');
  for (const item of freqs) {
    const f = Number(typeof item === 'object' && item ? item.frequency : item);
    if (!Number.isFinite(f)) continue;
    const det = typeof item === 'object' && item ? item : null;
    const state = det && det.receiving ? 'rx' : (det && det.fixed ? 'fixed' : 'detected');
    const markerFill = state === 'rx' ? greenFill : (state === 'fixed' ? blueFill : redFill);
    const markerStroke = state === 'rx' ? greenStroke : (state === 'fixed' ? blueStroke : redStroke);
    if (f < minF || f > maxF) continue;
    const xx = padL + (f - minF) / (maxF - minF || 1) * plotW;
    const half = 6 * dpr;
    const topY = yBase + 2 * dpr;
    const tipY = yBase + 12 * dpr;
    ctx.fillStyle = markerFill;
    ctx.strokeStyle = markerStroke;
    ctx.lineWidth = 1 * dpr;
    ctx.beginPath();
    ctx.moveTo(xx - half, topY);
    ctx.lineTo(xx + half, topY);
    ctx.lineTo(xx, tipY);
    ctx.closePath();
    ctx.fill();
    ctx.stroke();
  }
}

let cachedCallsign = '';
let cachedStation = null;
let lastConfigFetch = 0;
const CONFIG_REFRESH_MS = 5000;

function parseStation(configText) {
  const lat = parseFloat(iniValue(configText, 'station', 'lat'));
  const lon = parseFloat(iniValue(configText, 'station', 'lon'));
  const alt = parseFloat(iniValue(configText, 'station', 'alt'));
  if (!Number.isFinite(lat) || !Number.isFinite(lon) || (lat === 0 && lon === 0)) return null;
  return { lat, lon, alt: Number.isFinite(alt) ? alt : null };
}

async function refreshStatus() {
  try {
    const s = await getJson('/api/status');
    setHtml('running', s.running ? '<span class="ok">running</span>' : '<span class="bad">stopped</span>');
    setText('pid', s.pid || '-');
    const now = Date.now();
    if (now - lastConfigFetch > CONFIG_REFRESH_MS) {
      lastConfigFetch = now;
      try {
        const configText = await getText('/api/config');
        const callsign = iniValue(configText, 'station', 'callsign');
        cachedCallsign = callsign || '';
        cachedStation = parseStation(configText);
        updateStationMarker();
      } catch (e) {
        cachedCallsign = '';
      }
    }
    setHtml('path', cachedCallsign ? ('Receiver: <span class="header-value">' + escapeHtml(cachedCallsign) + '</span>') : '');
    setHtml('title', cachedCallsign ? ('Webinterface wsrx: ' + escapeHtml(cachedCallsign) + '') : '');
    setText('statusText', s.raw || '');
    const channels = s.channels || [];
    activeChannelFreqs = channels.map(x => Number(x)).filter(x => Number.isFinite(x));
    activeChannelDetails = Array.isArray(s.channel_details) ? s.channel_details : [];
    setText('channelCount', channels.length);
    if (activeChannelDetails.length) {
      setHtml('channels', activeChannelDetails.map(c => {
        const title = (c.fixed ? 'fixed channel' : 'detected by scan') + (c.receiving ? ', decoding' : ', waiting for frames');
        return '<span title="' + title + '">' + escapeHtml(c.frequency) + ' MHz</span>';
      }).join(''));
    } else {
      setHtml('channels', channels.map(x => '<span>' + x + ' MHz</span>').join(''));
    }
    setText('updated', new Date().toLocaleString());
  } catch (e) {
    activeChannelFreqs = [];
    activeChannelDetails = [];
    setHtml('running', '<span class="bad">error</span>');
  }
}

function setLogText(t) {
  const el = document.getElementById('logText');
  const nearBottom = (el.scrollTop + el.clientHeight + 40) >= el.scrollHeight;
  el.textContent = t;
  if (nearBottom || activeTab === 'log') el.scrollTop = el.scrollHeight;
}

function drawSpectrum(spec, peaksDoc) {
  const canvas = document.getElementById('spectrumCanvas');
  const info = document.getElementById('spectrumInfo');
  if (!canvas || !info) return;

  const { w, h, dpr } = resizeCanvas(canvas, 320, 180);

  const ctx = canvas.getContext('2d');
  ctx.clearRect(0, 0, w, h);
  ctx.fillStyle = getThemeColor('--spec-bg', '#000000');
  ctx.fillRect(0, 0, w, h);

  const points = spec && Array.isArray(spec.points) ? spec.points : [];
  if (!points.length) {
    ctx.fillStyle = getThemeColor('--spec-empty-text', '#8b949e');
    ctx.font = `${13 * dpr}px system-ui`;
    ctx.fillText(spec && spec.error ? spec.error : 'No live spectrum available yet', 14 * dpr, 28 * dpr);
    info.textContent = 'Live spectrum: no data';
    lastPlotMeta = null;
    peakHitboxes = [];
    return;
  }

  const padL = 48 * dpr;
  const padR = 16 * dpr;
  const padT = 30 * dpr;
  const padB = 40 * dpr;
  const plotW = w - padL - padR;
  const plotH = h - padT - padB;

  let minF = points[0][0], maxF = points[0][0];
  let minP = points[0][1], maxP = points[0][1];
  for (const p of points) {
    if (p[0] < minF) minF = p[0];
    if (p[0] > maxF) maxF = p[0];
    if (p[1] < minP) minP = p[1];
    if (p[1] > maxP) maxP = p[1];
  }
  const trig = Number((peaksDoc && peaksDoc.trigger_db) ?? spec.trigger_db);
  const noise = Number((peaksDoc && peaksDoc.noise_floor_db) ?? spec.noise_floor_db);
  if (Number.isFinite(trig)) {
    minP = Math.min(minP, trig - 4);
    maxP = Math.max(maxP, trig + 4);
  }
  minP = Math.floor(minP / 5) * 5;
  maxP = Math.ceil(maxP / 5) * 5;
  if (maxP - minP < 20) { maxP += 10; minP -= 10; }

  if (spectrumAxisMinP === null || spectrumAxisMaxP === null) {
    spectrumAxisMinP = minP;
    spectrumAxisMaxP = maxP;
  } else {
    const axisSmoothing = 0.25;
    spectrumAxisMinP += (minP - spectrumAxisMinP) * axisSmoothing;
    spectrumAxisMaxP += (maxP - spectrumAxisMaxP) * axisSmoothing;
  }
  minP = Math.floor(spectrumAxisMinP / 5) * 5;
  maxP = Math.ceil(spectrumAxisMaxP / 5) * 5;

  const x = f => padL + (f - minF) / (maxF - minF || 1) * plotW;
  const y = p => padT + (maxP - p) / (maxP - minP || 1) * plotH;

  const gridColor = getThemeColor('--spec-grid', '#507ba8');
  const axisTextColor = getThemeColor('--spec-axis-text', '#507ba8');
  const lineColor = getThemeColor('--spec-line', '#507ba8');
  const triggerColor = getThemeColor('--spec-trigger', '#bf702b');
  const peakColor = getThemeColor('--spec-peak', '#83c1ee');
  const peakLineColor = getThemeColor('--spec-peak-line', '#296481');
  const axisTitleColor = getThemeColor('--spec-axis-title', '#c9d1d9');

  ctx.strokeStyle = gridColor;
  ctx.lineWidth = 1 * dpr;
  ctx.beginPath();
  for (let i = 0; i <= 5; i++) {
    const yy = padT + i * plotH / 5;
    ctx.moveTo(padL, yy);
    ctx.lineTo(w - padR, yy);
  }
  ctx.stroke();

  ctx.fillStyle = axisTextColor;
  ctx.font = `${11 * dpr}px system-ui`;
  ctx.textAlign = 'right';
  ctx.textBaseline = 'middle';
  for (let i = 0; i <= 5; i++) {
    const val = maxP - i * (maxP - minP) / 5;
    ctx.fillText(val.toFixed(0), padL - 6 * dpr, padT + i * plotH / 5);
  }
  ctx.textAlign = 'center';
  ctx.textBaseline = 'top';
  for (let i = 0; i <= 5; i++) {
    const val = minF + i * (maxF - minF) / 5;
    ctx.fillText(val.toFixed(3).replace(/0+$/, '').replace(/\.$/, ''), padL + i * plotW / 5, h - padB + 8 * dpr);
  }

  if (Number.isFinite(trig)) {
    ctx.strokeStyle = triggerColor;
    ctx.setLineDash([6 * dpr, 5 * dpr]);
    ctx.beginPath();
    ctx.moveTo(padL, y(trig));
    ctx.lineTo(w - padR, y(trig));
    ctx.stroke();
    ctx.setLineDash([]);
  }

  ctx.strokeStyle = lineColor;
  ctx.lineWidth = 1 * dpr;
  ctx.beginPath();
  points.forEach((p, i) => {
    const xx = x(p[0]);
    const yy = y(p[1]);
    if (i === 0) ctx.moveTo(xx, yy);
    else ctx.lineTo(xx, yy);
  });
  ctx.stroke();

  const peaks = peaksDoc && Array.isArray(peaksDoc.peaks) ? peaksDoc.peaks : [];
  peakHitboxes = [];
  for (const pk of peaks) {
    const xx = x(pk[0]);
    const yy = y(pk[1]);
    ctx.fillStyle = peakColor;
    ctx.beginPath();
    ctx.arc(xx, yy, 5 * dpr, 0, Math.PI * 2);
    ctx.fill();
    ctx.strokeStyle = peakLineColor;
    ctx.beginPath();
    ctx.moveTo(xx, yy);
    ctx.lineTo(xx, padT);
    ctx.stroke();
    peakHitboxes.push({ xCss: xx / dpr, yCss: yy / dpr, freqMhz: pk[0], powerDb: pk[1] });
  }

  drawActiveChannelMarkers(ctx, activeChannelDetails.length ? activeChannelDetails : activeChannelFreqs, minF, maxF, padL, padT, plotW, plotH, dpr);

  const legend = [
    { label: 'Power (dB)', stroke: lineColor, fill: 'transparent', dash: false },
    { label: 'Threshold', stroke: triggerColor, fill: 'transparent', dash: true },
    { label: 'Peaks', stroke: peakColor, fill: peakColor, dash: false }
  ];
  ctx.font = `${12 * dpr}px system-ui`;
  ctx.textBaseline = 'middle';
  ctx.textAlign = 'left';
  const boxW = 22 * dpr, boxH = 11 * dpr, gapIn = 6 * dpr, gapOut = 16 * dpr;
  const legendW = legend.reduce((acc, it) => acc + boxW + gapIn + ctx.measureText(it.label).width, 0) + gapOut * (legend.length - 1);
  let lx = padL + (plotW - legendW) / 2;
  const ly = 14 * dpr;
  for (const it of legend) {
    ctx.fillStyle = it.fill;
    ctx.fillRect(lx, ly - boxH / 2, boxW, boxH);
    ctx.strokeStyle = it.stroke;
    ctx.lineWidth = 1 * dpr;
    if (it.dash) ctx.setLineDash([3 * dpr, 2 * dpr]);
    ctx.strokeRect(lx + 0.5, ly - boxH / 2 + 0.5, boxW - 1, boxH - 1);
    ctx.setLineDash([]);
    ctx.fillStyle = axisTitleColor;
    ctx.fillText(it.label, lx + boxW + gapIn, ly);
    lx += boxW + gapIn + ctx.measureText(it.label).width + gapOut;
  }

  lastPlotMeta = { points, minF, maxF, padL, padT, plotW, plotH, dpr };

  ctx.fillStyle = axisTitleColor;
  ctx.font = `${12 * dpr}px system-ui`;
  ctx.textAlign = 'right';
  ctx.textBaseline = 'bottom';
  ctx.fillText('Frequency (MHz)', w - padR, h - 4 * dpr);
  ctx.save();
  ctx.translate(12 * dpr, padT + plotH / 2);
  ctx.rotate(-Math.PI / 2);
  ctx.textAlign = 'center';
  ctx.fillText('Power (dB)', 0, 0);
  ctx.restore();

  const peakText = peaks.length
    ? peaks.map(p => `<span class="scanner-value">${p[0].toFixed(3)}</span> MHz`).join(', ')
    : 'none';
  const liveTs = spec.timestamp || '-';
  const scanTs = peaksDoc && peaksDoc.timestamp ? peaksDoc.timestamp : '-';
  const noiseText = Number.isFinite(noise) ? noise.toFixed(1) : '-';
  const trigText = Number.isFinite(trig) ? trig.toFixed(1) : '-';
  info.innerHTML = `Live: <span class="scanner-value">${escapeHtml(liveTs)}</span> | ` +
    `Last scan: <span class="scanner-value">${escapeHtml(scanTs)}</span> | ` +
    `Noise <span class="scanner-value">${noiseText}</span> dB | ` +
    `Trigger <span class="scanner-value">${trigText}</span> dB | ` +
    `Peaks: ${peakText}`;
}

const spectrumBinSmoothed = new Map();

const SPECTRUM_MIN_PEAK_HZ = 1500;

function removeNarrowSpikes(points, minWidthHz) {
  if (!Array.isArray(points) || points.length < 3 || !(minWidthHz > 0)) return points;
  const steps = [];
  for (let i = 1; i < points.length; i++) {
    const d = (points[i][0] - points[i - 1][0]) * 1e6;
    if (d > 0) steps.push(d);
  }
  if (!steps.length) return points;
  steps.sort((a, b) => a - b);
  const binHz = steps[Math.floor(steps.length / 2)];
  const k = Math.round(minWidthHz / binHz);
  if (k < 2) return points;
  const a = Math.floor((k - 1) / 2);
  const b = k - 1 - a;
  const n = points.length;
  const eroded = new Array(n);
  for (let i = 0; i < n; i++) {
    let m = Infinity;
    for (let j = Math.max(0, i - a); j <= Math.min(n - 1, i + b); j++) if (points[j][1] < m) m = points[j][1];
    eroded[i] = m;
  }
  const out = new Array(n);
  for (let i = 0; i < n; i++) {
    let m = -Infinity;
    for (let j = Math.max(0, i - b); j <= Math.min(n - 1, i + a); j++) if (eroded[j] > m) m = eroded[j];
    out[i] = [points[i][0], Math.min(points[i][1], m)];
  }
  return out;
}

function smoothSpectrumPoints(points) {
  const alpha = 0.35;
  const seen = new Set();
  const out = points.map(p => {
    const freq = p[0];
    const key = Math.round(freq * 1e6);
    seen.add(key);
    const prev = spectrumBinSmoothed.get(key);
    const smoothed = (prev === undefined) ? p[1] : prev + (p[1] - prev) * alpha;
    spectrumBinSmoothed.set(key, smoothed);
    return [freq, smoothed];
  });

  for (const key of Array.from(spectrumBinSmoothed.keys())) {
    if (!seen.has(key)) spectrumBinSmoothed.delete(key);
  }
  return out;
}

async function refreshSpectrum() {
  try {
    const [spec, peaks] = await Promise.all([
      getJson('/api/spectrum'),
      getJson('/api/peaks')
    ]);
    if (spec && Array.isArray(spec.points) && spec.points.length) {
      spec.points = smoothSpectrumPoints(removeNarrowSpikes(spec.points, SPECTRUM_MIN_PEAK_HZ));
    }
    lastSpectrum = spec;
    lastPeaks = peaks;
    drawSpectrum(lastSpectrum, lastPeaks);
  } catch (e) {
    drawSpectrum({ error: 'Spectrum could not be loaded', points: [] }, { peaks: [] });
  }
}

function escapeHtml(v) {
  return String(v).replace(/[&<>"']/g, c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
}

function fmtAltitude(v) {
  if (v === null || v === undefined || Number.isNaN(Number(v))) return '-';
  return Number(v).toFixed(1) + ' m';
}

function fmtDistance(v) {
  if (v === null || v === undefined || Number.isNaN(Number(v))) return '-';
  return Number(v).toFixed(1) + ' km';
}

function fmtDistanceBearing(distKm, bearing, elevation) {
  const dist = fmtDistance(distKm);
  const parts = [];
  if (bearing !== null && bearing !== undefined && !Number.isNaN(Number(bearing))) {
    parts.push(Number(bearing).toFixed(0) + '\u00b0 az');
  }
  if (elevation !== null && elevation !== undefined && !Number.isNaN(Number(elevation))) {
    parts.push(Number(elevation).toFixed(1) + '\u00b0 el');
  }
  if (!parts.length) return dist;
  return dist === '-' ? parts.join(', ') : dist + ', ' + parts.join(', ');
}

function fmtFrequency(v, digits = 3) {
  if (v === null || v === undefined || Number.isNaN(Number(v))) return '-';
  return Number(v).toFixed(digits) + ' MHz';
}

function fmtTime(v) {
  if (!v) return '-';
  return String(v).replace('T', ' ').replace('.000Z', ' UTC').replace('Z', ' UTC');
}

function fmtSondeType(v) {
  if (v === null || v === undefined || v === '') return '-';
  const s = String(v);
  const idx = s.lastIndexOf(':');
  return idx === -1 ? s : s.slice(idx + 1);
}

let radiosondesHours = 12;
const ACTIVE_SONDE_MAX_AGE_SEC = 600;
let sondesCache = new Map();

function renderRadiosondesTable() {
  const rows = document.getElementById('radiosondeRows');
  if (!rows) return;
  const sondes = Array.from(sondesCache.values());
  if (!sondes.length) {
    rows.innerHTML = '<tr><td class="empty" colspan="9">No radiosonde logs found for this time range</td></tr>';
    return;
  }
  sondes.sort((a, b) => (b.modified || 0) - (a.modified || 0));
  rows.innerHTML = sondes.map(s => `
    <tr data-serial="${escapeHtml(s.serial || '')}">
      <td>${s.serial || '-'}</td>
      <td>${s.launchsite || '-'}</td>
      <td>${fmtFrequency(s.frequency, 2)}</td>
      <td>${fmtSondeType(s.type)}</td>
      <td>${fmtAltitude(s.first_altitude)}</td>
      <td>${fmtAltitude(s.last_altitude)}</td>
      <td>${fmtDistanceBearing(s.distance_km, s.bearing_deg, s.elevation_deg)}</td>
      <td>${s.frames ?? '-'}</td>
      <td>${fmtTime(s.last_time)}</td>
    </tr>
  `).join('');
  rows.querySelectorAll('tr[data-serial]').forEach(tr => {
    tr.addEventListener('click', () => openSondeDetail(tr.dataset.serial));
  });
}

async function loadRadiosondesFull() {
  try {
    const data = await getJson('/api/radiosondes?hours=' + radiosondesHours);
    const sondes = Array.isArray(data.radiosondes) ? data.radiosondes : [];
    sondesCache = new Map(sondes.map(s => [s.serial, s]));
    renderRadiosondesTable();
  } catch (e) {
    const rows = document.getElementById('radiosondeRows');
    if (rows) rows.innerHTML = '<tr><td class="empty" colspan="9">Could not load radiosonde list</td></tr>';
  }
}

function mergeSondeRecord(existing, incoming) {
  const merged = existing ? { ...existing } : {};
  for (const key of Object.keys(incoming)) {
    const v = incoming[key];
    if (v === null || v === undefined || v === '') continue;
    merged[key] = v;
  }
  return merged;
}

async function refreshRadiosondesActive() {
  try {
    const data = await getJson('/api/radiosondes?active_sec=' + ACTIVE_SONDE_MAX_AGE_SEC);
    const sondes = Array.isArray(data.radiosondes) ? data.radiosondes : [];
    for (const s of sondes) sondesCache.set(s.serial, mergeSondeRecord(sondesCache.get(s.serial), s));
    renderRadiosondesTable();
  } catch (e) {

  }
}

async function refreshCpu() {
  try {
    const c = await getJson('/api/cpu');
    const pct = Number(c.cpu_percent);
    setText('cpuLoad', Number.isFinite(pct) ? (pct.toFixed(1) + '%') : '-');
  } catch (e) {
    setText('cpuLoad', '-');
  }
}

const TRACK_COLOR = '#0f6799';
let sondeIcon = null;
let predictionIcon = null;
let launchIcon = null;
let burstIcon = null;
let stationIcon = null;
let stationMarker = null;
let sondeMapStationCentered = false;

const STATION_COLOR = '#3b99fc';
const STATION_HALO = 'rgba(59, 153, 252, 0.22)';
const STATION_HALO_EDGE = 'rgba(59, 153, 252, 0.45)';

function stationIconHtml() {
  const center = 'position:absolute;left:50%;top:50%;border-radius:50%;box-sizing:border-box;';
  return '<div style="' + center + 'width:36px;height:36px;margin:-18px 0 0 -18px;' +
      'background:' + STATION_HALO + ';border:1px solid ' + STATION_HALO_EDGE + ';"></div>' +
    '<div style="' + center + 'width:18px;height:18px;margin:-9px 0 0 -9px;' +
      'background:' + STATION_COLOR + ';border:3px solid #fff;box-shadow:0 1px 4px rgba(0,0,0,0.45);"></div>';
}

function stationTooltipHtml(st) {
  const name = cachedCallsign ? escapeHtml(cachedCallsign) : 'Receiver';
  const altText = st.alt !== null ? ' · ' + st.alt.toFixed(0) + ' m' : '';
  return '<b>' + name + '</b><br>Receiver<br>' + st.lat.toFixed(5) + ', ' + st.lon.toFixed(5) + altText;
}

function updateStationMarker() {
  if (!sondeMap || !stationIcon) return;
  if (!cachedStation) {
    if (stationMarker) { sondeMap.removeLayer(stationMarker); stationMarker = null; }
    return;
  }
  const latlng = [cachedStation.lat, cachedStation.lon];
  const html = stationTooltipHtml(cachedStation);
  if (!stationMarker) {
    stationMarker = L.marker(latlng, { icon: stationIcon, zIndexOffset: -1000, keyboard: false }).addTo(sondeMap);
    stationMarker.bindTooltip(html, { direction: 'top', className: 'balloon-label' });
  } else {
    stationMarker.setLatLng(latlng);
    stationMarker.setTooltipContent(html);
  }
}

function initSondeMap() {
  if (sondeMap || typeof L === 'undefined') return;
  const container = document.getElementById('sondeMap');
  if (!container) return;
  sondeMap = cachedStation
    ? L.map('sondeMap').setView([cachedStation.lat, cachedStation.lon], 9)
    : L.map('sondeMap').setView([52, 8], 7);
  sondeMapStationCentered = !!cachedStation;
  L.tileLayer('https://tile.openstreetmap.org/{z}/{x}/{y}.png', {
    maxZoom: 19,
    attribution: '&copy; <a href="http://www.openstreetmap.org/copyright">OpenStreetMap</a>'
  }).addTo(sondeMap);
  sondeIcon = L.icon({
    iconUrl: 'ballon.png',
    iconSize: [16, 21],
    iconAnchor: [7, 18],
    popupAnchor: [1, 1]
  });
  predictionIcon = L.icon({
    iconUrl: 'target.png',
    iconSize: [14, 14],
    iconAnchor: [7, 7],
    popupAnchor: [1, 1]
  });
  launchIcon = L.icon({
    iconUrl:
      'data:image/svg+xml;utf8,' +
      encodeURIComponent(
        '<svg width="13" height="13" viewBox="0 0 13 13" xmlns="http://www.w3.org/2000/svg">' +
        '<polygon points="6.5,12 1,1 12,1" fill="#678eb9" stroke="#436c98" stroke-width="1"/>' +
        '</svg>'
      ),
    iconSize: [13, 13],
    iconAnchor: [6.5, 13],
    popupAnchor: [0, -13]
  });
  burstIcon = L.icon({
    iconUrl: 'burst.png',
    iconSize: [15, 15],
    iconAnchor: [7, 7],
    popupAnchor: [1, 1],
    className: 'sonde-burst-icon'
  });
  stationIcon = L.divIcon({
    className: 'station-dot',
    html: stationIconHtml(),
    iconSize: [36, 36],
    iconAnchor: [18, 18],
    tooltipAnchor: [0, -10]
  });
  updateStationMarker();

  initMapLiveFilterButton();
  initMapFullscreenButton();
  initMapAzElBox();
  initMapResizeObserver(container);
}

function initMapResizeObserver(container) {
  if (typeof ResizeObserver === 'undefined') return;
  let pending = null;
  const ro = new ResizeObserver(() => {
    if (pending) return;
    pending = requestAnimationFrame(() => {
      pending = null;
      if (sondeMap) sondeMap.invalidateSize();
    });
  });
  ro.observe(container);
}

function initMapFullscreenButton() {
  const btn = document.getElementById('mapFullscreenBtn');
  const wrap = document.querySelector('#mapview .map-wrap');
  if (!btn || !wrap) return;
  const requestFs = wrap.requestFullscreen || wrap.webkitRequestFullscreen;
  const exitFs = document.exitFullscreen || document.webkitExitFullscreen;
  if (!requestFs || !exitFs) { btn.style.display = 'none'; return; }

  const isFullscreen = () =>
    document.fullscreenElement === wrap || document.webkitFullscreenElement === wrap;

  const update = () => {
    const fs = isFullscreen();
    btn.textContent = fs ? 'Exit fullscreen' : 'Fullscreen';
    btn.setAttribute('aria-pressed', fs ? 'true' : 'false');
    if (sondeMap) sondeMap.invalidateSize();
  };

  btn.addEventListener('click', () => {
    if (isFullscreen()) {
      exitFs.call(document);
    } else {
      requestFs.call(wrap);
    }
  });
  document.addEventListener('fullscreenchange', update);
  document.addEventListener('webkitfullscreenchange', update);
  update();
}

function initMapAzElBox() {
  const box = document.getElementById('mapAzElBox');
  if (!box) return;
  if (typeof L !== 'undefined') {
    L.DomEvent.disableClickPropagation(box);
    L.DomEvent.disableScrollPropagation(box);
  }
  const closeBtn = document.getElementById('mapAzElClose');
  if (closeBtn) closeBtn.addEventListener('click', () => deselectMapSonde());
  if (sondeMap) sondeMap.on('click', () => deselectMapSonde());
  if (mapAzElInterval) clearInterval(mapAzElInterval);
  mapAzElInterval = setInterval(updateMapAzElBox, 1000);
}

function selectMapSonde(serial) {
  mapAzElSerial = serial;
  const box = document.getElementById('mapAzElBox');
  if (box) box.classList.add('visible');
  const serialEl = document.getElementById('mapAzElSerial');
  if (serialEl) serialEl.textContent = serial;
  updateMapAzElBox();
}

function deselectMapSonde() {
  mapAzElSerial = null;
  const box = document.getElementById('mapAzElBox');
  if (box) box.classList.remove('visible');
}

function updateMapAzElBox() {
  if (!mapAzElSerial) return;
  const box = document.getElementById('mapAzElBox');
  if (!box) return;

  const timeEl = document.getElementById('mapAzElTime');
  if (timeEl) timeEl.textContent = new Date().toISOString().slice(11, 19) + ' UTC';

  const s = lastSondesData.find(x => x.serial === mapAzElSerial);
  const az = s && Number.isFinite(s.bearing_deg) ? Number(s.bearing_deg) : null;
  const el = s && Number.isFinite(s.elevation_deg) ? Number(s.elevation_deg) : null;
  const dist = s && Number.isFinite(s.distance_km) ? Number(s.distance_km) : null;

  const dataEl = document.getElementById('mapAzElData');
  if (dataEl) {
    dataEl.innerHTML =
      '<div class="map-azel-row"><span>Azimuth</span><span>' + (az !== null ? az.toFixed(0) + '°' : '-') + '</span></div>' +
      '<div class="map-azel-row"><span>Elevation</span><span>' + (el !== null ? el.toFixed(1) + '°' : '-') + '</span></div>' +
      '<div class="map-azel-row"><span>Distance</span><span>' + (dist !== null ? dist.toFixed(1) + ' km' : '-') + '</span></div>';
  }
  const needle = document.getElementById('mapAzElNeedle');
  if (needle) needle.style.transform = 'rotate(' + (az !== null ? az : 0) + 'deg)';
}

function updateMapLiveFilterButton(btn) {
  btn.classList.toggle('active', mapLiveOnly);
  btn.setAttribute('aria-pressed', mapLiveOnly ? 'true' : 'false');
}

function initMapLiveFilterButton() {
  const btn = document.getElementById('mapLiveFilterBtn');
  if (!btn) return;
  updateMapLiveFilterButton(btn);
  btn.addEventListener('click', () => {
    mapLiveOnly = !mapLiveOnly;
    try { localStorage.setItem(MAP_LIVE_ONLY_KEY, mapLiveOnly ? '1' : '0'); } catch (e) {}
    updateMapLiveFilterButton(btn);
    sondeMapBoundsFitted = false;
    refreshSondeMap();
  });
}

function sondeLabelHtml(s) {
  const freqText = Number.isFinite(s.frequency) ? Number(s.frequency).toFixed(3) + 'MHz' : null;
  let html = '<b>' + escapeHtml(s.serial) + '</b>' + (freqText ? ' - ' + freqText : '');

  const nowSec = Date.now() / 1000;
  const stale = Number.isFinite(s.modified) && (nowSec - s.modified) > SONDE_FRESH_MAX_AGE_SEC;
  const color = stale ? '#900000' : '#436c98';
  const altText = Number.isFinite(s.last_altitude) ? Number(s.last_altitude).toFixed(1) + 'm' : '-';
  const vText = Number.isFinite(s.vel_v) ? Number(s.vel_v).toFixed(1) + 'm/s' : '-';
  const hText = Number.isFinite(s.vel_h) ? (Number(s.vel_h) * 3.6).toFixed(1) + 'km/h' : '-';
  html += '<br><b><font color="' + color + '">' + altText + '</font> ' + vText + ' ' + hText + '</b>';
  return html;
}

function bindSondeInteractivity(marker, serial) {
  marker.on('click', () => selectMapSonde(serial));
  marker.on('tooltipopen', () => {
    const tooltip = marker.getTooltip();
    const el = tooltip && tooltip.getElement();
    if (!el || el.dataset.sondeClickBound === '1') return;
    el.dataset.sondeClickBound = '1';
    L.DomEvent.on(el, 'click', (ev) => {
      L.DomEvent.stop(ev);
      selectMapSonde(serial);
    });
  });
}

function renderSondePrediction(s, allPoints) {
  const pred = s.prediction;
  const track = pred && Array.isArray(pred.track)
    ? pred.track.filter(p => Number.isFinite(p[0]) && Number.isFinite(p[1])).map(p => [p[0], p[1]])
    : [];
  if (!track.length) return false;

  allPoints.push(...track);
  const landing = pred.landing && Number.isFinite(pred.landing.lat) && Number.isFinite(pred.landing.lon)
    ? [pred.landing.lat, pred.landing.lon]
    : null;
  if (landing) allPoints.push(landing);

  const landingTimeText = pred.landing && pred.landing.time ? fmtTime(pred.landing.time) : '-';
  const landingAltText = pred.landing && Number.isFinite(pred.landing.alt) ? fmtAltitude(pred.landing.alt) : '-';
  const landingTooltip = '<b>Predicted landing</b><br>' + landingAltText + '<br>' + landingTimeText;

  let entry = sondeMapPredictionLayers.get(s.serial);
  if (!entry) {
    const line = L.polyline(track, {
      color: PREDICTION_COLOR, weight: 2, opacity: 0.85, dashArray: '4, 6'
    }).addTo(sondeMap);
    let marker = null;
    if (landing) {
      marker = L.marker(landing, { icon: predictionIcon }).addTo(sondeMap);
      marker.bindTooltip(landingTooltip, { direction: 'top', className: 'balloon-label' });
    }
    sondeMapPredictionLayers.set(s.serial, { line, marker });
  } else {
    entry.line.setLatLngs(track);
    if (landing) {
      if (!entry.marker) {
        entry.marker = L.marker(landing, { icon: predictionIcon }).addTo(sondeMap);
      } else {
        entry.marker.setLatLng(landing);
      }
      entry.marker.setTooltipContent(landingTooltip);
    } else if (entry.marker) {
      sondeMap.removeLayer(entry.marker);
      entry.marker = null;
    }
  }
  return true;
}

function renderSondeLaunchBurst(s, track, allPoints) {
  if (track.length < 2) {
    const existingLaunch = sondeMapLaunchLayers.get(s.serial);
    if (existingLaunch) { sondeMap.removeLayer(existingLaunch); sondeMapLaunchLayers.delete(s.serial); }
    const existingBurst = sondeMapBurstLayers.get(s.serial);
    if (existingBurst) { sondeMap.removeLayer(existingBurst); sondeMapBurstLayers.delete(s.serial); }
    return false;
  }

  const launch = track[0];
  const falling = Number.isFinite(s.vel_v) && s.vel_v < 0;
  let burst = null;
  if (falling) {
    for (const p of track) {
      if (Number.isFinite(p[2]) && (!burst || p[2] > burst[2])) burst = p;
    }
  }

  const launchLatLng = [launch[0], launch[1]];
  allPoints.push(launchLatLng);
  const launchAltText = Number.isFinite(launch[2]) ? fmtAltitude(launch[2]) : '-';
  const launchTimeText = launch[3] ? fmtTime(launch[3]) : '-';
  const launchTooltip = '<b>First position</b><br>at altitude ' + launchAltText + '<br>' + launchTimeText;

  let launchMarker = sondeMapLaunchLayers.get(s.serial);
  if (!launchMarker) {
    launchMarker = L.marker(launchLatLng, { icon: launchIcon }).addTo(sondeMap);
    launchMarker.bindTooltip(launchTooltip, { direction: 'top', className: 'balloon-label' });
    sondeMapLaunchLayers.set(s.serial, launchMarker);
  } else {
    launchMarker.setLatLng(launchLatLng);
    launchMarker.setTooltipContent(launchTooltip);
  }

  if (burst) {
    const burstLatLng = [burst[0], burst[1]];
    allPoints.push(burstLatLng);
    const burstAltText = fmtAltitude(burst[2]);
    const burstTimeText = burst[3] ? fmtTime(burst[3]) : '-';
    const burstTooltip = '<b>Burst</b><br>at altitude ' + burstAltText + '<br>' + burstTimeText;

    let burstMarker = sondeMapBurstLayers.get(s.serial);
    if (!burstMarker) {
      burstMarker = L.marker(burstLatLng, { icon: burstIcon }).addTo(sondeMap);
      burstMarker.bindTooltip(burstTooltip, { direction: 'top', className: 'balloon-label' });
      sondeMapBurstLayers.set(s.serial, burstMarker);
    } else {
      burstMarker.setLatLng(burstLatLng);
      burstMarker.setTooltipContent(burstTooltip);
    }
  } else {
    const existingBurst = sondeMapBurstLayers.get(s.serial);
    if (existingBurst) { sondeMap.removeLayer(existingBurst); sondeMapBurstLayers.delete(s.serial); }
  }

  return true;
}

async function refreshSondeMap() {
  if (!sondeMap) return;
  let data;
  try {
    data = await getJson('/api/radiosondes?hours=' + MAP_HOURS + '&tracks=1');
  } catch (e) {
    return;
  }

  let sondes = Array.isArray(data.radiosondes) ? data.radiosondes : [];
  lastSondesData = sondes;
  const totalCount = sondes.length;
  if (mapLiveOnly) {
    const nowSec = Date.now() / 1000;
    sondes = sondes.filter(s => Number.isFinite(s.modified) && (nowSec - s.modified) <= SONDE_FRESH_MAX_AGE_SEC);
  }
  const seen = new Set();
  const predSeen = new Set();
  const launchBurstSeen = new Set();
  const allPoints = [];

  for (const s of sondes) {
    if (!s.serial) continue;

    const track = Array.isArray(s.track)
      ? s.track.filter(p => Number.isFinite(p[0]) && Number.isFinite(p[1])).map(p => [p[0], p[1], p[2], p[3]])
      : [];
    let latlngs = track.map(p => [p[0], p[1]]);
    if (!latlngs.length && Number.isFinite(s.last_latitude) && Number.isFinite(s.last_longitude)) {
      latlngs = [[s.last_latitude, s.last_longitude]];
    }
    if (latlngs.length) {
      seen.add(s.serial);
      allPoints.push(...latlngs);

      const last = latlngs[latlngs.length - 1];
      const labelHtml = sondeLabelHtml(s);
      let entry = sondeMapLayers.get(s.serial);
      if (!entry) {
        const line = L.polyline(latlngs, { color: TRACK_COLOR, weight: 2, opacity: 0.8 }).addTo(sondeMap);
        const marker = L.marker(last, { icon: sondeIcon }).addTo(sondeMap);
        marker.bindTooltip(labelHtml, {
          permanent: true,
          direction: 'top',
          offset: [0, -20],
          opacity: 0.8,
          className: 'balloon-label',
          interactive: true
        });
        bindSondeInteractivity(marker, s.serial);
        entry = { line, marker };
        sondeMapLayers.set(s.serial, entry);
      } else {
        entry.line.setLatLngs(latlngs);
        entry.marker.setLatLng(last);
        entry.marker.setTooltipContent(labelHtml);
      }
    }

    if (renderSondePrediction(s, allPoints)) predSeen.add(s.serial);
    if (renderSondeLaunchBurst(s, track, allPoints)) launchBurstSeen.add(s.serial);
  }

  for (const [serial, entry] of sondeMapLayers) {
    if (!seen.has(serial)) {
      sondeMap.removeLayer(entry.line);
      sondeMap.removeLayer(entry.marker);
      sondeMapLayers.delete(serial);
    }
  }

  for (const [serial, entry] of sondeMapPredictionLayers) {
    if (!predSeen.has(serial)) {
      sondeMap.removeLayer(entry.line);
      if (entry.marker) sondeMap.removeLayer(entry.marker);
      sondeMapPredictionLayers.delete(serial);
    }
  }

  for (const [serial, marker] of sondeMapLaunchLayers) {
    if (!launchBurstSeen.has(serial)) {
      sondeMap.removeLayer(marker);
      sondeMapLaunchLayers.delete(serial);
    }
  }
  for (const [serial, marker] of sondeMapBurstLayers) {
    if (!launchBurstSeen.has(serial)) {
      sondeMap.removeLayer(marker);
      sondeMapBurstLayers.delete(serial);
    }
  }

  if (!sondeMapBoundsFitted && allPoints.length) {
    const fitPoints = cachedStation ? allPoints.concat([[cachedStation.lat, cachedStation.lon]]) : allPoints;
    sondeMap.fitBounds(fitPoints, { padding: [30, 30], maxZoom: 12 });
    sondeMapBoundsFitted = true;
  } else if (!sondeMapBoundsFitted && cachedStation && !sondeMapStationCentered) {
    sondeMap.setView([cachedStation.lat, cachedStation.lon], 9);
    sondeMapStationCentered = true;
  }

  updateMapAzElBox();

  const info = document.getElementById('mapInfo');
  if (info) {
    if (!totalCount) {
      info.textContent = 'No radiosondes received in the last ' + MAP_HOURS + ' hours';
    } else if (mapLiveOnly) {
      info.textContent = 'Showing ' + seen.size + ' live radiosonde(s) (updated within the last '
        + SONDE_FRESH_MAX_AGE_SEC + 's) · updates automatically';
    } else {
      info.textContent = 'Showing ' + seen.size + ' radiosonde(s) from the last ' + MAP_HOURS + ' hours · updates automatically';
    }
  }
}

let lastRadiosondesRefresh = 0;

const REFRESH_MS = 1000;
const CPU_REFRESH_MS = 3000;
let lastCpuRefresh = 0;
let refreshRunning = null;
let refreshAgain = false;

function refreshAll() {
  if (refreshRunning) {
    refreshAgain = true;
    return refreshRunning;
  }
  refreshRunning = (async () => {
    try {
      do {
        refreshAgain = false;
        try { await refreshAllOnce(); } catch (e) {   }
      } while (refreshAgain);
    } finally {
      refreshRunning = null;
    }
  })();
  return refreshRunning;
}

async function refreshLoop() {
  if (!document.hidden) await refreshAll();
  setTimeout(refreshLoop, REFRESH_MS);
}

document.addEventListener('visibilitychange', () => {
  if (!document.hidden) refreshAll();
});

async function refreshAllOnce() {
  await refreshStatus();
  const nowCpu = Date.now();
  if (nowCpu - lastCpuRefresh >= CPU_REFRESH_MS) {
    lastCpuRefresh = nowCpu;
    await refreshCpu();
  }
  await refreshSpectrum();
  if (activeTab === 'log') setLogText(await getText('/api/log?lines=300'));

  if (activeTab === 'radiosondes') {

    const now = Date.now();
    if (now - lastRadiosondesRefresh >= 10000) {
      lastRadiosondesRefresh = now;
      await refreshRadiosondesActive();
    }
  }

  if (activeTab === 'mapview' && sondeMap) {
    const now = Date.now();
    if (now - lastMapRefresh >= MAP_REFRESH_MS) {
      lastMapRefresh = now;
      await refreshSondeMap();
    }
  }
}

async function action(cmd) {
  if (cmd === 'stop' && !confirm('Really stop wsrx?')) return;
  if (cmd === 'clearlogs' && !confirm('Really delete wsrx.log, wsrx-web.log and all radiosonde logs? This cannot be undone.')) return;
  if (cmd === 'update' && !confirm(
    'Start update?\n\n' +
    'update.sh will stop wsrx AND this web interface, pull from git, rebuild, ' +
    'and restart both. This page will go quiet for a bit and pick back up on its own ' +
    'once the rebuild is done (can take a few minutes). Continue?'
  )) return;
  const r = await fetch('/api/' + cmd, { method: 'POST' });
  const t = await r.text();
  setText('statusText', t);
  if (cmd === 'clearlogs') {
    sondesCache = new Map();
    renderRadiosondesTable();
  }
  if (cmd === 'update') {
    const updateStatusEl = document.getElementById('updateStatus');
    if (updateStatusEl) {
      updateStatusEl.textContent = t.split('\n')[0];
      updateStatusEl.classList.toggle('ok', r.ok);
      updateStatusEl.classList.toggle('bad', !r.ok);
    }
  }
  setTimeout(refreshAll, 700);
}

const FILE_EDITORS = {
  config: { url: '/api/config', textareaId: 'configText', statusId: 'configStatus', dirty: false },
  whitelist: { url: '/api/whitelist', textareaId: 'whitelistText', statusId: 'whitelistStatus', dirty: false },
  blacklist: { url: '/api/blacklist', textareaId: 'blacklistText', statusId: 'blacklistStatus', dirty: false },
};

function editorTextarea(key) {
  return document.getElementById(FILE_EDITORS[key].textareaId);
}

function setEditorStatus(key, msg, kind) {
  const el = document.getElementById(FILE_EDITORS[key].statusId);
  if (!el) return;
  el.textContent = msg || '';
  el.classList.toggle('ok', kind === 'ok');
  el.classList.toggle('bad', kind === 'bad');
}

async function loadEditor(key, force) {
  const ed = FILE_EDITORS[key];
  if (!ed || (ed.dirty && !force)) return;
  const ta = editorTextarea(key);
  if (!ta) return;
  try {
    ta.value = await getText(ed.url);
    ed.dirty = false;
    if (FREQ_LISTS[key]) flFromText(key, ta.value);
    if (key === 'config') cfgFromText(ta.value);
    setEditorStatus(key, '');
  } catch (e) {
    setEditorStatus(key, 'Could not load file', 'bad');
  }
}

function markEditorDirty(key) {
  FILE_EDITORS[key].dirty = true;
  setEditorStatus(key, 'Unsaved changes');
}

async function saveEditor(key) {
  const ed = FILE_EDITORS[key];
  const ta = editorTextarea(key);
  if (!ed || !ta) return;
  if (FREQ_LISTS[key] && !FREQ_LISTS[key].textMode) {
    const bad = FREQ_LISTS[key].entries.filter(e => !flValidFreq(e.freq));
    if (bad.length) { setEditorStatus(key, 'Invalid frequency in ' + bad.length + ' row(s)', 'bad'); return; }
    ta.value = flToText(key);
  }
  if (key === 'config' && !cfgTextMode) {
    const bad = cfgInvalidFields();
    if (bad.length) { setEditorStatus(key, 'Invalid: ' + bad.join(', '), 'bad'); return; }
  }
  setEditorStatus(key, 'Saving…');
  try {
    const r = await fetch(ed.url, { method: 'POST', body: ta.value });
    const t = await r.text();
    if (r.ok) {
      ed.dirty = false;
      setEditorStatus(key, FREQ_LISTS[key] ? 'Saved – wsrx applies it within a few seconds'
        : 'Saved – station and login apply immediately, decoder changes after Restart', 'ok');
    } else {
      setEditorStatus(key, 'Save failed: ' + t.trim(), 'bad');
    }
  } catch (e) {
    setEditorStatus(key, 'Save failed', 'bad');
  }
}

function reloadEditor(key) {
  const ed = FILE_EDITORS[key];
  if (ed && ed.dirty && !confirm('Discard unsaved changes?')) return;
  loadEditor(key, true);
}

const WL_TYPES = [
  ['', 'Scan (auto)'], ['rs41', 'RS41'], ['rs92', 'RS92'], ['dfm', 'DFM'], ['m10', 'M10'], ['m20', 'M20'],
  ['imet4', 'iMet-4'], ['imet54', 'iMet-54'], ['ims100', 'iMS-100'], ['lms6', 'LMS6'], ['mrz', 'MRZ / MP3-H1'],
  ['mts01', 'MTS01'], ['cf06', 'CF-06 / HT03'], ['c50', 'SRS-C50'], ['windsond', 'Windsond'], ['rd41', 'RD41 / RD94'],
];

const FREQ_LISTS = {
  whitelist: {
    withType: true,
    prefix: 'wl',
    header: [
      '# whitelist.txt (edited in the wsrx web interface)',
      '#',
      '# <frequency>            scan candidate, decoder starts when a sonde is detected',
      '# <frequency> <type>     fixed channel, decoder starts directly and stays open',
      '# a leading "#" disables a channel, text after a second "#" is its name',
      '# types: ' + WL_TYPES.slice(1).map(t => t[0]).join(' '),
      '',
    ],
    entries: [],
    textMode: false,
  },
  blacklist: {
    withType: false,
    prefix: 'bl',
    header: [
      '# blacklist.txt (edited in the wsrx web interface)',
      '#',
      '# <frequency>   never used by the scan (e.g. local interference)',
      '# a leading "#" disables an entry, text after a second "#" is its name',
      '',
    ],
    entries: [],
    textMode: false,
  },
};

function flValidFreq(f) {
  const v = Number(f);
  return String(f).trim() !== '' && Number.isFinite(v) && v >= 1 && v <= 6000;
}

function flFromText(key, text) {
  const L = FREQ_LISTS[key];
  L.entries = [];
  const re = /^\s*(#)?\s*(\d+(?:\.\d+)?)\s*(?:[,;\s]\s*([A-Za-z][\w-]*))?\s*(?:#\s*(.*?))?\s*$/;
  String(text || '').split(/\r?\n/).forEach(line => {
    const m = line.match(re);
    if (!m) return;
    L.entries.push({ active: !m[1], freq: m[2], type: (m[3] || '').toLowerCase(), name: (m[4] || '').trim() });
  });
  flRender(key);
}

function flToText(key) {
  const L = FREQ_LISTS[key];
  const lines = L.header.slice();
  L.entries.forEach(e => {
    if (!flValidFreq(e.freq)) return;
    let l = (e.active ? '' : '# ') + Number(e.freq).toFixed(3);
    if (L.withType && e.type) l += ' ' + e.type;
    if (e.name) l += '  # ' + e.name.replace(/[\r\n]/g, ' ');
    lines.push(l);
  });
  return lines.join('\n') + '\n';
}

function flChanged(key) {
  editorTextarea(key).value = flToText(key);
  markEditorDirty(key);
}

function flRender(key) {
  const L = FREQ_LISTS[key];
  const body = document.getElementById(L.prefix + 'TableBody');
  if (!body) return;
  body.innerHTML = '';
  const cols = L.withType ? 5 : 4;
  if (!L.entries.length) {
    body.innerHTML = '<tr><td colspan="' + cols + '" class="empty">No entries – use "+ Add"</td></tr>';
    return;
  }
  L.entries.forEach((e, idx) => {
    const tr = document.createElement('tr');
    if (!e.active) tr.classList.add('wl-off');

    const tdOn = document.createElement('td');
    const cb = document.createElement('input');
    cb.type = 'checkbox'; cb.checked = e.active;
    cb.addEventListener('change', () => { e.active = cb.checked; tr.classList.toggle('wl-off', !e.active); flChanged(key); });
    tdOn.appendChild(cb);

    const tdF = document.createElement('td');
    const fi = document.createElement('input');
    fi.type = 'number'; fi.step = '0.001'; fi.min = '1'; fi.value = e.freq;
    fi.classList.toggle('invalid', !flValidFreq(e.freq));
    fi.addEventListener('input', () => { e.freq = fi.value; fi.classList.toggle('invalid', !flValidFreq(e.freq)); flChanged(key); });
    tdF.appendChild(fi);

    const tds = [tdOn, tdF];

    if (L.withType) {
      const tdT = document.createElement('td');
      const sel = document.createElement('select');
      const types = WL_TYPES.slice();
      if (e.type && !types.some(t => t[0] === e.type)) types.push([e.type, e.type + ' (unknown)']);
      types.forEach(([v, label]) => {
        const o = document.createElement('option');
        o.value = v; o.textContent = label; if (v === e.type) o.selected = true;
        sel.appendChild(o);
      });
      sel.addEventListener('change', () => { e.type = sel.value; flChanged(key); });
      tdT.appendChild(sel);
      tds.push(tdT);
    }

    const tdN = document.createElement('td');
    const ni = document.createElement('input');
    ni.type = 'text'; ni.value = e.name; ni.placeholder = L.withType ? 'e.g. launch site' : 'e.g. local interference';
    ni.addEventListener('input', () => { e.name = ni.value.replace(/#/g, ''); flChanged(key); });
    tdN.appendChild(ni);
    tds.push(tdN);

    const tdX = document.createElement('td');
    const del = document.createElement('button');
    del.className = 'wl-del'; del.textContent = '✕'; del.title = 'Remove';
    del.addEventListener('click', () => { L.entries.splice(idx, 1); flRender(key); flChanged(key); });
    tdX.appendChild(del);
    tds.push(tdX);

    tds.forEach(td => tr.appendChild(td));
    body.appendChild(tr);
  });
}

function flSetTextMode(key, on) {
  const L = FREQ_LISTS[key];
  const ta = editorTextarea(key);
  if (!on) flFromText(key, ta.value);
  else ta.value = flToText(key);
  L.textMode = on;
  ta.style.display = on ? '' : 'none';
  document.getElementById(L.prefix + 'TableWrap').style.display = on ? 'none' : '';
  document.getElementById(L.prefix + 'AddBtn').style.display = on ? 'none' : '';
  document.getElementById(L.prefix + 'ModeBtn').textContent = on ? 'Edit as table' : 'Edit as text';
}

const CFG_DECODERS = [
  ['rs41', 'RS41'], ['rs92', 'RS92'], ['dfm9', 'DFM'], ['m10', 'M10 / M20'],
  ['imet4', 'iMet-4'], ['imet54', 'iMet-54 / 50'], ['meisei', 'iMS-100'], ['lms6', 'LMS6'],
  ['mrz', 'MRZ / MP3-H1'], ['mts01', 'MTS01'], ['cf06ht03', 'CF-06 / HT03'], ['c34c50', 'SRS-C34 / C50'],
  ['s1', 'Windsond S1'], ['dropsonde', 'RD41 / RD94'],
];
let cfgTextMode = false;

function iniSetValue(text, section, key, value) {
  const nl = String(text).includes('\r\n') ? '\r\n' : '\n';
  const lines = String(text).split(/\r?\n/);
  const sec = section.toLowerCase(), k = key.toLowerCase();
  let inSec = false, secStart = -1, secEnd = -1;
  for (let i = 0; i < lines.length; i++) {
    const t = lines[i].trim();
    const m = t.match(/^\[(.+)\]$/);
    if (m) {
      if (inSec) { secEnd = i; break; }
      inSec = m[1].trim().toLowerCase() === sec;
      if (inSec) secStart = i;
      continue;
    }
    if (!inSec || !t || t.startsWith('#') || t.startsWith(';')) continue;
    const eq = t.indexOf('=');
    if (eq > 0 && t.slice(0, eq).trim().toLowerCase() === k) {
      lines[i] = key + ' = ' + value;
      return lines.join(nl);
    }
  }
  if (secStart < 0) {
    while (lines.length && lines[lines.length - 1].trim() === '') lines.pop();
    lines.push('', '[' + section + ']', key + ' = ' + value, '');
    return lines.join(nl);
  }
  let ins = secEnd < 0 ? lines.length : secEnd;
  while (ins > secStart + 1 && lines[ins - 1].trim() === '') ins--;
  lines.splice(ins, 0, key + ' = ' + value);
  return lines.join(nl);
}

function cfgBool(v, def) {
  if (v === null || v === undefined || String(v).trim() === '') return def;
  return ['1', 'true', 'yes', 'on'].includes(String(v).trim().toLowerCase());
}

function cfgBuildDecoders() {
  const box = document.getElementById('cfgDecoders');
  if (!box || box.childElementCount) return;
  CFG_DECODERS.forEach(([k, label]) => {
    const l = document.createElement('label');
    const cb = document.createElement('input');
    cb.type = 'checkbox'; cb.id = 'cfgDec_' + k; cb.dataset.ini = 'decoder.' + k; cb.dataset.bool = '1';
    l.appendChild(cb);
    l.appendChild(document.createTextNode(label));
    box.appendChild(l);
  });
}

function cfgFields() {
  return Array.from(document.querySelectorAll('#cfgFormWrap [data-ini]'));
}

function cfgFromText(text) {
  cfgBuildDecoders();
  cfgFields().forEach(el => {
    const [sec, key] = el.dataset.ini.split('.');
    const v = iniValue(text, sec, key);
    if (el.dataset.bool) el.checked = cfgBool(v, true);
    else el.value = v === null || v === undefined ? '' : String(v).trim();
    cfgValidate(el);
  });
}

function cfgValidate(el) {
  let ok = true;
  if (el.type === 'number') {
    const v = Number(el.value);
    ok = String(el.value).trim() !== '' && Number.isFinite(v);
    if (ok && el.min !== '' && v < Number(el.min)) ok = false;
    if (ok && el.max !== '' && v > Number(el.max)) ok = false;
  }
  if (el.id === 'cfgCallsign') ok = /^[A-Za-z0-9\/-]{1,12}$/.test(String(el.value).trim());
  el.classList.toggle('invalid', !ok);
  return ok;
}

function cfgInvalidFields() {
  return cfgFields().filter(el => !el.dataset.bool && !cfgValidate(el))
    .map(el => (el.closest('label')?.firstChild?.textContent || el.id).trim());
}

function cfgFieldChanged(el) {
  cfgValidate(el);
  const [sec, key] = el.dataset.ini.split('.');
  let value = el.dataset.bool ? (el.checked ? 'true' : 'false') : String(el.value).trim();
  if (el.id === 'cfgCallsign') value = value.toUpperCase();
  const ta = editorTextarea('config');
  ta.value = iniSetValue(ta.value, sec, key, value);
  markEditorDirty('config');
}

function cfgSetTextMode(on) {
  const ta = editorTextarea('config');
  if (!on) cfgFromText(ta.value);
  cfgTextMode = on;
  ta.style.display = on ? '' : 'none';
  document.getElementById('cfgFormWrap').style.display = on ? 'none' : '';
  document.getElementById('cfgModeBtn').textContent = on ? 'Edit as form' : 'Edit as text';
}

cfgBuildDecoders();
cfgFields().forEach(el => {
  el.addEventListener(el.dataset.bool ? 'change' : 'input', () => cfgFieldChanged(el));
});
document.getElementById('cfgModeBtn')?.addEventListener('click', () => cfgSetTextMode(!cfgTextMode));
document.getElementById('cfgPassShow')?.addEventListener('click', () => {
  const pi = document.getElementById('cfgWebPass');
  const show = pi.type === 'password';
  pi.type = show ? 'text' : 'password';
  document.getElementById('cfgPassShow').textContent = show ? 'Hide' : 'Show';
});

Object.keys(FREQ_LISTS).forEach(key => {
  const L = FREQ_LISTS[key];
  document.getElementById(L.prefix + 'AddBtn')?.addEventListener('click', () => {
    L.entries.push({ active: true, freq: '', type: '', name: '' });
    flRender(key);
    const inputs = document.querySelectorAll('#' + L.prefix + 'TableBody input[type="number"]');
    if (inputs.length) inputs[inputs.length - 1].focus();
    markEditorDirty(key);
  });
  document.getElementById(L.prefix + 'ModeBtn')?.addEventListener('click', () => flSetTextMode(key, !L.textMode));
});

Object.keys(FILE_EDITORS).forEach(key => {
  const ta = editorTextarea(key);
  if (ta) ta.addEventListener('input', () => markEditorDirty(key));
});

document.querySelectorAll('[data-editor-action]').forEach(btn => {
  btn.addEventListener('click', () => {
    const key = btn.dataset.editorKey;
    if (btn.dataset.editorAction === 'save') saveEditor(key);
    else if (btn.dataset.editorAction === 'reload') reloadEditor(key);
  });
});

window.addEventListener('beforeunload', (e) => {
  const anyDirty = Object.values(FILE_EDITORS).some(ed => ed.dirty);
  if (anyDirty) { e.preventDefault(); e.returnValue = ''; }
});

function showTab(id, btn) {
  activeTab = id;
  document.querySelectorAll('.pane').forEach(p => p.classList.remove('active'));
  document.getElementById(id).classList.add('active');
  document.querySelectorAll('.tab').forEach(t => t.classList.remove('active'));
  btn.classList.add('active');
  if (id === 'radiosondes') {
    lastRadiosondesRefresh = Date.now();
    loadRadiosondesFull();
  }
  if (id === 'mapview') {
    initSondeMap();
    setTimeout(() => { if (sondeMap) sondeMap.invalidateSize(); }, 0);
    lastMapRefresh = Date.now();
    refreshSondeMap();
  }
  if (FILE_EDITORS[id]) loadEditor(id, false);
  refreshAll();
}

document.querySelectorAll('[data-tab]').forEach(btn => {
  btn.addEventListener('click', () => showTab(btn.dataset.tab, btn));
});

let radarInterval = null;
let radarStation = null;

const RADAR_DEG_TO_RAD = Math.PI / 180.0;
const RADAR_EARTH_RADIUS = 6371000.0;

function radarToRadians(degrees) { return degrees * RADAR_DEG_TO_RAD; }

function radarCalculateLookAngles(a, b) {
  const aLat = a.lat * RADAR_DEG_TO_RAD, aLon = a.lon * RADAR_DEG_TO_RAD;
  const bLat = b.lat * RADAR_DEG_TO_RAD, bLon = b.lon * RADAR_DEG_TO_RAD;

  const dLon = bLon - aLon;
  const sa = Math.cos(bLat) * Math.sin(dLon);
  const sb = (Math.cos(aLat) * Math.sin(bLat)) - (Math.sin(aLat) * Math.cos(bLat) * Math.cos(dLon));
  let bearing = Math.atan2(sa, sb);
  const aa = Math.sqrt(sa * sa + sb * sb);
  const ab = (Math.sin(aLat) * Math.sin(bLat)) + (Math.cos(aLat) * Math.cos(bLat) * Math.cos(dLon));
  const angleAtCentre = Math.atan2(aa, ab);

  const ta = RADAR_EARTH_RADIUS + a.alt;
  const tb = RADAR_EARTH_RADIUS + b.alt;
  const ea = (Math.cos(angleAtCentre) * tb) - ta;
  const eb = Math.sin(angleAtCentre) * tb;
  const elevation = Math.atan2(ea, eb) / RADAR_DEG_TO_RAD;
  const distance = Math.sqrt(ta * ta + tb * tb - 2 * tb * ta * Math.cos(angleAtCentre));

  bearing += (bearing < 0) ? 2 * Math.PI : 0;
  bearing /= RADAR_DEG_TO_RAD;

  return { elevation, azimuth: bearing, range: distance };
}

const RADAR_FONT_SCALE = 1.3;

function radarText(ctx, top, left, size, color, text) {
  ctx.fillStyle = color;
  ctx.font = Math.round(size * RADAR_FONT_SCALE) + 'px Arial';
  ctx.fillText(text, left, top);
}

const RADAR_SIZE = 560;
const RADAR_CX = 280, RADAR_CY = 286;
const RADAR_R = 188;
const RADAR_HZ_PX = 4;
const RADAR_HZ_MAX = 10;
const RADAR_RANGE_STEPS = [25, 50, 100, 150, 200, 300, 400, 600, 800];
const RADAR_HORIZON_URL = '//api.wettersonde.net/horizon.php';
const RADAR_K = 4 / 3;

let radarRangeKm = 100;
let radarHorizon = null;
let radarHorizonKey = '';
let radarHorizonRetryAt = 0;

function radarPickRange(maxKm) {
  const need = maxKm * 1.1;
  for (const r of RADAR_RANGE_STEPS) if (need <= r) return r;
  return RADAR_RANGE_STEPS[RADAR_RANGE_STEPS.length - 1];
}

function radarXY(azDeg, rPx) {
  const a = radarToRadians(azDeg);
  return [RADAR_CX + Math.sin(a) * rPx, RADAR_CY - Math.cos(a) * rPx];
}

function radarHorizonColor(el) {
  if (el > 5) return '#e03131';
  if (el > 3) return '#f08c00';
  if (el > 1) return '#f2c200';
  return '#2f9e44';
}

function radarApparentElevation(a, b) {
  const re = RADAR_EARTH_RADIUS * RADAR_K;
  const aLat = a.lat * RADAR_DEG_TO_RAD, bLat = b.lat * RADAR_DEG_TO_RAD;
  const dLon = (b.lon - a.lon) * RADAR_DEG_TO_RAD;
  const c = Math.acos(Math.min(1, Math.max(-1,
    Math.sin(aLat) * Math.sin(bLat) + Math.cos(aLat) * Math.cos(bLat) * Math.cos(dLon))));
  const cEff = c * RADAR_EARTH_RADIUS / re;
  const ta = re + a.alt, tb = re + b.alt;
  return Math.atan2(Math.cos(cEff) * tb - ta, Math.sin(cEff) * tb) / RADAR_DEG_TO_RAD;
}

async function radarLoadHorizon(station) {
  const key = station.lat.toFixed(4) + ',' + station.lon.toFixed(4) + ',' + Math.round(station.alt);
  if (radarHorizon && radarHorizonKey === key) return radarHorizon;
  try {
    const cached = JSON.parse(localStorage.getItem('wsrx_horizon') || 'null');
    if (cached && cached.key === key && Array.isArray(cached.horizon) && cached.horizon.length === 360) {
      radarHorizon = cached; radarHorizonKey = key;
      return radarHorizon;
    }
  } catch (e) {   }
  if (Date.now() < radarHorizonRetryAt) return null;
  try {
    const url = RADAR_HORIZON_URL + '?lat=' + station.lat.toFixed(5) + '&lon=' + station.lon.toFixed(5) +
      '&alt=' + Math.round(station.alt);
    const res = await fetch(url, { cache: 'force-cache' });
    const js = await res.json();
    if (!Array.isArray(js.horizon) || js.horizon.length !== 360) throw new Error('bad horizon data');
    radarHorizon = { key, horizon: js.horizon.map(Number), distance: (js.distance || []).map(Number) };
    radarHorizonKey = key;
    try { localStorage.setItem('wsrx_horizon', JSON.stringify(radarHorizon)); } catch (e) {   }
    return radarHorizon;
  } catch (e) {
    radarHorizonRetryAt = Date.now() + 5 * 60 * 1000;
    return null;
  }
}

function radarDrawSonde(ctx, distanceKm, degree, label, isClosest, closestText, hidden) {
  let hyp = RADAR_R * distanceKm / radarRangeKm;
  if (hyp > RADAR_R) hyp = RADAR_R;
  const [x, y] = radarXY(degree, hyp);
  const textColor = hidden ? getThemeColor('--muted', '#8b949e') : getThemeColor('--axis-title', '#c9d1d9');

  ctx.textAlign = 'center';
  if (isClosest) {
    radarText(ctx, y - 24, x, 13, textColor, label);
    radarText(ctx, y - 10, x, 12, textColor, closestText);
  } else {
    radarText(ctx, y - 10, x, 12, textColor, label);
  }
  ctx.textAlign = 'left';

  let color = getThemeColor('--accent', '#2f80b8');
  if (distanceKm > 100) color = getThemeColor('--bad', '#b23327');
  else if (distanceKm < 20) color = getThemeColor('--ok', '#1f7a30');
  if (hidden) color = getThemeColor('--muted', '#8b949e');

  ctx.beginPath();
  ctx.strokeStyle = color;
  ctx.lineWidth = 2.5;
  if (hidden) ctx.setLineDash([3, 3]);
  ctx.arc(x, y, 6, 0, 2 * Math.PI, false);
  ctx.stroke();
  ctx.setLineDash([]);
}

let radarBaseCanvas = null;
let radarBaseKey = '';

function radarDpr() {
  const canvas = document.getElementById('radarCanvas');
  const shown = canvas && canvas.clientWidth ? canvas.clientWidth / RADAR_SIZE : 1;
  const s = Math.max(1, shown) * (window.devicePixelRatio || 1);
  return Math.max(1, Math.min(5, Math.round(s * 4) / 4));
}

function radarGetBaseCanvas(stationLabel) {
  const theme = document.documentElement.getAttribute('data-theme') || 'dark';
  const dpr = radarDpr();
  const key = theme + '|' + stationLabel + '|' + radarRangeKm + '|' + radarHorizonKey + '|' + (radarHorizon ? 1 : 0) + '|' + dpr;
  if (!radarBaseCanvas || radarBaseKey !== key) {
    radarBaseCanvas = document.createElement('canvas');
    radarBaseCanvas.width = RADAR_SIZE * dpr;
    radarBaseCanvas.height = RADAR_SIZE * dpr;
    const bctx = radarBaseCanvas.getContext('2d');
    bctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    radarDrawBase(bctx, stationLabel);
    radarBaseKey = key;
  }
  return radarBaseCanvas;
}

function radarHexToRgba(hex, a) {
  const n = parseInt(hex.slice(1), 16);
  return 'rgba(' + ((n >> 16) & 255) + ',' + ((n >> 8) & 255) + ',' + (n & 255) + ',' + a + ')';
}

function radarDrawHorizon(ctx) {
  const rOf = el => RADAR_R - Math.max(0, Math.min(RADAR_HZ_MAX, el)) * RADAR_HZ_PX;
  const pts = [];
  for (let i = 0; i <= 720; i++) {
    const az = i / 2;
    const a0 = Math.floor(az) % 360, a1 = (a0 + 1) % 360, f = az - Math.floor(az);
    const el = radarHorizon.horizon[a0] * (1 - f) + radarHorizon.horizon[a1] * f;
    pts.push({ az, el, xy: radarXY(az, rOf(el)) });
  }
  for (let i = 0; i < pts.length - 1; i++) {
    const p = pts[i], q = pts[i + 1];
    const el = Math.max(p.el, q.el);
    if (el <= 0.3) continue;
    const [ox1, oy1] = radarXY(p.az, RADAR_R), [ox2, oy2] = radarXY(q.az, RADAR_R);
    ctx.beginPath();
    ctx.moveTo(ox1, oy1); ctx.lineTo(p.xy[0], p.xy[1]); ctx.lineTo(q.xy[0], q.xy[1]); ctx.lineTo(ox2, oy2);
    ctx.closePath();
    ctx.fillStyle = radarHexToRgba(radarHorizonColor(el), el > 3 ? 0.28 : 0.18);
    ctx.fill();
  }
  ctx.lineWidth = 2.5;
  ctx.lineJoin = 'round';
  for (let i = 0; i < pts.length - 1; i++) {
    const p = pts[i], q = pts[i + 1];
    ctx.beginPath();
    ctx.strokeStyle = radarHorizonColor((p.el + q.el) / 2);
    ctx.moveTo(p.xy[0], p.xy[1]); ctx.lineTo(q.xy[0], q.xy[1]);
    ctx.stroke();
  }
}

function radarDrawBase(ctx, stationLabel) {
  const bgColor = getThemeColor('--plot-bg', '#0c1828');
  const gridColor = getThemeColor('--plot-grid', '#507ba8');
  const textColor = getThemeColor('--axis-title', '#c9d1d9');
  const mutedColor = getThemeColor('--muted', '#8b949e');
  const S = RADAR_SIZE;

  ctx.fillStyle = bgColor;
  ctx.fillRect(0, 0, S, S);

  if (radarHorizon) {
    ctx.beginPath();
    ctx.lineWidth = RADAR_HZ_MAX * RADAR_HZ_PX;
    ctx.strokeStyle = radarHexToRgba('#8fb4dc', 0.10);
    ctx.arc(RADAR_CX, RADAR_CY, RADAR_R - RADAR_HZ_MAX * RADAR_HZ_PX / 2, 0, 2 * Math.PI);
    ctx.stroke();
  }

  ctx.strokeStyle = gridColor;
  for (let s = 0; s < 360; s += 10) {
    const major = s % 30 === 0;
    ctx.globalAlpha = major ? 0.8 : 0.25;
    ctx.lineWidth = major ? 1 : 0.6;
    const [x, y] = radarXY(s, RADAR_R + (major ? 8 : 4));
    ctx.beginPath(); ctx.moveTo(RADAR_CX, RADAR_CY); ctx.lineTo(x, y); ctx.stroke();
  }
  ctx.globalAlpha = 1;

  for (let i = 1; i <= 5; i++) {
    ctx.beginPath();
    ctx.lineWidth = i === 5 ? 2 : 1.2;
    ctx.arc(RADAR_CX, RADAR_CY, RADAR_R * i / 5, 0, 2 * Math.PI, false);
    ctx.stroke();
  }
  ctx.textAlign = 'center';
  for (let i = 1; i <= 5; i++) {
    const km = radarRangeKm * i / 5;
    const txt = Number.isInteger(km) ? String(km) : km.toFixed(1);
    ctx.textAlign = 'right';
    radarText(ctx, RADAR_CY + 20, RADAR_CX + RADAR_R * i / 5 - 3, 12, textColor, txt);
  }
  radarText(ctx, RADAR_CY + 39, RADAR_CX + RADAR_R - 3, 12, textColor, 'km');
  ctx.textAlign = 'center';

  if (radarHorizon) radarDrawHorizon(ctx);

  const lab = { 0: 'N', 90: 'O', 180: 'S', 270: 'W' };
  for (let s = 0; s < 360; s += 30) {
    if (lab[s] !== undefined) {
      const [x, y] = radarXY(s, RADAR_R + (s % 180 === 0 ? 32 : 38));
      ctx.font = 'bold ' + Math.round(17 * RADAR_FONT_SCALE) + 'px Arial'; ctx.fillStyle = textColor;
      ctx.fillText(lab[s], x, y + (s === 0 ? -8 : s === 180 ? 10 : 2));
      radarText(ctx, y + (s === 0 ? 9 : s === 180 ? 27 : 19), x, 11, mutedColor, s + '°');
    } else {
      const [x, y] = radarXY(s, RADAR_R + 28);
      radarText(ctx, y + 6, x, 12, textColor, s + '°');
    }
  }
  ctx.textAlign = 'left';

  const legend = [[getThemeColor('--bad', '#b23327'), '> 100 km'], [getThemeColor('--accent', '#2f80b8'), '< 100 km'],
    [getThemeColor('--ok', '#1f7a30'), '< 20 km']];
  legend.forEach(([c, t], i) => {
    ctx.beginPath(); ctx.strokeStyle = c; ctx.lineWidth = 2; ctx.arc(S - 100, 17 + 21 * i, 6, 0, 2 * Math.PI, false); ctx.stroke();
    radarText(ctx, 23 + 21 * i, S - 88, 12, textColor, t);
  });

  if (radarHorizon) {
    const lx = S - 128, ly = S - 112;
    radarText(ctx, ly, lx, 12, textColor, 'Horizon (terrain)');
    [['#e03131', '> 5°'], ['#f08c00', '3° – 5°'], ['#f2c200', '1° – 3°'], ['#2f9e44', '< 1°']].forEach(([c, t], i) => {
      ctx.fillStyle = c; ctx.fillRect(lx, ly + 11 + 19 * i, 24, 6);
      radarText(ctx, ly + 19 + 19 * i, lx + 32, 11, textColor, t);
    });
    ctx.beginPath(); ctx.strokeStyle = mutedColor; ctx.lineWidth = 2; ctx.setLineDash([3, 3]);
    ctx.arc(lx + 12, ly + 92, 6, 0, 2 * Math.PI, false); ctx.stroke(); ctx.setLineDash([]);
    radarText(ctx, ly + 97, lx + 32, 11, textColor, 'hidden');
  } else {
    radarText(ctx, S - 10, 8, 11, mutedColor, 'Horizon: not available');
  }

  radarText(ctx, 22, 10, 13, textColor, stationLabel);
}

async function radarLoadStation() {
  if (radarStation) return radarStation;
  const configText = await getText('/api/config');
  const lat = parseFloat(iniValue(configText, 'station', 'lat'));
  const lon = parseFloat(iniValue(configText, 'station', 'lon'));
  const alt = parseFloat(iniValue(configText, 'station', 'alt'));
  radarStation = {
    lat: Number.isFinite(lat) ? lat : 0,
    lon: Number.isFinite(lon) ? lon : 0,
    alt: Number.isFinite(alt) ? alt : 0,
  };
  return radarStation;
}

async function radarDrawFrame() {
  const canvas = document.getElementById('radarCanvas');
  if (!canvas) return;
  const ctx = canvas.getContext('2d');
  const station = await radarLoadStation();
  const stationEl = document.getElementById('radarStation');
  const closestEl = document.getElementById('radarClosest');

  let data;
  try {
    data = await getJson('/api/radiosondes?active_sec=600');
  } catch (e) {
    if (closestEl) closestEl.textContent = 'Closest sonde: could not load data';
    return;
  }

  if (station.lat !== 0 || station.lon !== 0) await radarLoadHorizon(station);

  if (stationEl) {
    let txt = 'Station: ' + station.lat.toFixed(5) + ', ' + station.lon.toFixed(5) +
      ' (' + station.alt.toFixed(0) + ' m)';
    if (radarHorizon) txt += ' – horizon from SRTM terrain data';
    stationEl.textContent = txt;
  }
  const stationLabel = 'Position: ' + station.lat.toFixed(5) + ' ' + station.lon.toFixed(5) + ' ' + station.alt.toFixed(0) + 'm';

  const RADAR_MAX_AGE_SEC = 10 * 60;
  const nowSec = Date.now() / 1000;
  const sondes = (Array.isArray(data.radiosondes) ? data.radiosondes : [])
    .filter(s => Number.isFinite(s.last_latitude) && Number.isFinite(s.last_longitude))
    .filter(s => Number.isFinite(s.modified) && (nowSec - s.modified) <= RADAR_MAX_AGE_SEC);

  const a = { lat: station.lat, lon: station.lon, alt: station.alt };
  let closest = null;

  const withLook = sondes.map(s => {
    const b = { lat: s.last_latitude, lon: s.last_longitude, alt: s.last_altitude || 0 };
    const look = radarCalculateLookAngles(a, b);
    const distanceKm = look.range / 1000.0;
    const degree = Math.round(look.azimuth);
    let hidden = false;
    if (radarHorizon) {
      const h = radarHorizon.horizon[((degree % 360) + 360) % 360];
      hidden = Number.isFinite(h) && radarApparentElevation(a, b) < h;
    }
    if (!closest || distanceKm < closest.distanceKm) {
      closest = { serial: s.serial, distanceKm, azimuth: degree, elevation: look.elevation, hidden };
    }
    return { serial: s.serial, distanceKm, degree, hidden };
  });

  const farthest = withLook.reduce((m, s) => Math.max(m, s.distanceKm), 0);
  radarRangeKm = radarPickRange(farthest);

  const dpr = radarDpr();
  if (canvas.width !== RADAR_SIZE * dpr) { canvas.width = RADAR_SIZE * dpr; canvas.height = RADAR_SIZE * dpr; }
  const base = radarGetBaseCanvas(stationLabel);
  ctx.setTransform(1, 0, 0, 1, 0, 0);
  ctx.clearRect(0, 0, canvas.width, canvas.height);
  ctx.drawImage(base, 0, 0);
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);

  if (!sondes.length) {
    if (closestEl) closestEl.textContent = 'Closest sonde: none tracked in the last 10 minutes';
    return;
  }

  withLook.forEach(s => {
    const isClosest = !!closest && s.serial === closest.serial;
    const closestText = isClosest
      ? closest.elevation.toFixed(2) + '° - ' + closest.azimuth + '° - ' + closest.distanceKm.toFixed(1) + 'km'
      : '';
    radarDrawSonde(ctx, s.distanceKm, s.degree, s.serial, isClosest, closestText, s.hidden);
  });

  if (closest && closestEl) {
    closestEl.textContent = 'Closest sonde: ' + closest.serial + ' – ' + closest.distanceKm.toFixed(1) +
      ' km, az ' + closest.azimuth + '°, el ' + closest.elevation.toFixed(1) + '°' +
      (closest.hidden ? ' (behind terrain horizon)' : '');
  }
}

const RADAR_REFRESH_MS = 10000;

function openRadar() {
  const dialog = document.getElementById('radarDialog');
  if (!dialog) return;
  if (typeof dialog.showModal === 'function') dialog.showModal();
  else dialog.setAttribute('open', '');
  radarDrawFrame();
  if (radarInterval) clearInterval(radarInterval);
  radarInterval = setInterval(radarDrawFrame, RADAR_REFRESH_MS);
}

function radarSetMax(on) {
  const dialog = document.getElementById('radarDialog');
  const btn = document.getElementById('radarMaxBtn');
  if (!dialog) return;
  dialog.classList.toggle('radar-max', on);
  if (btn) {
    btn.textContent = on ? '\u2750' : '\u26f6';
    btn.title = on ? 'Restore' : 'Maximize';
    btn.setAttribute('aria-label', btn.title);
  }
  requestAnimationFrame(() => radarDrawFrame());
}

function closeRadar() {
  const dialog = document.getElementById('radarDialog');
  if (radarInterval) { clearInterval(radarInterval); radarInterval = null; }
  if (dialog) dialog.classList.remove('radar-max');
  const maxBtn = document.getElementById('radarMaxBtn');
  if (maxBtn) { maxBtn.textContent = '\u26f6'; maxBtn.title = 'Maximize'; }
  if (dialog) {
    if (typeof dialog.close === 'function') dialog.close();
    else dialog.removeAttribute('open');
  }
}

document.getElementById('radarCloseBtn')?.addEventListener('click', closeRadar);
document.getElementById('radarMaxBtn')?.addEventListener('click', () => {
  radarSetMax(!document.getElementById('radarDialog').classList.contains('radar-max'));
});
window.addEventListener('resize', () => {
  const dialog = document.getElementById('radarDialog');
  if (dialog && dialog.open) radarDrawFrame();
});
document.getElementById('radarDialog')?.addEventListener('cancel', closeRadar);
document.getElementById('radarDialog')?.addEventListener('click', (e) => {
  if (e.target === document.getElementById('radarDialog')) closeRadar();
});

document.querySelectorAll('[data-action]').forEach(btn => {
  btn.addEventListener('click', () => {
    if (btn.dataset.action === 'radar') { openRadar(); return; }
    if (btn.dataset.action === 'sonde-filter') {
      radiosondesHours = parseInt(btn.dataset.hours, 10) || 0;
      document.querySelectorAll('[data-action="sonde-filter"]').forEach(b => b.classList.toggle('active', b === btn));
      lastRadiosondesRefresh = Date.now();
      loadRadiosondesFull();
      return;
    }
    action(btn.dataset.action);
  });
});

function fmtUnixTime(v) {
  if (v === null || v === undefined || !Number.isFinite(Number(v)) || Number(v) <= 0) return '-';
  return new Date(Number(v) * 1000).toISOString().replace('T', ' ').replace('.000Z', ' UTC').replace('Z', ' UTC');
}

function fmt1(v) {
  return (v === null || v === undefined || v === '') ? null : v;
}

function joinParts(parts, sep) {
  const filtered = parts.filter(p => p !== null && p !== undefined && p !== '');
  return filtered.length ? filtered.join(sep) : null;
}

function fmtHoursMinutes(sec) {
  if (!Number.isFinite(sec) || sec < 0) return '-';
  const h = Math.floor(sec / 3600);
  const m = Math.floor((sec % 3600) / 60);
  return h + ' h ' + String(m).padStart(2, '0') + ' min';
}

function rs41LaunchAltEllipsoid(launchAlt, latDeg) {
  if (!Number.isFinite(launchAlt) || latDeg == null || !Number.isFinite(Number(latDeg))) return null;
  const a = 6378137.0, f = 1 / 298.257223563, b = a * (1 - f);
  const phi = Number(latDeg) * Math.PI / 180;
  const c = Math.cos(phi), s = Math.sin(phi);
  const rGeo = Math.sqrt(((a * a * c) ** 2 + (b * b * s) ** 2) / ((a * c) ** 2 + (b * s) ** 2));
  return 6371008.0 + launchAlt - rGeo;
}

const SONDE_DETAIL_ROWS = [
  { label: 'Serial', render: d => fmt1(d.serial) },
  { label: 'Type / Frequency', render: d => joinParts(
      [fmt1(d.type != null ? fmtSondeType(d.type) : d.type), d.wsrx_frequency != null ? fmtFrequency(d.wsrx_frequency) : null], ' @ ') },
  { label: 'Encrypted', render: d => d.encrypted != null ? (d.encrypted ? 'Yes' : 'No') : null },
  { label: 'Frame # / Frames received', render: d => joinParts(
      [d.frame != null ? '#' + d.frame : null,
       d.frames != null ? d.frames + ' received' : null], ', ') },
  { label: 'Uptime', render: d => {
      const t = String(d.type || '').toUpperCase();
      if (d.frame == null || !(t.indexOf('RS41') !== -1 || t.indexOf('RS92') !== -1)) return null;
      const sec = Number(d.frame);
      if (!Number.isFinite(sec) || sec < 0) return null;
      return fmtHoursMinutes(sec) + ' ' + String(Math.floor(sec % 60)).padStart(2, '0') + ' s';
    } },
  { label: 'GPS datetime', render: d => fmt1(d.datetime) },
  { label: 'Datetime / Position reference', render: d => joinParts([fmt1(d.ref_datetime), fmt1(d.ref_position)], ', ') },
  { label: 'First seen', render: d => fmt1(d.first_time) },
  { label: 'Last update', render: d => d.modified != null ? fmtUnixTime(d.modified) : null },
  { label: 'Distance / Bearing / Elevation', render: d => joinParts(
      [d.distance_km != null ? fmtDistance(d.distance_km) : null,
       d.bearing_deg != null ? Number(d.bearing_deg).toFixed(0) + '\u00b0 az' : null,
       d.elevation_deg != null ? Number(d.elevation_deg).toFixed(1) + '\u00b0 el' : null], ', ') },
  { label: 'Latitude / Longitude', render: d => joinParts(
      [d.lat != null ? Number(d.lat).toFixed(5) + '\u00b0' : null,
       d.lon != null ? Number(d.lon).toFixed(5) + '\u00b0' : null], ', ') },
  { label: 'Altitude (first / last)', render: d => {
      const last = d.alt != null ? d.alt : d.altitude;
      return joinParts(
        [d.first_altitude != null ? 'First: ' + fmtAltitude(d.first_altitude) : null,
         last != null ? 'Last: ' + fmtAltitude(last) : null], ', ');
    } },
  { label: 'Horizontal speed / Heading / Climb rate', render: d => joinParts(
      [d.vel_h != null ? Number(d.vel_h).toFixed(1) + ' m/s (' + (Number(d.vel_h) * 3.6).toFixed(1) + ' km/h)' : null,
       d.heading != null ? Number(d.heading).toFixed(1) + '\u00b0' : null,
       d.vel_v != null ? Number(d.vel_v).toFixed(1) + ' m/s climb' : null], ', ') },
  { label: 'Satellites', render: d => fmt1(d.sats != null ? d.sats : d.sat) },
  { label: 'Temperature / Humidity / Pressure', render: d => joinParts(
      [d.temp != null ? Number(d.temp).toFixed(1) + ' \u00b0C' : null,
       d.humidity != null ? Number(d.humidity).toFixed(1) + ' %' : null,
       d.pressure != null ? Number(d.pressure).toFixed(2) + ' hPa' : null], ', ') },
  { label: 'Battery', render: d => {
      let cap = null;
      if (d.batt_capacity != null) {
        const rem = Number(d.batt_capacity);
        const fresh = d.batt_capacity_fresh != null ? Number(d.batt_capacity_fresh) / 16 : 0;
        if (fresh > 0) {
          cap = Math.round(rem / fresh * 100) + ' %';
          if (d.batt_capacity_low != null && rem <= Number(d.batt_capacity_low)) cap += ' LOW';
        } else {
          cap = 'remaining capacity ' + rem;
        }
      }
      return joinParts([d.batt != null ? Number(d.batt).toFixed(2) + ' V' : null, cap], ', ');
    } },
  { label: 'Sonde status', render: d => {
      if (d.sonde_status == null) return null;
      const v = Number(d.sonde_status);
      return joinParts([
        (v & 0x0001) ? 'flight mode' : 'start phase',
        (v & 0x0001) ? ((v & 0x0002) ? 'descending' : 'ascending') : null,
        (v & 0x0020) ? 'self-check' : null,
        (v & 0x1000) ? 'VBAT too low' : 'VBAT ok',
        (v & 0x0800) ? 'VBATmin check on' : null,
        '0x' + v.toString(16).toUpperCase().padStart(4, '0'),
      ], ', ');
    } },
  { label: 'PCB ref. temperature / Humidity heating', render: d => joinParts(
      [d.ref_temp != null ? Number(d.ref_temp) + ' \u00b0C' : null,
       d.heating_pwm != null ? 'PWM ' + Number(d.heating_pwm) + '/1000' : null], ', ') },
  { label: 'CPU / Radio temperature', render: d => joinParts(
      [d.cpu_temp != null ? Number(d.cpu_temp) + ' \u00b0C CPU' : null,
       d.radio_temp != null ? Number(d.radio_temp) + ' \u00b0C Si4032' : null], ', ') },
  { label: 'Launch altitude', render: d => {
      if (d.launch_alt == null) return null;
      const lat = d.first_latitude != null ? d.first_latitude : d.lat;
      const h = rs41LaunchAltEllipsoid(Number(d.launch_alt), lat);
      return h != null ? '\u2248 ' + Math.round(h) + ' m (ellipsoid)' : Number(d.launch_alt) + ' m (sphere R=6371.008 km)';
    } },
  { label: 'Flight mode', render: d => d.flightmode_height != null && Number(d.flightmode_height) > 0
      ? 'since ' + Number(d.flightmode_height) + ' m above launch site' : null },
  { label: 'Power level / SW resets', render: d => joinParts(
      [d.power_level != null ? 'power ' + Number(d.power_level)
         : (d.tx_power_raw != null ? 'power ' + Number(d.tx_power_raw) : null),
       d.sw_resets != null ? Number(d.sw_resets) + ' resets' : null], ', ') },
  { label: 'GPS (UBX) packets', render: d => joinParts(
      [d.ubx_discarded != null ? Number(d.ubx_discarded) + ' discarded' : null,
       d.ubx_missing != null ? Number(d.ubx_missing) + 'x essential missing' : null], ', ') },
  { label: 'Kill countdown', render: d => d.bt != null && d.bt > 0 && d.bt < 65535
      ? 'kill in ' + fmtHoursMinutes(Number(d.bt)) + ' (' + Number(d.bt) + ' s)' : null },
  { label: 'Burst-kill timer (set)', render: d => d.burstkilltimer != null && d.burstkilltimer > 0
      ? d.burstkilltimer + ' s (' + (d.burstkilltimer / 60).toFixed(1) + ' min)' : null },
  { label: 'Kill timer', render: d => {
      if (d.killtimer == null) return null;
      if (d.killtimer >= 65535) return 'off';
      return d.killtimer + ' s (' + (d.killtimer / 60).toFixed(1) + ' min)';
    } },
  { label: 'Mainboard / Firmware', render: d => {
      if (!d.type || String(d.type).toUpperCase().indexOf('RS41') === -1) return null;
      return joinParts(
        [fmt1(d.rs41_mainboard),
         d.rs41_mainboard_serial ? 'SN ' + d.rs41_mainboard_serial : null,
         d.rs41_mainboard_fw != null ? 'FW ' + d.rs41_mainboard_fw : null], ', ');
    } },
  { label: 'Pressure sensor serial', render: d => d.rs41_pressure_serial || null },
  { label: 'Aux data', render: d => fmt1(d.aux) },
  { label: 'Ozone: pump temperature', render: d => d.o3_pump_temperature_c != null ? Number(d.o3_pump_temperature_c).toFixed(2) + ' °C' : null },
  { label: 'Ozone: sensor current', render: d => d.o3_current_ua != null ? Number(d.o3_current_ua).toFixed(4) + ' µA' : null },
  { label: 'Ozone: pump current', render: d => d.o3_pump_current_ma != null ? d.o3_pump_current_ma + ' mA' : null },
  { label: 'Ozone: interface battery', render: d => d.o3_battery_v != null ? Number(d.o3_battery_v).toFixed(1) + ' V' : null },
  { label: 'Ozone: external voltage', render: d => d.o3_external_v != null ? Number(d.o3_external_v).toFixed(1) + ' V' : null },
];

const SONDE_DETAIL_CONSUMED_KEYS = new Set([
  'serial', 'type', 'wsrx_frequency', 'encrypted', 'frame', 'datetime', 'ref_datetime', 'ref_position',
  'first_time', 'modified', 'frames', 'distance_km', 'bearing_deg', 'elevation_deg', 'lat', 'lon', 'first_altitude', 'first_latitude', 'alt', 'altitude',
  'vel_h', 'heading', 'vel_v', 'sats', 'sat', 'temp', 'humidity', 'pressure', 'batt',
  'burstkilltimer', 'killtimer', 'bt', 'aux', 'cpu_temp', 'batt_capacity',
  'radio_temp', 'launch_alt', 'flightmode_height', 'power_level', 'sw_resets', 'ubx_discarded', 'ubx_missing', 'sonde_status',
  'status_0B', 'ref_temp', 'error_log', 'heating_pwm', 'batt_capacity_fresh', 'batt_capacity_low',
  'rs41_mainboard_serial', 'rs41_pressure_serial', 'rs41_mainboard', 'rs41_mainboard_fw', 'tx_power_raw',
  'o3_instrument_number', 'o3_pump_temperature_c', 'o3_current_ua', 'o3_battery_v', 'o3_pump_current_ma', 'o3_external_v',
]);

function openSondeDetail(serial) {
  const dialog = document.getElementById('sondeDialog');
  if (!dialog || !serial) return;
  const title = document.getElementById('sondeDialogTitle');
  if (title) title.textContent = 'Radiosonde ' + serial;
  const mapLink = document.getElementById('sondeMapLink');
  if (mapLink) mapLink.href = 'https://www.wettersonde.net/map.php?sonde=' + encodeURIComponent(serial);
  const scroller = dialog.querySelector('.sonde-detail-scroll');
  if (scroller) scroller.scrollTop = 0;
  if (typeof dialog.showModal === 'function') dialog.showModal();
  else dialog.setAttribute('open', '');
  loadSondeDetail(serial);
}

function closeSondeDetail() {
  const dialog = document.getElementById('sondeDialog');
  if (dialog) {
    if (typeof dialog.close === 'function') dialog.close();
    else dialog.removeAttribute('open');
  }
}

async function loadSondeDetail(serial) {
  const tbody = document.querySelector('#sondeDetailTable tbody');
  if (!tbody) return;
  tbody.innerHTML = '<tr><td colspan="2">loading...</td></tr>';
  let data;
  try {
    data = await getJson('/api/radiosonde?serial=' + encodeURIComponent(serial));
  } catch (e) {
    tbody.innerHTML = '<tr><td colspan="2">Could not load sonde details</td></tr>';
    return;
  }
  if (data.error) {
    tbody.innerHTML = '<tr><td colspan="2">' + escapeHtml(data.error) + '</td></tr>';
    return;
  }

  let rowsHtml = '';
  for (const row of SONDE_DETAIL_ROWS) {
    const val = row.render(data);
    if (val === null || val === undefined || val === '') continue;
    rowsHtml += '<tr><td>' + escapeHtml(row.label) + '</td><td>' + escapeHtml(val) + '</td></tr>';
  }
  for (const key of Object.keys(data)) {
    if (SONDE_DETAIL_CONSUMED_KEYS.has(key)) continue;
    const v = data[key];
    if (v === null || v === undefined || v === '') continue;
    rowsHtml += '<tr><td>' + escapeHtml(key) + '</td><td>' + escapeHtml(v) + '</td></tr>';
  }

  tbody.innerHTML = rowsHtml || '<tr><td colspan="2">No data</td></tr>';
}

document.getElementById('sondeCloseBtn')?.addEventListener('click', closeSondeDetail);
document.getElementById('sondeDialog')?.addEventListener('cancel', closeSondeDetail);
document.getElementById('sondeDialog')?.addEventListener('click', (e) => {
  if (e.target === document.getElementById('sondeDialog')) closeSondeDetail();
});

document.getElementById('refreshBtn').addEventListener('click', refreshAll);
window.addEventListener('resize', () => { if (lastSpectrum) drawSpectrum(lastSpectrum, lastPeaks); });

(function initControlsMenu() {
  const toggleBtn = document.getElementById('menuToggle');
  const actionsEl = document.getElementById('menuActions');
  if (!toggleBtn || !actionsEl) return;

  function setOpen(open) {
    actionsEl.classList.toggle('open', open);
    toggleBtn.setAttribute('aria-expanded', open ? 'true' : 'false');
  }

  toggleBtn.addEventListener('click', (e) => {
    e.stopPropagation();
    setOpen(!actionsEl.classList.contains('open'));
  });

  actionsEl.addEventListener('click', (e) => {
    if (e.target.tagName === 'BUTTON') setOpen(false);
  });

  document.addEventListener('click', (e) => {
    if (!actionsEl.contains(e.target) && e.target !== toggleBtn) setOpen(false);
  });

  document.addEventListener('keydown', (e) => {
    if (e.key === 'Escape') setOpen(false);
  });
})();

const themeToggleBtn = document.getElementById('themeToggle');
if (themeToggleBtn) themeToggleBtn.addEventListener('click', toggleTheme);
initTheme();

function initSpectrumTooltip() {
  const canvas = document.getElementById('spectrumCanvas');
  const tooltip = document.getElementById('spectrumTooltip');
  if (!canvas || !tooltip) return;
  const PEAK_SNAP_CSS = 8;
  const IDLE_DELAY_MS = 150;
  let idleTimer = null;
  let pendingPos = null;

  function updateTooltip(mx, my) {
    if (!lastPlotMeta || !lastPlotMeta.points.length) {
      tooltip.style.display = 'none';
      return;
    }
    const { points, minF, maxF, padL, padT, plotW, plotH, dpr } = lastPlotMeta;
    const padLCss = padL / dpr, padTCss = padT / dpr, plotWCss = plotW / dpr, plotHCss = plotH / dpr;

    if (mx < padLCss || mx > padLCss + plotWCss || my < padTCss || my > padTCss + plotHCss) {
      tooltip.style.display = 'none';
      canvas.style.cursor = 'default';
      return;
    }

    const freq = minF + (mx - padLCss) / plotWCss * (maxF - minF);
    let lo = 0, hi = points.length - 1;
    while (lo < hi) {
      const mid = (lo + hi) >> 1;
      if (points[mid][0] < freq) lo = mid + 1; else hi = mid;
    }
    if (lo > 0 && Math.abs(points[lo - 1][0] - freq) < Math.abs(points[lo][0] - freq)) lo -= 1;
    const pt = points[lo];

    let hit = null, bestDist = Infinity;
    for (const p of peakHitboxes) {
      const d = Math.abs(p.xCss - mx);
      if (d < bestDist) { bestDist = d; hit = p; }
    }
    const isPeak = hit && bestDist <= PEAK_SNAP_CSS;

    const freqMhz = isPeak ? hit.freqMhz : pt[0];
    const powerDb = isPeak ? hit.powerDb : pt[1];
    tooltip.textContent = `${freqMhz.toFixed(3)} MHz | ${powerDb.toFixed(1)} dB${isPeak ? ' (Peak)' : ''}`;
    tooltip.style.left = mx + 'px';
    tooltip.style.top = (my - 20) + 'px';
    tooltip.style.display = 'block';
    canvas.style.cursor = 'crosshair';
  }

  canvas.addEventListener('mousemove', (e) => {
    const rect = canvas.getBoundingClientRect();
    pendingPos = { mx: e.clientX - rect.left, my: e.clientY - rect.top };
    tooltip.style.display = 'none';
    if (idleTimer) clearTimeout(idleTimer);
    idleTimer = setTimeout(() => {
      if (pendingPos) updateTooltip(pendingPos.mx, pendingPos.my);
    }, IDLE_DELAY_MS);
  });

  canvas.addEventListener('mouseleave', () => {
    if (idleTimer) clearTimeout(idleTimer);
    pendingPos = null;
    tooltip.style.display = 'none';
  });
}

const UPDATE_CHECK_URL = 'https://raw.githubusercontent.com/DO2JMG/wsrx/main/src/config.h';
const UPDATE_REPO_URL = 'https://github.com/DO2JMG/wsrx';
const UPDATE_CHECK_INTERVAL_MS = 6 * 60 * 60 * 1000;

let localVersion = null;

async function checkForUpdate() {
  const el = document.getElementById('updateBadge');
  if (!el || !localVersion) return;
  try {
    const r = await fetch(UPDATE_CHECK_URL, { cache: 'no-store' });
    if (!r.ok) return;
    const text = await r.text();
    const m = text.match(/WSRX_VERSION\s*=\s*"([^"]+)"/);
    if (!m) return;
    const remoteVersion = m[1];
    if (remoteVersion.trim() !== localVersion.trim()) {
      el.href = UPDATE_REPO_URL;
      el.textContent = 'Update available: v' + remoteVersion;
      el.title = 'Installed: v' + localVersion + ' \u2013 new: v' + remoteVersion + '. Run ./update.sh to update.';
      el.hidden = false;
    } else {
      el.hidden = true;
    }
  } catch (e) {
  }
}

async function loadVersion() {
  try {
    const v = await getJson('/api/version');
    localVersion = v && v.version ? String(v.version) : null;
    setText('appVersion', localVersion ? ('v' + localVersion) : '');
  } catch (e) {
    localVersion = null;
    setText('appVersion', '');
  }
  checkForUpdate();
}

setInterval(checkForUpdate, UPDATE_CHECK_INTERVAL_MS);

const WF_RANGE_DB = 35;
const WF_PAD_L = 48;
const WF_PAD_R = 16;
let wfSource = null;
let wfDisabled = false;
let wfLevelLow = null;
let wfMap = null;
let wfRowTimes = [];
let wfRowH = 1;
let wfRates = [];
let wfLastFrame = null;
let wfState = 'connecting';
let wfHistory = [];
let wfZoom = 4;
let wfHover = null;
const WF_LENS_W = 260;
const WF_LENS_H = 170;
const WF_PALETTE = (() => {
  const stops = [
    [0.00, [0, 0, 16]],
    [0.15, [0, 0, 90]],
    [0.35, [0, 70, 200]],
    [0.50, [0, 170, 220]],
    [0.65, [40, 200, 70]],
    [0.78, [240, 220, 40]],
    [0.90, [240, 70, 20]],
    [1.00, [255, 255, 255]]
  ];
  const pal = new Uint8ClampedArray(256 * 3);
  for (let i = 0; i < 256; i++) {
    const t = i / 255;
    let k = 0;
    while (k < stops.length - 2 && t > stops[k + 1][0]) k++;
    const [t0, c0] = stops[k];
    const [t1, c1] = stops[k + 1];
    const u = Math.max(0, Math.min(1, (t - t0) / (t1 - t0)));
    for (let j = 0; j < 3; j++) pal[i * 3 + j] = c0[j] + (c1[j] - c0[j]) * u;
  }
  return pal;
})();

function wfSetInfo(text) {
  const el = document.getElementById('waterfallInfo');
  if (el) el.innerHTML = text;
}

function wfUpdateInfo() {
  if (wfDisabled) { wfSetInfo('Waterfall: disabled in config.ini ([waterfall] enabled = false)'); return; }
  if (wfState === 'live' && wfLastFrame) {
    const rate = wfRates.length > 1 ? (wfRates.length - 1) / ((wfRates[wfRates.length - 1] - wfRates[0]) / 1000) : 0;
    wfSetInfo(`Waterfall: <span class="scanner-value">live</span> | ` +
      `<span class="scanner-value">${rate ? rate.toFixed(1) : '-'}</span> lines/s | ` +
      `<span class="scanner-value">${wfLastFrame.f0.toFixed(3)}</span> - <span class="scanner-value">${wfLastFrame.f1.toFixed(3)}</span> MHz`);
    return;
  }
  wfSetInfo(`Waterfall: ${escapeHtml(wfState)}`);
}

function wfDecode(b64) {
  const s = atob(b64);
  const a = new Uint8Array(s.length);
  for (let i = 0; i < s.length; i++) a[i] = s.charCodeAt(i);
  return a;
}

function wfResetCanvas(canvas, ctx, w, h) {
  ctx.fillStyle = getThemeColor('--spec-bg', '#000000');
  ctx.fillRect(0, 0, w, h);
  wfRowTimes = [];
  wfHistory = [];
  wfMap = null;
}

function wfColorIndex(db, low) {
  return Math.max(0, Math.min(255, Math.round((db - low) * 255 / WF_RANGE_DB)));
}

function wfDrawLens() {
  const lens = document.getElementById('waterfallLens');
  const canvas = document.getElementById('waterfallCanvas');
  if (!lens || !canvas) return;
  if (!wfHover || !wfHistory.length || !wfMap) { lens.style.display = 'none'; return; }
  const rect = canvas.getBoundingClientRect();
  const plotW = rect.width - WF_PAD_L - WF_PAD_R;
  const { mx, my } = wfHover;
  if (mx < WF_PAD_L || mx > WF_PAD_L + plotW || my < 0 || my > rect.height) { lens.style.display = 'none'; return; }
  const dpr = window.devicePixelRatio || 1;
  const lc = lens.querySelector('canvas');
  const lw = Math.round(WF_LENS_W * dpr), lh = Math.round(WF_LENS_H * dpr);
  if (lc.width !== lw || lc.height !== lh) { lc.width = lw; lc.height = lh; }
  const ctx = lc.getContext('2d');
  const span = wfMap.maxF - wfMap.minF;
  const fCenter = wfMap.minF + (mx - WF_PAD_L) / plotW * span;
  const fHalf = (WF_LENS_W / wfZoom) / plotW * span / 2;
  const f0 = fCenter - fHalf, f1 = fCenter + fHalf;
  const rowCss = wfRowH / dpr;
  const rowCenter = my / rowCss;
  const rowsHalf = (WF_LENS_H / wfZoom) / rowCss / 2;
  const img = ctx.createImageData(lw, lh);
  const px = img.data;
  const bg = [0, 0, 0];
  const colIdx = new Float64Array(lw);
  for (let x = 0; x < lw; x++) colIdx[x] = f0 + (x + 0.5) / lw * (f1 - f0);
  const fStep = (f1 - f0) / lw;
  for (let y = 0; y < lh; y++) {
    const row = Math.floor(rowCenter - rowsHalf + (y + 0.5) / lh * rowsHalf * 2);
    const fr = row >= 0 ? wfHistory[row] : null;
    for (let x = 0; x < lw; x++) {
      let r = bg[0], g = bg[1], b = bg[2];
      if (fr) {
        const n = fr.data.length;
        const sc = (n - 1) / (fr.f1 - fr.f0);
        let a = Math.round((colIdx[x] - fStep / 2 - fr.f0) * sc);
        let c = Math.round((colIdx[x] + fStep / 2 - fr.f0) * sc);
        if (c >= 0 && a <= n - 1) {
          a = Math.max(0, a); c = Math.min(n - 1, Math.max(a, c));
          let m = 0;
          for (let i = a; i <= c; i++) if (fr.data[i] > m) m = fr.data[i];
          const ci = wfColorIndex(fr.base + m * fr.step, fr.low);
          r = WF_PALETTE[ci * 3]; g = WF_PALETTE[ci * 3 + 1]; b = WF_PALETTE[ci * 3 + 2];
        }
      }
      const o = (y * lw + x) * 4;
      px[o] = r; px[o + 1] = g; px[o + 2] = b; px[o + 3] = 255;
    }
  }
  ctx.putImageData(img, 0, 0);
  ctx.strokeStyle = 'rgba(255,255,255,0.55)';
  ctx.lineWidth = 1;
  ctx.setLineDash([3 * dpr, 3 * dpr]);
  ctx.beginPath();
  ctx.moveTo(lw / 2 + 0.5, 0); ctx.lineTo(lw / 2 + 0.5, lh);
  ctx.stroke();
  ctx.setLineDash([]);
  const tickKhz = [1, 2, 5, 10, 20, 50, 100, 200, 500].find(k => (k / 1000) / (f1 - f0) * lw >= 45 * dpr) || 1000;
  ctx.fillStyle = 'rgba(255,255,255,0.85)';
  ctx.font = `${Math.round(10 * dpr)}px sans-serif`;
  ctx.textAlign = 'center';
  const tStep = tickKhz / 1000;
  const kMax = Math.floor(fHalf / tStep);
  for (let k = -kMax; k <= kMax; k++) {
    if (k === 0) continue;
    const x = lw / 2 + (k * tStep) / (f1 - f0) * lw;
    ctx.fillRect(Math.round(x), lh - 5 * dpr, 1, 5 * dpr);
    ctx.fillText(`${k > 0 ? '+' : '-'}${Math.abs(k) * tickKhz}k`, x, lh - 7 * dpr);
  }
  const rowAt = wfHistory[Math.floor(rowCenter)];
  const ago = rowAt ? `${Math.max(0, (Date.now() - rowAt.t) / 1000).toFixed(0)} s ago` : '';
  let dbText = '';
  if (rowAt) {
    const n = rowAt.data.length;
    const i = Math.round((fCenter - rowAt.f0) / (rowAt.f1 - rowAt.f0) * (n - 1));
    if (i >= 0 && i < n) dbText = ` | ${(rowAt.base + rowAt.data[i] * rowAt.step).toFixed(1)} dB`;
  }
  lens.querySelector('.wf-lens-label').textContent = `${fCenter.toFixed(4)} MHz${dbText} | ${ago} | ${wfZoom}x`;
  const wrap = lens.parentElement.getBoundingClientRect();
  let left = mx + 18, top = my - WF_LENS_H - 30;
  if (left + WF_LENS_W + 4 > wrap.width) left = mx - WF_LENS_W - 18;
  if (top < 0) top = my + 18;
  lens.style.left = `${Math.max(0, left)}px`;
  lens.style.top = `${top}px`;
  lens.style.display = 'block';
}

function wfDrawFrame(frame) {
  const canvas = document.getElementById('waterfallCanvas');
  if (!canvas) return;
  const prevW = canvas.width, prevH = canvas.height;
  const { w, h, dpr } = resizeCanvas(canvas, 320, 80);
  const ctx = canvas.getContext('2d');
  if (w !== prevW || h !== prevH || !wfRowTimes.length) wfResetCanvas(canvas, ctx, w, h);

  const data = wfDecode(frame.d);
  const n = data.length;
  if (n < 2) return;

  const hist = new Uint32Array(256);
  for (let i = 0; i < n; i++) hist[data[i]]++;
  let acc = 0, q25 = 0;
  for (let i = 0; i < 256; i++) { acc += hist[i]; if (acc >= n * 0.25) { q25 = i; break; } }
  const noiseDb = frame.base + q25 * frame.step;
  const target = noiseDb - 3;
  wfLevelLow = wfLevelLow === null ? target : wfLevelLow + (target - wfLevelLow) * 0.08;

  const padL = Math.round(WF_PAD_L * dpr);
  const padR = Math.round(WF_PAD_R * dpr);
  const plotW = Math.max(1, w - padL - padR);
  let minF = frame.f0, maxF = frame.f1;
  if (lastPlotMeta && Math.abs(lastPlotMeta.minF - frame.f0) < 0.01 && Math.abs(lastPlotMeta.maxF - frame.f1) < 0.01) {
    minF = lastPlotMeta.minF;
    maxF = lastPlotMeta.maxF;
  }
  const key = `${plotW}|${n}|${frame.f0}|${frame.f1}|${minF}|${maxF}`;
  if (wfMap && (Math.abs(wfMap.minF - minF) > 1e-6 || Math.abs(wfMap.maxF - maxF) > 1e-6)) {
    wfResetCanvas(canvas, ctx, w, h);
  }
  if (!wfMap || wfMap.key !== key) {
    const lo = new Int32Array(plotW), hi = new Int32Array(plotW);
    const span = (frame.f1 - frame.f0) || 1;
    for (let x = 0; x < plotW; x++) {
      const fa = minF + (x / plotW) * (maxF - minF);
      const fb = minF + ((x + 1) / plotW) * (maxF - minF);
      let a = Math.floor((fa - frame.f0) / span * (n - 1));
      let b = Math.ceil((fb - frame.f0) / span * (n - 1));
      if (b < 0 || a > n - 1) { lo[x] = -1; hi[x] = -1; continue; }
      a = Math.max(0, a); b = Math.min(n - 1, Math.max(a, b));
      lo[x] = a; hi[x] = b;
    }
    wfMap = { key, lo, hi, minF, maxF };
  }

  wfRowH = Math.max(1, Math.round(dpr));
  ctx.drawImage(canvas, 0, 0, w, h - wfRowH, 0, wfRowH, w, h - wfRowH);
  ctx.fillStyle = getThemeColor('--spec-bg', '#000000');
  ctx.fillRect(0, 0, w, wfRowH);

  const img = ctx.createImageData(plotW, wfRowH);
  const px = img.data;
  for (let x = 0; x < plotW; x++) {
    let r = 0, g = 0, b = 0;
    if (wfMap.lo[x] >= 0) {
      let m = 0;
      for (let i = wfMap.lo[x]; i <= wfMap.hi[x]; i++) if (data[i] > m) m = data[i];
      const db = frame.base + m * frame.step;
      const c = wfColorIndex(db, wfLevelLow);
      r = WF_PALETTE[c * 3]; g = WF_PALETTE[c * 3 + 1]; b = WF_PALETTE[c * 3 + 2];
    }
    for (let y = 0; y < wfRowH; y++) {
      const o = (y * plotW + x) * 4;
      px[o] = r; px[o + 1] = g; px[o + 2] = b; px[o + 3] = 255;
    }
  }
  ctx.putImageData(img, padL, 0);

  const now = Date.now();
  wfHistory.unshift({ data, base: frame.base, step: frame.step, f0: frame.f0, f1: frame.f1, low: wfLevelLow, t: now });
  wfRowTimes.unshift(now);
  const maxRows = Math.ceil(h / wfRowH) + 1;
  if (wfRowTimes.length > maxRows) wfRowTimes.length = maxRows;
  if (wfHistory.length > maxRows) wfHistory.length = maxRows;
  wfRates.push(now);
  while (wfRates.length > 2 && now - wfRates[0] > 5000) wfRates.shift();
  wfLastFrame = frame;
  wfState = 'live';
  if (wfHover) wfDrawLens();
}

function wfStart() {
  if (wfSource || wfDisabled || document.hidden || typeof EventSource === 'undefined') return;
  if (!document.getElementById('waterfallCanvas')) return;
  wfState = 'connecting';
  wfUpdateInfo();
  wfSource = new EventSource('/api/waterfall');
  wfSource.onmessage = ev => {
    try { wfDrawFrame(JSON.parse(ev.data)); } catch (e) {   }
  };
  wfSource.addEventListener('status', ev => {
    let st = {};
    try { st = JSON.parse(ev.data); } catch (e) {   }
    if (st.disabled) {
      wfDisabled = true;
      wfStop();
      const wrap = document.getElementById('waterfallWrap');
      if (wrap) wrap.style.display = 'none';
    } else if (st.error) {
      wfState = st.error;
    } else if (st.state) {
      wfState = st.state;
    }
    wfUpdateInfo();
  });
  wfSource.onerror = () => {
    if (!wfSource) return;
    wfState = 'connection lost, reconnecting';
    wfUpdateInfo();
  };
}

function wfStop() {
  if (wfSource) { wfSource.close(); wfSource = null; }
}

function initWaterfall() {
  const canvas = document.getElementById('waterfallCanvas');
  const tooltip = document.getElementById('waterfallTooltip');
  if (!canvas) return;
  document.addEventListener('visibilitychange', () => {
    if (document.hidden) wfStop();
    else wfStart();
  });
  window.addEventListener('resize', () => { wfRowTimes = []; });
  setInterval(wfUpdateInfo, 1000);
  canvas.addEventListener('mousemove', ev => {
    const rect = canvas.getBoundingClientRect();
    wfHover = { mx: ev.clientX - rect.left, my: ev.clientY - rect.top };
    if (tooltip) tooltip.style.display = 'none';
    wfDrawLens();
  });
  canvas.addEventListener('mouseleave', () => {
    wfHover = null;
    wfDrawLens();
  });
  canvas.addEventListener('wheel', ev => {
    if (!wfHover) return;
    ev.preventDefault();
    const steps = [2, 3, 4, 6, 8, 12, 16];
    let i = steps.indexOf(wfZoom);
    if (i < 0) i = 2;
    i = Math.max(0, Math.min(steps.length - 1, i + (ev.deltaY < 0 ? 1 : -1)));
    wfZoom = steps[i];
    wfDrawLens();
  }, { passive: false });
  wfStart();
}

initSpectrumTooltip();
initWaterfall();
loadVersion();
refreshLoop();
