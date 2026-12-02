# bridge (家の PC) の対話式セットアップ。Windows 用。
#   powershell -ExecutionPolicy Bypass -File home\setup.ps1
#
# やること:
#   1. python / adb の確認、scrcpy-server の取得 (無ければ公式リリースから)
#   2. 接続形態を聞く: relay / direct / both
#   3. 直接モードのときはポートとトークン (自動生成も可) を決める
#   4. 起動スクリプト (run-bridge.ps1) を作り、希望すればログオン時の
#      自動起動 (タスクスケジューラ) を登録する
#   5. クライアント側の設定 (remote-client.ini の書き方) を表示する
#
# WireGuard 自体の設定はこのスクリプトでは行わない (wireguard\README.md 参照)。
#
# 値は環境変数でも渡せる: BRIDGE_MODE / BRIDGE_LISTEN_HOST /
# BRIDGE_LISTEN_PORT / BRIDGE_DIRECT_HOST / BRIDGE_DIRECT_PORT /
# BRIDGE_DIRECT_TOKEN / BRIDGE_WEB_PORT (Web ゲートウェイ、既定 8088、
# 0 で無効。認証は BRIDGE_DIRECT_TOKEN と共通)
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot
$repoDir = Split-Path $PSScriptRoot -Parent

function Ask($name, $question, $default) {
  $cur = [Environment]::GetEnvironmentVariable($name)
  if ($cur) { return $cur }
  $ans = Read-Host "$question [$default]"
  if ([string]::IsNullOrWhiteSpace($ans)) { return $default }
  return $ans
}

Write-Host "== bridge セットアップ (Windows) =="

# --- 1. 前提チェックと scrcpy-server ---
$py = $null
foreach ($cand in @("python", "py", "python3")) {
  if (Get-Command $cand -ErrorAction SilentlyContinue) { $py = $cand; break }
}
if (-not $py) { throw "python が必要です (python.org か Microsoft Store から入れてください)" }
if (Get-Command adb -ErrorAction SilentlyContinue) {
  Write-Host "-- adb: $((Get-Command adb).Source)"
} else {
  Write-Host "警告: adb が見つかりません。Android platform-tools を入れて PATH を通してください"
}

$bridgePy = Join-Path $PSScriptRoot "bridge.py"
$verLine = Select-String -Path $bridgePy -Pattern 'SCRCPY_VERSION = "(.+)"' | Select-Object -First 1
$scrcpyVer = $verLine.Matches[0].Groups[1].Value
$serverJar = Join-Path $PSScriptRoot "scrcpy-server"
if (Test-Path $serverJar) {
  Write-Host "-- scrcpy-server は既にあります"
} else {
  $url = "https://github.com/Genymobile/scrcpy/releases/download/v$scrcpyVer/scrcpy-server-v$scrcpyVer"
  Write-Host "-- scrcpy-server v$scrcpyVer を取得します"
  Invoke-WebRequest -Uri $url -OutFile $serverJar
}

# --- 2. 接続形態 ---
$mode = $env:BRIDGE_MODE
if (-not $mode) {
  Write-Host "接続形態を選んでください:"
  Write-Host "  1) relay 経由 (WireGuard 越し。外から使うならこちら)"
  Write-Host "  2) 直接モード (同じ LAN 内だけ。relay も WireGuard も不要)"
  Write-Host "  3) 両方"
  $n = Read-Host "番号 [1]"
  $mode = switch ($n) { "2" { "direct" } "3" { "both" } default { "relay" } }
}

$listenHost = $env:BRIDGE_LISTEN_HOST
$listenPort = $env:BRIDGE_LISTEN_PORT
if ($mode -ne "direct") {
  if (-not $listenHost) { $listenHost = Ask "BRIDGE_LISTEN_HOST" "通常の待ち受けアドレス (WireGuard 内)" "10.10.0.2" }
  if (-not $listenPort) { $listenPort = Ask "BRIDGE_LISTEN_PORT" "通常の待ち受けポート" "5555" }
} else {
  if (-not $listenHost) { $listenHost = "127.0.0.1" }
  if (-not $listenPort) { $listenPort = "5555" }
}

$directHost = ""; $directPort = ""; $directToken = ""
if ($mode -ne "relay") {
  $directHost = if ($env:BRIDGE_DIRECT_HOST) { $env:BRIDGE_DIRECT_HOST } else { "0.0.0.0" }
  $directPort = Ask "BRIDGE_DIRECT_PORT" "直接モードの待ち受けポート" "5556"
  $directToken = $env:BRIDGE_DIRECT_TOKEN
  if (-not $directToken) {
    $bytes = New-Object byte[] 24
    [Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($bytes)
    $directToken = -join ($bytes | ForEach-Object { $_.ToString("x2") })
    Write-Host "-- 直接モードのトークンを自動生成しました:"
    Write-Host "   $directToken"
    Write-Host "   (クライアント側の設定に必要です。この画面を控えてください)"
  }
}

# Web ゲートウェイ (ブラウザから bridge へ直接)。トークンは直接モードと共通
$webPort = ""
if ($mode -ne "relay") {
  $webPort = Ask "BRIDGE_WEB_PORT" "Web ゲートウェイのポート (ブラウザから直接つなぐ用。0 で無効)" "8088"
  if ($webPort -eq "0") { $webPort = "" }
}

# --- 3. 起動スクリプト ---
$run = Join-Path $PSScriptRoot "run-bridge.ps1"
$lines = @(
  "`$env:BRIDGE_LISTEN_HOST = `"$listenHost`""
  "`$env:BRIDGE_LISTEN_PORT = `"$listenPort`""
)
if ($mode -ne "relay") {
  $lines += "`$env:BRIDGE_DIRECT_HOST = `"$directHost`""
  $lines += "`$env:BRIDGE_DIRECT_PORT = `"$directPort`""
  $lines += "`$env:BRIDGE_DIRECT_TOKEN = `"$directToken`""
  if ($webPort) { $lines += "`$env:BRIDGE_WEB_PORT = `"$webPort`"" }
}
$lines += "& `"$py`" `"$bridgePy`""
$lines | Set-Content -Encoding UTF8 $run

$auto = Read-Host "ログオン時に自動起動しますか? (y/N) [N]"
if ($auto -eq "y") {
  $action = New-ScheduledTaskAction -Execute "powershell.exe" `
    -Argument "-ExecutionPolicy Bypass -WindowStyle Hidden -File `"$run`""
  $trigger = New-ScheduledTaskTrigger -AtLogOn
  Register-ScheduledTask -TaskName "android-remote-bridge" -Action $action `
    -Trigger $trigger -Force | Out-Null
  Write-Host "タスク 'android-remote-bridge' を登録しました"
}

# --- 4. 案内 ---
Write-Host ""
Write-Host "== セットアップ完了 =="
Write-Host "  起動: powershell -ExecutionPolicy Bypass -File `"$run`""
Write-Host "Android 端末を USB 接続し、端末側で USB デバッグを許可してください"
Write-Host "(adb devices で device と出ることが目安です)"
if ($mode -ne "direct") {
  Write-Host ""
  Write-Host "relay 経由: WireGuard の設定がまだなら wireguard\README.md の手順で"
  Write-Host "トンネルを張り、relay の -target を $listenHost`:$listenPort に合わせてください"
}
if ($mode -ne "relay") {
  $lanIp = (Get-NetIPAddress -AddressFamily IPv4 |
    Where-Object { $_.IPAddress -notlike "127.*" -and $_.PrefixOrigin -ne "WellKnown" } |
    Select-Object -First 1).IPAddress
  if (-not $lanIp) { $lanIp = "<このPCのLANアドレス>" }
  Write-Host ""
  Write-Host "直接モード: クライアントの remote-client.ini に書く内容:"
  Write-Host "  mode=direct"
  Write-Host "  direct_host=$lanIp"
  Write-Host "  direct_port=$directPort"
  Write-Host "  direct_token=$directToken"
  Write-Host "または起動時に: remote-client --direct $lanIp`:$directPort --token <トークン>"
  Write-Host "注意: 直接モードの通信は平文です。信頼できる LAN の中だけで使ってください。"
  if ($webPort) {
    Write-Host ""
    Write-Host "Web ブラウザから直接: この PC と同じ LAN のブラウザで"
    Write-Host "  http://$lanIp`:$webPort/"
    Write-Host "を開くと Web クライアントが表示されます。「bridge 直接」モードで、"
    Write-Host "アドレスは空欄のまま、トークンに上記の直接モード用トークンを"
    Write-Host "入れてください (Web ゲートウェイの認証はトークン共通です)。"
    Write-Host "公開 Web クライアント (https://kirea413.github.io/android-remote/) からは、"
    Write-Host "LAN の平文には直接つなげません。外から使う場合は下のトンネル公開を"
    Write-Host "使うか、relay 経由にしてください。"
  }
}

# --- 5. トンネルで公開 (任意) ---
if ($webPort) {
  Write-Host ""
  Write-Host "== トンネル公開 (任意) =="
  Write-Host "cloudflared のクイックトンネルを使うと、Web ゲートウェイを"
  Write-Host "https の一時 URL で公開できます。公開 Web クライアントの"
  Write-Host "「bridge 直接」モードにその URL とトークンを入れれば、外の"
  Write-Host "ネットワークからもブラウザだけで使えます。"
  Write-Host "・ポート開放は不要です (外向きの接続だけを使います)"
  Write-Host "・トンネル URL は実質公開されます。防御はトークンだけなので、"
  Write-Host "  URL とトークンは秘密として扱い、使い終わったらトンネルを"
  Write-Host "  閉じてください (URL は起動のたびに変わります)"
  $tunnelNow = Read-Host "今すぐトンネルを起動しますか? (y/N) [N]"
  if ($tunnelNow -eq "y") {
    if (Get-Command cloudflared -ErrorAction SilentlyContinue) {
      Write-Host "-- cloudflared を起動します。表示される https://....trycloudflare.com の"
      Write-Host "   URL を、公開 Web クライアント (https://kirea413.github.io/android-remote/)"
      Write-Host "   の「bridge 直接」モードのアドレスに入れてください。"
      Write-Host "   トンネルを止めるには Ctrl+C を押してください。"
      & cloudflared tunnel --url "http://localhost:$webPort"
    } else {
      Write-Host "cloudflared が見つかりません。先に入れてください:"
      Write-Host "  winget install Cloudflare.cloudflared"
      Write-Host "  または https://github.com/cloudflare/cloudflared/releases から取得"
      Write-Host "入れたあとは次のコマンドで公開できます:"
      Write-Host "  cloudflared tunnel --url http://localhost:$webPort"
    }
  } else {
    Write-Host "あとから公開するときのコマンド:"
    Write-Host "  cloudflared tunnel --url http://localhost:$webPort"
    Write-Host "  (cloudflared が無い場合は https://github.com/cloudflare/cloudflared/releases から取得)"
  }
}
