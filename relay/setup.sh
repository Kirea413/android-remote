#!/bin/bash
# relay (公開窓口) の対話式セットアップ。Linux / macOS 用。
#   bash relay/setup.sh
#
# やること:
#   1. relay をビルドする (Go が必要。無ければ relay バイナリを同フォルダに置く)
#   2. 接続先 (家側 bridge)・待受ポート・TLS 証明書の扱い・管理者名を聞く
#   3. バイナリと Web クライアントを配置し、常駐化する
#      - Linux (systemd): /etc/systemd/system/relay.service を書いて有効化
#      - macOS: ~/Library/LaunchAgents に plist を書いて読み込む
#   4. 管理者アカウントを発行する (relay adduser、パスワードは対話入力)
#   5. 最後に接続情報とファイアウォールの案内を表示する
#
# 値は環境変数でも渡せる (スクリプト実行・自動化用):
#   RELAY_TARGET      家側 bridge のアドレス (既定 10.10.0.2:5555、例示)
#   RELAY_LISTEN      データ接続の待受 (既定 :8443)
#   RELAY_HTTPS       ログイン/Web の待受 (既定 :8444)
#   RELAY_CERT_MODE   self (自己署名を生成) / path (既存の証明書) / none (平文)
#   RELAY_CERT, RELAY_KEY   CERT_MODE=path のときの証明書と鍵のパス
#   AR_ADMIN_USER     管理者ユーザー名 (既定 admin)
#   RELAY_PASSWORD    管理者のパスワード (未指定なら adduser が対話で聞く)
set -euo pipefail
cd "$(dirname "$0")"

ask() { # ask VAR "質問" "既定値"  — 環境変数があればそれを優先
  local var="$1" q="$2" def="$3" cur="${!1:-}"
  if [ -n "$cur" ]; then printf -v "$var" '%s' "$cur"; return; fi
  if [ -t 0 ]; then
    local ans
    read -r -p "$q [$def]: " ans || ans=""
    printf -v "$var" '%s' "${ans:-$def}"
  else
    printf -v "$var" '%s' "$def"
  fi
}

SUDO=""
if [ "$(id -u)" -ne 0 ]; then SUDO="sudo"; fi
OS="$(uname -s)"

echo "== relay セットアップ =="

# --- 1. ビルド ---
if command -v go >/dev/null 2>&1; then
  echo "-- go build"
  go build -o relay .
elif [ -x ./relay ]; then
  echo "-- Go が無いので、同フォルダの relay バイナリを使います"
else
  echo "エラー: Go が見つからず、relay バイナリもありません。" >&2
  echo "  Go を入れるか、ビルド済みの relay をこのフォルダに置いてください。" >&2
  exit 1
fi

# --- 2. 対話入力 ---
ask RELAY_TARGET "家側 bridge のアドレス (WireGuard 内)" "10.10.0.2:5555"
ask RELAY_LISTEN "データ接続の待受ポート" ":8443"
ask RELAY_HTTPS "ログイン/Web の待受ポート" ":8444"
ask RELAY_CERT_MODE "TLS 証明書 (self=自己署名を生成 / path=既存を使う / none=平文)" "self"
ask AR_ADMIN_USER "管理者ユーザー名" "admin"
CERT=""; KEY=""
case "$RELAY_CERT_MODE" in
  self)
    CERT=/etc/relay/cert.pem; KEY=/etc/relay/key.pem
    [ "$OS" = "Darwin" ] && { CERT="$HOME/.android-remote/relay/cert.pem"; KEY="$HOME/.android-remote/relay/key.pem"; }
    ;;
  path)
    ask RELAY_CERT "証明書ファイルのパス" ""
    ask RELAY_KEY "秘密鍵ファイルのパス" ""
    CERT="$RELAY_CERT"; KEY="$RELAY_KEY"
    ;;
  none)
    echo "警告: 平文 HTTP で起動します。テスト以外では使わないでください。"
    ;;
  *) echo "エラー: RELAY_CERT_MODE は self / path / none のどれかです" >&2; exit 1 ;;
esac

USERS=/etc/relay/users.json
[ "$OS" = "Darwin" ] && USERS="$HOME/.android-remote/relay/users.json"
mkdir -p "$(dirname "$USERS")" 2>/dev/null || $SUDO mkdir -p "$(dirname "$USERS")"

# --- 3. 配置と常駐化 ---
if [ "$OS" = "Darwin" ]; then
  INST="$HOME/.android-remote/relay"
  mkdir -p "$INST"
  cp relay "$INST/relay"
  if [ -d ../web ]; then mkdir -p "$INST/web"; cp -r ../web/* "$INST/web/"; fi
  WEBDIR="$INST/web"
  BIN="$INST/relay"
else
  $SUDO install -m 0755 relay /usr/local/bin/relay
  $SUDO mkdir -p /usr/local/share/android-remote/web
  if [ -d ../web ]; then $SUDO cp -r ../web/* /usr/local/share/android-remote/web/; fi
  WEBDIR=/usr/local/share/android-remote/web
  BIN=/usr/local/bin/relay
  $SUDO mkdir -p /etc/relay
fi

if [ "$RELAY_CERT_MODE" = "self" ]; then
  echo "-- 自己署名証明書を生成: $CERT"
  mkdir -p "$(dirname "$CERT")" 2>/dev/null || $SUDO mkdir -p "$(dirname "$CERT")"
  if [ ! -f "$CERT" ]; then
    $SUDO openssl req -x509 -newkey rsa:2048 -nodes \
      -keyout "$KEY" -out "$CERT" -days 365 -subj "/CN=android-remote-relay"
  else
    echo "   既にあるので作り直しません"
  fi
fi

CERTARGS=""
[ -n "$CERT" ] && CERTARGS="-cert $CERT -key $KEY"

if [ "$OS" = "Linux" ] && command -v systemctl >/dev/null 2>&1; then
  echo "-- systemd ユニットを配置"
  $SUDO tee /etc/systemd/system/relay.service >/dev/null <<EOF
[Unit]
Description=android-remote relay
After=network-online.target
Wants=network-online.target

[Service]
Environment=RELAY_USERS=$USERS
Environment=AR_ADMIN_USER=$AR_ADMIN_USER
ExecStart=$BIN serve -listen $RELAY_LISTEN -https $RELAY_HTTPS -target $RELAY_TARGET -web $WEBDIR $CERTARGS
Restart=always
RestartSec=2

[Install]
WantedBy=multi-user.target
EOF
  $SUDO systemctl daemon-reload
  STARTCMD="$SUDO systemctl enable --now relay"
elif [ "$OS" = "Darwin" ]; then
  echo "-- launchd plist を配置"
  PLIST="$HOME/Library/LaunchAgents/com.android-remote.relay.plist"
  mkdir -p "$HOME/Library/LaunchAgents"
  CERTXML=""
  [ -n "$CERT" ] && CERTXML="<string>-cert</string><string>$CERT</string><string>-key</string><string>$KEY</string>"
  cat > "$PLIST" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>com.android-remote.relay</string>
  <key>ProgramArguments</key>
  <array>
    <string>$BIN</string><string>serve</string>
    <string>-listen</string><string>$RELAY_LISTEN</string>
    <string>-https</string><string>$RELAY_HTTPS</string>
    <string>-target</string><string>$RELAY_TARGET</string>
    <string>-web</string><string>$WEBDIR</string>
    $CERTXML
  </array>
  <key>EnvironmentVariables</key>
  <dict>
    <key>RELAY_USERS</key><string>$USERS</string>
    <key>AR_ADMIN_USER</key><string>$AR_ADMIN_USER</string>
  </dict>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key><true/>
  <key>StandardOutPath</key><string>$INST/relay.log</string>
  <key>StandardErrorPath</key><string>$INST/relay.log</string>
</dict>
</plist>
EOF
  STARTCMD="launchctl unload $PLIST 2>/dev/null; launchctl load $PLIST"
else
  STARTCMD="$BIN serve -listen $RELAY_LISTEN -https $RELAY_HTTPS -target $RELAY_TARGET -web $WEBDIR $CERTARGS"
  echo "-- 常駐化の仕組みが無い環境なので、起動コマンドだけ表示します:"
  echo "   RELAY_USERS=$USERS AR_ADMIN_USER=$AR_ADMIN_USER $STARTCMD"
  STARTCMD="true"
fi

# --- 4. 管理者アカウント (サービス起動前に作る) ---
if [ -f "$USERS" ] && grep -q "\"$AR_ADMIN_USER\"" "$USERS" 2>/dev/null; then
  echo "-- 管理者 $AR_ADMIN_USER は登録済みなので飛ばします"
else
  echo "-- 管理者アカウントを発行します (パスワードは8文字以上)"
  RELAY_USERS="$USERS" "$BIN" adduser "$AR_ADMIN_USER"
fi

# --- 5. 起動 ---
echo "-- relay を起動"
eval "$STARTCMD" || true

cat <<EOF

== セットアップ完了 ==
  データ接続: $RELAY_LISTEN / ログイン・Web: $RELAY_HTTPS
  接続先 (bridge): $RELAY_TARGET
  管理者: $AR_ADMIN_USER (アカウントファイル: $USERS)

次にやること:
  1. VPS のファイアウォールで TCP ${RELAY_LISTEN#:} と TCP ${RELAY_HTTPS#:}
     (と WireGuard の UDP) を許可する (クラウド側コンソールも忘れずに)
  2. 家の PC で bridge のセットアップ (home/setup.sh) を行う
  3. クライアントから このマシンのアドレス + $AR_ADMIN_USER でログインする
  追加ユーザーは管理画面 (Web/ネイティブ) から発行できます。
EOF
