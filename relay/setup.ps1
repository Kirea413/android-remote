# relay (公開窓口) の対話式セットアップ。Windows 用。
#   powershell -ExecutionPolicy Bypass -File relay\setup.ps1
#
# やること:
#   1. relay.exe をビルドする (Go が必要。無ければ relay.exe を同フォルダに置く)
#   2. 接続先 (家側 bridge)・待受ポート・TLS 証明書・管理者名を聞く
#   3. %LOCALAPPDATA%\android-remote\relay へ配置し、起動スクリプトを作る
#   4. 管理者アカウントを発行する (relay adduser)
#   5. 希望すればログオン時の自動起動 (タスクスケジューラ) を登録する
#
# 値は環境変数でも渡せる: RELAY_TARGET / RELAY_LISTEN / RELAY_HTTPS /
# RELAY_CERT_MODE (self/path/none) / RELAY_CERT / RELAY_KEY /
# AR_ADMIN_USER / RELAY_PASSWORD
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

function Ask($name, $question, $default) {
  $cur = [Environment]::GetEnvironmentVariable($name)
  if ($cur) { return $cur }
  $ans = Read-Host "$question [$default]"
  if ([string]::IsNullOrWhiteSpace($ans)) { return $default }
  return $ans
}

Write-Host "== relay セットアップ (Windows) =="

# --- 1. ビルド ---
if (Get-Command go -ErrorAction SilentlyContinue) {
  Write-Host "-- go build"
  go build -o relay.exe .
} elseif (Test-Path .\relay.exe) {
  Write-Host "-- Go が無いので、同フォルダの relay.exe を使います"
} else {
  throw "Go が見つからず、relay.exe もありません。Go を入れるか、ビルド済みの relay.exe をこのフォルダに置いてください。"
}

# --- 2. 対話入力 ---
$target   = Ask "RELAY_TARGET" "家側 bridge のアドレス (WireGuard 内)" "10.10.0.2:5555"
$listen   = Ask "RELAY_LISTEN" "データ接続の待受ポート" ":8443"
$https    = Ask "RELAY_HTTPS" "ログイン/Web の待受ポート" ":8444"
$certMode = Ask "RELAY_CERT_MODE" "TLS 証明書 (self=自己署名を生成 / path=既存を使う / none=平文)" "self"
$admin    = Ask "AR_ADMIN_USER" "管理者ユーザー名" "admin"

$inst = Join-Path $env:LOCALAPPDATA "android-remote\relay"
New-Item -ItemType Directory -Force $inst | Out-Null
Copy-Item .\relay.exe (Join-Path $inst "relay.exe") -Force
if (Test-Path ..\web) {
  New-Item -ItemType Directory -Force (Join-Path $inst "web") | Out-Null
  Copy-Item ..\web\* (Join-Path $inst "web") -Recurse -Force
}
$webDir  = Join-Path $inst "web"
$users   = Join-Path $inst "users.json"
$certArg = ""
switch ($certMode) {
  "self" {
    $cert = Join-Path $inst "cert.pem"; $key = Join-Path $inst "key.pem"
    if (-not (Test-Path $cert)) {
      if (Get-Command openssl -ErrorAction SilentlyContinue) {
        openssl req -x509 -newkey rsa:2048 -nodes -keyout $key -out $cert -days 365 -subj "/CN=android-remote-relay"
      } else {
        throw "自己署名証明書の生成に openssl が必要です (Git for Windows 等に含まれます)。RELAY_CERT_MODE=path で既存の証明書を指定するか、none (平文) を選んでください。"
      }
    }
    $certArg = "-cert `"$cert`" -key `"$key`""
  }
  "path" {
    $cert = Ask "RELAY_CERT" "証明書ファイルのパス" ""
    $key  = Ask "RELAY_KEY" "秘密鍵ファイルのパス" ""
    $certArg = "-cert `"$cert`" -key `"$key`""
  }
  "none" {
    Write-Host "警告: 平文 HTTP で起動します。テスト以外では使わないでください。"
  }
  default { throw "RELAY_CERT_MODE は self / path / none のどれかです" }
}

# --- 3. 起動スクリプト ---
$run = Join-Path $inst "run-relay.ps1"
@"
`$env:RELAY_USERS = "$users"
`$env:AR_ADMIN_USER = "$admin"
& "$inst\relay.exe" serve -listen $listen -https $https -target $target -web "$webDir" $certArg
"@ | Set-Content -Encoding UTF8 $run

# --- 4. 管理者アカウント (起動前に作る) ---
$env:RELAY_USERS = $users
& (Join-Path $inst "relay.exe") adduser $admin

# --- 5. 自動起動 (任意) ---
$auto = Read-Host "ログオン時に自動起動しますか? (y/N) [N]"
if ($auto -eq "y") {
  $action = New-ScheduledTaskAction -Execute "powershell.exe" `
    -Argument "-ExecutionPolicy Bypass -WindowStyle Hidden -File `"$run`""
  $trigger = New-ScheduledTaskTrigger -AtLogOn
  Register-ScheduledTask -TaskName "android-remote-relay" -Action $action `
    -Trigger $trigger -Force | Out-Null
  Write-Host "タスク 'android-remote-relay' を登録しました"
}

Write-Host ""
Write-Host "== セットアップ完了 =="
Write-Host "  起動: powershell -ExecutionPolicy Bypass -File `"$run`""
Write-Host "  データ接続: $listen / ログイン・Web: $https / 接続先 (bridge): $target"
Write-Host "  管理者: $admin"
Write-Host "次にやること:"
Write-Host "  1. Windows ファイアウォールで TCP $($listen.TrimStart(':')) と TCP $($https.TrimStart(':')) を許可する"
Write-Host "  2. 家の PC で bridge のセットアップ (home\setup.ps1) を行う"
Write-Host "  3. クライアントから このマシンのアドレス + $admin でログインする"
