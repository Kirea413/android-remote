import { useEffect, useRef, useState } from 'react'
import {
  ArrowRightLeft,
  Ban,
  Eye,
  EyeOff,
  Gauge,
  Home,
  Info,
  Keyboard,
  KeyRound,
  LayoutGrid,
  Loader2,
  LogIn,
  LogOut,
  Menu,
  Monitor,
  MonitorOff,
  PlugZap,
  Power,
  RefreshCw,
  Send,
  Settings as SettingsIcon,
  Shield,
  Smartphone,
  Trash2,
  Undo2,
  Unplug,
  UserPlus,
  Users,
  X,
} from 'lucide-react'

import { Alert, AlertDescription, AlertTitle } from '@/components/ui/alert'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import {
  Card,
  CardContent,
  CardDescription,
  CardHeader,
  CardTitle,
} from '@/components/ui/card'
import { Input } from '@/components/ui/input'
import { Label } from '@/components/ui/label'
import {
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from '@/components/ui/select'
import { Separator } from '@/components/ui/separator'
import {
  Sheet,
  SheetContent,
  SheetTitle,
} from '@/components/ui/sheet'
import { Switch } from '@/components/ui/switch'
import {
  ACT,
  ApiError,
  BUILD_ID,
  RemoteClient,
  STANDALONE,
  apiBase,
  changeMyPassword,
  clearSavedLogin,
  deleteUser,
  fetchDevices,
  fetchMe,
  fetchPreview,
  fetchServerBuildId,
  fetchSessionStatus,
  fetchUsers,
  isDirectMode,
  keyEventFor,
  kickSession,
  login as apiLogin,
  loginDirect,
  savedBridgeInput,
  savedMode,
  savedPerms,
  savedRole,
  savedServerInput,
  savedToken,
  savedUser,
  setDirectBase,
  setServerBase,
  setUnauthorizedHandler,
  transferSession,
  upsertUser,
  type DeviceInfo,
  type LockInfo,
  type Role,
} from '@/lib/client'

// ---------- 設定 (localStorage に保存) ----------
export interface AppSettings {
  br: number // ビットレート bps (0 = サーバー既定)
  ms: number // 最大辺 px (0 = サーバー既定)
  invertScroll: boolean
  autoOff: boolean // 接続時に端末画面を自動で消灯
}

const DEFAULT_SETTINGS: AppSettings = { br: 0, ms: 0, invertScroll: false, autoOff: true }

function loadSettings(): AppSettings {
  try {
    const raw = localStorage.getItem('ar_settings')
    if (raw) return { ...DEFAULT_SETTINGS, ...(JSON.parse(raw) as Partial<AppSettings>) }
  } catch { /* ignore */ }
  // 旧キー (スクロール反転のみ) から引き継ぐ
  return { ...DEFAULT_SETTINGS, invertScroll: localStorage.getItem('invScroll') === '1' }
}

const ROLE_LABEL: Record<Role, string> = { admin: '管理者', user: '利用者', viewer: '閲覧のみ' }

type View = 'devices' | 'operate' | 'settings' | 'admin'

export default function App() {
  const [token, setToken] = useState(savedToken())
  const [user, setUser] = useState(savedUser())
  const [role, setRole] = useState<Role>(savedRole())
  const [server, setServer] = useState(savedServerInput())
  const [username, setUsername] = useState('')
  const [password, setPassword] = useState('')
  const [loginMode, setLoginMode] = useState<'relay' | 'direct'>(savedMode())
  const [bridge, setBridge] = useState(savedBridgeInput())
  const [directToken, setDirectToken] = useState('')
  const [loginError, setLoginError] = useState('')
  const [connHelp, setConnHelp] = useState(false)
  const [loggingIn, setLoggingIn] = useState(false)
  const [view, setView] = useState<View>('devices')
  const [perms, setPerms] = useState<Record<string, string>>(savedPerms)

  const [settings, setSettings] = useState<AppSettings>(loadSettings)
  const [status, setStatus] = useState('')
  const [connected, setConnected] = useState(false)
  const [connecting, setConnecting] = useState(false)
  const [videoSize, setVideoSize] = useState<{ w: number; h: number } | null>(null)
  const [displayOn, setDisplayOn] = useState(true)
  const [showTextRow, setShowTextRow] = useState(false)
  const [textValue, setTextValue] = useState('')
  const [menuOpen, setMenuOpen] = useState(false)
  const [stageSize, setStageSize] = useState({ w: 0, h: 0 })
  const [devices, setDevices] = useState<DeviceInfo[]>([])
  const [deviceSerial, setDeviceSerial] = useState(
    () => localStorage.getItem('ar_device') || ''
  )
  const [devicesLoading, setDevicesLoading] = useState(false)
  const [occupiedBy, setOccupiedBy] = useState('')

  // 目立つ案内バナー (致命的エラー・サーバー更新など)。
  // 小さなステータス文字では見落とすため、理由と「何をすればいいか」を
  // ボタン付きで画面上部に出す。
  type Banner = {
    kind: 'error' | 'update'
    title: string
    detail?: string
    actionLabel?: string
    onAction?: () => void
  }
  const [banner, setBanner] = useState<Banner | null>(null)
  const [loginNotice, setLoginNotice] = useState('')

  const isAdmin = role === 'admin'

  // 端末に対する自分の実効許可
  const permFor = (serial: string): 'operator' | 'viewer' | 'none' => {
    if (isAdmin) return 'operator'
    const p = perms[serial]
    if (p !== 'operator' && p !== 'viewer') return 'none'
    if (p === 'operator' && role === 'viewer') return 'viewer'
    return p
  }
  // 選択中の端末について閲覧のみかどうか (端末ごとの許可で決まる)
  const devViewer = deviceSerial !== '' && permFor(deviceSerial) === 'viewer'

  const canvasRef = useRef<HTMLCanvasElement>(null)
  const stageRef = useRef<HTMLDivElement>(null)
  const clientRef = useRef<RemoteClient | null>(null)
  const settingsRef = useRef(settings)
  settingsRef.current = settings
  const tokenRef = useRef(token)
  tokenRef.current = token
  const deviceSerialRef = useRef(deviceSerial)
  deviceSerialRef.current = deviceSerial
  const connectToRef = useRef<(device: string, force?: boolean) => void>(() => {})
  // マウスの押下中ボタンのビットマスク (Android のボタン定数:
  // 左=1 (PRIMARY) / 右=2 (SECONDARY) / 中=4 (TERTIARY) / 戻る=8 / 進む=16)。
  // 公式クライアントと同じく、押下状態を保持して down/up/move に反映する。
  const mouseButtons = useRef(0)

  // サーバーのビルドIDと自分のビルドIDを照合し、違えば
  // 「再読み込みしてください」のバナーを出す (30秒に1回まで)。
  const updateCheckedAt = useRef(0)
  const checkServerUpdate = async () => {
    const now = Date.now()
    if (now - updateCheckedAt.current < 30000) return
    updateCheckedAt.current = now
    const serverId = await fetchServerBuildId()
    if (serverId && serverId !== BUILD_ID) {
      setBanner({
        kind: 'update',
        title: 'サーバーが更新されました',
        detail: '新しいバージョンの画面があります。このまま使うと正しく動かないことがあるため、ページを再読み込みしてください。',
        actionLabel: '再読み込み',
        onAction: () => location.reload(),
      })
    }
  }
  const checkServerUpdateRef = useRef(checkServerUpdate)
  checkServerUpdateRef.current = checkServerUpdate

  // セッション切れ: ログイン画面へ戻し、理由を明示する。
  // 中継サーバーの再起動でもトークンは消えるため、その場合もここに来る。
  const expireSession = () => {
    clientRef.current?.disconnect()
    clientRef.current = null
    clearSavedLogin()
    setToken('')
    setUser('')
    setRole('user')
    setOccupiedBy('')
    setConnected(false)
    setVideoSize(null)
    setStatus('')
    setPerms({})
    setView('devices')
    setBanner(null)
    setLoginNotice('ログインの有効期限が切れました。お手数ですが、ログインし直してください。(中継サーバーの再起動でも同様になります)')
  }
  const expireSessionRef = useRef(expireSession)
  expireSessionRef.current = expireSession

  // API の 401 はどこからでもセッション切れとして扱う
  useEffect(() => {
    setUnauthorizedHandler(() => expireSessionRef.current())
    return () => setUnauthorizedHandler(null)
  }, [])

  // 起動時にサーバー更新を照合する
  useEffect(() => {
    void checkServerUpdateRef.current()
  }, [])

  useEffect(() => {
    localStorage.setItem('ar_settings', JSON.stringify(settings))
  }, [settings])

  // ステージの実寸を測ってキャンバスの表示サイズを決める
  useEffect(() => {
    const el = stageRef.current
    if (!el) return
    const ro = new ResizeObserver(() => {
      setStageSize({ w: el.clientWidth, h: el.clientHeight })
    })
    ro.observe(el)
    setStageSize({ w: el.clientWidth, h: el.clientHeight })
    return () => ro.disconnect()
  }, [token])

  // 映像 WS が何も受け取らずに切れたときの確認。
  // トークンが有効なら単なる切断として再接続を案内し、無効 (401) なら
  // 共通ハンドラがログイン画面へ戻す。
  const verifySessionAfterDrop = async () => {
    try {
      await fetchMe(tokenRef.current)
      setBanner({
        kind: 'error',
        title: '接続が切れました',
        detail: 'サーバーとの接続が切れました。再接続してください。',
        actionLabel: '再接続',
        onAction: () => {
          setBanner(null)
          const d = deviceSerialRef.current
          if (d) connectToRef.current(d)
        },
      })
    } catch {
      // 401 は共通ハンドラ側で処理される。通信自体ができない場合に備え、
      // サーバー更新の照合だけ試す。
      void checkServerUpdateRef.current()
    }
  }

  const makeClient = (device: string) => {
    if (!canvasRef.current) return null
    clientRef.current?.disconnect(false)
    const c = new RemoteClient(
      canvasRef.current,
      token,
      {
        onStatus: setStatus,
        onVideoSize: (w, h) => setVideoSize({ w, h }),
        onConnectionChange: (conn) => {
          setConnected(conn)
          if (!conn) {
            setConnecting(false)
            void checkServerUpdateRef.current()
          }
          if (conn) setOccupiedBy('')
        },
        onDisplayPower: setDisplayOn,
        onOccupied: (owner) => {
          setOccupiedBy(owner)
          setConnecting(false)
        },
        onFatalError: (title, detail) => {
          setBanner({
            kind: 'error',
            title,
            detail,
            actionLabel: '再接続',
            onAction: () => {
              setBanner(null)
              connectToRef.current(device)
            },
          })
        },
        onAuthSuspect: () => {
          void verifySessionAfterDrop()
        },
        onUnexpectedClose: () => {
          // 映像が流れていたのにサーバー側から切れた。端末の電源切れ
          // (バッテリー切れ等) や切断でブリッジが閉じたケース。
          // 一覧へ戻れるバナーを出す (操作画面に固まったままにしない)。
          setBanner({
            kind: 'error',
            title: '端末との接続が切れました',
            detail: '端末の電源が切れたか、接続が切れた可能性があります。',
            actionLabel: 'デバイス一覧へ戻る',
            onAction: () => {
              setBanner(null)
              setView('devices')
            },
          })
        },
      },
      device
    )
    const s = settingsRef.current
    c.viewerOnly = permFor(device) === 'viewer'
    c.autoDisplayOff = s.autoOff
    c.quality = { br: s.br, ms: s.ms }
    clientRef.current = c
    return c
  }

  const refreshDevices = async () => {
    if (!token) return
    setDevicesLoading(true)
    try {
      setDevices(await fetchDevices(token))
    } catch {
      setDevices([])
    } finally {
      setDevicesLoading(false)
    }
  }

  useEffect(() => {
    if (token) void refreshDevices()
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [token])

  // 自分の端末ごとの許可を最新化する (画面を移動するたび)
  useEffect(() => {
    if (!token) return
    fetchMe(token)
      .then((me) => {
        setPerms(me.devices || {})
        setRole(me.role)
      })
      .catch(() => {})
  }, [token, view])

  const currentDevice = devices.find((d) => d.serial === deviceSerial)

  const handleLogin = async (e: React.FormEvent) => {
    e.preventDefault()
    setLoginError('')
    setLoginNotice('')
    setConnHelp(false)
    // 接続先を先に確定する (形式エラーはここで日本語で出す)
    try {
      setServerBase(server)
    } catch (err) {
      setLoginError((err as Error).message)
      return
    }
    setLoggingIn(true)
    try {
      const t = await apiLogin(username, password)
      setToken(t)
      setUser(savedUser())
      setRole(savedRole())
      clientRef.current = null
    } catch (err) {
      if (err instanceof ApiError && err.status === 0) {
        // サーバーまで届いていない (到達不可・証明書・mixed content 等)
        setLoginError('サーバーに接続できませんでした。')
        setConnHelp(true)
      } else if (err instanceof ApiError && err.status === 429) {
        setLoginError('ログイン試行が多すぎます。しばらく待ってからやり直してください。')
      } else {
        setLoginError('ログインに失敗しました。ユーザー名とパスワードを確認してください。')
      }
    } finally {
      setLoggingIn(false)
    }
  }

  const handleDirectLogin = async (e: React.FormEvent) => {
    e.preventDefault()
    setLoginError('')
    setLoginNotice('')
    setConnHelp(false)
    try {
      setDirectBase(bridge)
    } catch (err) {
      setLoginError((err as Error).message)
      return
    }
    setLoggingIn(true)
    try {
      const me = await loginDirect(directToken)
      setToken(savedToken())
      setUser(me.user || 'direct')
      setRole(me.role)
      setPerms(me.devices || {})
      clientRef.current = null
    } catch (err) {
      // セッション切れ共通処理が出した案内は、ここでの理由表示に差し替える
      setLoginNotice('')
      if (err instanceof ApiError && err.status === 401) {
        setLoginError('トークンが違います。')
      } else if (err instanceof ApiError && err.status === 0) {
        setLoginError('bridge に接続できませんでした。')
        setConnHelp(true)
      } else if (err instanceof Error && err.message === 'トークンを入力してください') {
        setLoginError(err.message)
      } else {
        setLoginError('bridge に接続できませんでした。')
        setConnHelp(true)
      }
    } finally {
      setLoggingIn(false)
    }
  }

  const handleLogout = () => {
    clientRef.current?.disconnect()
    clientRef.current = null
    clearSavedLogin()
    setToken('')
    setUser('')
    setRole('user')
    setOccupiedBy('')
    setConnected(false)
    setVideoSize(null)
    setStatus('')
    setPerms({})
    setView('devices')
  }

  const connectTo = async (device: string, force = false) => {
    const client = makeClient(device)
    if (!client) return
    client.force = force
    setOccupiedBy('')
    setConnecting(true)
    try {
      await client.connect()
    } catch (e) {
      setStatus('接続失敗: ' + (e as Error).message)
      void checkServerUpdateRef.current()
      // 直前に致命的エラーのバナーが出ている場合はそちらを優先する
      setBanner((prev) =>
        prev ?? {
          kind: 'error',
          title: '接続できませんでした',
          detail:
            'サーバーへの接続に失敗しました。少し待ってから再接続してください。' +
            (apiBase()
              ? '接続先が自己署名証明書のサーバーでは、ブラウザが接続を拒否することがあります。その場合はサーバーの URL を一度ブラウザで開いてから再試行してください。'
              : ''),
          actionLabel: '再接続',
          onAction: () => {
            setBanner(null)
            connectToRef.current(device, force)
          },
        }
      )
    } finally {
      setConnecting(false)
    }
  }
  connectToRef.current = connectTo

  const handleConnect = () => {
    if (!deviceSerial) {
      setView('devices')
      return
    }
    void connectTo(deviceSerial)
  }

  // デバイス一覧から端末を開く: 操作画面へ移って接続する
  const openDevice = (serial: string, force = false) => {
    setDeviceSerial(serial)
    localStorage.setItem('ar_device', serial)
    setView('operate')
    if (!force && clientRef.current?.connected && clientRef.current.device === serial) return
    if (connected || connecting) {
      clientRef.current?.disconnect()
      setConnected(false)
      setVideoSize(null)
    }
    void connectTo(serial, force)
  }

  const handleDisconnect = () => {
    clientRef.current?.disconnect()
    mouseButtons.current = 0
    setConnected(false)
  }

  const handleSendText = (e: React.FormEvent) => {
    e.preventDefault()
    if (!textValue) return
    clientRef.current?.sendText(textValue)
    setTextValue('')
  }

  // ---------- 入力 ----------
  const toDevice = (e: { clientX: number; clientY: number }) => {
    const canvas = canvasRef.current!
    const client = clientRef.current!
    const r = canvas.getBoundingClientRect()
    const x = Math.round(((e.clientX - r.left) / r.width) * client.videoW)
    const y = Math.round(((e.clientY - r.top) / r.height) * client.videoH)
    return [
      Math.max(0, Math.min(client.videoW - 1, x)),
      Math.max(0, Math.min(client.videoH - 1, y)),
    ] as const
  }

  const activePointers = useRef(new Set<number>())

  // ブラウザのボタン番号 → Android のボタン定数。
  // 左=PRIMARY(1) / 中=TERTIARY(4) / 右=SECONDARY(2) / 戻る=BACK(8) / 進む=FORWARD(16)。
  // 公式クライアント (scrcpy) の convert_mouse_buttons と同じ対応。
  const MOUSE_BTN_BIT: Record<number, number> = { 0: 1, 1: 4, 2: 2, 3: 8, 4: 16 }

  const onPointerDown = (e: React.PointerEvent<HTMLCanvasElement>) => {
    const client = clientRef.current
    if (!client || !connected || devViewer) return
    e.currentTarget.setPointerCapture(e.pointerId)
    if (e.pointerType === 'mouse') {
      // マウスは全ボタンを実ボタンとして送る (右・中クリックも含む)。
      // 押したボタンは actionButton に、押下後の全ボタンの状態は buttons に入れる
      // (公式クライアント・サーバー側の ACTION_BUTTON_PRESS 生成条件と同じ形)。
      const bit = MOUSE_BTN_BIT[e.button]
      if (bit === undefined) return
      mouseButtons.current |= bit
      const [x, y] = toDevice(e)
      client.sendTouch(ACT.DOWN, x, y, mouseButtons.current, undefined, null, bit)
      return
    }
    activePointers.current.add(e.pointerId)
    const [x, y] = toDevice(e)
    client.sendTouch(ACT.DOWN, x, y, 0, BigInt(e.pointerId), e.pressure || 1)
  }
  const onPointerMove = (e: React.PointerEvent<HTMLCanvasElement>) => {
    const client = clientRef.current
    if (!client) return
    if (e.pointerType === 'mouse') {
      // ドラッグ中だけ送る。buttons は押下中の全ボタンの状態。
      if (mouseButtons.current === 0) return
      const [x, y] = toDevice(e)
      client.sendTouch(ACT.MOVE, x, y, mouseButtons.current)
      return
    }
    if (!activePointers.current.has(e.pointerId)) return
    const [x, y] = toDevice(e)
    client.sendTouch(ACT.MOVE, x, y, 0, BigInt(e.pointerId), e.pressure || 1)
  }
  const onPointerEnd = (e: React.PointerEvent<HTMLCanvasElement>) => {
    const client = clientRef.current
    if (!client) return
    if (e.pointerType === 'mouse') {
      const bit = MOUSE_BTN_BIT[e.button]
      const [x, y] = toDevice(e)
      if (bit !== undefined && (mouseButtons.current & bit) !== 0) {
        // 離したボタンを actionButton に、離した後の状態を buttons に入れる
        mouseButtons.current &= ~bit
        client.sendTouch(ACT.UP, x, y, mouseButtons.current, undefined, null, bit)
      } else if (e.type === 'pointercancel' && mouseButtons.current !== 0) {
        // どのボタンか分からないキャンセルでは、押下中の全ボタンを離す
        let state = mouseButtons.current
        for (const b of [1, 2, 4, 8, 16]) {
          if (state & b) {
            state &= ~b
            client.sendTouch(ACT.UP, x, y, state, undefined, null, b)
          }
        }
        mouseButtons.current = 0
      }
      return
    }
    if (!activePointers.current.has(e.pointerId)) return
    activePointers.current.delete(e.pointerId)
    const [x, y] = toDevice(e)
    client.sendTouch(ACT.UP, x, y, 0, BigInt(e.pointerId), 0)
  }

  // ホイール (量はパソコン側に合わせ、端数は蓄積)
  useEffect(() => {
    const canvas = canvasRef.current
    if (!canvas) return
    let accX = 0
    let accY = 0
    let sentX = 0
    let sentY = 0
    const toFp = (acc: number, sent: number) =>
      Math.max(-32767, Math.min(32767, Math.round(acc * 2048) - sent))
    const onWheel = (e: WheelEvent) => {
      const client = clientRef.current
      if (!client || !client.connected || client.viewerOnly) return
      e.preventDefault()
      const unit = e.deltaMode === 1 ? 3 : e.deltaMode === 2 ? 0.1 : 100
      const inv = settingsRef.current.invertScroll ? -1 : 1
      accX += (inv * e.deltaX) / unit
      accY += (inv * e.deltaY) / unit
      const fx = toFp(accX, sentX)
      const fy = toFp(accY, sentY)
      if (fx === 0 && fy === 0) return
      sentX += fx
      sentY += fy
      const [x, y] = toDevice(e)
      client.sendScroll(x, y, fx, fy)
    }
    canvas.addEventListener('wheel', onWheel, { passive: false })
    return () => canvas.removeEventListener('wheel', onWheel)
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [token, connected])

  // キーボード入力をそのまま端末へ (操作画面のときだけ)
  useEffect(() => {
    if (!connected || devViewer || view !== 'operate') return
    const isFormTarget = (e: KeyboardEvent) => {
      const t = e.target as HTMLElement
      return t.tagName === 'INPUT' || t.tagName === 'TEXTAREA' || t.tagName === 'SELECT'
    }
    // 修飾キーを Android の metastate へ (SHIFT_ON|LEFT=0x41, CTRL_ON|LEFT=0x3000, ALT_ON|LEFT=0x12)
    const metaOf = (e: KeyboardEvent, shift: boolean) =>
      (e.shiftKey || shift ? 0x41 : 0) | (e.ctrlKey ? 0x3000 : 0) | (e.altKey ? 0x12 : 0)
    const down = (e: KeyboardEvent) => {
      const client = clientRef.current
      if (!client || isFormTarget(e)) return
      if (e.key === 'Escape') {
        client.back()
        e.preventDefault()
        return
      }
      const k = keyEventFor(e.key)
      if (k !== undefined) {
        client.sendKey(ACT.DOWN, k.code, metaOf(e, k.shift))
        e.preventDefault()
      }
    }
    const up = (e: KeyboardEvent) => {
      const client = clientRef.current
      if (!client || isFormTarget(e)) return
      const k = keyEventFor(e.key)
      if (k !== undefined) client.sendKey(ACT.UP, k.code, metaOf(e, k.shift))
    }
    window.addEventListener('keydown', down)
    window.addEventListener('keyup', up)
    return () => {
      window.removeEventListener('keydown', down)
      window.removeEventListener('keyup', up)
    }
  }, [connected, devViewer, view])

  // ---------- ログイン画面 ----------
  if (!token) {
    return (
      <div className="flex h-dvh items-center justify-center p-4">
        <Card className="w-full max-w-sm">
          <CardHeader className="text-center">
            <div className="mx-auto mb-2 flex size-12 items-center justify-center rounded-full bg-primary/10">
              <Smartphone className="size-6" />
            </div>
            <CardTitle className="text-xl">android-remote</CardTitle>
            <CardDescription>
              {loginMode === 'direct'
                ? 'relay を介さず、bridge に直接つなぎます'
                : STANDALONE
                  ? '接続先の relay サーバーとアカウントを入力してください'
                  : '家の Android 端末にブラウザから接続します'}
            </CardDescription>
          </CardHeader>
          <CardContent>
            {loginNotice && (
              <p className="mb-4 rounded-md border border-amber-500/50 bg-amber-500/10 px-3 py-2 text-sm">
                {loginNotice}
              </p>
            )}
            <div className="mb-4 grid grid-cols-2 gap-2" role="tablist" aria-label="接続方法">
              <Button
                type="button"
                variant={loginMode === 'relay' ? 'default' : 'outline'}
                onClick={() => { setLoginMode('relay'); setLoginError(''); setConnHelp(false) }}
              >
                relay 経由
              </Button>
              <Button
                type="button"
                variant={loginMode === 'direct' ? 'default' : 'outline'}
                onClick={() => { setLoginMode('direct'); setLoginError(''); setConnHelp(false) }}
              >
                bridge 直接
              </Button>
            </div>
            {loginMode === 'direct' ? (
            <form onSubmit={handleDirectLogin} className="flex flex-col gap-4">
              <div className="flex flex-col gap-2">
                <Label htmlFor="bridge">bridge のアドレス</Label>
                <Input
                  id="bridge"
                  value={bridge}
                  onChange={(e) => setBridge(e.target.value)}
                  placeholder="例: 192.168.1.10:8088 / https://xxxx.trycloudflare.com"
                  autoComplete="url"
                  inputMode="url"
                  autoFocus
                />
                <p className="text-xs text-muted-foreground">
                  ポートを省略すると 8088 になります。bridge が配信するページ
                  (http://アドレス) から開いている場合は、空欄でも構いません。
                  トークンは保存されません (アドレスだけ次回用に保持します)。
                </p>
              </div>
              <div className="flex flex-col gap-2">
                <Label htmlFor="token">トークン</Label>
                <Input
                  id="token"
                  type="password"
                  value={directToken}
                  onChange={(e) => setDirectToken(e.target.value)}
                  autoComplete="off"
                  placeholder="bridge の BRIDGE_DIRECT_TOKEN"
                />
              </div>
              {loginError && (
                <p className="text-sm text-destructive">{loginError}</p>
              )}
              {connHelp && (
                <div className="flex flex-col gap-2 rounded-md border border-border bg-muted/40 px-3 py-2 text-sm">
                  <p className="font-medium">接続できないときの確認</p>
                  <ul className="list-disc pl-5 text-muted-foreground [&>li]:mt-1">
                    <li>bridge が起動していて、Web ゲートウェイ (BRIDGE_WEB_PORT) が有効かを確認してください。</li>
                    <li>
                      LAN 内で使う場合は、bridge が配信するページ
                      (http://bridgeのアドレス) を開いて、そこから直接モードで
                      つなぐのが確実です。この公開ページ (https) からは、
                      LAN 内の平文 (http) の bridge へはブラウザの仕様
                      (mixed content) で接続できません。
                    </li>
                    <li>
                      外のネットワークからは、cloudflared 等のトンネルで
                      bridge を https 化した URL
                      (https://xxxx.trycloudflare.com のようなアドレス) を
                      直接モードのアドレスに入力すると接続できます。
                      その場合はトンネルが起動していることと、URL が
                      最新であることを確認してください。
                    </li>
                  </ul>
                </div>
              )}
              <Button type="submit" className="w-full" disabled={loggingIn}>
                {loggingIn ? <Loader2 className="animate-spin" /> : <LogIn />}
                接続
              </Button>
            </form>
            ) : (
            <form onSubmit={handleLogin} className="flex flex-col gap-4">
              <div className="flex flex-col gap-2">
                <Label htmlFor="server">サーバー</Label>
                <Input
                  id="server"
                  value={server}
                  onChange={(e) => setServer(e.target.value)}
                  placeholder={
                    STANDALONE
                      ? '例: 203.0.113.10 / relay.example.com:8444'
                      : '空欄ならこのページのサーバー'
                  }
                  autoComplete="url"
                  inputMode="url"
                  autoFocus={STANDALONE}
                />
                <p className="text-xs text-muted-foreground">
                  ポートを省略すると 8444 になります。パスワードは保存されません
                  (サーバーのアドレスだけ次回用に保持します)。
                </p>
              </div>
              <div className="flex flex-col gap-2">
                <Label htmlFor="user">ユーザー名</Label>
                <Input
                  id="user"
                  value={username}
                  onChange={(e) => setUsername(e.target.value)}
                  autoComplete="username"
                  autoFocus={!STANDALONE}
                />
              </div>
              <div className="flex flex-col gap-2">
                <Label htmlFor="pass">パスワード</Label>
                <Input
                  id="pass"
                  type="password"
                  value={password}
                  onChange={(e) => setPassword(e.target.value)}
                  autoComplete="current-password"
                />
              </div>
              {loginError && (
                <p className="text-sm text-destructive">{loginError}</p>
              )}
              {connHelp && (
                <div className="flex flex-col gap-2 rounded-md border border-border bg-muted/40 px-3 py-2 text-sm">
                  <p className="font-medium">接続できないときの確認</p>
                  <ul className="list-disc pl-5 text-muted-foreground [&>li]:mt-1">
                    <li>サーバーのアドレスとポート、サーバーが起動しているかを確認してください。</li>
                    <li>
                      サーバーが自己署名証明書の場合は、ブラウザが接続を拒否します。
                      サーバーの URL (https://アドレス:8444/) を別のタブで一度開き、
                      証明書の警告画面で「詳細設定」からアクセスを進めてから、
                      この画面に戻ってログインし直すと接続できることがあります。
                    </li>
                    <li>
                      サーバーが平文 (http) の場合は、このページ (https) からは
                      ブラウザの仕様で接続できません。公開クライアントから使うには、
                      relay にドメインと有効な証明書が必要です
                      (リポジトリのセルフホストガイド参照)。
                      自己署名のままでも、サーバー自身が配信する画面
                      (https://アドレス:8444/) からは利用できます。
                    </li>
                  </ul>
                </div>
              )}
              <Button type="submit" className="w-full" disabled={loggingIn}>
                {loggingIn ? <Loader2 className="animate-spin" /> : <LogIn />}
                ログイン
              </Button>
            </form>
            )}
          </CardContent>
        </Card>
      </div>
    )
  }

  // ---------- 操作画面 ----------
  const effW = videoSize?.w ?? 360
  const effH = videoSize?.h ?? 640
  const scale =
    stageSize.w > 0 && stageSize.h > 0
      ? Math.min(stageSize.w / effW, stageSize.h / effH)
      : 0
  const canvasStyle: React.CSSProperties =
    scale > 0
      ? {
          width: Math.max(1, Math.floor(effW * scale)),
          height: Math.max(1, Math.floor(effH * scale)),
          maxWidth: '100%',
          maxHeight: '100%',
        }
      : { width: 360, height: 640, maxWidth: '100%', maxHeight: '100%' }

  const client = () => clientRef.current
  const act = (fn: () => void) => () => {
    fn()
    setMenuOpen(false)
  }

  const renderOperateMenu = (suffix: string) => (
    <div className="flex h-full flex-col gap-1 overflow-y-auto p-3">
      <div className="flex flex-wrap items-center gap-2 px-2 py-2">
        <Badge variant={connected ? 'default' : 'secondary'}>
          <span
            className={
              'size-1.5 rounded-full ' +
              (connected ? 'bg-green-400' : 'bg-zinc-500')
            }
          />
          {connected ? '接続中' : '未接続'}
        </Badge>
        {videoSize && (
          <Badge variant="outline">
            {videoSize.w}×{videoSize.h}
          </Badge>
        )}
        {devViewer && (
          <Badge variant="outline">
            <Eye className="size-3" />
            閲覧のみ
          </Badge>
        )}
      </div>

      {connected ? (
        <Button variant="destructive" onClick={act(handleDisconnect)}>
          <Unplug />
          切断する
        </Button>
      ) : (
        <Button onClick={act(handleConnect)} disabled={connecting}>
          {connecting ? <Loader2 className="animate-spin" /> : <PlugZap />}
          端末に接続
        </Button>
      )}
      {status && (
        <p className="px-2 pt-1 text-xs text-muted-foreground">{status}</p>
      )}
      {occupiedBy && !connected && (
        <div className="px-2 pt-1">
          <p className="text-xs text-destructive">
            {occupiedBy} さんがこの端末を使用中です。同時には接続できません。
          </p>
          {isAdmin && (
            <Button
              variant="destructive"
              size="sm"
              className="mt-2 w-full"
              onClick={act(() => void connectTo(deviceSerial, true))}
            >
              <Ban />
              割り込んで接続 (管理者)
            </Button>
          )}
        </div>
      )}

      <Separator className="my-2" />
      <p className="px-2 pt-1 pb-1.5 text-xs font-medium text-muted-foreground">
        接続中の端末
      </p>
      <p className="px-2 pb-1.5 text-sm">
        {currentDevice
          ? `${currentDevice.model} (…${currentDevice.serial.slice(-4)})`
          : '未選択'}
      </p>
      <Button
        variant="ghost"
        className="h-11 justify-start md:h-9"
        onClick={act(() => setView('devices'))}
      >
        <LayoutGrid />
        デバイス一覧へ戻る
      </Button>

      {!devViewer && (
        <>
          <Separator className="my-2" />
          <p className="px-2 pt-1 pb-1.5 text-xs font-medium text-muted-foreground">
            操作
          </p>
          <Button
            variant="ghost"
            className="h-11 justify-start md:h-9"
            disabled={!connected}
            onClick={act(() => client()?.back())}
          >
            <Undo2 />
            戻る
          </Button>
          <Button
            variant="ghost"
            className="h-11 justify-start md:h-9"
            disabled={!connected}
            onClick={act(() => client()?.home())}
          >
            <Home />
            ホーム
          </Button>
          <Button
            variant="ghost"
            className="h-11 justify-start md:h-9"
            disabled={!connected}
            onClick={act(() => client()?.power())}
          >
            <Power />
            電源
          </Button>
          <Button
            variant={showTextRow ? 'secondary' : 'ghost'}
            className="h-11 justify-start md:h-9"
            disabled={!connected}
            onClick={act(() => setShowTextRow((s) => !s))}
          >
            <Keyboard />
            文字入力
          </Button>
          <Button
            variant="ghost"
            className="h-11 justify-start md:h-9"
            disabled={!connected}
            onClick={act(() => client()?.zenhan())}
          >
            <ArrowRightLeft />
            半角/全角
          </Button>
          <div className="flex items-center justify-between px-2 py-2">
            <Label htmlFor={`dispPower-${suffix}`} className="cursor-pointer">
              {displayOn ? (
                <Monitor className="size-4" />
              ) : (
                <MonitorOff className="size-4" />
              )}
              端末画面
            </Label>
            <Switch
              id={`dispPower-${suffix}`}
              checked={displayOn}
              disabled={!connected}
              onCheckedChange={(on) => client()?.setDisplayPower(on)}
            />
          </div>
        </>
      )}
      {devViewer && (
        <p className="px-2 pt-3 text-xs text-muted-foreground">
          あなたの権限は「閲覧のみ」です。映像を見ることはできますが、
          タッチやキーなどの操作はできません。
        </p>
      )}
    </div>
  )

  const navBtn = (v: View, icon: React.ReactNode, label: string) => (
    <Button
      variant={view === v ? 'secondary' : 'ghost'}
      size="sm"
      className="h-9"
      onClick={() => setView(v)}
    >
      {icon}
      <span className="max-sm:hidden">{label}</span>
    </Button>
  )

  return (
    <div className="flex h-dvh flex-col pb-[env(safe-area-inset-bottom)]">
      {/* 共通ヘッダー: 画面切り替え */}
      <header className="flex flex-none items-center gap-2 border-b bg-card/40 px-3 py-2">
        <div className="flex items-center gap-2">
          <Smartphone className="size-5" />
          <span className="font-semibold max-lg:hidden">android-remote</span>
        </div>
        <nav className="mx-auto flex items-center gap-1">
          {navBtn('devices', <LayoutGrid />, 'デバイス')}
          {navBtn('operate', <Monitor />, '操作')}
          {navBtn('settings', <SettingsIcon />, '設定')}
          {isAdmin && navBtn('admin', <Users />, 'ユーザー管理')}
        </nav>
        <div className="flex items-center gap-2">
          <span className="min-w-0 max-w-32 truncate text-sm text-muted-foreground max-sm:hidden">
            {user}
          </span>
          <Badge variant="outline">{ROLE_LABEL[role]}</Badge>
          <Button
            variant="ghost"
            size="icon"
            className="size-9"
            onClick={handleLogout}
            aria-label="ログアウト"
          >
            <LogOut className="size-4" />
          </Button>
        </div>
      </header>

      {/* 案内バナー: 致命的エラーとサーバー更新を目立つ形で知らせる */}
      {banner && (
        <Alert
          variant={banner.kind === 'update' ? 'default' : 'destructive'}
          className={
            'flex flex-none items-start gap-3 rounded-none border-x-0 border-t-0 px-4 py-3 ' +
            (banner.kind === 'update'
              ? 'border-amber-500/50 bg-amber-500/10'
              : 'border-destructive/50 bg-destructive/10')
          }
        >
          {banner.kind === 'update' ? (
            <Info className="mt-0.5 size-5 shrink-0" />
          ) : (
            <Ban className="mt-0.5 size-5 shrink-0 text-destructive" />
          )}
          <div className="min-w-0 flex-1">
            <AlertTitle>{banner.title}</AlertTitle>
            {banner.detail && (
              <AlertDescription>{banner.detail}</AlertDescription>
            )}
          </div>
          {banner.actionLabel && banner.onAction && (
            <Button size="sm" className="shrink-0" onClick={banner.onAction}>
              <RefreshCw />
              {banner.actionLabel}
            </Button>
          )}
          <Button
            variant="ghost"
            size="icon"
            className="size-8 shrink-0"
            onClick={() => setBanner(null)}
            aria-label="案内を閉じる"
          >
            <X className="size-4" />
          </Button>
        </Alert>
      )}

      {/* 操作画面 (接続を保つため常にマウントし、非表示で切り替える) */}
      <div className={view === 'operate' ? 'flex min-h-0 flex-1' : 'hidden'}>
        <aside className="hidden w-64 flex-none border-r bg-card/40 md:block">
          {renderOperateMenu('side')}
        </aside>

        <Sheet open={menuOpen} onOpenChange={setMenuOpen}>
          <SheetContent side="left" className="w-72 p-0">
            <SheetTitle className="sr-only">メニュー</SheetTitle>
            {renderOperateMenu('drawer')}
          </SheetContent>
        </Sheet>

        <div className="flex min-w-0 flex-1 flex-col">
          <div className="flex flex-none items-center gap-2 px-3 py-2 md:hidden">
            <Button
              variant="ghost"
              size="icon"
              className="size-10"
              onClick={() => setMenuOpen(true)}
              aria-label="メニューを開く"
            >
              <Menu className="size-5" />
            </Button>
            <Badge variant={connected ? 'default' : 'secondary'}>
              <span
                className={
                  'size-1.5 rounded-full ' +
                  (connected ? 'bg-green-400' : 'bg-zinc-500')
                }
              />
              {connected ? '接続中' : '未接続'}
            </Badge>
            {!connected && (
              <Button
                size="sm"
                className="ml-auto h-10"
                onClick={handleConnect}
                disabled={connecting}
              >
                {connecting ? <Loader2 className="animate-spin" /> : <PlugZap />}
                接続
              </Button>
            )}
            {connected && (
              <Button
                size="sm"
                variant="destructive"
                className="ml-auto h-10"
                onClick={handleDisconnect}
              >
                <Unplug />
                切断
              </Button>
            )}
          </div>

          {showTextRow && !devViewer && (
            <form
              onSubmit={handleSendText}
              className="flex flex-none items-center gap-2 border-b px-3 py-2 sm:px-4"
            >
              <Input
                value={textValue}
                onChange={(e) => setTextValue(e.target.value)}
                placeholder="端末に入力するテキスト (日本語OK)"
                className="max-sm:h-10"
                autoComplete="off"
              />
              <Button
                type="submit"
                size="sm"
                className="shrink-0 max-sm:h-10"
                disabled={!connected || !textValue}
              >
                <Send />
                送信
              </Button>
            </form>
          )}

          <div
            ref={stageRef}
            className="relative flex min-h-0 flex-1 items-center justify-center bg-black/40 p-2 sm:p-3"
            onContextMenu={(e) => e.preventDefault()}
          >
            <canvas
              ref={canvasRef}
              width={360}
              height={640}
              style={canvasStyle}
              className="touch-none select-none rounded-lg bg-black shadow-2xl ring-1 ring-white/15"
              onPointerDown={onPointerDown}
              onPointerMove={onPointerMove}
              onPointerUp={onPointerEnd}
              onPointerCancel={onPointerEnd}
              onContextMenu={(e) => e.preventDefault()}
            />
            {!videoSize && (
              <div className="pointer-events-none absolute inset-0 flex flex-col items-center justify-center gap-2 p-6 text-center text-sm text-muted-foreground">
                <Smartphone className="size-8 opacity-50" />
                <p>
                  {status ||
                    (connected
                      ? '映像を待っています…'
                      : 'メニューの「端末に接続」から始めてください')}
                </p>
              </div>
            )}
          </div>

          <footer className="flex-none px-4 py-2 text-center text-xs text-muted-foreground max-md:hidden">
            {devViewer
              ? '閲覧のみ: 映像の表示だけできます'
              : 'クリック / ドラッグ：タッチ · 右クリック：そのまま端末へ · Esc：戻る · キー入力：そのまま端末へ · ホイール：スクロール'}
          </footer>
        </div>
      </div>

      {/* デバイス一覧画面 (ログイン直後の入口) */}
      {view === 'devices' && (
        <DevicesView
          token={token}
          user={user}
          isAdminUser={isAdmin}
          permFor={permFor}
          devices={devices}
          devicesLoading={devicesLoading}
          onRefresh={() => void refreshDevices()}
          connectedSerial={connected ? deviceSerial : ''}
          onOpen={(s) => openDevice(s)}
          onOpenForce={(s) => openDevice(s, true)}
        />
      )}

      {/* 設定画面 */}
      {view === 'settings' && (
        <SettingsView
          settings={settings}
          onChange={setSettings}
          token={token}
          user={user}
          role={role}
          connected={connected}
          direct={isDirectMode()}
          onReconnect={() => {
            if (deviceSerial) void connectTo(deviceSerial)
          }}
          onLogout={handleLogout}
        />
      )}

      {/* ユーザー管理画面 (管理者のみ) */}
      {view === 'admin' && isAdmin && (
        <AdminView token={token} user={user} devices={devices} />
      )}
    </div>
  )
}

// ---------- 設定画面 ----------
function SettingsView(props: {
  settings: AppSettings
  onChange: (s: AppSettings) => void
  token: string
  user: string
  role: Role
  connected: boolean
  direct?: boolean
  onReconnect: () => void
  onLogout: () => void
}) {
  const { settings, onChange } = props
  const [curPw, setCurPw] = useState('')
  const [newPw, setNewPw] = useState('')
  const [newPw2, setNewPw2] = useState('')
  const [pwMsg, setPwMsg] = useState('')
  const [pwBusy, setPwBusy] = useState(false)

  const set = (patch: Partial<AppSettings>) => onChange({ ...settings, ...patch })

  const handleChangePw = async (e: React.FormEvent) => {
    e.preventDefault()
    setPwMsg('')
    if (newPw.length < 8) {
      setPwMsg('新しいパスワードは8文字以上にしてください')
      return
    }
    if (newPw !== newPw2) {
      setPwMsg('新しいパスワードが一致しません')
      return
    }
    setPwBusy(true)
    try {
      await changeMyPassword(props.token, curPw, newPw)
      setCurPw('')
      setNewPw('')
      setNewPw2('')
      setPwMsg('パスワードを変更しました')
    } catch (err) {
      setPwMsg('変更失敗: ' + (err as Error).message)
    } finally {
      setPwBusy(false)
    }
  }

  return (
    <div className="min-h-0 flex-1 overflow-y-auto">
      <div className="mx-auto flex max-w-2xl flex-col gap-4 p-4">
        <Card>
          <CardHeader>
            <CardTitle className="flex items-center gap-2 text-base">
              <Gauge className="size-4" />
              画質
            </CardTitle>
            <CardDescription>
              次に接続したときから適用されます。回線が細いときは下げると安定します。
            </CardDescription>
          </CardHeader>
          <CardContent className="flex flex-col gap-4">
            <div className="flex items-center justify-between gap-4">
              <Label htmlFor="set-br">ビットレート</Label>
              <Select
                value={String(settings.br)}
                onValueChange={(v) => set({ br: Number(v) })}
              >
                <SelectTrigger id="set-br" className="w-44">
                  <SelectValue />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem value="0">サーバー既定</SelectItem>
                  <SelectItem value="2000000">2 Mbps (軽い)</SelectItem>
                  <SelectItem value="4000000">4 Mbps</SelectItem>
                  <SelectItem value="8000000">8 Mbps</SelectItem>
                  <SelectItem value="12000000">12 Mbps</SelectItem>
                  <SelectItem value="16000000">16 Mbps</SelectItem>
                  <SelectItem value="24000000">24 Mbps (最高)</SelectItem>
                </SelectContent>
              </Select>
            </div>
            <div className="flex items-center justify-between gap-4">
              <Label htmlFor="set-ms">最大解像度 (長辺)</Label>
              <Select
                value={String(settings.ms)}
                onValueChange={(v) => set({ ms: Number(v) })}
              >
                <SelectTrigger id="set-ms" className="w-44">
                  <SelectValue />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem value="0">サーバー既定</SelectItem>
                  <SelectItem value="720">720 px</SelectItem>
                  <SelectItem value="1080">1080 px</SelectItem>
                  <SelectItem value="1280">1280 px</SelectItem>
                  <SelectItem value="1440">1440 px</SelectItem>
                  <SelectItem value="1920">1920 px</SelectItem>
                </SelectContent>
              </Select>
            </div>
            {props.connected && (
              <Button variant="outline" onClick={props.onReconnect}>
                <RefreshCw />
                再接続して今すぐ適用
              </Button>
            )}
          </CardContent>
        </Card>

        <Card>
          <CardHeader>
            <CardTitle className="flex items-center gap-2 text-base">
              <SettingsIcon className="size-4" />
              操作
            </CardTitle>
          </CardHeader>
          <CardContent className="flex flex-col gap-2">
            <div className="flex items-center justify-between py-1.5">
              <Label htmlFor="set-inv" className="cursor-pointer">
                スクロール方向を反転
              </Label>
              <Switch
                id="set-inv"
                checked={settings.invertScroll}
                onCheckedChange={(v) => set({ invertScroll: v })}
              />
            </div>
            <div className="flex items-center justify-between py-1.5">
              <Label htmlFor="set-off" className="cursor-pointer">
                接続時に端末の画面を自動で消す
              </Label>
              <Switch
                id="set-off"
                checked={settings.autoOff}
                onCheckedChange={(v) => set({ autoOff: v })}
              />
            </div>
            <p className="text-xs text-muted-foreground">
              端末の画面を消しても映像の配信は続きます (電池とプライバシー対策)。
            </p>
          </CardContent>
        </Card>

        <Card>
          <CardHeader>
            <CardTitle className="flex items-center gap-2 text-base">
              <KeyRound className="size-4" />
              アカウント
            </CardTitle>
            <CardDescription>
              {props.direct
                ? 'bridge 直接モード (トークン認証) で接続中'
                : `${props.user} さん · 権限: ${ROLE_LABEL[props.role]}`}
            </CardDescription>
          </CardHeader>
          <CardContent className="flex flex-col gap-4">
            {!props.direct && (
            <form onSubmit={handleChangePw} className="flex flex-col gap-3">
              <div className="flex flex-col gap-1.5">
                <Label htmlFor="pw-cur">現在のパスワード</Label>
                <Input
                  id="pw-cur"
                  type="password"
                  value={curPw}
                  onChange={(e) => setCurPw(e.target.value)}
                  autoComplete="current-password"
                />
              </div>
              <div className="flex flex-col gap-1.5">
                <Label htmlFor="pw-new">新しいパスワード (8文字以上)</Label>
                <Input
                  id="pw-new"
                  type="password"
                  value={newPw}
                  onChange={(e) => setNewPw(e.target.value)}
                  autoComplete="new-password"
                />
              </div>
              <div className="flex flex-col gap-1.5">
                <Label htmlFor="pw-new2">新しいパスワード (確認)</Label>
                <Input
                  id="pw-new2"
                  type="password"
                  value={newPw2}
                  onChange={(e) => setNewPw2(e.target.value)}
                  autoComplete="new-password"
                />
              </div>
              {pwMsg && <p className="text-sm text-muted-foreground">{pwMsg}</p>}
              <Button type="submit" disabled={pwBusy || !curPw || !newPw}>
                {pwBusy ? <Loader2 className="animate-spin" /> : <KeyRound />}
                パスワードを変更
              </Button>
            </form>
            )}
            <Separator />
            <Button variant="outline" onClick={props.onLogout}>
              <LogOut />
              ログアウト
            </Button>
          </CardContent>
        </Card>
      </div>
    </div>
  )
}

// ---------- ユーザー管理画面 (管理者) ----------
function AdminView(props: { token: string; user: string; devices: DeviceInfo[] }) {
  const { token } = props
  const [users, setUsers] = useState<{ name: string; role: Role }[]>([])
  const [permsMap, setPermsMap] = useState<Record<string, Record<string, string>>>({})
  const [locks, setLocks] = useState<LockInfo[]>([])
  const [msg, setMsg] = useState('')
  const [newUser, setNewUser] = useState('')
  const [newPass, setNewPass] = useState('')
  const [newRole, setNewRole] = useState<'user' | 'viewer'>('user')
  const [resetTarget, setResetTarget] = useState('')
  const [resetPass, setResetPass] = useState('')
  const [confirmDelete, setConfirmDelete] = useState('')
  const [transferTo, setTransferTo] = useState<Record<string, string>>({})

  const refresh = async () => {
    try {
      const [u, s] = await Promise.all([fetchUsers(token), fetchSessionStatus(token)])
      setUsers(
        (u.users || []).map((name) => ({ name, role: (u.roles?.[name] || 'user') as Role }))
      )
      setPermsMap(u.devicePerms || {})
      setLocks(s.locks || [])
    } catch {
      /* ignore */
    }
  }

  useEffect(() => {
    void refresh()
    const id = setInterval(() => void refresh(), 10000)
    return () => clearInterval(id)
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [token])

  const deviceName = (serial: string) => {
    const d = props.devices.find((x) => x.serial === serial)
    return d ? `${d.model} (…${serial.slice(-4)})` : serial === '-' ? '(自動選択)' : `…${serial.slice(-6)}`
  }

  const handleCreate = async (e: React.FormEvent) => {
    e.preventDefault()
    setMsg('')
    try {
      const r = await upsertUser(token, {
        username: newUser.trim(),
        password: newPass,
        role: newRole,
      })
      setUsers(r.users.map((name) => ({ name, role: (r.roles?.[name] || 'user') as Role })))
      setMsg(`ユーザー「${newUser.trim()}」を作成しました`)
      setNewUser('')
      setNewPass('')
      setNewRole('user')
    } catch (err) {
      setMsg('作成失敗: ' + (err as Error).message)
    }
  }

  const handleRole = async (name: string, role: 'user' | 'viewer') => {
    setMsg('')
    try {
      const r = await upsertUser(token, { username: name, role })
      setUsers(r.users.map((n) => ({ name: n, role: (r.roles?.[n] || 'user') as Role })))
      setMsg(`「${name}」の権限を ${role === 'viewer' ? '閲覧のみ' : '利用者'} に変更しました`)
    } catch (err) {
      setMsg('権限変更失敗: ' + (err as Error).message)
    }
  }

  const handleDevicePerm = async (name: string, serial: string, perm: string) => {
    setMsg('')
    try {
      const r = await upsertUser(token, { username: name, devicePerms: { [serial]: perm } })
      setPermsMap(r.devicePerms || {})
      const label = perm === 'operator' ? '操作可' : perm === 'viewer' ? '閲覧のみ' : 'なし'
      setMsg(`「${name}」の端末許可を「${label}」にしました`)
    } catch (err) {
      setMsg('端末許可の変更失敗: ' + (err as Error).message)
    }
  }

  const handleReset = async (name: string) => {
    setMsg('')
    try {
      await upsertUser(token, { username: name, password: resetPass })
      setMsg(`「${name}」のパスワードをリセットしました`)
      setResetTarget('')
      setResetPass('')
    } catch (err) {
      setMsg('リセット失敗: ' + (err as Error).message)
    }
  }

  const handleDelete = async (name: string) => {
    if (confirmDelete !== name) {
      setConfirmDelete(name)
      setMsg(`もう一度押すと「${name}」を削除します`)
      return
    }
    setMsg('')
    setConfirmDelete('')
    try {
      const r = await deleteUser(token, name)
      setUsers((r.users || []).map((n) => ({ name: n, role: 'user' as Role })))
      void refresh()
      setMsg(`ユーザー「${name}」を削除しました`)
    } catch (err) {
      setMsg('削除失敗: ' + (err as Error).message)
    }
  }

  const handleKick = async (device: string) => {
    setMsg('')
    try {
      const r = await kickSession(token, device)
      setLocks(r.locks || [])
      setMsg(r.kicked ? `${r.kicked} さんの接続を切りました` : 'その端末は使われていませんでした')
      void refresh()
    } catch (err) {
      setMsg('切断失敗: ' + (err as Error).message)
    }
  }

  const handleTransfer = async (device: string) => {
    const to = transferTo[device]
    if (!to) {
      setMsg('移譲先のユーザーを選んでください')
      return
    }
    setMsg('')
    try {
      const r = await transferSession(token, device, to)
      setLocks(r.locks || [])
      setMsg(`利用権を ${to} さんへ移しました (10分以内に接続してください)`)
      void refresh()
    } catch (err) {
      setMsg('移譲失敗: ' + (err as Error).message)
    }
  }

  return (
    <div className="min-h-0 flex-1 overflow-y-auto">
      <div className="mx-auto flex max-w-2xl flex-col gap-4 p-4">
        {msg && (
          <p className="rounded-md border bg-card/60 px-3 py-2 text-sm text-muted-foreground">
            {msg}
          </p>
        )}

        <Card>
          <CardHeader>
            <CardTitle className="flex items-center gap-2 text-base">
              <Smartphone className="size-4" />
              利用状況
            </CardTitle>
            <CardDescription>
              端末は同時に1人だけが使えます。管理者は切断と移譲ができます。
            </CardDescription>
          </CardHeader>
          <CardContent className="flex flex-col gap-3">
            {locks.length === 0 && (
              <p className="text-sm text-muted-foreground">今は誰も使っていません</p>
            )}
            {locks.map((lk) => (
              <div key={lk.device} className="flex flex-col gap-2 rounded-md border p-3">
                <p className="text-sm">
                  {deviceName(lk.device)}
                  {lk.owner ? (
                    <span className="ml-2 font-medium">{lk.owner} さんが使用中</span>
                  ) : (
                    <span className="ml-2 text-muted-foreground">
                      {lk.grant} さんへ移譲済み (予約中)
                    </span>
                  )}
                </p>
                {lk.owner && lk.owner !== props.user && (
                  <div className="flex flex-wrap items-center gap-1.5">
                    <Button
                      variant="outline"
                      size="sm"
                      className="h-8"
                      onClick={() => void handleKick(lk.device)}
                    >
                      <Ban />
                      切断
                    </Button>
                    <Select
                      value={transferTo[lk.device] || ''}
                      onValueChange={(v) =>
                        setTransferTo((m) => ({ ...m, [lk.device]: v }))
                      }
                    >
                      <SelectTrigger
                        size="sm"
                        className="min-w-0 flex-1 text-xs"
                        aria-label="移譲先ユーザー"
                      >
                        <SelectValue placeholder="移譲先…" />
                      </SelectTrigger>
                      <SelectContent>
                        {users
                          .filter((u) => u.name !== lk.owner)
                          .map((u) => (
                            <SelectItem key={u.name} value={u.name}>
                              {u.name}
                            </SelectItem>
                          ))}
                      </SelectContent>
                    </Select>
                    <Button
                      variant="outline"
                      size="sm"
                      className="h-8"
                      onClick={() => void handleTransfer(lk.device)}
                    >
                      <ArrowRightLeft />
                      移譲
                    </Button>
                  </div>
                )}
              </div>
            ))}
          </CardContent>
        </Card>

        <Card>
          <CardHeader>
            <CardTitle className="flex items-center gap-2 text-base">
              <Shield className="size-4" />
              ユーザー
            </CardTitle>
            <CardDescription>
              権限は「利用者 (操作できます)」と「閲覧のみ (映像だけ)」の2段階です。
            </CardDescription>
          </CardHeader>
          <CardContent className="flex flex-col gap-2">
            {users.map((u) => (
              <div key={u.name} className="flex flex-col gap-2 rounded-md border p-3">
                <div className="flex flex-wrap items-center gap-2">
                  <span className="min-w-0 flex-1 truncate text-sm font-medium">
                    {u.name}
                    {u.name === props.user && (
                      <span className="ml-1.5 text-xs text-muted-foreground">(自分)</span>
                    )}
                  </span>
                  <Badge variant={u.role === 'viewer' ? 'outline' : 'secondary'}>
                    {ROLE_LABEL[u.role]}
                  </Badge>
                  {u.name !== props.user && (
                    <>
                      <Select
                        value={u.role === 'viewer' ? 'viewer' : 'user'}
                        onValueChange={(v) =>
                          void handleRole(u.name, v as 'user' | 'viewer')
                        }
                      >
                        <SelectTrigger
                          size="sm"
                          className="text-xs"
                          aria-label={`${u.name} の権限`}
                        >
                          <SelectValue />
                        </SelectTrigger>
                        <SelectContent>
                          <SelectItem value="user">利用者</SelectItem>
                          <SelectItem value="viewer">閲覧のみ</SelectItem>
                        </SelectContent>
                      </Select>
                      <Button
                        variant="outline"
                        size="sm"
                        className="h-8"
                        onClick={() => {
                          setResetTarget(resetTarget === u.name ? '' : u.name)
                          setResetPass('')
                        }}
                      >
                        <KeyRound />
                        パスワード
                      </Button>
                      <Button
                        variant={confirmDelete === u.name ? 'destructive' : 'ghost'}
                        size="sm"
                        className="h-8 text-destructive"
                        onClick={() => void handleDelete(u.name)}
                      >
                        <Trash2 />
                        {confirmDelete === u.name ? '本当に削除' : '削除'}
                      </Button>
                    </>
                  )}
                </div>
                {u.name !== props.user && props.devices.length > 0 && (
                  <div className="flex flex-col gap-1 border-t pt-2">
                    <p className="text-xs text-muted-foreground">端末ごとの許可</p>
                    {props.devices.map((d) => (
                      <div key={d.serial} className="flex items-center gap-2">
                        <span className="min-w-0 flex-1 truncate text-xs">
                          {d.model}
                          <span className="ml-1 text-muted-foreground">
                            …{d.serial.slice(-4)}
                          </span>
                        </span>
                        <Select
                          value={permsMap[u.name]?.[d.serial] || 'none'}
                          onValueChange={(v) =>
                            void handleDevicePerm(u.name, d.serial, v)
                          }
                        >
                          <SelectTrigger
                            size="sm"
                            className="text-xs"
                            aria-label={`${u.name} の ${d.model} への許可`}
                          >
                            <SelectValue />
                          </SelectTrigger>
                          <SelectContent>
                            <SelectItem value="none">なし (開けない)</SelectItem>
                            <SelectItem value="viewer">閲覧のみ</SelectItem>
                            <SelectItem value="operator">操作可</SelectItem>
                          </SelectContent>
                        </Select>
                      </div>
                    ))}
                  </div>
                )}
                {resetTarget === u.name && (
                  <form
                    className="flex items-center gap-1.5"
                    onSubmit={(e) => {
                      e.preventDefault()
                      void handleReset(u.name)
                    }}
                  >
                    <Input
                      type="password"
                      value={resetPass}
                      onChange={(e) => setResetPass(e.target.value)}
                      placeholder="新しいパスワード (8文字以上)"
                      className="h-8"
                      autoComplete="new-password"
                      autoFocus
                    />
                    <Button
                      type="submit"
                      size="sm"
                      className="h-8 shrink-0"
                      disabled={resetPass.length < 8}
                    >
                      リセット
                    </Button>
                  </form>
                )}
              </div>
            ))}

            <Separator className="my-2" />
            <form onSubmit={handleCreate} className="flex flex-col gap-2">
              <p className="text-sm font-medium">新規ユーザー</p>
              <div className="flex flex-col gap-2 sm:flex-row">
                <Input
                  value={newUser}
                  onChange={(e) => setNewUser(e.target.value)}
                  placeholder="ユーザー名"
                  autoComplete="off"
                />
                <Input
                  value={newPass}
                  onChange={(e) => setNewPass(e.target.value)}
                  placeholder="パスワード (8文字以上)"
                  type="password"
                  autoComplete="new-password"
                />
                <Select
                  value={newRole}
                  onValueChange={(v) => setNewRole(v as 'user' | 'viewer')}
                >
                  <SelectTrigger aria-label="権限">
                    <SelectValue />
                  </SelectTrigger>
                  <SelectContent>
                    <SelectItem value="user">利用者</SelectItem>
                    <SelectItem value="viewer">閲覧のみ</SelectItem>
                  </SelectContent>
                </Select>
              </div>
              <Button
                type="submit"
                disabled={!newUser.trim() || newPass.length < 8}
              >
                <UserPlus />
                ユーザーを作成
              </Button>
            </form>
          </CardContent>
        </Card>
      </div>
    </div>
  )
}

// ---------- デバイス一覧画面 ----------
function DevicePreview(props: { token: string; serial: string; allowed: boolean }) {
  const [url, setUrl] = useState('')
  const [failed, setFailed] = useState(false)
  const urlRef = useRef('')

  useEffect(() => {
    if (!props.allowed) return
    let alive = true
    const load = async () => {
      try {
        const blob = await fetchPreview(props.token, props.serial)
        if (!alive) return
        const u = URL.createObjectURL(blob)
        if (urlRef.current) URL.revokeObjectURL(urlRef.current)
        urlRef.current = u
        setUrl(u)
        setFailed(false)
      } catch {
        if (alive) setFailed(true)
      }
    }
    void load()
    const id = setInterval(() => void load(), 4000)
    return () => {
      alive = false
      clearInterval(id)
    }
  }, [props.token, props.serial, props.allowed])

  useEffect(
    () => () => {
      if (urlRef.current) URL.revokeObjectURL(urlRef.current)
    },
    []
  )

  if (!props.allowed) {
    return (
      <div className="flex aspect-[9/16] max-h-72 w-full flex-col items-center justify-center gap-2 bg-black/60 text-muted-foreground">
        <EyeOff className="size-8 opacity-60" />
        <p className="px-4 text-center text-xs">
          使用中のため、プレビューは管理者だけが見られます
        </p>
      </div>
    )
  }
  if (!url) {
    return (
      <div className="flex aspect-[9/16] max-h-72 w-full flex-col items-center justify-center gap-2 bg-black/60 text-muted-foreground">
        {failed ? <EyeOff className="size-8 opacity-60" /> : <Loader2 className="size-8 animate-spin opacity-60" />}
        <p className="text-xs">{failed ? 'プレビューを取得できません' : 'プレビュー読み込み中…'}</p>
      </div>
    )
  }
  return (
    <div className="flex max-h-72 w-full items-center justify-center overflow-hidden bg-black/60">
      <img src={url} alt="画面プレビュー" className="max-h-72 object-contain" />
    </div>
  )
}

function DevicesView(props: {
  token: string
  user: string
  isAdminUser: boolean
  permFor: (serial: string) => 'operator' | 'viewer' | 'none'
  devices: DeviceInfo[]
  devicesLoading: boolean
  onRefresh: () => void
  connectedSerial: string
  onOpen: (serial: string) => void
  onOpenForce: (serial: string) => void
}) {
  const [locks, setLocks] = useState<LockInfo[]>([])

  useEffect(() => {
    const load = async () => {
      try {
        const s = await fetchSessionStatus(props.token)
        setLocks(s.locks || [])
      } catch { /* ignore */ }
    }
    void load()
    const id = setInterval(() => {
      void load()
      props.onRefresh()
    }, 5000)
    return () => clearInterval(id)
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [props.token])

  const lockFor = (serial: string) => locks.find((l) => l.device === serial)

  return (
    <div className="min-h-0 flex-1 overflow-y-auto">
      <div className="mx-auto max-w-5xl p-4">
        <div className="mb-4 flex items-center gap-2">
          <h2 className="text-base font-semibold">デバイス一覧</h2>
          <Button
            variant="ghost"
            size="icon"
            className="size-8"
            onClick={props.onRefresh}
            aria-label="一覧を更新"
          >
            <RefreshCw className={props.devicesLoading ? 'animate-spin' : ''} />
          </Button>
          <p className="ml-auto text-xs text-muted-foreground">
            開きたい端末を選んでください
          </p>
        </div>

        {props.devices.length === 0 && (
          <p className="rounded-md border bg-card/60 px-4 py-6 text-center text-sm text-muted-foreground">
            {props.devicesLoading
              ? '読み込み中…'
              : '接続された端末がありません。家の PC に USB で Android 端末を接続してください。'}
          </p>
        )}

        <div className="grid grid-cols-1 gap-4 sm:grid-cols-2 lg:grid-cols-3">
          {props.devices.map((d) => {
            const lk = lockFor(d.serial)
            const inUse = !!lk?.owner
            const mine = inUse && lk?.owner === props.user
            const perm = props.permFor(d.serial)
            const usable = d.state === 'device'
            const previewAllowed = usable && (!inUse || mine || props.isAdminUser)
            const isConnectedHere = props.connectedSerial === d.serial
            return (
              <Card key={d.serial} className="overflow-hidden">
                <DevicePreview
                  token={props.token}
                  serial={d.serial}
                  allowed={previewAllowed}
                />
                <CardContent className="flex flex-col gap-2 pt-3">
                  <div className="flex items-center gap-2">
                    <Smartphone className="size-4 shrink-0" />
                    <span className="min-w-0 flex-1 truncate text-sm font-medium">
                      {d.model}
                      <span className="ml-1.5 text-xs text-muted-foreground">
                        …{d.serial.slice(-4)}
                      </span>
                    </span>
                  </div>
                  <div className="flex flex-wrap items-center gap-1.5">
                    {!usable ? (
                      <Badge variant="outline">{d.state}</Badge>
                    ) : inUse ? (
                      <Badge variant="destructive">
                        {mine ? '使用中 (自分)' : `${lk?.owner} さんが使用中`}
                      </Badge>
                    ) : lk?.grant ? (
                      <Badge variant="secondary">{lk.grant} さんへ移譲済み</Badge>
                    ) : (
                      <Badge variant="default">空いています</Badge>
                    )}
                    <Badge variant="outline">
                      {props.isAdminUser
                        ? '管理者'
                        : perm === 'operator'
                          ? '操作できます'
                          : perm === 'viewer'
                            ? '閲覧のみ'
                            : 'アクセス権なし'}
                    </Badge>
                    {d.battery !== undefined && (
                      <Badge variant="outline">
                        {d.charging ? '充電中 ' : ''}
                        {d.battery}%
                      </Badge>
                    )}
                  </div>
                  <Button
                    className="mt-1 w-full"
                    disabled={!usable || perm === 'none' || (inUse && !mine && !props.isAdminUser)}
                    onClick={() =>
                      inUse && !mine && props.isAdminUser
                        ? props.onOpenForce(d.serial)
                        : props.onOpen(d.serial)
                    }
                  >
                    {isConnectedHere ? (
                      <>
                        <Monitor />
                        操作画面を開く (接続中)
                      </>
                    ) : inUse && !mine && props.isAdminUser ? (
                      <>
                        <Ban />
                        割り込んで開く (管理者)
                      </>
                    ) : perm === 'viewer' ? (
                      <>
                        <Eye />
                        閲覧する
                      </>
                    ) : (
                      <>
                        <Monitor />
                        開く
                      </>
                    )}
                  </Button>
                  {perm === 'none' && !props.isAdminUser && (
                    <p className="text-center text-xs text-muted-foreground">
                      この端末の許可は管理者からもらってください
                    </p>
                  )}
                </CardContent>
              </Card>
            )
          })}
        </div>
      </div>
    </div>
  )
}
