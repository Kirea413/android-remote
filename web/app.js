'use strict';
// android-remote Web クライアント
// 中継サーバーにログインし、WebSocket 2本 (映像/操作) で scrcpy ストリームを受ける。
// 映像は WebCodecs (VideoDecoder) でハードウェアデコードする。前提: Chrome / Edge。
//
// scrcpy (tunnel_forward) の受信形式:
//   [ダミー 1B][端末名 64B][codecId u32][width u32][height u32]
//   以後フレーム繰り返し: [pts+flags u64][size u32][H.264 Annex B]
//   pts の bit63 = 設定パケット(SPS/PPS), bit62 = キーフレーム
//
// 操作メッセージは scrcpy 制御プロトコル (big-endian)。

const $ = (id) => document.getElementById(id);
const status = (s) => { $('status').textContent = s; };

let token = sessionStorage.getItem('ar_token') || '';
let videoWS = null, controlWS = null;
let decoder = null;
let videoW = 0, videoH = 0;

// ---------- ログイン ----------
$('loginBtn').onclick = async () => {
  const res = await fetch('/login', {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ username: $('user').value, password: $('pass').value }),
  });
  if (!res.ok) { status('ログイン失敗'); return; }
  const data = await res.json();
  token = data.token;
  sessionStorage.setItem('ar_token', token);
  $('login').classList.add('hidden');
  $('panel').classList.remove('hidden');
  $('who').textContent = $('user').value;
  status('ログインOK。「接続」を押してください');
};
if (token) { $('login').classList.add('hidden'); $('panel').classList.remove('hidden'); }

// ---------- 制御メッセージ ----------
const MT = { KEYCODE: 0, TEXT: 1, TOUCH: 2, SCROLL: 3, BACK: 4, DISPLAY_POWER: 10 };
const ACT = { DOWN: 0, UP: 1, MOVE: 2 };
const POINTER_MOUSE = 0xFFFFFFFFFFFFFFFEn; // scrcpy のマウス用 ID (-2)

function sendControl(buf) {
  if (controlWS && controlWS.readyState === WebSocket.OPEN) controlWS.send(buf);
}

function touchMsg(action, x, y, buttons) {
  const b = new ArrayBuffer(32);
  const v = new DataView(b);
  v.setUint8(0, MT.TOUCH);
  v.setUint8(1, action);
  v.setBigUint64(2, POINTER_MOUSE);
  v.setUint32(10, x); v.setUint32(14, y);
  v.setUint16(18, videoW); v.setUint16(20, videoH);
  v.setUint16(22, action === ACT.UP ? 0 : 0xFFFF); // pressure
  v.setUint32(24, action === ACT.DOWN ? buttons : 0); // actionButton
  v.setUint32(28, buttons);
  return b;
}

function keyMsg(action, keycode, meta) {
  const b = new ArrayBuffer(14);
  const v = new DataView(b);
  v.setUint8(0, MT.KEYCODE);
  v.setUint8(1, action);
  v.setUint32(2, keycode);
  v.setUint32(6, 0); // repeat
  v.setUint32(10, meta || 0); // metastate (META_SHIFT_ON=0x1 等。記号の Shift 併用に必須)
  return b;
}

function scrollMsg(x, y, hScrollFp, vScrollFp) {
  // scrcpy 3.3.1 の INJECT_SCROLL_EVENT は 21 バイト (公式ソースで確認):
  // type(1) position{x(4) y(4) w(2) h(2)} hScroll(2) vScroll(2) buttons(4)
  // スクロール量は i16 固定小数点: 値/32767 が [-1,1] を表し、×16 で
  // ノッチ数になる (1ノッチ = 2048)。buttons は必ず 0。
  // ※過去にここを i32 と誤り、buttons に化けた -1 が Android 16 の
  //   入力検証を落として端末が再起動した。絶対に長さを変えないこと。
  const b = new ArrayBuffer(21);
  const v = new DataView(b);
  v.setUint8(0, MT.SCROLL);
  v.setUint32(1, x); v.setUint32(5, y);
  v.setUint16(9, videoW); v.setUint16(11, videoH);
  v.setInt16(13, hScrollFp);
  v.setInt16(15, vScrollFp);
  v.setUint32(17, 0); // buttons
  return b;
}

function backOrScreenOn() {
  // BACK_OR_SCREEN_ON は type + action(DOWN=0/UP=1) の2バイト1組
  sendControl(new Uint8Array([MT.BACK, 0]).buffer);
  sendControl(new Uint8Array([MT.BACK, 1]).buffer);
}

function tapKey(keycode, meta) { sendControl(keyMsg(ACT.DOWN, keycode, meta)); sendControl(keyMsg(ACT.UP, keycode, meta)); }
$('backBtn').onclick = () => backOrScreenOn();
$('homeBtn').onclick = () => tapKey(3);   // KEYCODE_HOME
$('powerBtn').onclick = () => tapKey(26); // KEYCODE_POWER
$('zenhanBtn').onclick = () => tapKey(211); // KEYCODE_ZENKAKU_HANKAKU=211: 端末IMEの半角/全角切替 (85はメディア再生/停止)

// 端末側ディスプレイの電源 (scrcpy の SET_DISPLAY_POWER)。
// 消灯しても映像配信は続く (パネルだけ消える)。
let displayOn = true;
function setDisplayPower(on) {
  sendControl(new Uint8Array([MT.DISPLAY_POWER, on ? 1 : 0]).buffer);
  displayOn = on;
  $('dispBtn').textContent = on ? '画面を消灯' : '画面を点灯';
}
$('dispBtn').onclick = () => setDisplayPower(!displayOn);

// ---------- 入力 (マウス/タッチ/キー) ----------
const canvas = $('screen');

// 映像全体が画面に収まるよう、縦横比を保ってキャンバスの表示サイズを調整
function fitCanvas() {
  if (!videoW || !videoH) return;
  const stage = $('stage');
  const aw = stage.clientWidth, ah = stage.clientHeight;
  if (aw <= 0 || ah <= 0) return;
  const scale = Math.min(aw / videoW, ah / videoH);
  canvas.style.width = Math.max(1, Math.floor(videoW * scale)) + 'px';
  canvas.style.height = Math.max(1, Math.floor(videoH * scale)) + 'px';
}
window.addEventListener('resize', fitCanvas);
function toDevice(e) {
  const r = canvas.getBoundingClientRect();
  const x = Math.round((e.clientX - r.left) / r.width * videoW);
  const y = Math.round((e.clientY - r.top) / r.height * videoH);
  return [Math.max(0, Math.min(videoW - 1, x)), Math.max(0, Math.min(videoH - 1, y))];
}
let pressing = false;
canvas.addEventListener('pointerdown', (e) => {
  canvas.setPointerCapture(e.pointerId);
  if (e.button === 2) { backOrScreenOn(); return; }
  pressing = true;
  const [x, y] = toDevice(e);
  sendControl(touchMsg(ACT.DOWN, x, y, 1));
});
canvas.addEventListener('pointermove', (e) => {
  if (!pressing) return;
  const [x, y] = toDevice(e);
  sendControl(touchMsg(ACT.MOVE, x, y, 1));
});
canvas.addEventListener('pointerup', (e) => {
  if (!pressing) return;
  pressing = false;
  const [x, y] = toDevice(e);
  sendControl(touchMsg(ACT.UP, x, y, 0));
});
// ホイール量はパソコン側の量そのままに合わせる:
// deltaMode (0=ピクセル/1=行/2=ページ) をノッチ数へ換算し、
// 端数も蓄積してトラックパッドの細かいスクロールも落とさない。
let wheelAccX = 0, wheelAccY = 0, wheelSentX = 0, wheelSentY = 0;
const invScrollEl = $('invScroll');
invScrollEl.checked = localStorage.getItem('invScroll') === '1';
invScrollEl.onchange = () => localStorage.setItem('invScroll', invScrollEl.checked ? '1' : '0');
function wheelToFp(acc, sent) {
  return Math.max(-32767, Math.min(32767, Math.round(acc * 2048) - sent));
}
canvas.addEventListener('wheel', (e) => {
  e.preventDefault();
  const [x, y] = toDevice(e);
  const unit = e.deltaMode === 1 ? 3 : e.deltaMode === 2 ? 0.1 : 100;
  const inv = invScrollEl.checked ? -1 : 1;
  wheelAccX += inv * e.deltaX / unit;
  wheelAccY += inv * e.deltaY / unit;
  const fx = wheelToFp(wheelAccX, wheelSentX);
  const fy = wheelToFp(wheelAccY, wheelSentY);
  if (fx === 0 && fy === 0) return;
  wheelSentX += fx; wheelSentY += fy;
  sendControl(scrollMsg(x, y, fx, fy));
}, { passive: false });
canvas.addEventListener('contextmenu', (e) => e.preventDefault());

const KEYMAP = {
  Enter: 66, Backspace: 67, Tab: 61, ' ': 62,
  ArrowUp: 19, ArrowDown: 20, ArrowLeft: 21, ArrowRight: 22,
  Delete: 112, PageUp: 92, PageDown: 93,
  ZenkakuHankaku: 211, // 物理キーの半角/全角
  Escape: null, // 戻る扱い
};
/* 記号キー: 文字 → [Android キーコード, Shift 併用が要るか]。
   端末側 IME が keycode + metastate から文字を決めるので US 配列の
   物理キー位置に寄せる。これが無いと '-' (伸ばし棒) や ',' '.' が落ちる */
const SYMBOLS = {
  ',': [55, 0], '.': [56, 0], '-': [69, 0], '=': [70, 0],
  '[': [71, 0], ']': [72, 0], '\\': [73, 0], ';': [74, 0],
  "'": [75, 0], '/': [76, 0], '@': [77, 0], '`': [68, 0],
  '#': [18, 0], '*': [17, 0], '+': [81, 0],
  '!': [8, 1], '"': [75, 1], '$': [11, 1], '%': [12, 1],
  '&': [14, 1], '(': [16, 1], ')': [7, 1], '_': [69, 1],
  '~': [68, 1], '|': [73, 1], ':': [74, 1], '<': [55, 1],
  '>': [56, 1], '?': [76, 1], '^': [13, 1], '{': [71, 1],
  '}': [72, 1],
};
function keyEventFor(key) {
  const mapped = KEYMAP[key];
  if (mapped !== undefined) return [mapped, 0];
  const sym = SYMBOLS[key];
  if (sym) return sym;
  if (key.length === 1) {
    const c = key.toUpperCase().charCodeAt(0);
    if (c >= 65 && c <= 90) return [c - 65 + 29, 0]; // A-Z
    if (c >= 48 && c <= 57) return [c - 48 + 7, 0];  // 0-9
  }
  return undefined;
}
function metaOf(e, shift) {
  return (e.shiftKey || shift ? 0x41 : 0) | (e.ctrlKey ? 0x3000 : 0) | (e.altKey ? 0x12 : 0);
}
window.addEventListener('keydown', (e) => {
  if (!controlWS || controlWS.readyState !== WebSocket.OPEN) return;
  if (e.target.tagName === 'INPUT') return;
  if (e.key === 'Escape') { backOrScreenOn(); e.preventDefault(); return; }
  const k = keyEventFor(e.key);
  if (k !== undefined && k[0] !== null) { sendControl(keyMsg(ACT.DOWN, k[0], metaOf(e, k[1]))); e.preventDefault(); }
});
window.addEventListener('keyup', (e) => {
  if (!controlWS || controlWS.readyState !== WebSocket.OPEN) return;
  const k = keyEventFor(e.key);
  if (k !== undefined && k[0] !== null) sendControl(keyMsg(ACT.UP, k[0], metaOf(e, k[1])));
});

// ---------- 映像ストリーム解析 + デコード ----------
let buf = new Uint8Array(0);
let stage = 0; // 0: ダミー, 1: 端末名, 2: ストリームヘッダ, 3: フレーム
let frameHeader = null;
let configData = null; // 設定パケット (SPS/PPS) の保持用

function appendBuf(chunk) {
  const nb = new Uint8Array(buf.length + chunk.length);
  nb.set(buf); nb.set(chunk, buf.length);
  buf = nb;
}
function take(n) {
  const out = buf.slice(0, n);
  buf = buf.slice(n);
  return out;
}

function spsCodecString(annexB) {
  // SPS NAL (0x67) を探し、profile/compat/level から avc1 文字列を作る
  for (let i = 0; i + 4 < annexB.length; i++) {
    if (annexB[i] === 0 && annexB[i + 1] === 0 &&
        (annexB[i + 2] === 1 || (annexB[i + 2] === 0 && annexB[i + 3] === 1))) {
      const off = annexB[i + 2] === 1 ? i + 3 : i + 4;
      if (annexB[off] === 0x67) {
        const hex = (b) => b.toString(16).padStart(2, '0');
        return 'avc1.' + hex(annexB[off + 1]) + hex(annexB[off + 2]) + hex(annexB[off + 3]);
      }
    }
  }
  return 'avc1.640028';
}

function setupDecoder(configPacket) {
  decoder = new VideoDecoder({
    output: (frame) => {
      if (canvas.width !== frame.displayWidth) {
        canvas.width = frame.displayWidth; canvas.height = frame.displayHeight;
      }
      canvas.getContext('2d').drawImage(frame, 0, 0);
      frame.close();
    },
    error: (e) => { status('デコーダエラー: ' + e.message + ' (再接続してください)'); decoder = null; },
  });
  decoder.configure({
    codec: spsCodecString(configPacket),
    hardwareAcceleration: 'prefer-hardware',
    optimizeForLatency: true,
  });
}

function processStream() {
  for (;;) {
    if (stage === 0) {
      // tunnel_forward では先頭にダミー1バイト (0x00) が付く (scrcpy 仕様)
      if (buf.length < 1) return;
      take(1); stage = 1;
    } else if (stage === 1) {
      if (buf.length < 64) return;
      take(64); stage = 2;
    } else if (stage === 2) {
      if (buf.length < 12) return;
      const h = new DataView(take(12).buffer);
      videoW = h.getUint32(4); videoH = h.getUint32(8);
      stage = 3;
      status(`接続OK (${videoW}x${videoH})`);
      fitCanvas();
    } else {
      if (!frameHeader) {
        if (buf.length < 12) return;
        const h = new DataView(take(12).buffer);
        const ptsFlags = h.getBigUint64(0);
        frameHeader = {
          isConfig: (ptsFlags & (1n << 63n)) !== 0n,
          isKey: (ptsFlags & (1n << 62n)) !== 0n,
          pts: Number(ptsFlags & 0x3FFFFFFFFFFFFFFFn),
          size: h.getUint32(8),
        };
      }
      if (buf.length < frameHeader.size) return;
      const payload = take(frameHeader.size);
      const fh = frameHeader; frameHeader = null;
      if (fh.isConfig) {
        // 設定パケット (SPS/PPS) は単体で decode に入れない。
        // Chrome は「IDR を含まないチャンク」をキーフレームとして
        // 認めず、decode() が DataError を投げる。保持しておいて
        // キーフレームの先頭に結合して投入する。
        configData = payload;
        if (!decoder) setupDecoder(payload);
      } else if (decoder && decoder.state === 'configured') {
        let data = payload;
        if (fh.isKey && configData) {
          const merged = new Uint8Array(configData.length + payload.length);
          merged.set(configData); merged.set(payload, configData.length);
          data = merged;
        }
        try {
          decoder.decode(new EncodedVideoChunk({
            type: fh.isKey ? 'key' : 'delta', timestamp: fh.pts, data,
          }));
        } catch (e) {
          status('デコード投入エラー: ' + e.message);
        }
      }
    }
  }
}

// ---------- 接続 ----------
function openWS() {
  return new Promise((resolve, reject) => {
    const proto = location.protocol === 'https:' ? 'wss:' : 'ws:';
    const ws = new WebSocket(`${proto}//${location.host}/ws`);
    ws.binaryType = 'arraybuffer';
    ws.onopen = () => { ws.send(token); resolve(ws); };
    ws.onerror = () => reject(new Error('WS接続失敗'));
    return ws;
  });
}

$('connectBtn').onclick = async () => {
  if (!('VideoDecoder' in window)) {
    status('このブラウザは WebCodecs 非対応です。Chrome / Edge で開いてください');
    return;
  }
  try {
    buf = new Uint8Array(0); stage = 0; frameHeader = null; configData = null;
    if (decoder) { try { decoder.close(); } catch (e) {} decoder = null; }
    videoWS = await openWS();          // 1本目 = 映像 (接続順が役割を決める)
    videoWS.onmessage = (ev) => { appendBuf(new Uint8Array(ev.data)); processStream(); };
    videoWS.onclose = () => status('映像接続が切れました');
    controlWS = await openWS();        // 2本目 = 操作
    controlWS.onmessage = () => {};    // 制御側の受信は破棄 (デバイス情報等)
    status('接続中...');
    // 接続中は端末側の画面を消しておく (映像は流れ続ける)
    displayOn = true; $('dispBtn').textContent = '画面を消灯';
    setTimeout(() => setDisplayPower(false), 500);
  } catch (e) {
    status('接続失敗: ' + e.message + ' (セッション切れの場合は再ログイン)');
  }
};
