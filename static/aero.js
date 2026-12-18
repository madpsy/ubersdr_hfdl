'use strict';
// aero.js — aviation overlay for the Leaflet map: airports, runways, navaids,
// airport frequencies, plus airport/navaid search in the map search bar.
//
// Data comes from the launcher's /aero/* endpoints (compiled at build time
// from OurAirports, public domain). The map asks for the current viewport
// only; everything is drawn on canvas so thousands of features stay smooth.
//
// Entry point: initAeroLayers(map), called from initMap() in map.js.

/* global L, BASE_PATH, distanceToReceiverKm, fmtKm */

// ---- Layer definitions -----------------------------------------------------
// minZoom: below this the layer is not requested (the row says "zoom in").
// The dense layers need it: there are 43,000 small airfields and 23,000
// heliports in the world.
const AERO_LAYERS = [
  { key: 'large',       group: 'ap',  label: 'Large',            minZoom: 4, def: true,  color: '#3f4b5e', shape: 'airport', r: 5  },
  { key: 'medium',      group: 'ap',  label: 'Medium',           minZoom: 6, def: true,  color: '#5c6878', shape: 'circle', r: 3.5 },
  { key: 'small',       group: 'ap',  label: 'Small',            minZoom: 7, def: true,  color: '#7a6f86', shape: 'circle', r: 2.5 },
  { key: 'seaplane',    group: 'ap',  label: 'Seaplane',         minZoom: 7, def: true,  color: '#4f7f8a', shape: 'circle', r: 3   },
  { key: 'heliport',    group: 'ap',  label: 'Heliports',        minZoom: 9, def: false, color: '#6e7781', shape: 'heli',   r: 5   },
  { key: 'balloonport', group: 'ap',  label: 'Balloon',          minZoom: 8, def: false, color: '#9a7b3a', shape: 'circle', r: 2.5 },
  { key: 'closed',      group: 'ap',  label: 'Closed',           minZoom: 9, def: false, color: '#a0a7ae', shape: 'cross',  r: 3   },
  { key: 'runways',     group: 'rw',  label: 'Runways',          minZoom: 8, def: true,  color: '#3d4450', shape: 'line'              },
  { key: 'vor',         title: 'VOR / VOR-DME / VORTAC',         group: 'nav', label: 'VOR', minZoom: 7, def: true, color: '#56709a', shape: 'hex', r: 5.5 },
  { key: 'dme',         group: 'nav', label: 'DME/TACAN',        minZoom: 8, def: true,  color: '#5a7d62', shape: 'square', r: 4   },
  { key: 'ndb',         group: 'nav', label: 'NDB',              minZoom: 8, def: true,  color: '#8c7a52', shape: 'ndb',    r: 4.5 },
];
// Airport type number (from the server) -> layer definition.
const AERO_TYPE_ORDER = ['large', 'medium', 'small', 'seaplane', 'heliport', 'balloonport', 'closed'];
const AERO_BY_KEY = Object.fromEntries(AERO_LAYERS.map(l => [l.key, l]));

// Labels are drawn on the canvas next to each symbol, from these zooms up.
const AERO_LABEL_ZOOM = { large: 7, medium: 8, small: 10, seaplane: 10, heliport: 12, balloonport: 11, closed: 12, nav: 9 };
const AERO_RUNWAY_LABEL_ZOOM = 12;

const AERO_STORAGE_KEY = 'hfdl_aero_prefs';

const aero = {
  map: null,
  on: {},              // layer key -> bool
  apLabels: true,
  navLabels: true,
  collapsed: true,
  ready: false,
  status: null,        // /aero/status answer
  renderer: null,
  rwRenderer: null,
  apGroup: null,
  rwGroup: null,
  navGroup: null,
  ctrlDiv: null,
  fetchTimer: null,
  abort: null,
  last: null,          // { key, bounds, truncated } of the last drawn answer
  truncated: false,
  thinned: false,
};

// ---- Preferences -------------------------------------------------------------

function aeroLoadPrefs() {
  for (const l of AERO_LAYERS) aero.on[l.key] = l.def;
  try {
    const p = JSON.parse(localStorage.getItem(AERO_STORAGE_KEY) || 'null');
    if (!p) return;
    if (p.on) for (const k of Object.keys(aero.on)) if (typeof p.on[k] === 'boolean') aero.on[k] = p.on[k];
    if (typeof p.apLabels === 'boolean') aero.apLabels = p.apLabels;
    if (typeof p.navLabels === 'boolean') aero.navLabels = p.navLabels;
    if (typeof p.collapsed === 'boolean') aero.collapsed = p.collapsed;
  } catch (_) { /* corrupt or unavailable storage */ }
}

function aeroSavePrefs() {
  try {
    localStorage.setItem(AERO_STORAGE_KEY, JSON.stringify({
      on: aero.on, apLabels: aero.apLabels, navLabels: aero.navLabels, collapsed: aero.collapsed,
    }));
  } catch (_) { /* storage unavailable */ }
}

// ---- Helpers -----------------------------------------------------------------

function aeroEsc(s) {
  return String(s == null ? '' : s)
    .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;').replace(/'/g, '&#39;');
}

function aeroFt(ft) {
  if (ft == null) return '';
  return `${Number(ft).toLocaleString()} ft (${Math.round(ft * 0.3048).toLocaleString()} m)`;
}

function aeroLatLon(lat, lon) {
  const ns = lat >= 0 ? 'N' : 'S';
  const ew = lon >= 0 ? 'E' : 'W';
  return `${Math.abs(lat).toFixed(4)}°${ns} ${Math.abs(lon).toFixed(4)}°${ew}`;
}

function aeroDistance(lat, lon) {
  if (typeof distanceToReceiverKm !== 'function') return '';
  const km = distanceToReceiverKm(lat, lon);
  if (km == null) return '';
  const txt = typeof fmtKm === 'function' ? fmtKm(km) : `${Math.round(km)} km`;
  return `${txt} (${Math.round(km / 1.852).toLocaleString()} nm)`;
}

// Navaid frequency: NDBs are in kHz, VHF aids (VOR, DME pairing) in MHz.
function aeroNavFreq(type, khz) {
  if (!khz) return '';
  if (type && type.startsWith('NDB')) return `${Number(khz).toLocaleString()} kHz`;
  return `${(khz / 1000).toFixed(2)} MHz`;
}

const AERO_PAVED = /^(ASP|ASPH|CON|CONC|PEM|BIT|PAV|PAVED|ASPHALT|CONCRETE|TAR|BRI|MAC|COP)/i;
const AERO_WATER = /^(WAT|WATER)/i;

function aeroRunwayColour(surface) {
  if (AERO_WATER.test(surface || '')) return '#2f81f7';
  if (AERO_PAVED.test(surface || '')) return '#3d4450';
  if (!surface) return '#6e7781';
  return '#8a6d3b'; // grass, turf, gravel, dirt, sand, snow…
}

const AERO_SURFACE_NAMES = {
  ASP: 'Asphalt', ASPH: 'Asphalt', CON: 'Concrete', CONC: 'Concrete', PEM: 'Partly paved',
  BIT: 'Bitumen', TURF: 'Turf', GRS: 'Grass', GRASS: 'Grass', GRE: 'Gravel', GVL: 'Gravel',
  GRAVEL: 'Gravel', DIRT: 'Dirt', EARTH: 'Earth', SAND: 'Sand', WATER: 'Water', SNOW: 'Snow',
  ICE: 'Ice', COR: 'Coral', CLA: 'Clay', LAT: 'Laterite', MATS: 'Mats',
};

function aeroSurface(s) {
  if (!s) return '';
  const k = s.toUpperCase();
  const base = AERO_SURFACE_NAMES[k] || AERO_SURFACE_NAMES[k.split(/[-/ ]/)[0]];
  return base && base.toUpperCase() !== k ? `${base} (${s})` : s;
}

// ---- Canvas symbol marker ------------------------------------------------------
// A CircleMarker that draws an aviation symbol and an optional text label on
// the canvas renderer, instead of a DOM element per feature.

const AeroMarker = L.CircleMarker.extend({
  options: { shape: 'circle', label: '', labelColor: '#0d1117' },

  _updatePath() {
    const r = this._renderer;
    if (!r._drawing || this._empty()) return;
    const ctx = r._ctx;
    const p = this._point;
    const s = this._radius;
    const o = this.options;
    ctx.save();
    ctx.lineJoin = 'round';
    ctx.beginPath();
    switch (o.shape) {
      case 'hex':
        for (let i = 0; i < 6; i++) {
          const a = Math.PI / 3 * i;
          const x = p.x + s * Math.cos(a), y = p.y + s * Math.sin(a);
          if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
        }
        ctx.closePath();
        break;
      case 'square':
        ctx.rect(p.x - s, p.y - s, s * 2, s * 2);
        break;
      case 'cross':
        ctx.moveTo(p.x - s, p.y - s); ctx.lineTo(p.x + s, p.y + s);
        ctx.moveTo(p.x + s, p.y - s); ctx.lineTo(p.x - s, p.y + s);
        break;
      case 'none':
        break;
      default: // circle, airport, heli, ndb
        ctx.arc(p.x, p.y, s, 0, Math.PI * 2);
    }
    if (o.shape !== 'none') r._fillStroke(ctx, this);

    // Shape decorations.
    ctx.globalAlpha = 1;
    if (o.shape === 'hex') {
      ctx.globalAlpha = o.opacity;
      ctx.beginPath(); ctx.fillStyle = o.color;
      ctx.arc(p.x, p.y, 1.2, 0, Math.PI * 2); ctx.fill();
      ctx.globalAlpha = 1;
    } else if (o.shape === 'ndb') {
      ctx.globalAlpha = o.opacity * 0.8;
      ctx.fillStyle = o.color;
      for (let i = 0; i < 10; i++) {
        const a = Math.PI / 5 * i;
        ctx.beginPath();
        ctx.arc(p.x + (s + 2.5) * Math.cos(a), p.y + (s + 2.5) * Math.sin(a), 0.9, 0, Math.PI * 2);
        ctx.fill();
      }
      ctx.beginPath(); ctx.arc(p.x, p.y, 1.4, 0, Math.PI * 2); ctx.fill();
      ctx.globalAlpha = 1;
    } else if (o.shape === 'heli') {
      ctx.fillStyle = '#ffffff';
      ctx.font = `bold ${Math.round(s * 1.5)}px sans-serif`;
      ctx.textAlign = 'center';
      ctx.textBaseline = 'middle';
      ctx.fillText('H', p.x, p.y + 0.5);
    } else if (o.shape === 'airport') {
      ctx.globalAlpha = o.opacity;
      ctx.beginPath(); ctx.fillStyle = o.color;
      ctx.arc(p.x, p.y, s * 0.38, 0, Math.PI * 2); ctx.fill();
      ctx.globalAlpha = 1;
    }

    if (o.label) {
      ctx.font = o.labelFont || AERO_LABEL_FONT;
      ctx.textAlign = o.labelAlign || 'left';
      ctx.textBaseline = 'middle';
      // labelAlign is the canvas textAlign: 'left' = text to the right of
      // the symbol, 'right' = text to its left, 'center' = on the point.
      const lx = o.labelAlign === 'center' ? p.x : o.labelAlign === 'right' ? p.x - s - 4 : p.x + s + 4;
      ctx.lineWidth = 3;
      ctx.strokeStyle = 'rgba(255,255,255,0.9)';
      ctx.strokeText(o.label, lx, p.y);
      ctx.fillStyle = o.labelColor;
      ctx.fillText(o.label, lx, p.y);
    }
    ctx.restore();
  },
});

// ---- Layer control ------------------------------------------------------------

function aeroRenderControl() {
  const div = aero.ctrlDiv;
  if (!div) return;
  const z = aero.map ? aero.map.getZoom() : 0;
  const swatch = (l) => {
    if (l.shape === 'line') return `<span class="aero-swatch aero-swatch--line" style="background:${l.color}"></span>`;
    const cls = { hex: 'hex', square: 'square', ndb: 'ndb', airport: 'airport', heli: 'heli', cross: 'cross' }[l.shape] || 'circle';
    return `<span class="aero-swatch aero-swatch--${cls}" style="--c:${l.color}"></span>`;
  };
  const row = (l) => {
    const gated = z < l.minZoom;
    const tip = `${l.title || l.label}${gated ? ` — shown from zoom ${l.minZoom} (now ${z})` : ''}`;
    return `<label class="map-layer-ctrl__row aero-row${gated ? ' aero-row--gated' : ''}" title="${aeroEsc(tip)}">` +
      `<input type="checkbox" data-aero="${l.key}" ${aero.on[l.key] ? 'checked' : ''}>` +
      swatch(l) + `<span>${aeroEsc(l.label)}</span></label>`;
  };
  const optRow = (id, label, checked, title) =>
    `<label class="map-layer-ctrl__row aero-row" title="${aeroEsc(title)}"><input type="checkbox" data-aero-opt="${id}" ${checked ? 'checked' : ''}>` +
    `<span class="aero-swatch aero-swatch--text">Aa</span><span>${label}</span></label>`;

  let body = '';
  if (aero.status && !aero.status.loaded) {
    body = `<div class="aero-note">${aeroEsc(aero.status.loading ? 'Loading aviation data…' : (aero.status.error || 'Aviation data unavailable'))}</div>`;
  } else {
    body =
      `<div class="aero-sub">Airfields</div>` +
      `<div class="aero-grid">` +
        AERO_LAYERS.filter(l => l.group !== 'nav').map(row).join('') +
        optRow('apLabels', 'Labels', aero.apLabels, 'Airport labels') +
      `</div>` +
      `<div class="aero-sub">Navaids</div>` +
      `<div class="aero-grid">` +
        AERO_LAYERS.filter(l => l.group === 'nav').map(row).join('') +
        optRow('navLabels', 'Labels', aero.navLabels, 'Navaid labels') +
      `</div>` +
      `<div class="aero-note aero-trunc" ${aero.truncated || aero.thinned ? '' : 'hidden'}>Thinned to fit — zoom in for more</div>` +
      `<div class="aero-credit">Data: <a href="https://ourairports.com/data/" target="_blank" rel="noopener">OurAirports</a></div>`;
  }
  div.innerHTML =
    `<div class="map-layer-ctrl__title aero-title" role="button" tabindex="0">` +
      `<span>✈ Aviation</span><span class="aero-caret">${aero.collapsed ? '▸' : '▾'}</span>` +
    `</div>` +
    `<div class="aero-body" ${aero.collapsed ? 'hidden' : ''}>${body}</div>`;
}

function aeroInitControl() {
  const ctrl = L.control({ position: 'topright' });
  ctrl.onAdd = function () {
    const div = L.DomUtil.create('div', 'map-layer-ctrl aero-ctrl');
    L.DomEvent.disableClickPropagation(div);
    L.DomEvent.disableScrollPropagation(div);
    aero.ctrlDiv = div;

    div.addEventListener('click', (e) => {
      if (e.target.closest('.aero-title')) {
        aero.collapsed = !aero.collapsed;
        aeroSavePrefs();
        aeroRenderControl();
      }
    });
    div.addEventListener('keydown', (e) => {
      if ((e.key === 'Enter' || e.key === ' ') && e.target.closest('.aero-title')) {
        e.preventDefault();
        aero.collapsed = !aero.collapsed;
        aeroSavePrefs();
        aeroRenderControl();
      }
    });
    div.addEventListener('change', (e) => {
      const t = e.target;
      if (t.dataset.aero) {
        aero.on[t.dataset.aero] = t.checked;
      } else if (t.dataset.aeroOpt) {
        aero[t.dataset.aeroOpt] = t.checked;
      } else {
        return;
      }
      aeroSavePrefs();
      aero.last = null; // force a redraw with the new selection
      aeroScheduleFetch(0);
    });
    aeroRenderControl();
    return div;
  };
  ctrl.addTo(aero.map);
}

// ---- Fetch & draw -------------------------------------------------------------

function aeroWanted(z) {
  const airports = AERO_LAYERS.filter(l => l.group === 'ap' && aero.on[l.key] && z >= l.minZoom).map(l => l.key);
  const navaids = AERO_LAYERS.filter(l => l.group === 'nav' && aero.on[l.key] && z >= l.minZoom).map(l => l.key);
  const runways = aero.on.runways && z >= AERO_BY_KEY.runways.minZoom;
  return { airports, navaids, runways };
}

function aeroScheduleFetch(delay) {
  clearTimeout(aero.fetchTimer);
  aero.fetchTimer = setTimeout(aeroFetch, delay == null ? 200 : delay);
}

function aeroClear() {
  aero.apGroup.clearLayers();
  aero.rwGroup.clearLayers();
  aero.navGroup.clearLayers();
}

function aeroFetch() {
  const map = aero.map;
  if (!map || !aero.ready) return;
  const z = map.getZoom();
  const want = aeroWanted(z);
  aeroRenderControl();
  if (!want.airports.length && !want.navaids.length && !want.runways) {
    if (aero.abort) aero.abort.abort();
    aeroClear();
    aero.last = null;
    aeroSetTruncated(false);
    aeroSetThinned(false);
    return;
  }

  const view = map.getBounds();
  // Labels and runway widths depend on the exact zoom, so a zoom change always redraws.
  const key = JSON.stringify([want, z, aero.apLabels, aero.navLabels]);
  if (aero.last && aero.last.key === key && !aero.last.truncated && aero.last.bounds.contains(view)) return;

  const b = view.pad(0.25);
  const sw = b.getSouthWest(), ne = b.getNorthEast();
  const bbox = [sw.lng, Math.max(-90, sw.lat), ne.lng, Math.min(90, ne.lat)].map(v => v.toFixed(4)).join(',');
  const qs = `bbox=${bbox}&airports=${want.airports.join(',')}&navaids=${want.navaids.join(',')}&runways=${want.runways ? 1 : 0}`;

  if (aero.abort) aero.abort.abort();
  const ac = new AbortController();
  aero.abort = ac;
  fetch(`${BASE_PATH}/aero/features?${qs}`, { signal: ac.signal })
    .then(r => (r.ok ? r.json() : Promise.reject(new Error(`HTTP ${r.status}`))))
    .then(data => {
      if (ac.signal.aborted) return;
      aeroDraw(data, z);
      const t = data.truncated || {};
      const truncated = !!(t.airports || t.runways || t.navaids);
      aero.last = { key, bounds: b, truncated };
      aeroSetTruncated(truncated);
    })
    .catch(err => { if (err.name !== 'AbortError') console.warn('aero fetch:', err); });
}

function aeroSetTruncated(v) {
  aero.truncated = v;
  aeroShowMoreNote();
}

function aeroSetThinned(v) {
  aero.thinned = v;
  aeroShowMoreNote();
}

function aeroShowMoreNote() {
  const el = aero.ctrlDiv && aero.ctrlDiv.querySelector('.aero-trunc');
  if (el) el.hidden = !(aero.truncated || aero.thinned);
}

// ---- Label placement ------------------------------------------------------------
// Labels are offered most important first; one that would overlap a label
// already placed is dropped. Boxes are in world pixels at the current zoom, so
// they stay valid while the map pans without a refetch.

const AERO_LABEL_FONT = '600 11px -apple-system, "Segoe UI", Helvetica, Arial, sans-serif';
let aeroMeasureCtx = null;

function aeroTextWidth(text) {
  if (!aeroMeasureCtx) {
    aeroMeasureCtx = document.createElement('canvas').getContext('2d');
    aeroMeasureCtx.font = AERO_LABEL_FONT;
  }
  return aeroMeasureCtx.measureText(text).width;
}

function aeroLabelPlacer(z) {
  const cell = 64;
  const grid = new Map();
  const cells = (b, fn) => {
    for (let x = Math.floor(b[0] / cell); x <= Math.floor(b[2] / cell); x++) {
      for (let y = Math.floor(b[1] / cell); y <= Math.floor(b[3] / cell); y++) {
        if (fn(`${x},${y}`)) return true;
      }
    }
    return false;
  };
  const hits = (a, b) => a[0] < b[2] && a[2] > b[0] && a[1] < b[3] && a[3] > b[1];
  const reserve = (b) => cells(b, (k) => { (grid.get(k) || grid.set(k, []).get(k)).push(b); return false; });
  return {
    // Keep the symbol itself clear of later labels.
    symbol(lat, lon, r) {
      const p = aero.map.project([lat, lon], z);
      reserve([p.x - r, p.y - r, p.x + r, p.y + r]);
    },
    // Returns 'right' or 'left' (and reserves the space) for the first side
    // of the symbol the text fits on, or '' if neither.
    label(lat, lon, r, text) {
      const p = aero.map.project([lat, lon], z);
      const w = aeroTextWidth(text);
      const sides = [['right', [p.x + r + 2, p.y - 8, p.x + r + 6 + w, p.y + 8]],
                     ['left', [p.x - r - 6 - w, p.y - 8, p.x - r - 2, p.y + 8]]];
      for (const [side, b] of sides) {
        if (cells(b, (k) => (grid.get(k) || []).some(o => hits(o, b)))) continue;
        reserve(b);
        return side;
      }
      return '';
    },
  };
}

// Minimum spacing between minor symbols, in pixels, by zoom (0 = draw all).
const AERO_THIN_PX = (z) => (z >= 13 ? 0 : z >= 11 ? 8 : z >= 9 ? 12 : z >= 6 ? 18 : 24);

// A bucketed set of pixel points for "is anything within r px?" questions.
function aeroPointGrid(cell) {
  const g = new Map();
  const k = (x, y) => `${x},${y}`;
  return {
    add(p) {
      const key = k(Math.floor(p.x / cell), Math.floor(p.y / cell));
      (g.get(key) || g.set(key, []).get(key)).push(p);
    },
    near(p, r) {
      const cx = Math.floor(p.x / cell), cy = Math.floor(p.y / cell);
      for (let x = cx - 1; x <= cx + 1; x++) {
        for (let y = cy - 1; y <= cy + 1; y++) {
          for (const q of g.get(k(x, y)) || []) {
            if ((q.x - p.x) ** 2 + (q.y - p.y) ** 2 < r * r) return true;
          }
        }
      }
      return false;
    },
  };
}

// An OurAirports-made ident (GB-0794, US-1234) means nothing to anyone: label
// such fields by name.
function aeroAirportLabel(code, iata, name, z) {
  const synthetic = /-/.test(code);
  if (synthetic) return name || code;
  const id = z >= 8 && iata && iata !== code ? `${code} ${iata}` : code;
  return z >= 10 && name ? `${id} · ${name}` : id;
}

// Metres per screen pixel at a latitude and zoom (Web Mercator, 256 px tiles).
function aeroMetresPerPixel(lat, z) {
  return 40075016.686 * Math.cos(lat * Math.PI / 180) / Math.pow(2, z + 8);
}

function aeroDraw(data, z) {
  aeroClear();

  // Runways first, so airport symbols sit on top of them.
  const rwLabels = z >= AERO_RUNWAY_LABEL_ZOOM;
  for (const rw of data.runways || []) {
    const [ap, leId, heId, lat1, lon1, lat2, lon2, lenFt, widFt, surface, lighted] = rw;
    const widthPx = Math.max(2, Math.min(40, ((widFt || 100) * 0.3048) / aeroMetresPerPixel(lat1, z)));
    const line = L.polyline([[lat1, lon1], [lat2, lon2]], {
      renderer: aero.rwRenderer,
      color: aeroRunwayColour(surface),
      weight: widthPx,
      opacity: 0.9,
      lineCap: 'butt',
      dashArray: AERO_WATER.test(surface || '') ? '6 4' : null,
    });
    line.bindTooltip(
      `${aeroEsc(ap)} ${aeroEsc([leId, heId].filter(Boolean).join('/'))}` +
      (lenFt ? ` · ${Number(lenFt).toLocaleString()} ft` : '') +
      (surface ? ` · ${aeroEsc(aeroSurface(surface))}` : '') + (lighted ? ' · lit' : ''),
      { sticky: true, className: 'aero-tip' });
    line.on('click', (e) => { L.DomEvent.stopPropagation(e); aeroOpenAirport(ap, e.latlng); });
    aero.rwGroup.addLayer(line);

    if (rwLabels) {
      // Each designator sits 14 px beyond its own threshold, along the runway axis.
      const p1 = aero.map.project([lat1, lon1], z), p2 = aero.map.project([lat2, lon2], z);
      const v = p2.subtract(p1);
      const u = v.divideBy(Math.hypot(v.x, v.y) || 1).multiplyBy(14);
      const ends = [[leId, aero.map.unproject(p1.subtract(u), z)], [heId, aero.map.unproject(p2.add(u), z)]];
      for (const [id, at] of ends) {
        if (!id) continue;
        aero.rwGroup.addLayer(new AeroMarker(at, {
          renderer: aero.rwRenderer, shape: 'none', radius: 1, interactive: false,
          label: id, labelAlign: 'center', labelColor: '#24292f',
          labelFont: 'bold 11px -apple-system, "Segoe UI", Helvetica, Arial, sans-serif',
        }));
      }
    }
  }

  // Thin the symbols: anything within AERO_THIN_PX of something more
  // important is left out until the map is zoomed in far enough to separate
  // them. Only large airports, from zoom 6, are always drawn. The server
  // sends rows most important first, so first come wins.
  const grow = z >= 10 ? 1.4 : z >= 8 ? 1.2 : z >= 5 ? 1 : 0.75;
  // Fainter when zoomed out, where they share the screen with the traffic.
  const alpha = z < 6 ? 0.55 : z < 8 ? 0.8 : 1;
  const thinPx = AERO_THIN_PX(z);
  const occupied = aeroPointGrid(thinPx || 1);
  let thinned = false;
  const keepPoint = (lat, lon, always) => {
    const p = aero.map.project([lat, lon], z);
    if (!always && thinPx && occupied.near(p, thinPx)) { thinned = true; return false; }
    occupied.add(p);
    return true;
  };
  const allAps = data.airports || [];
  const allNavs = data.navaids || [];
  const aps = [];
  const navs = [];
  // Order of claim: large, medium, VORs, other navaids, everything else.
  for (const a of allAps) if (a[2] === 0 && keepPoint(a[3], a[4], z >= 6)) aps.push(a);
  for (const a of allAps) if (a[2] === 1 && keepPoint(a[3], a[4], false)) aps.push(a);
  for (const n of allNavs) if (n[2] === 'vor' && keepPoint(n[4], n[5], false)) navs.push(n);
  for (const n of allNavs) if (n[2] !== 'vor' && keepPoint(n[4], n[5], false)) navs.push(n);
  for (const a of allAps) if (a[2] > 1 && keepPoint(a[3], a[4], false)) aps.push(a);
  aeroSetThinned(thinned);

  // Labels, in importance order: major airports, navaids, then the rest.
  const placer = aeroLabelPlacer(z);
  for (const a of aps) placer.symbol(a[3], a[4], (AERO_BY_KEY[AERO_TYPE_ORDER[a[2]]] || AERO_BY_KEY.small).r * grow);
  for (const n of navs) placer.symbol(n[4], n[5], (AERO_BY_KEY[n[2]] || AERO_BY_KEY.vor).r + 2);
  const apLabel = new Array(aps.length).fill(null);
  const navLabel = new Array(navs.length).fill(null);
  const navLabelsOn = aero.navLabels && z >= AERO_LABEL_ZOOM.nav;
  const offerAirports = (major) => {
    if (!aero.apLabels) return;
    aps.forEach((a, i) => {
      const [, code, type, lat, lon, name, iata] = a;
      if ((type <= 1) !== major) return;
      const key = AERO_TYPE_ORDER[type] || 'small';
      if (z < AERO_LABEL_ZOOM[key]) return;
      const text = aeroAirportLabel(code, iata, name, z);
      const side = placer.label(lat, lon, AERO_BY_KEY[key].r * grow, text);
      if (side) apLabel[i] = { text, side };
    });
  };
  offerAirports(true);
  if (navLabelsOn) {
    navs.forEach((n, i) => {
      const [, ident, cat, type, lat, lon, khz] = n;
      const freq = z >= 9 ? aeroNavFreq(type, khz) : '';
      const text = `${ident}${freq ? ' ' + freq : ''}`;
      const side = placer.label(lat, lon, (AERO_BY_KEY[cat] || AERO_BY_KEY.vor).r + 2, text);
      if (side) navLabel[i] = { text, side };
    });
  }
  offerAirports(false);

  // Airports: draw the least important first so the big fields end up on top.
  for (let i = aps.length - 1; i >= 0; i--) {
    const [ident, code, type, lat, lon, name, iata, sched] = aps[i];
    const key = AERO_TYPE_ORDER[type] || 'small';
    const l = AERO_BY_KEY[key];
    const lab = apLabel[i];
    // Hollow, muted symbols: the aircraft are the bright things on this map.
    const solid = l.shape === 'heli';
    const m = new AeroMarker([lat, lon], {
      renderer: aero.renderer,
      shape: l.shape,
      radius: l.r * grow,
      color: solid ? '#ffffff' : l.color,
      opacity: alpha,
      weight: l.shape === 'airport' ? 2 : 1.5,
      fill: l.shape !== 'cross',
      fillColor: solid ? l.color : '#ffffff',
      fillOpacity: (solid ? 1 : 0.85) * alpha,
      label: lab ? lab.text : '',
      labelAlign: lab && lab.side === 'left' ? 'right' : 'left',
      labelColor: '#0d1117',
    });
    m.bindTooltip(`<b>${aeroEsc(code)}</b>${iata && iata !== code ? ' / ' + aeroEsc(iata) : ''} ${aeroEsc(name)}` +
      (sched ? ' <span class="aero-tag">scheduled</span>' : ''), { className: 'aero-tip', direction: 'top', offset: [0, -6] });
    m.on('click', (e) => { L.DomEvent.stopPropagation(e); aeroOpenAirport(ident, L.latLng(lat, lon)); });
    aero.apGroup.addLayer(m);
  }

  for (let i = navs.length - 1; i >= 0; i--) {
    const [id, ident, cat, type, lat, lon, khz, name] = navs[i];
    const l = AERO_BY_KEY[cat] || AERO_BY_KEY.vor;
    const freq = aeroNavFreq(type, khz);
    const m = new AeroMarker([lat, lon], {
      renderer: aero.renderer,
      shape: l.shape,
      navType: type,
      radius: l.r * Math.min(1, grow),
      color: l.color,
      opacity: alpha,
      weight: 1.5,
      fillColor: '#ffffff',
      fillOpacity: (l.shape === 'ndb' ? 0.6 : 0.85) * alpha,
      label: navLabel[i] ? navLabel[i].text : '',
      labelAlign: navLabel[i] && navLabel[i].side === 'left' ? 'right' : 'left',
      labelColor: l.color,
    });
    m.bindTooltip(`<b>${aeroEsc(ident)}</b> ${aeroEsc(type)} ${aeroEsc(freq)}<br>${aeroEsc(name)}`,
      { className: 'aero-tip', direction: 'top', offset: [0, -6] });
    m.on('click', (e) => { L.DomEvent.stopPropagation(e); aeroOpenNavaid(id, L.latLng(lat, lon)); });
    aero.navGroup.addLayer(m);
  }
}

// ---- Detail popups ------------------------------------------------------------

function aeroPopup(latlng, html) {
  return L.popup({ maxWidth: 420, minWidth: 280, className: 'aero-popup-wrap', autoPanPadding: [40, 40] })
    .setLatLng(latlng).setContent(html).openOn(aero.map);
}

function aeroRow(k, v) {
  return v ? `<tr><th>${k}</th><td>${v}</td></tr>` : '';
}

// moveTo: put the popup on the airport's reference point once it is known
// (used when it is opened from somewhere else, such as a navaid popup).
function aeroOpenAirport(ident, latlng, moveTo) {
  const popup = aeroPopup(latlng, '<div class="aero-popup">Loading…</div>');
  fetch(`${BASE_PATH}/aero/airport?id=${encodeURIComponent(ident)}`)
    .then(r => (r.ok ? r.json() : Promise.reject(new Error(`HTTP ${r.status}`))))
    .then(a => {
      if (moveTo) {
        popup.setLatLng([a.lat, a.lon]);
        aero.map.panTo([a.lat, a.lon]);
      }
      popup.setContent(aeroAirportHtml(a));
    })
    .catch(err => popup.setContent(`<div class="aero-popup">Could not load ${aeroEsc(ident)}: ${aeroEsc(err.message)}</div>`));
}

function aeroOpenNavaid(id, latlng) {
  const popup = aeroPopup(latlng, '<div class="aero-popup">Loading…</div>');
  fetch(`${BASE_PATH}/aero/navaid?id=${encodeURIComponent(id)}`)
    .then(r => (r.ok ? r.json() : Promise.reject(new Error(`HTTP ${r.status}`))))
    .then(n => { popup.setContent(aeroNavaidHtml(n)); })
    .catch(err => popup.setContent(`<div class="aero-popup">Could not load navaid: ${aeroEsc(err.message)}</div>`));
}

function aeroAirportHtml(a) {
  const codes = [
    a.icao && `ICAO <b>${aeroEsc(a.icao)}</b>`,
    a.iata && `IATA <b>${aeroEsc(a.iata)}</b>`,
    a.gps && a.gps !== a.icao && `GPS ${aeroEsc(a.gps)}`,
    a.local && a.local !== a.icao && a.local !== a.iata && `Local ${aeroEsc(a.local)}`,
    !a.icao && !a.gps && `ID ${aeroEsc(a.ident)}`,
  ].filter(Boolean).join(' · ');
  const place = [a.municipality, a.region_name, a.country_name].filter(Boolean).map(aeroEsc).join(', ');
  const l = AERO_BY_KEY[a.type] || AERO_BY_KEY.small;

  let rw = '';
  if (a.runways && a.runways.length) {
    rw = `<div class="aero-sec">Runways</div><table class="aero-tbl"><tr><th>Rwy</th><th>Length</th><th>Width</th><th>Surface</th><th>Hdg °T</th></tr>` +
      a.runways.map(r => {
        const hdg = [r.le.heading_true, r.he.heading_true].filter(h => h != null).map(h => Math.round(h)).join('/');
        const lit = r.lighted ? ' <span class="aero-tag" title="Lighted">lit</span>' : '';
        const disp = [r.le, r.he].filter(e => e.displaced_threshold_ft).map(e => `${aeroEsc(e.ident)} displaced ${e.displaced_threshold_ft} ft`).join('; ');
        return `<tr><td><b>${aeroEsc([r.le.ident, r.he.ident].filter(Boolean).join('/'))}</b>${lit}</td>` +
          `<td>${r.length_ft ? Number(r.length_ft).toLocaleString() + ' ft' : ''}</td>` +
          `<td>${r.width_ft ? r.width_ft + ' ft' : ''}</td>` +
          `<td>${aeroEsc(aeroSurface(r.surface))}</td><td>${hdg}</td></tr>` +
          (disp ? `<tr class="aero-tbl-note"><td colspan="5">${disp}</td></tr>` : '');
      }).join('') + `</table>`;
  }

  let fq = '';
  if (a.frequencies && a.frequencies.length) {
    fq = `<div class="aero-sec">Frequencies</div><table class="aero-tbl"><tr><th>Type</th><th>MHz</th><th>Description</th></tr>` +
      a.frequencies.map(f => `<tr><td><b>${aeroEsc(f.type)}</b></td><td class="aero-mono">${Number(f.mhz).toFixed(3)}</td><td>${aeroEsc(f.desc)}</td></tr>`).join('') +
      `</table>`;
  }

  let nv = '';
  if (a.navaids && a.navaids.length) {
    nv = `<div class="aero-sec">Navaids</div><table class="aero-tbl"><tr><th>Ident</th><th>Type</th><th>Freq</th><th>Name</th></tr>` +
      a.navaids.map(n => `<tr><td><b>${aeroEsc(n.ident)}</b></td><td>${aeroEsc(n.type)}</td>` +
        `<td class="aero-mono">${aeroEsc(aeroNavFreq(n.type, n.frequency_khz))}${n.dme_channel ? ' · ' + aeroEsc(n.dme_channel) : ''}</td><td>${aeroEsc(n.name)}</td></tr>`).join('') +
      `</table>`;
  }

  const links = [
    a.home_link && `<a href="${aeroEsc(a.home_link)}" target="_blank" rel="noopener">Website</a>`,
    a.wikipedia_link && `<a href="${aeroEsc(a.wikipedia_link)}" target="_blank" rel="noopener">Wikipedia</a>`,
    `<a href="https://ourairports.com/airports/${encodeURIComponent(a.ident)}/" target="_blank" rel="noopener">OurAirports</a>`,
  ].filter(Boolean).join(' · ');

  return `<div class="aero-popup">` +
    `<div class="aero-head"><span class="aero-dot" style="background:${l.color}"></span>${aeroEsc(a.name)}</div>` +
    `<div class="aero-codes">${codes}</div>` +
    `<table class="aero-kv">` +
      aeroRow('Type', aeroEsc(a.type_label) + (a.scheduled_service ? ' · <span class="aero-tag">scheduled service</span>' : '')) +
      aeroRow('Location', place) +
      aeroRow('Elevation', a.elevation_ft != null ? aeroFt(a.elevation_ft) : '') +
      aeroRow('Position', aeroLatLon(a.lat, a.lon)) +
      aeroRow('From receiver', aeroDistance(a.lat, a.lon)) +
      aeroRow('Also known as', aeroEsc(a.keywords)) +
    `</table>` +
    rw + fq + nv +
    `<div class="aero-links">${links}</div>` +
  `</div>`;
}

const AERO_USAGE = { HI: 'High altitude', LO: 'Low altitude', BOTH: 'High & low altitude', TERMINAL: 'Terminal', RNAV: 'RNAV' };

function aeroNavaidHtml(n) {
  const l = AERO_BY_KEY[n.category] || AERO_BY_KEY.vor;
  const magVar = n.magnetic_variation_deg != null
    ? `${Math.abs(n.magnetic_variation_deg).toFixed(1)}° ${n.magnetic_variation_deg < 0 ? 'W' : 'E'}` : '';
  const slaved = n.slaved_variation_deg != null
    ? `${Math.abs(n.slaved_variation_deg).toFixed(1)}° ${n.slaved_variation_deg < 0 ? 'W' : 'E'}` : '';
  const dme = [n.dme_channel && `Channel ${aeroEsc(n.dme_channel)}`,
    n.dme_frequency_khz && aeroEsc(aeroNavFreq('DME', n.dme_frequency_khz))].filter(Boolean).join(' · ');
  const ap = n.airport
    ? `<a href="#" class="aero-ap-link" data-ident="${aeroEsc(n.airport)}">${aeroEsc(n.airport_code || n.airport)}</a> ${aeroEsc(n.airport_name || '')}`
    : '';
  return `<div class="aero-popup">` +
    `<div class="aero-head"><span class="aero-dot" style="background:${l.color}"></span>${aeroEsc(n.ident)} — ${aeroEsc(n.name)}</div>` +
    `<div class="aero-codes">${aeroEsc(n.type)}${n.frequency_khz ? ' · <b class="aero-mono">' + aeroEsc(aeroNavFreq(n.type, n.frequency_khz)) + '</b>' : ''}</div>` +
    `<table class="aero-kv">` +
      aeroRow('DME', dme) +
      aeroRow('Usage', aeroEsc(AERO_USAGE[n.usage] || n.usage || '')) +
      aeroRow('Power', aeroEsc(n.power ? n.power.charAt(0) + n.power.slice(1).toLowerCase() : '')) +
      aeroRow('Elevation', n.elevation_ft != null ? aeroFt(n.elevation_ft) : '') +
      aeroRow('Magnetic var.', magVar) +
      aeroRow('Slaved var.', slaved) +
      aeroRow('Airport', ap) +
      aeroRow('Country', aeroEsc(n.country_name || n.country || '')) +
      aeroRow('Position', aeroLatLon(n.lat, n.lon)) +
      aeroRow('From receiver', aeroDistance(n.lat, n.lon)) +
    `</table>` +
  `</div>`;
}

// ---- Search -------------------------------------------------------------------
// Adds airport and navaid results under the map search box. The box keeps its
// existing job of filtering aircraft; these results are extra.

function aeroInitSearch() {
  const input = document.getElementById('map-search');
  const bar = document.getElementById('map-search-bar');
  if (!input || !bar) return;
  const list = document.createElement('div');
  list.className = 'aero-search-results';
  list.hidden = true;
  bar.style.position = 'relative';
  bar.appendChild(list);

  let timer = null;
  let ctl = null;
  let hits = [];
  const hide = () => { list.hidden = true; list.innerHTML = ''; hits = []; };

  const run = () => {
    const q = input.value.trim();
    if (q.length < 2 || !aero.ready) { hide(); return; }
    if (ctl) ctl.abort();
    ctl = new AbortController();
    fetch(`${BASE_PATH}/aero/search?q=${encodeURIComponent(q)}`, { signal: ctl.signal })
      .then(r => (r.ok ? r.json() : []))
      .then(res => {
        if (input.value.trim() !== q) return;
        hits = Array.isArray(res) ? res.slice(0, 10) : [];
        if (!hits.length) { hide(); return; }
        list.innerHTML = `<div class="aero-search-head">Airports &amp; navaids</div>` + hits.map((h, i) => {
          const l = AERO_BY_KEY[h.kind === 'navaid' ? (h.type.startsWith('NDB') ? 'ndb' : (h.type === 'DME' || h.type === 'TACAN') ? 'dme' : 'vor') : h.type] || AERO_BY_KEY.small;
          return `<div class="aero-search-item" data-i="${i}">` +
            `<span class="aero-dot" style="background:${l.color}"></span>` +
            `<b>${aeroEsc(h.code)}</b>${h.iata && h.iata !== h.code ? ' <span class="aero-muted">' + aeroEsc(h.iata) + '</span>' : ''} ` +
            `<span class="aero-search-name">${aeroEsc(h.name)}</span>` +
            (h.location ? `<span class="aero-muted"> · ${aeroEsc(h.location)}</span>` : '') +
            (h.kind === 'navaid' ? `<span class="aero-muted"> · ${aeroEsc(h.type)}</span>` : '') +
          `</div>`;
        }).join('');
        list.hidden = false;
      })
      .catch(() => {});
  };

  input.addEventListener('input', () => { clearTimeout(timer); timer = setTimeout(run, 250); });
  input.addEventListener('keydown', (e) => {
    if (e.key === 'Escape') hide();
    if (e.key === 'Enter' && hits.length) { e.preventDefault(); aeroGoTo(hits[0]); hide(); }
  });
  const clear = document.getElementById('map-search-clear');
  if (clear) clear.addEventListener('click', hide);
  list.addEventListener('mousedown', (e) => {
    const item = e.target.closest('.aero-search-item');
    if (!item) return;
    e.preventDefault();
    const h = hits[Number(item.dataset.i)];
    hide();
    if (h) aeroGoTo(h);
  });
  input.addEventListener('blur', () => setTimeout(hide, 150));
}

function aeroGoTo(h) {
  const map = aero.map;
  if (!map) return;
  // The search box also filters aircraft; clear it so they all come back.
  const input = document.getElementById('map-search');
  if (input && input.value) {
    input.value = '';
    input.dispatchEvent(new Event('input'));
  }
  const latlng = L.latLng(h.lat, h.lon);
  const zoom = h.kind === 'navaid' ? 10 : (h.type === 'large' ? 12 : 13);
  map.flyTo(latlng, Math.max(map.getZoom(), zoom), { duration: 1.2 });
  map.once('moveend', () => {
    if (h.kind === 'navaid') aeroOpenNavaid(h.id, latlng);
    else aeroOpenAirport(h.id, latlng);
  });
}

// ---- Init ---------------------------------------------------------------------

function aeroCheckStatus() {
  fetch(`${BASE_PATH}/aero/status`)
    .then(r => r.json())
    .then(s => {
      aero.status = s;
      aero.ready = !!s.loaded;
      aeroRenderControl();
      if (s.loaded) {
        aeroScheduleFetch(0);
      } else if (s.loading) {
        setTimeout(aeroCheckStatus, 1500);
      }
    })
    .catch(() => { setTimeout(aeroCheckStatus, 10_000); });
}

function initAeroLayers(map) {
  if (!map || aero.map) return;
  aero.map = map;
  aeroLoadPrefs();

  // Below the aircraft and ground-station markers (markerPane 600) and above
  // the greyline/propagation overlays (overlayPane 400) only where it helps.
  map.createPane('aeroRunways').style.zIndex = 380;
  map.createPane('aeroPoints').style.zIndex = 390;
  aero.rwRenderer = L.canvas({ pane: 'aeroRunways', padding: 0.25 });
  aero.renderer = L.canvas({ pane: 'aeroPoints', padding: 0.25, tolerance: 3 });
  aero.rwGroup = L.layerGroup().addTo(map);
  aero.apGroup = L.layerGroup().addTo(map);
  aero.navGroup = L.layerGroup().addTo(map);

  aeroInitControl();
  aeroInitSearch();
  map.on('moveend', () => aeroScheduleFetch());
  map.on('zoomend', () => aeroRenderControl());
  aeroCheckStatus();
}

// The "Airport" link inside a navaid popup opens that airport.
document.addEventListener('click', (e) => {
  const a = e.target.closest && e.target.closest('.aero-ap-link');
  if (!a || !aero.map) return;
  e.preventDefault();
  aeroOpenAirport(a.dataset.ident, aero.map.getCenter(), true);
});
