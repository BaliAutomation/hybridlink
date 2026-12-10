/*
 * hybridlink web UI: talks to the probe over WebUSB (vendor requests, DFU)
 * and to its virtual COM port over Web Serial. Chromium browsers only.
 * SPDX-License-Identifier: MIT
 */
'use strict';

/* ---- protocol constants (common/settings.h, common/layout.h) ------------ */

const HL = { MAGIC: 0x484C, GET_VERSION: 0x01, SET_VERSION: 0x02, GET_MODE: 0x03,
             SET_MODE: 0x04, ENTER_DFU: 0x05, SWO_STATUS: 0x06, VCP_STATUS: 0x09,
             IMAGES: 0x0A };
const IMAGE_MAGIC = 0x4B4E4C48, IMAGE_MAGIC_OFF = 0x1C, IMAGE_VERSION_OFF = 0x34;
const MODES = [
  { n: 0, name: 'ST-Link' }, { n: 1, name: 'CMSIS-DAP' },
  { n: 3, name: 'J-Link' }, { n: 2, name: 'WCH-Link' },
];
const IDS = {
  '0483:3752': 'hybridlink, ST-Link mode',
  '0d28:0204': 'hybridlink, CMSIS-DAP mode',
  '1366:0105': 'hybridlink, J-Link mode',
  '1a86:8010': 'hybridlink, WCH-Link mode',
  '0483:3748': 'bootloader',
  '0483:374b': 'ST-Link/V2-1 (ST firmware)',
};
const FILTERS = Object.keys(IDS).map(k => {
  const [v, p] = k.split(':').map(x => parseInt(x, 16));
  return { vendorId: v, productId: p };
});
const BOOT_ID = '0483:3748';
const DFU = { DNLOAD: 1, GETSTATUS: 3, CLRSTATUS: 4, ABORT: 6,
              IDLE: 2, DNLOAD_IDLE: 5, MANIFEST: 7, ERROR: 10, XFER: 1024 };

/* ---- small helpers ------------------------------------------------------ */

const $ = id => document.getElementById(id);
const sleep = ms => new Promise(r => setTimeout(r, ms));
const hex = (v, n) => v.toString(16).padStart(n, '0');
const usbId = d => `${hex(d.vendorId, 4)}:${hex(d.productId, 4)}`;

function log(msg, cls) {
  const l = $('log');
  const t = new Date().toLocaleTimeString();
  l.textContent += `${t}  ${msg}\n`;
  l.scrollTop = l.scrollHeight;
  if (cls === 'access') $('udev').hidden = !navigator.userAgent.includes('Linux');
}

function stVersion(v) { return `V${v >> 12}J${(v >> 6) & 63}M${v & 63}`; }

function parseStVersion(s) {
  const m = /^V?(\d+)J(\d+)M(\d+)$/i.exec(s.trim());
  if (!m) throw new Error(`bad version "${s}", expected e.g. V2J49M36`);
  const [a, b, c] = m.slice(1).map(Number);
  if (a !== 2 || b < 1 || b > 63 || c > 63) throw new Error('version out of range (V2, J1..63, M0..63)');
  return (a << 12) | (b << 6) | c;
}

function imageStr(w, what) {
  if (w === 0xFFFFFFFF)
    return what === 'bootloader' ? "not hybridlink (ST's or other)" : 'none installed';
  if (w === 0) return 'hybridlink, older than 0.8.1';
  return `hybridlink ${(w >> 16) & 255}.${(w >> 8) & 255}.${w & 255}`;
}

/* the decimal serial the probe reports in J-Link mode (common/usb_serial.c) */
function jlinkSerial(sn) {
  if (!sn || !/^[0-9A-F]{24}$/i.test(sn)) return null;
  const u = [0, 8, 16].map(i => parseInt(sn.slice(i, i + 8), 16) >>> 0);
  const mix = (u[0] ^ Math.imul(u[1], 2654435761 | 0) ^ (u[2] << 3)) >>> 0;
  return String(100000000 + mix % 900000000).padStart(12, '0');
}

function sameProbe(a, b) {
  return !!a && !!b && (a === b || jlinkSerial(a) === b || jlinkSerial(b) === a);
}

/* ---- USB access --------------------------------------------------------- */

let dev = null;          // the connected USBDevice
let hexSerial = null;    // the probe's 24-hex serial, kept across identities
let manifest = null;     // firmware the server offers

async function openDevice(d) {
  if (!d.opened) await d.open();
  if (d.configuration === null) await d.selectConfiguration(1);
  return d;
}

async function vin(req, len) {
  const r = await dev.controlTransferIn({ requestType: 'vendor', recipient: 'device',
    request: req, value: 0, index: HL.MAGIC }, len);
  if (r.status !== 'ok') throw new Error(`request ${req}: ${r.status}`);
  return new Uint8Array(r.data.buffer, r.data.byteOffset, r.data.byteLength);
}

async function vinOpt(req, len) {
  try { return await vin(req, len); } catch (e) { return null; }
}

async function vout(req, value) {
  const r = await dev.controlTransferOut({ requestType: 'vendor', recipient: 'device',
    request: req, value, index: HL.MAGIC });
  if (r.status !== 'ok') throw new Error(`request ${req}: ${r.status}`);
}

function words(b) {
  const dv = new DataView(b.buffer, b.byteOffset, b.byteLength);
  const w = [];
  for (let i = 0; i + 4 <= b.length; i += 4) w.push(dv.getUint32(i, true));
  return w;
}

function accessHint(e) {
  if (e && (e.name === 'SecurityError' || /access denied/i.test(e.message)))
    log('the browser may not open the device: on Linux it needs a udev rule (below)', 'access');
}

/* wait for the probe to come back, possibly under another USB identity.
 * Chrome only lists devices it has been given permission for: a new
 * identity needs one click on Reconnect the first time. */
async function waitProbe(timeout, want) {
  const t0 = Date.now();
  while (Date.now() - t0 < timeout) {
    const list = await navigator.usb.getDevices();
    const hit = list.find(d => sameProbe(d.serialNumber, hexSerial) &&
                               (!want || usbId(d) === want));
    if (hit) return hit;
    await sleep(300);
  }
  return null;
}

async function reattach(what, want, timeout = 8000) {
  setStatus(`waiting for the probe (${what})…`);
  if (dev) { try { await dev.close(); } catch (e) { /* gone already */ } }
  dev = null;
  await sleep(700);
  const d = await waitProbe(timeout, want);
  if (d) return attach(d);
  $('reconnect').hidden = false;
  $('reconnect').dataset.want = want || '';
  setStatus(`The probe came back as a USB device this page has not been allowed to use yet: ` +
            `click Reconnect and pick it.`);
  render(null);
  return null;
}

/* ---- reading the probe -------------------------------------------------- */

async function readProbe() {
  const p = { id: usbId(dev), kind: IDS[usbId(dev)] || 'unknown', serial: dev.serialNumber };
  p.boot = p.id === BOOT_ID;
  const v = await vinOpt(HL.GET_VERSION, 9);
  if (v && (v.length === 8 || v.length === 9)) {
    p.hl = true;
    p.reported = (v[0] << 8) | v[1];
    p.stored = (v[2] << 8) | v[3];
    p.def = (v[4] << 8) | v[5];
    p.fw = `${v[6]}.${v[7]}` + (v.length === 9 ? `.${v[8]}` : '');
    const m = await vinOpt(HL.GET_MODE, 3);
    if (m && m.length >= 2) p.mode = m[0];
    p.built = m && m.length >= 3 ? MODES.filter(x => m[2] >> x.n & 1).map(x => x.n) : [0, 1, 3];
  }
  const im = await vinOpt(HL.IMAGES, 8);
  if (im && im.length === 8) [p.bootImg, p.appImg] = words(im);
  if (p.boot) p.hlBoot = dev.configuration.interfaces.length === 2;
  if (!p.serial || !/^[0-9A-F]{24}$/i.test(p.serial)) {
    /* J-Link mode: keep the hex serial we knew */
    if (!(hexSerial && sameProbe(hexSerial, p.serial))) hexSerial = p.serial;
  } else hexSerial = p.serial;
  return p;
}

async function attach(d) {
  try {
    dev = await openDevice(d);
  } catch (e) {
    log(`cannot open ${usbId(d)}: ${e.message}`);
    accessHint(e);
    setStatus('Could not open the probe.');
    return null;
  }
  $('reconnect').hidden = true;
  const p = await readProbe();
  render(p);
  log(`connected: ${p.kind} (${p.id}), serial ${p.serial}`);
  return p;
}

/* ---- rendering ---------------------------------------------------------- */

let probe = null;

function setStatus(s) { $('status').textContent = s; }

function render(p) {
  probe = p;
  const info = $('info');
  info.innerHTML = '';
  $('actions').hidden = $('fwcard').hidden = $('statuscard').hidden = !p;
  info.hidden = !p;
  if (!p) return;
  setStatus(`Connected: ${p.kind}`);
  const rows = [['USB', `${p.id}  ${p.kind}`], ['Serial', hexSerial || p.serial]];
  if (p.hl) {
    rows.push(['Firmware', `hybridlink ${p.fw}`]);
    if (p.mode !== undefined) rows.push(['Mode', (MODES.find(m => m.n === p.mode) || {}).name || p.mode]);
    const src = p.stored === 0xFFFF || p.stored === 0 ? 'firmware default' : 'set on this probe';
    rows.push(['ST-Link version', `${stVersion(p.reported)} (${src}; default ${stVersion(p.def)})`]);
  }
  if (p.bootImg !== undefined) {
    rows.push(['Bootloader', imageStr(p.bootImg, 'bootloader')]);
    rows.push(['Application', imageStr(p.appImg, 'application')]);
  }
  if (p.boot) rows.push(['Running', p.hlBoot ? 'hybridlink bootloader (DFU)' : "ST's bootloader"]);
  if (!p.hl && !p.boot)
    rows.push(['Note', "ST's firmware: converting it from the browser is not supported yet; use hybridlink install"]);
  for (const [k, v] of rows) {
    const tr = info.insertRow();
    tr.insertCell().textContent = k;
    tr.insertCell().textContent = v;
  }

  /* modes */
  const box = $('modes');
  box.innerHTML = '';
  for (const m of MODES.filter(m => p.hl && p.built.includes(m.n))) {
    const b = document.createElement('button');
    b.textContent = m.name;
    if (m.n === p.mode) b.className = 'current';
    b.onclick = () => run(() => setMode(m.n, m.name));
    box.appendChild(b);
  }
  $('actions').hidden = !p.hl;
  $('versionbox').hidden = !p.hl;
  if (p.hl) $('version').value = stVersion(p.reported);
  $('statuscard').hidden = !p.hl;

  /* firmware */
  $('fwcard').hidden = !(p.hl || (p.boot && p.hlBoot));
  $('dfu').hidden = !p.hl;
  const img = manifest && manifest.images && manifest.images['app.bin'];
  const have = p.hl ? p.fw : (p.appImg !== undefined && p.appImg !== 0xFFFFFFFF
                              ? `${(p.appImg >> 16) & 255}.${(p.appImg >> 8) & 255}.${p.appImg & 255}` : null);
  $('fwinfo').textContent = img
    ? `Available: hybridlink ${img.version || '?'} (${img.size} bytes)` +
      (have ? `, installed: ${have}` : ', no application installed')
    : 'No application image on the server: pick a file.';
  $('update').disabled = !img;
}

/* ---- actions ------------------------------------------------------------ */

let busy = false;
async function run(fn) {
  if (busy) return;
  busy = true;
  document.querySelectorAll('button').forEach(b => { if (b.id !== 'seropen') b.disabled = true; });
  try {
    await fn();
  } catch (e) {
    log(`error: ${e.message}`);
    accessHint(e);
  } finally {
    busy = false;
    document.querySelectorAll('button').forEach(b => { b.disabled = false; });
    if (probe) render(probe);
  }
}

async function connect() {
  let d;
  try {
    d = await navigator.usb.requestDevice({ filters: FILTERS });
  } catch (e) {
    if (e.name !== 'NotFoundError') log(`error: ${e.message}`);
    return;
  }
  if (dev && dev !== d) { try { await dev.close(); } catch (e) { /* */ } }
  hexSerial = d.serialNumber;
  await attach(d);
}

async function reconnect() {
  const want = $('reconnect').dataset.want;
  const filters = want
    ? [{ vendorId: parseInt(want.slice(0, 4), 16), productId: parseInt(want.slice(5), 16) }]
    : FILTERS;
  try {
    const d = await navigator.usb.requestDevice({ filters });
    await attach(d);
  } catch (e) {
    if (e.name !== 'NotFoundError') log(`error: ${e.message}`);
  }
}

async function setMode(n, name) {
  log(`switching to ${name} mode`);
  await vout(HL.SET_MODE, n);
  await reattach(`${name} mode`, null);
}

async function setVersion(v) {
  await vout(HL.SET_VERSION, v);
  log(v === 0xFFFF ? 'ST-Link version back to the firmware default' : `ST-Link version set to ${stVersion(v)}`);
  await sleep(300);
  render(await readProbe());
}

async function enterBootloader() {
  if (probe && probe.boot) return dev;
  log('restarting into the bootloader');
  await vout(HL.ENTER_DFU, 0);
  return reattach('bootloader', BOOT_ID);
}

/* ---- DFU 1.1 download --------------------------------------------------- */

function dfuInterface(d) {
  for (const itf of d.configuration.interfaces)
    for (const alt of itf.alternates)
      if (alt.interfaceClass === 0xFE && alt.interfaceSubclass === 0x01)
        return itf.interfaceNumber;
  return null;
}

async function dfuStatus(ifn) {
  const r = await dev.controlTransferIn({ requestType: 'class', recipient: 'interface',
    request: DFU.GETSTATUS, value: 0, index: ifn }, 6);
  if (r.status !== 'ok') throw new Error(`DFU GETSTATUS: ${r.status}`);
  const b = new Uint8Array(r.data.buffer);
  return { status: b[0], poll: b[1] | (b[2] << 8) | (b[3] << 16), state: b[4] };
}

async function dfuCtl(ifn, req, value, data) {
  const r = await dev.controlTransferOut({ requestType: 'class', recipient: 'interface',
    request: req, value, index: ifn }, data);
  if (r.status !== 'ok') throw new Error(`DFU request ${req}: ${r.status}`);
}

async function dfuWait(ifn, until) {
  for (;;) {
    const s = await dfuStatus(ifn);
    if (s.status !== 0) throw new Error(`DFU error status ${s.status} in state ${s.state}`);
    if (until.includes(s.state)) return s;
    await sleep(Math.max(s.poll, 5));
  }
}

function checkImage(buf) {
  const dv = new DataView(buf);
  if (buf.byteLength < 0x40 || dv.getUint32(IMAGE_MAGIC_OFF, true) !== IMAGE_MAGIC)
    throw new Error('not a hybridlink application image (no HLNK marker)');
  const w = dv.getUint32(IMAGE_VERSION_OFF, true);
  return w >>> 24 === 0x56 ? `${(w >> 16) & 255}.${(w >> 8) & 255}.${w & 255}` : '?';
}

async function dfuDownload(buf) {
  const ifn = dfuInterface(dev);
  if (ifn === null) throw new Error('the bootloader has no DFU interface');
  await dev.claimInterface(ifn);
  await dev.selectAlternateInterface(ifn, 0);
  let s = await dfuStatus(ifn);
  if (s.state === DFU.ERROR) await dfuCtl(ifn, DFU.CLRSTATUS, 0);
  else if (s.state !== DFU.IDLE) await dfuCtl(ifn, DFU.ABORT, 0);

  const data = new Uint8Array(buf);
  const n = Math.ceil(data.length / DFU.XFER);
  const bar = $('progress');
  bar.hidden = false; bar.max = n; bar.value = 0;
  for (let i = 0; i < n; i++) {
    await dfuCtl(ifn, DFU.DNLOAD, i, data.subarray(i * DFU.XFER, (i + 1) * DFU.XFER));
    await dfuWait(ifn, [DFU.DNLOAD_IDLE]);
    bar.value = i + 1;
  }
  await dfuCtl(ifn, DFU.DNLOAD, n, new Uint8Array(0));        // end: manifest
  await dfuWait(ifn, [DFU.IDLE, 8]);
  bar.hidden = true;
  try { await dev.releaseInterface(ifn); } catch (e) { /* */ }
  log(`${data.length} bytes written, starting the application`);
  try { await dev.reset(); } catch (e) { /* the probe restarts and leaves */ }
}

async function update(buf, label) {
  const ver = checkImage(buf);
  log(`updating the application to hybridlink ${ver} (${label}, ${buf.byteLength} bytes)`);
  if (!(await enterBootloader())) return;
  if (!probe.hlBoot) throw new Error("the probe runs ST's bootloader: use hybridlink update");
  await dfuDownload(buf);
  await reattach('application', null, 10000);
}

async function fetchImage(name) {
  const r = await fetch(`fw/${name}`);
  if (!r.ok) throw new Error(`fw/${name}: HTTP ${r.status}`);
  return r.arrayBuffer();
}

/* ---- diagnostics -------------------------------------------------------- */

function uartLine(sr, brr, cr1, cr3) {
  const errs = [[3, 'overrun'], [2, 'noise'], [1, 'framing']].filter(([b]) => sr & (1 << b)).map(x => x[1]);
  return `uart     SR ${hex(sr, 4)} (${errs.join(', ') || 'no errors'}), BRR ${brr.toString(16)}, ` +
         `CR1 ${hex(cr1, 4)}, CR3 ${hex(cr3, 4)}`;
}

async function swoStatus() {
  const w = words(await vin(HL.SWO_STATUS, 64));
  const [on, head, tail, dropped] = w;
  const out = [`swo      ${on ? 'receiving' : 'off'}`,
               `received ${head} bytes, delivered ${tail}, waiting ${on ? head - tail : 0}, dropped ${dropped}`];
  if (w.length >= 12) {
    out.push(uartLine(w[4], w[5], w[6], w[7]));
    out.push(`dma      CCR ${w[8].toString(16)}${w[8] & 1 ? ' (enabled)' : ' (disabled)'}, CNDTR ${w[9]}`);
  }
  if (w.length >= 13) out.push(`stack    ${w[12]} bytes never used since reset`);
  showDiag(out);
}

async function vcpStatus() {
  const w = words(await vin(HL.VCP_STATUS, 64));
  const [head, tail, dropped] = w;
  const out = [`received ${head} bytes from the target, delivered ${tail - dropped}, ` +
               `dropped ${dropped}, waiting ${head - tail}`];
  if (w.length >= 7) out.push(uartLine(w[3], w[4], w[5], w[6]));
  if (w.length >= 8) out.push(`service  longest gap between receive polls ${w[7]} us`);
  showDiag(out);
}

function showDiag(lines) {
  $('diag').hidden = false;
  $('diag').textContent = lines.join('\n');
}

/* ---- serial terminal (Web Serial) --------------------------------------- */

let port = null, reader = null;

async function serialOpen() {
  if (port) return serialClose();
  if (!('serial' in navigator)) { log('this browser has no Web Serial'); return; }
  try {
    port = await navigator.serial.requestPort({ filters: Object.values(FILTERS)
      .filter((f, i, a) => a.findIndex(g => g.vendorId === f.vendorId) === i)
      .map(f => ({ usbVendorId: f.vendorId })) });
    await port.open({ baudRate: Number($('baud').value) });
  } catch (e) {
    if (e.name !== 'NotFoundError') log(`serial: ${e.message}`);
    port = null;
    return;
  }
  $('seropen').textContent = 'Close port';
  $('serin').disabled = false;
  log(`serial port open at ${$('baud').value} baud`);
  const dec = new TextDecoder();
  const term = $('term');
  (async () => {
    while (port && port.readable) {
      reader = port.readable.getReader();
      try {
        for (;;) {
          const { value, done } = await reader.read();
          if (done) break;
          term.textContent += dec.decode(value, { stream: true });
          if (term.textContent.length > 200000) term.textContent = term.textContent.slice(-100000);
          term.scrollTop = term.scrollHeight;
        }
      } catch (e) {
        log(`serial: ${e.message}`);
      } finally {
        reader.releaseLock();
        reader = null;
      }
      if (!port) break;
      await sleep(100);
    }
  })();
}

async function serialClose() {
  const p = port;
  port = null;
  if (reader) { try { await reader.cancel(); } catch (e) { /* */ } }
  try { await p.close(); } catch (e) { /* */ }
  $('seropen').textContent = 'Open port…';
  $('serin').disabled = true;
  log('serial port closed');
}

async function serialSend(line) {
  if (!port || !port.writable) return;
  const w = port.writable.getWriter();
  try {
    await w.write(new TextEncoder().encode(line + ($('crlf').checked ? '\r\n' : '\n')));
  } finally {
    w.releaseLock();
  }
}

/* ---- wiring ------------------------------------------------------------- */

async function init() {
  if (!('usb' in navigator)) {
    $('unsupported').hidden = false;
    $('connect').disabled = true;
  }
  $('connect').onclick = () => run(connect);
  $('reconnect').onclick = () => run(reconnect);
  $('setversion').onclick = () => run(() => setVersion(parseStVersion($('version').value)));
  $('defversion').onclick = () => run(() => setVersion(0xFFFF));
  $('dfu').onclick = () => run(enterBootloader);
  $('update').onclick = () => run(async () => update(await fetchImage('app.bin'), 'from the server'));
  $('fwfile').onchange = e => {
    const f = e.target.files[0];
    e.target.value = '';
    if (f) run(async () => update(await f.arrayBuffer(), f.name));
  };
  $('swo').onclick = () => run(swoStatus);
  $('vcpstat').onclick = () => run(vcpStatus);
  $('seropen').onclick = () => serialOpen();
  $('serclear').onclick = () => { $('term').textContent = ''; };
  $('serin').onkeydown = e => {
    if (e.key === 'Enter') { serialSend(e.target.value); e.target.value = ''; }
  };
  try {
    manifest = await (await fetch('fw/manifest.json')).json();
  } catch (e) {
    manifest = null;
  }
  if ('usb' in navigator) {
    navigator.usb.addEventListener('disconnect', e => {
      if (e.device === dev && !busy) {
        dev = null;
        render(null);
        setStatus('The probe was disconnected.');
        log('probe disconnected');
      }
    });
    navigator.usb.addEventListener('connect', e => {
      if (!dev && !busy && sameProbe(e.device.serialNumber, hexSerial)) attach(e.device);
    });
    /* a probe this page was allowed to use before */
    const known = await navigator.usb.getDevices();
    if (known.length === 1) { hexSerial = known[0].serialNumber; await attach(known[0]); }
  }
}

init();
