// android-remote Web クライアントのコア処理 (フレームワーク非依存)
//
// 中継サーバーにログインし、WebSocket 2本 (1本目=映像 / 2本目=操作) で
// scrcpy ストリームを受ける。映像は WebCodecs (VideoDecoder) でデコード。
//
// scrcpy (tunnel_forward) の受信形式:
//   [ダミー 1B][端末名 64B][codecId u32][width u32][height u32]
//   以後フレーム繰り返し: [pts+flags u64][size u32][H.264 Annex B]
//   pts の bit63 = 設定パケット(SPS/PPS), bit62 = キーフレーム
//
// 操作メッセージは scrcpy 3.3.1 制御プロトコル (big-endian)。
// ⚠ スクロール形式は公式ソースで確認済みの 21 バイト (i16 固定小数点)。
//    i32 と誤ると buttons 欄に化けた値が Android 16 の入力検証を落とし、
//    端末が再起動する。絶対に変えないこと。

export const ACT = { DOWN: 0, UP: 1, MOVE: 2 } as const;

const MT = { KEYCODE: 0, TEXT: 1, TOUCH: 2, SCROLL: 3, BACK: 4, DISPLAY_POWER: 10 } as const;
export const POINTER_MOUSE = -1n; // scrcpy のマウス用ポインタ ID は -1 (サーバー Controller.java の POINTER_ID_MOUSE)。
// -2 にするとサーバーは通常の指ポインタとして扱い、右/中ボタンがタッチに化ける (2026-11-30 実機で実測)。

export interface ClientEvents {
  onStatus?: (s: string) => void;
  onVideoSize?: (w: number, h: number) => void;
  onConnectionChange?: (connected: boolean) => void;
  onDisplayPower?: (on: boolean) => void;
  onOccupied?: (owner: string) => void; // 他ユーザーが使用中だったとき
  // 致命的エラー (デコーダが全候補失敗、WebCodecs 非対応など)。
  // 小さなステータス文字ではなく、画面側で目立つバナーとして出すための通知。
  onFatalError?: (title: string, detail?: string) => void;
  // 映像 WS がデータを1つも受け取らないまま閉じたときに呼ばれる。
  // 中継がセッション無効のときは何も送らずに切るため、認証切れの疑いがある。
  // 画面側で /me を確認し、401 なら再ログインへ誘導すること。
  onAuthSuspect?: () => void;
  // 映像が流れていたのにサーバー側から WS が閉じたときに呼ばれる。
  // 端末の電源切れ・切断でブリッジがセッションを閉じたケースが該当する。
  // 自分から disconnect() した場合は呼ばれない (WS を null にしてから
  // 閉じるため、onclose 側の同一性チェックで弾かれる)。
  onUnexpectedClose?: () => void;
}

// このクライアントのビルドID (vite がビルド時に埋め込む)。
// サーバー上の /version.json と照合して、古い画面のまま使っている
// 状態 (サーバー更新後の再読み込み漏れ) を検出するのに使う。
declare const __BUILD_ID__: string;
export const BUILD_ID: string = typeof __BUILD_ID__ !== 'undefined' ? __BUILD_ID__ : 'dev';

// 公開 Web クライアント (GitHub Pages 等の独立した静的ページ) として
// ビルドされたかどうか。true のときは接続先サーバーをログイン画面で
// 必ず指定する。relay 同梱配信 (false) では従来どおり、このページを
// 配信しているサーバー自身に接続する (サーバー欄は空欄でよい)。
declare const __STANDALONE__: boolean;
export const STANDALONE: boolean = typeof __STANDALONE__ !== 'undefined' ? __STANDALONE__ : false;

// ---------- 接続先サーバー (API ベース URL) ----------
//
// relay 同梱配信では API は same-origin (ベース '') だが、公開 Web
// クライアントでは利用者が入力した relay のオリジン (例:
// https://203.0.113.10:8444) へ cross-origin で接続する。
// ベースはログイン時に setServerBase() で確定し、セッションの間
// sessionStorage に保持する (トークンと同じ寿命)。パスワードは
// どこにも保存しない。サーバーの入力文字列だけは、次回の下書き用に
// localStorage へ残す (アドレス自体は秘密ではない)。

let serverBase: string | null = null; // null = 未確定 (sessionStorage から復元する)

export function apiBase(): string {
  if (serverBase === null) {
    serverBase = sessionStorage.getItem('ar_server') || '';
  }
  return serverBase;
}

// 利用者が入力したサーバー文字列をベース URL に正規化する。
// 受け付ける形: "203.0.113.10" / "192.168.1.10:8444" /
// "relay.example.com" / "https://relay.example.com:8444" /
// "http://192.168.1.10:8444" (平文は同一 LAN やテスト用)。
// スキームなしでポートも無い場合は relay の既定ポート 8444 を付ける。
// 問題があれば日本語の Error を投げる (画面側でそのまま見せる)。
export function normalizeServer(input: string): string {
  const raw = input.trim();
  if (!raw) return '';
  const hasScheme = /^[a-zA-Z][a-zA-Z0-9+.-]*:\/\//.test(raw);
  const urlText = hasScheme ? raw : `https://${raw}`;
  let u: URL;
  try {
    u = new URL(urlText);
  } catch {
    throw new Error('サーバーのアドレスの形式が正しくありません。例: 203.0.113.10 / relay.example.com:8444');
  }
  if (u.protocol !== 'https:' && u.protocol !== 'http:') {
    throw new Error('サーバーは https:// または http:// で始まるアドレスで指定してください');
  }
  if (!u.hostname) {
    throw new Error('サーバーのアドレスの形式が正しくありません。例: 203.0.113.10 / relay.example.com:8444');
  }
  if (!hasScheme && !u.port) u.port = '8444';
  return `${u.protocol}//${u.host}`;
}

// ログイン前に接続先を確定する。正規化したベースを返す。
// 入力文字列は次回の下書き用に localStorage へ保存する。
export function setServerBase(input: string): string {
  const base = normalizeServer(input);
  if (STANDALONE && !base) {
    throw new Error('接続先サーバーのアドレスを入力してください');
  }
  serverBase = base;
  sessionStorage.setItem('ar_mode', 'relay');
  if (base) {
    sessionStorage.setItem('ar_server', base);
  } else {
    sessionStorage.removeItem('ar_server');
  }
  try {
    localStorage.setItem('ar_server_last', input.trim());
    localStorage.setItem('ar_mode_last', 'relay');
  } catch { /* ignore */ }
  return base;
}

// ログイン画面のサーバー欄の下書き (前回入力したアドレス)。
export function savedServerInput(): string {
  try {
    return localStorage.getItem('ar_server_last') || '';
  } catch {
    return '';
  }
}

// ---------- 直接モード (relay を介さず bridge の Web ゲートウェイへ) ----------
//
// bridge の Web ゲートウェイ (BRIDGE_WEB_PORT) は relay と同じ Web API
// (/me・/devices・/preview・/ws) を提供するが、アカウントの代わりに
// 共有トークン (BRIDGE_DIRECT_TOKEN) で認証する。ここでは接続先を
// bridge に向け、トークンをそのままセッショントークンとして使う。
// 接続先は LAN の http://IP:ポート のほか、cloudflared 等のトンネルで
// https 化した公開 URL (https://xxxx.trycloudflare.com 等) も使える。

export function isDirectMode(): boolean {
  return sessionStorage.getItem('ar_mode') === 'direct';
}

// bridge のアドレス入力をベース URL に正規化する。
// スキーム付き (http:// / https://) はそのまま (トンネル URL 用)。
// スキームなしは LAN の平文とみなし http:// を付け、ポート省略時は
// Web ゲートウェイの既定 8088 を付ける。空欄は「このページを配信して
// いる bridge 自身」(ゲートウェイ配信ページから開いた場合) を指す。
export function normalizeBridge(input: string): string {
  const raw = input.trim();
  if (!raw) return '';
  const hasScheme = /^[a-zA-Z][a-zA-Z0-9+.-]*:\/\//.test(raw);
  const urlText = hasScheme ? raw : `http://${raw}`;
  let u: URL;
  try {
    u = new URL(urlText);
  } catch {
    throw new Error('bridge のアドレスの形式が正しくありません。例: 192.168.1.10:8088 / https://xxxx.trycloudflare.com');
  }
  if (u.protocol !== 'https:' && u.protocol !== 'http:') {
    throw new Error('bridge は https:// または http:// で始まるアドレスで指定してください');
  }
  if (!u.hostname) {
    throw new Error('bridge のアドレスの形式が正しくありません。例: 192.168.1.10:8088 / https://xxxx.trycloudflare.com');
  }
  if (!hasScheme && !u.port) u.port = '8088';
  return `${u.protocol}//${u.host}`;
}

// 直接モードの接続先を確定する。
export function setDirectBase(input: string): string {
  const base = normalizeBridge(input);
  serverBase = base;
  sessionStorage.setItem('ar_mode', 'direct');
  if (base) {
    sessionStorage.setItem('ar_server', base);
  } else {
    sessionStorage.removeItem('ar_server');
  }
  try {
    localStorage.setItem('ar_bridge_last', input.trim());
    localStorage.setItem('ar_mode_last', 'direct');
  } catch { /* ignore */ }
  return base;
}

// ログイン画面の bridge 欄の下書き (前回入力したアドレス)。
export function savedBridgeInput(): string {
  try {
    return localStorage.getItem('ar_bridge_last') || '';
  } catch {
    return '';
  }
}

// 前回どちらのモードでログインしたか (フォームの初期値用)。
export function savedMode(): 'relay' | 'direct' {
  try {
    return localStorage.getItem('ar_mode_last') === 'direct' ? 'direct' : 'relay';
  } catch {
    return 'relay';
  }
}

// サーバーが配信している現在のビルドIDを取る。取れなければ null。
// 照合対象は「このページ自身」の配信物なので、接続先ではなく
// ページのオリジン (BASE_URL 配下) から取る。
export async function fetchServerBuildId(): Promise<string | null> {
  try {
    const res = await fetch(`${import.meta.env.BASE_URL}version.json`, { cache: 'no-store' });
    if (!res.ok) return null;
    const data = (await res.json()) as { buildId?: string };
    return typeof data.buildId === 'string' ? data.buildId : null;
  } catch {
    return null;
  }
}

// HTTP ステータスを持つ API エラー。401 はセッション切れとして扱う。
export class ApiError extends Error {
  status: number;
  constructor(status: number, message: string) {
    super(message);
    this.status = status;
  }
}

// API が 401 を返したときの共通ハンドラ (画面側が登録する)。
// 中継の再起動や有効期限切れでトークンが無効になった場合に、
// どの API 呼び出しからでも再ログインへ誘導できるようにする。
let unauthorizedHandler: (() => void) | null = null;
export function setUnauthorizedHandler(fn: (() => void) | null) {
  unauthorizedHandler = fn;
}
function noteHttpStatus(status: number) {
  if (status === 401) unauthorizedHandler?.();
}

export type Role = 'admin' | 'user' | 'viewer';

export async function login(username: string, password: string): Promise<string> {
  let res: Response;
  try {
    res = await fetch(`${apiBase()}/login`, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ username, password }),
    });
  } catch {
    // ネットワーク到達不可・証明書エラー・mixed content 等はここに来る。
    // 画面側で原因別の案内を出すため、status 0 の ApiError として投げる。
    throw new ApiError(0, 'サーバーに接続できませんでした');
  }
  if (!res.ok) throw new ApiError(res.status, 'ログイン失敗');
  const data = (await res.json()) as { token: string; user?: string; admin?: boolean; role?: Role; devices?: Record<string, string> };
  sessionStorage.setItem('ar_token', data.token);
  sessionStorage.setItem('ar_user', data.user || username);
  sessionStorage.setItem('ar_admin', data.admin ? '1' : '0');
  sessionStorage.setItem('ar_role', data.role || (data.admin ? 'admin' : 'user'));
  sessionStorage.setItem('ar_perms', JSON.stringify(data.devices || {}));
  return data.token;
}

// 端末ごとの許可 (serial -> "viewer"/"operator")。管理者はサーバー側で全端末可。
export function savedPerms(): Record<string, string> {
  try {
    return JSON.parse(sessionStorage.getItem('ar_perms') || '{}') as Record<string, string>;
  } catch {
    return {};
  }
}

export interface MeResponse {
  user: string;
  admin: boolean;
  role: Role;
  devices: Record<string, string>;
}

export async function fetchMe(token: string): Promise<MeResponse> {
  const me = await api<MeResponse>(token, '/me');
  sessionStorage.setItem('ar_perms', JSON.stringify(me.devices || {}));
  sessionStorage.setItem('ar_role', me.role);
  return me;
}

export function savedAdmin(): boolean {
  return sessionStorage.getItem('ar_admin') === '1';
}

export function savedRole(): Role {
  const r = sessionStorage.getItem('ar_role');
  return r === 'admin' || r === 'viewer' ? r : 'user';
}

// ---------- 管理API (管理者のみサーバー側で許可される) ----------

export interface LockInfo {
  device: string;
  owner?: string;
  since?: string;
  grant?: string;
}

async function api<T>(token: string, path: string, method = 'GET', body?: unknown): Promise<T> {
  const res = await fetch(`${apiBase()}${path}`, {
    method,
    headers: {
      Authorization: `Bearer ${token}`,
      ...(body !== undefined ? { 'Content-Type': 'application/json' } : {}),
    },
    body: body !== undefined ? JSON.stringify(body) : undefined,
  });
  if (!res.ok) {
    noteHttpStatus(res.status);
    const text = await res.text().catch(() => '');
    throw new ApiError(res.status, text.trim() || `API失敗 (${res.status})`);
  }
  return (await res.json()) as T;
}

export function fetchSessionStatus(token: string): Promise<{ locks: LockInfo[]; adminUser: string }> {
  return api(token, '/session');
}

export interface UsersResponse {
  users: string[];
  roles: Record<string, Role>;
  devicePerms: Record<string, Record<string, string>>;
  adminUser: string;
}

export function fetchUsers(token: string): Promise<UsersResponse> {
  return api(token, '/admin/users');
}

// ユーザー作成 / パスワードリセット / 権限変更 / 端末ごとの許可 (すべて同じエンドポイント)。
// password を渡せば設定 (新規は必須、既存はリセット)、role を渡せば権限変更、
// devicePerms を渡せば端末ごとの許可 (serial -> "viewer"/"operator"/"none")。
export function upsertUser(
  token: string,
  body: {
    username: string;
    password?: string;
    role?: 'user' | 'viewer';
    devicePerms?: Record<string, string>;
  }
): Promise<UsersResponse & { ok: boolean }> {
  return api(token, '/admin/users', 'POST', body);
}

export function changeMyPassword(
  token: string,
  currentPassword: string,
  newPassword: string
): Promise<{ ok: boolean }> {
  return api(token, '/me/password', 'POST', { currentPassword, newPassword });
}

export function deleteUser(token: string, username: string): Promise<{ users: string[] }> {
  return api(token, '/admin/users/delete', 'POST', { username });
}

export function kickSession(token: string, device: string): Promise<{ kicked: string; locks: LockInfo[] }> {
  return api(token, '/admin/kick', 'POST', { device });
}

export function transferSession(token: string, device: string, to: string): Promise<{ kicked: string; locks: LockInfo[] }> {
  return api(token, '/admin/transfer', 'POST', { device, to });
}

// 直接モードのログイン: トークンをセッショントークンとして仮置きし、
// ゲートウェイの /me で検証する。成功すれば許可情報 (全端末 operator)
// が sessionStorage に入り、以降の API / WS は relay 経由と同じ経路で
// 動く。失敗したら仮置きしたトークンは消す。
export async function loginDirect(token: string): Promise<MeResponse> {
  if (!token) throw new Error('トークンを入力してください');
  sessionStorage.setItem('ar_token', token);
  try {
    const me = await fetchMe(token);
    sessionStorage.setItem('ar_user', me.user || 'direct');
    sessionStorage.setItem('ar_admin', me.admin ? '1' : '0');
    return me;
  } catch (e) {
    sessionStorage.removeItem('ar_token');
    if (e instanceof ApiError) throw e;
    // fetch のネットワーク例外は status 0 にそろえる (画面側の案内分岐用)
    throw new ApiError(0, 'bridge に接続できませんでした');
  }
}

export function savedToken(): string {
  return sessionStorage.getItem('ar_token') || '';
}

export interface DeviceInfo {
  serial: string;
  model: string;
  state: string; // "device" = 利用可, "unauthorized" / "offline" 等
  battery?: number; // 残量 % (ブリッジが取得できた端末だけ付く)
  charging?: boolean; // 充電中 (満充電含む)
}

// 家の PC につながっている Android 端末の一覧を中継サーバー経由で取る
export async function fetchDevices(token: string): Promise<DeviceInfo[]> {
  const res = await fetch(`${apiBase()}/devices`, {
    headers: { Authorization: `Bearer ${token}` },
  });
  if (!res.ok) {
    noteHttpStatus(res.status);
    throw new ApiError(res.status, '端末一覧の取得に失敗');
  }
  return (await res.json()) as DeviceInfo[];
}

export function savedUser(): string {
  return sessionStorage.getItem('ar_user') || '';
}

export function clearSavedLogin() {
  sessionStorage.removeItem('ar_token');
  sessionStorage.removeItem('ar_user');
  sessionStorage.removeItem('ar_admin');
  sessionStorage.removeItem('ar_role');
  sessionStorage.removeItem('ar_perms');
  sessionStorage.removeItem('ar_server');
  sessionStorage.removeItem('ar_mode');
  serverBase = '';
}

// 端末画面のプレビュー画像 (PNG) を取る。利用中の端末は利用者本人と管理者以外 403。
export async function fetchPreview(token: string, serial: string): Promise<Blob> {
  const res = await fetch(`${apiBase()}/preview?device=${encodeURIComponent(serial)}`, {
    headers: { Authorization: `Bearer ${token}` },
  });
  if (!res.ok) {
    noteHttpStatus(res.status);
    throw new ApiError(res.status, `preview ${res.status}`);
  }
  return res.blob();
}

const KEYMAP: Record<string, number> = {
  Enter: 66, Backspace: 67, Tab: 61, ' ': 62,
  ArrowUp: 19, ArrowDown: 20, ArrowLeft: 21, ArrowRight: 22,
  Delete: 112, PageUp: 92, PageDown: 93,
  ZenkakuHankaku: 211, // 物理キーの半角/全角 (KEYCODE_ZENKAKU_HANKAKU=211。85はメディア再生/停止)
};

/* 記号キー: 文字 → [Android キーコード, Shift 併用が要るか]。
   端末側 IME (Gboard 等) が keycode + metastate から文字を決めるので、
   記号は US 配列の物理キー位置に寄せる。これが無いと '-' (伸ばし棒) や
   '、' '。' の元になる ',' '.' などが丸ごと落ちて入力できなかった */
const SYMBOLS: Record<string, [number, boolean]> = {
  ',': [55, false], '.': [56, false], '-': [69, false], '=': [70, false],
  '[': [71, false], ']': [72, false], '\\': [73, false], ';': [74, false],
  "'": [75, false], '/': [76, false], '@': [77, false], '`': [68, false],
  '#': [18, false], '*': [17, false], '+': [81, false],
  '!': [8, true], '"': [75, true], '$': [11, true], '%': [12, true],
  '&': [14, true], '(': [16, true], ')': [7, true], '_': [69, true],
  '~': [68, true], '|': [73, true], ':': [74, true], '<': [55, true],
  '>': [56, true], '?': [76, true], '^': [13, true], '{': [71, true],
  '}': [72, true],
};

export interface KeyStroke { code: number; shift: boolean }

export function keyEventFor(key: string): KeyStroke | undefined {
  const mapped = KEYMAP[key];
  if (mapped !== undefined) return { code: mapped, shift: false };
  const sym = SYMBOLS[key];
  if (sym) return { code: sym[0], shift: sym[1] };
  if (key.length === 1) {
    const c = key.toUpperCase().charCodeAt(0);
    if (c >= 65 && c <= 90) return { code: c - 65 + 29, shift: false }; // A-Z
    if (c >= 48 && c <= 57) return { code: c - 48 + 7, shift: false };  // 0-9
  }
  return undefined;
}

export class RemoteClient {
  videoW = 0;
  videoH = 0;
  displayOn = true;

  private token: string;
  readonly device: string;
  force = false; // 管理者専用: 使用中でも割り込んで接続する
  viewerOnly = false; // 閲覧のみ権限: 操作用WSを開かない
  autoDisplayOff = true; // 接続時に端末画面を自動で消すか
  quality = { br: 0, ms: 0 }; // 画質 (0 = サーバー既定)。br=bps, ms=最大辺px
  private canvas: HTMLCanvasElement;
  private events: ClientEvents;
  private videoWS: WebSocket | null = null;
  private controlWS: WebSocket | null = null;
  private decoder: VideoDecoder | null = null;

  private buf = new Uint8Array(0);
  private stage = 0; // 0: ダミー, 1: 端末名, 2: ストリームヘッダ, 3: フレーム
  private frameHeader: { isConfig: boolean; isKey: boolean; pts: number; size: number } | null = null;
  private configData: Uint8Array | null = null;

  // デコーダのフォールバック選択まわり。
  // Chrome は hardwareAcceleration: 'prefer-hardware' の設定を、ハードウェア
  // デコーダが使えない環境では isConfigSupported=false にし、configure すると
  // "Unsupported configuration" でエラーを返す (実機 SPS で実測済み)。
  // そのため候補を順に試し、ダメなら次の候補へ自動で切り替える。
  private decoderFormat: 'annexb' | 'avcc' = 'annexb';
  private decoderReady = false; // configure 済みで decode に入れられる状態か
  private decoderSettingUp = false;
  private setupQueued = false; // 選択中に新しい設定が来たら終わってからやり直す
  private candidateIdx = 0; // 次に試す候補の位置
  private configGen = 0; // 設定パケットが変わるたびに増える (古い非同期処理の無効化用)
  private lastKeyPayload: { data: Uint8Array; pts: number } | null = null;
  private lastDecoderError = '';
  private receivedAnyMessage = false; // WS で何か受け取ったか (認証切れ検出用)
  // サーバーから届いた拒否理由 (権限不足・使用中・閲覧のみ) の表示文。
  // 保持されている間は、直後の onclose が汎用の切断文言や
  // 「端末との接続が切れました」バナーで理由を上書きしないようにする。
  private rejection: string | null = null;
  // 拒否が映像 WS から届いたか。映像自体が拒否された場合は接続を
  // 成功扱いにしない (操作 WS だけの拒否 = 閲覧のみ、は映像が流れる
  // ため対象外)。
  private videoRejection = false;

  constructor(canvas: HTMLCanvasElement, token: string, events: ClientEvents = {}, device = '') {
    this.canvas = canvas;
    this.token = token;
    this.events = events;
    this.device = device;
  }

  private status(s: string) {
    this.events.onStatus?.(s);
  }

  // video/control 両 WS で届く拒否の error JSON を解釈し、理由文を
  // 保持してステータスに出す。error でないメッセージでは何もしない。
  private noteErrorMessage(m: { error?: string; owner?: string }) {
    if (m.error === 'in_use') {
      const owner = m.owner || '他のユーザー';
      this.events.onOccupied?.(owner);
      this.rejection = `使用中です (${owner} さんが利用中)`;
    } else if (m.error === 'forbidden') {
      this.rejection = 'この端末へのアクセス権がありません (管理者に許可をもらってください)';
    } else if (m.error === 'viewer') {
      this.rejection = '閲覧のみの許可のため操作はできません';
    }
    if (this.rejection) this.status(this.rejection);
  }

  get connected(): boolean {
    return this.videoWS !== null && this.videoWS.readyState === WebSocket.OPEN;
  }

  // ---------- 接続 ----------
  private openWS(role: 'video' | 'control'): Promise<WebSocket> {
    return new Promise((resolve, reject) => {
      // 接続先が指定されていればそのオリジンへ、なければこのページ自身へ。
      const base = apiBase();
      let wsURL: string;
      if (base) {
        const u = new URL(base);
        wsURL = `${u.protocol === 'https:' ? 'wss:' : 'ws:'}//${u.host}/ws`;
      } else {
        const proto = location.protocol === 'https:' ? 'wss:' : 'ws:';
        wsURL = `${proto}//${location.host}/ws`;
      }
      const ws = new WebSocket(wsURL);
      ws.binaryType = 'arraybuffer';
      ws.onopen = () => {
        // 中継サーバーへセッションと接続先の端末、役割、画質を伝える
        ws.send(JSON.stringify({
          token: this.token, device: this.device, role, force: this.force,
          br: this.quality.br, ms: this.quality.ms,
        }));
        resolve(ws);
      };
      ws.onerror = () => reject(new Error('WS接続失敗'));
    });
  }

  async connect(): Promise<void> {
    if (!('VideoDecoder' in window)) {
      this.events.onFatalError?.(
        'このブラウザは WebCodecs に対応していません',
        '映像の表示に必要な機能がありません。Chrome / Edge の最新版で開いてください。'
      );
      throw new Error('このブラウザは WebCodecs 非対応です。Chrome / Edge で開いてください');
    }
    this.disconnect(false);
    this.buf = new Uint8Array(0);
    this.stage = 0;
    this.frameHeader = null;
    this.configData = null;
    this.receivedAnyMessage = false;
    this.rejection = null;
    this.videoRejection = false;

    const videoWS = await this.openWS('video'); // 1本目 = 映像 (役割はクライアントが宣言)
    this.videoWS = videoWS;
    videoWS.onmessage = (ev) => {
      this.receivedAnyMessage = true;
      if (typeof ev.data === 'string') {
        // サーバーからの制御メッセージ (使用中・権限不足などの拒否通知)
        try {
          const m = JSON.parse(ev.data) as { error?: string; owner?: string };
          this.noteErrorMessage(m);
          if (this.rejection) this.videoRejection = true;
        } catch { /* ignore */ }
        return;
      }
      this.appendBuf(new Uint8Array(ev.data as ArrayBuffer));
      this.processStream();
    };
    videoWS.onclose = () => {
      if (this.videoWS === videoWS) {
        this.events.onConnectionChange?.(false);
        // 拒否理由が届いている場合は、それを伝えたままにする。
        // 汎用の切断文言で上書きしたり、切断バナー (onUnexpectedClose) や
        // 認証切れ確認 (onAuthSuspect) を発火させたりしない。
        if (this.rejection) return;
        this.status('映像接続が切れました');
        // 何も受け取らないまま切れた場合、中継がセッションを拒否した
        // (トークン無効) 可能性がある。画面側で確認してもらう。
        if (!this.receivedAnyMessage) {
          this.events.onAuthSuspect?.();
        } else {
          // 映像が流れていたのにサーバー側から切れた = 端末の電源切れ
          // や切断でブリッジがセッションを閉じた可能性が高い。
          this.events.onUnexpectedClose?.();
        }
      }
    };
    if (!this.viewerOnly) {
      const controlWS = await this.openWS('control'); // 2本目 = 操作
      this.controlWS = controlWS;
      controlWS.onmessage = (ev) => {
        if (typeof ev.data !== 'string') return;
        try {
          const m = JSON.parse(ev.data) as { error?: string; owner?: string };
          this.noteErrorMessage(m);
        } catch { /* ignore */ }
      };
    }
    if (this.videoRejection) {
      // 映像 WS 自体が拒否された (権限不足・使用中)。理由は表示済み
      // なので、成功扱い (接続中) にせず未接続に戻して終える。
      // この後の onclose は同一性チェックで弾かれ、二重処理にならない。
      try { videoWS.close(); } catch { /* ignore */ }
      try { this.controlWS?.close(); } catch { /* ignore */ }
      if (this.videoWS === videoWS) this.videoWS = null;
      this.controlWS = null;
      this.events.onConnectionChange?.(false);
      return;
    }
    this.events.onConnectionChange?.(true);
    this.status('接続中...');

    // 接続中は端末側の画面を消しておく (映像は流れ続ける)
    this.displayOn = true;
    this.events.onDisplayPower?.(true);
    if (this.autoDisplayOff && !this.viewerOnly) {
      setTimeout(() => this.setDisplayPower(false), 500);
    }
  }

  disconnect(notify = true) {
    try { this.videoWS?.close(); } catch { /* ignore */ }
    try { this.controlWS?.close(); } catch { /* ignore */ }
    this.videoWS = null;
    this.controlWS = null;
    this.rejection = null;
    this.videoRejection = false;
    this.configGen++; // 進行中のデコーダ選択を無効化する
    this.decoderSettingUp = false;
    this.setupQueued = false;
    this.decoderReady = false;
    this.candidateIdx = 0;
    this.lastKeyPayload = null;
    if (this.decoder) {
      try { this.decoder.close(); } catch { /* ignore */ }
      this.decoder = null;
    }
    if (notify) this.events.onConnectionChange?.(false);
  }

  // ---------- 制御メッセージ ----------
  private sendControl(buf: ArrayBuffer) {
    if (this.controlWS && this.controlWS.readyState === WebSocket.OPEN) {
      this.controlWS.send(buf);
    }
  }

  sendTouch(
    action: number,
    x: number,
    y: number,
    buttons: number,
    pointerId: bigint = POINTER_MOUSE,
    pressure: number | null = null,
    actBtn: number | null = null
  ) {
    const b = new ArrayBuffer(32);
    const v = new DataView(b);
    v.setUint8(0, MT.TOUCH);
    v.setUint8(1, action);
    v.setBigUint64(2, pointerId);
    v.setUint32(10, x); v.setUint32(14, y);
    v.setUint16(18, this.videoW); v.setUint16(20, this.videoH);
    // pressure: u16 固定小数点 (0xFFFF = 1.0)。null のときは従来通り
    v.setUint16(22, pressure !== null ? Math.round(pressure * 0xFFFF) : action === ACT.UP ? 0 : 0xFFFF);
    // actionButton: 押された/離されたボタン (1=左, 2=右)。未指定時は DOWN の buttons
    v.setUint32(24, actBtn !== null ? actBtn : action === ACT.DOWN ? buttons : 0);
    v.setUint32(28, buttons);
    this.sendControl(b);
  }

  // テキストをそのまま端末に入力する (INJECT_TEXT)。
  // 形式: type(1) + 長さ u32 + UTF-8 バイト列 (上限 300 バイト)。
  // スマホのソフトウェアキーボードから日本語等を送るのに使う。
  sendText(text: string) {
    let bytes = new TextEncoder().encode(text);
    if (bytes.length > 300) {
      // 300 バイトに収まるよう文字の途中で切らない
      let end = 300;
      while (end > 0 && (bytes[end] & 0xc0) === 0x80) end--;
      bytes = bytes.slice(0, end);
    }
    if (bytes.length === 0) return;
    const b = new ArrayBuffer(5 + bytes.length);
    const v = new DataView(b);
    v.setUint8(0, MT.TEXT);
    v.setUint32(1, bytes.length);
    new Uint8Array(b, 5).set(bytes);
    this.sendControl(b);
  }

  sendKey(action: number, keycode: number, meta = 0) {
    const b = new ArrayBuffer(14);
    const v = new DataView(b);
    v.setUint8(0, MT.KEYCODE);
    v.setUint8(1, action);
    v.setUint32(2, keycode);
    v.setUint32(6, 0);     // repeat
    v.setUint32(10, meta); // metastate (META_SHIFT_ON=0x1 等。記号の Shift 併用に必須)
    this.sendControl(b);
  }

  tapKey(keycode: number, meta = 0) {
    this.sendKey(ACT.DOWN, keycode, meta);
    this.sendKey(ACT.UP, keycode, meta);
  }

  back() {
    // BACK_OR_SCREEN_ON は type + action(DOWN=0/UP=1) の2バイト1組
    this.sendControl(new Uint8Array([MT.BACK, 0]).buffer);
    this.sendControl(new Uint8Array([MT.BACK, 1]).buffer);
  }

  home() { this.tapKey(3); }   // KEYCODE_HOME
  power() { this.tapKey(26); } // KEYCODE_POWER
  zenhan() { this.tapKey(211); } // KEYCODE_ZENKAKU_HANKAKU=211: 端末IMEの半角/全角切替

  // 端末側ディスプレイの電源 (scrcpy の SET_DISPLAY_POWER)。
  // 消灯しても映像配信は続く (パネルだけ消える)。
  setDisplayPower(on: boolean) {
    this.sendControl(new Uint8Array([MT.DISPLAY_POWER, on ? 1 : 0]).buffer);
    this.displayOn = on;
    this.events.onDisplayPower?.(on);
  }

  sendScroll(x: number, y: number, hScrollFp: number, vScrollFp: number) {
    // 21 バイト: type(1) x(4) y(4) w(2) h(2) hScroll i16(2) vScroll i16(2) buttons(4)
    const b = new ArrayBuffer(21);
    const v = new DataView(b);
    v.setUint8(0, MT.SCROLL);
    v.setUint32(1, x); v.setUint32(5, y);
    v.setUint16(9, this.videoW); v.setUint16(11, this.videoH);
    v.setInt16(13, hScrollFp);
    v.setInt16(15, vScrollFp);
    v.setUint32(17, 0); // buttons
    this.sendControl(b);
  }

  // ---------- 映像ストリーム解析 + デコード ----------
  private appendBuf(chunk: Uint8Array) {
    const nb = new Uint8Array(this.buf.length + chunk.length);
    nb.set(this.buf);
    nb.set(chunk, this.buf.length);
    this.buf = nb;
  }

  private take(n: number): Uint8Array {
    const out = this.buf.slice(0, n);
    this.buf = this.buf.slice(n);
    return out;
  }

  // Annex B の NAL ユニット列に分割する (スタートコードを除いた中身を返す)
  private splitNals(annexB: Uint8Array): Uint8Array[] {
    const nals: Uint8Array[] = [];
    let start = -1;
    let startCodeLen = 0;
    for (let i = 0; i + 3 <= annexB.length; i++) {
      let sc = 0;
      if (annexB[i] === 0 && annexB[i + 1] === 0) {
        if (annexB[i + 2] === 1) sc = 3;
        else if (i + 4 <= annexB.length && annexB[i + 2] === 0 && annexB[i + 3] === 1) sc = 4;
      }
      if (sc > 0) {
        if (start >= 0) nals.push(annexB.subarray(start, i));
        start = i + sc;
        startCodeLen = sc;
        i += sc - 1;
      }
    }
    if (start >= 0 && start < annexB.length) nals.push(annexB.subarray(start));
    void startCodeLen;
    return nals;
  }

  // SPS NAL から avc1.XXXXXX 形式のコーデック文字列を作る。
  // NAL ヘッダは nal_ref_idc によって 0x67 以外にもなるので、
  // 下位5ビット (nal_unit_type) が 7 かどうかで判定する。
  private spsCodecString(sps: Uint8Array): string {
    if (sps.length >= 4) {
      const hex = (b: number) => b.toString(16).padStart(2, '0');
      return 'avc1.' + hex(sps[1]) + hex(sps[2]) + hex(sps[3]);
    }
    return 'avc1.640028';
  }

  // SPS/PPS から avcC (description) を組み立てる。作れなければ null。
  private buildAvcC(sps: Uint8Array, pps: Uint8Array | null): Uint8Array | null {
    if (sps.length < 4 || !pps) return null;
    const out = new Uint8Array(8 + sps.length + 3 + pps.length);
    const v = new DataView(out.buffer);
    out[0] = 1; // configurationVersion
    out[1] = sps[1]; // AVCProfileIndication
    out[2] = sps[2]; // profile_compatibility
    out[3] = sps[3]; // AVCLevelIndication
    out[4] = 0xff; // lengthSizeMinusOne = 3 (4バイト長)
    out[5] = 0xe1; // numOfSequenceParameterSets = 1
    v.setUint16(6, sps.length);
    out.set(sps, 8);
    const p = 8 + sps.length;
    out[p] = 1; // numOfPictureParameterSets
    v.setUint16(p + 1, pps.length);
    out.set(pps, p + 3);
    return out;
  }

  // Annex B のフレームデータを AVCC 形式 (長さ前缀) に変換する。
  // description を渡したデコーダにはこちら形式で渡す必要がある。
  private annexBToAvcc(annexB: Uint8Array): Uint8Array {
    const nals = this.splitNals(annexB);
    let total = 0;
    for (const n of nals) total += 4 + n.length;
    const out = new Uint8Array(total);
    const v = new DataView(out.buffer);
    let off = 0;
    for (const n of nals) {
      v.setUint32(off, n.length);
      out.set(n, off + 4);
      off += 4 + n.length;
    }
    return out;
  }

  // 設定パケットからデコーダ候補を優先順に組み立てる。
  // 先頭は従来どおりハードウェア優先だが、Chrome が対応しない環境では
  // isConfigSupported で落として次の候補 (指定なし→ソフトウェア) へ進む。
  // avcC 形式の候補も後ろに用意し、Annex B が受け付けられない環境に備える。
  private buildCandidates(configPacket: Uint8Array): { cfg: VideoDecoderConfig; format: 'annexb' | 'avcc' }[] {
    const nals = this.splitNals(configPacket);
    const sps = nals.find((n) => (n[0] & 0x1f) === 7) ?? null;
    const pps = nals.find((n) => (n[0] & 0x1f) === 8) ?? null;
    const codec = sps ? this.spsCodecString(sps) : 'avc1.640028';
    const list: { cfg: VideoDecoderConfig; format: 'annexb' | 'avcc' }[] = [
      { cfg: { codec, hardwareAcceleration: 'prefer-hardware', optimizeForLatency: true }, format: 'annexb' },
      { cfg: { codec, optimizeForLatency: true }, format: 'annexb' },
      { cfg: { codec, hardwareAcceleration: 'prefer-software', optimizeForLatency: true }, format: 'annexb' },
    ];
    const avcc = sps ? this.buildAvcC(sps, pps) : null;
    if (avcc) {
      list.push(
        { cfg: { codec, description: avcc, hardwareAcceleration: 'prefer-hardware', optimizeForLatency: true }, format: 'avcc' },
        { cfg: { codec, description: avcc, optimizeForLatency: true }, format: 'avcc' },
        { cfg: { codec, description: avcc, hardwareAcceleration: 'prefer-software', optimizeForLatency: true }, format: 'avcc' }
      );
    }
    return list;
  }

  // デコーダを用意する。候補を isConfigSupported で事前に確認しながら
  // 順に試し、使えるものが見つかったら直近のキーフレームから再生を始める。
  // configure 後にエラーが出た場合も、error コールバック側から
  // 次の候補でここが呼び直される。全候補ダメなら onFatalError で通知する。
  private async setupDecoder(configPacket: Uint8Array): Promise<void> {
    if (this.decoderSettingUp) {
      this.setupQueued = true;
      return;
    }
    const gen = this.configGen;
    this.decoderSettingUp = true;
    try {
      const candidates = this.buildCandidates(configPacket);
      while (this.candidateIdx < candidates.length) {
        if (gen !== this.configGen) return; // 設定が変わった/切断された
        const cand = candidates[this.candidateIdx];
        let supported = false;
        try {
          supported = (await VideoDecoder.isConfigSupported(cand.cfg)).supported === true;
        } catch {
          supported = false;
        }
        if (gen !== this.configGen) return;
        if (!supported) {
          this.candidateIdx++;
          continue;
        }
        if (this.installDecoder(cand)) {
          this.decoderReady = true;
          this.feedCachedKeyframe();
          return;
        }
        this.candidateIdx++;
      }
      // 全候補が使えなかった
      this.events.onFatalError?.(
        '映像を表示できませんでした',
        'このブラウザ・端末の組み合わせで使える映像デコーダが見つかりませんでした。' +
          '再接続しても直らない場合は、Chrome / Edge の最新版で開くか、ハードウェアアクセラレーションの設定を確認してください。' +
          (this.lastDecoderError ? ` (詳細: ${this.lastDecoderError})` : '')
      );
      this.status('映像デコーダを用意できませんでした');
    } finally {
      this.decoderSettingUp = false;
      if (this.setupQueued) {
        this.setupQueued = false;
        // 選択中に設定パケットが変わっていたら、最新の設定でやり直す
        if (this.configData && this.videoWS) {
          void this.setupDecoder(this.configData);
        }
      }
    }
  }

  private installDecoder(cand: { cfg: VideoDecoderConfig; format: 'annexb' | 'avcc' }): boolean {
    const canvas = this.canvas;
    let dec: VideoDecoder;
    try {
      dec = new VideoDecoder({
        output: (frame) => {
          if (canvas.width !== frame.displayWidth || canvas.height !== frame.displayHeight) {
            canvas.width = frame.displayWidth;
            canvas.height = frame.displayHeight;
          }
          // 回転などでフレーム寸法が変わったら、タッチ/スクロールの
          // 座標空間 (videoW/videoH) と表示サイズ通知も追随させる。
          // ストリームヘッダの寸法は接続時のものなので、ここで更新しないと
          // 回転後にタッチ座標がずれる。
          if (this.videoW !== frame.displayWidth || this.videoH !== frame.displayHeight) {
            this.videoW = frame.displayWidth;
            this.videoH = frame.displayHeight;
            this.events.onVideoSize?.(this.videoW, this.videoH);
          }
          canvas.getContext('2d')?.drawImage(frame, 0, 0);
          frame.close();
        },
        error: (e) => {
          // この候補は使えないものとして、次の候補を試す。
          // (configure 直後の "Unsupported configuration" もここに来る)
          this.lastDecoderError = e.message;
          if (this.decoder === dec) {
            this.decoder = null;
            this.decoderReady = false;
            try { dec.close(); } catch { /* ignore */ }
            this.candidateIdx++;
            if (this.configData) {
              void this.setupDecoder(this.configData);
            }
          }
        },
      });
      dec.configure(cand.cfg);
    } catch (e) {
      this.lastDecoderError = (e as Error).message;
      try { dec!.close(); } catch { /* ignore */ }
      return false;
    }
    this.decoder = dec;
    this.decoderFormat = cand.format;
    return true;
  }

  // デコーダの用意が終わった直後に、保持しておいた最新キーフレームを
  // 入れて表示を始める (次のキーフレームまで待たない)。
  private feedCachedKeyframe() {
    if (!this.lastKeyPayload || !this.decoderReady || !this.decoder) return;
    const { data, pts } = this.lastKeyPayload;
    this.decodeFrame(data, true, pts);
  }

  private decodeFrame(payload: Uint8Array, isKey: boolean, pts: number) {
    if (!this.decoder || this.decoder.state !== 'configured') return;
    let data: Uint8Array;
    if (this.decoderFormat === 'avcc') {
      // description に SPS/PPS が入っているので、フレーム側は
      // 長さ前缀形式に変換してそのまま入れる (SPS/PPS の結合はしない)
      data = this.annexBToAvcc(payload);
    } else if (isKey && this.configData) {
      // Annex B 形式: 設定パケット (SPS/PPS) は単体で decode に入れない。
      // Chrome は IDR を含まないチャンクをキーフレームと認めず
      // DataError を投げるため、保持してキーフレームに結合する。
      const merged = new Uint8Array(this.configData.length + payload.length);
      merged.set(this.configData);
      merged.set(payload, this.configData.length);
      data = merged;
    } else {
      data = payload;
    }
    try {
      this.decoder.decode(new EncodedVideoChunk({
        type: isKey ? 'key' : 'delta',
        timestamp: pts,
        data,
      }));
    } catch (e) {
      this.status('デコード投入エラー: ' + (e as Error).message);
    }
  }

  private processStream() {
    for (;;) {
      if (this.stage === 0) {
        // tunnel_forward では先頭にダミー1バイト (0x00) が付く (scrcpy 仕様)
        if (this.buf.length < 1) return;
        this.take(1);
        this.stage = 1;
      } else if (this.stage === 1) {
        if (this.buf.length < 64) return;
        this.take(64);
        this.stage = 2;
      } else if (this.stage === 2) {
        if (this.buf.length < 12) return;
        const h = new DataView(this.take(12).buffer);
        this.videoW = h.getUint32(4);
        this.videoH = h.getUint32(8);
        this.stage = 3;
        this.status(`接続OK (${this.videoW}x${this.videoH})`);
        this.events.onVideoSize?.(this.videoW, this.videoH);
      } else {
        if (!this.frameHeader) {
          if (this.buf.length < 12) return;
          const h = new DataView(this.take(12).buffer);
          const ptsFlags = h.getBigUint64(0);
          this.frameHeader = {
            isConfig: (ptsFlags & (1n << 63n)) !== 0n,
            isKey: (ptsFlags & (1n << 62n)) !== 0n,
            pts: Number(ptsFlags & 0x3FFFFFFFFFFFFFFFn),
            size: h.getUint32(8),
          };
        }
        if (this.buf.length < this.frameHeader.size) return;
        const payload = this.take(this.frameHeader.size);
        const fh = this.frameHeader;
        this.frameHeader = null;
        if (fh.isConfig) {
          // 設定パケット (SPS/PPS)。内容が変わったら (回転などでの
          // 解像度変更) デコーダを作り直す。同じ内容なら、デコーダが
          // 無いときだけ用意し直す (エラー復帰用)。
          const prevConfig = this.configData;
          const changed =
            !prevConfig ||
            prevConfig.length !== payload.length ||
            prevConfig.some((b, i) => b !== payload[i]);
          this.configData = payload;
          if (changed) {
            this.configGen++;
            this.candidateIdx = 0;
            this.lastKeyPayload = null;
            this.decoderReady = false;
            if (this.decoder) {
              try { this.decoder.close(); } catch { /* ignore */ }
              this.decoder = null;
            }
            void this.setupDecoder(payload);
          } else if (!this.decoder && !this.decoderSettingUp) {
            void this.setupDecoder(payload);
          }
        } else if (fh.isKey) {
          // デコーダの用意が終わるまで待てるよう、最新キーフレームを保持する
          this.lastKeyPayload = { data: payload, pts: fh.pts };
          if (this.decoderReady) this.decodeFrame(payload, true, fh.pts);
        } else if (this.decoderReady) {
          this.decodeFrame(payload, false, fh.pts);
        }
      }
    }
  }
}
