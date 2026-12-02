#!/bin/bash
# bridge (家の PC) の対話式セットアップ。Linux / macOS 用。
#   bash home/setup.sh
#
# やること:
#   1. python3 / adb の確認、scrcpy-server の取得 (無ければ公式リリースから)
#   2. 接続形態を聞く: 1=relay 経由 (WireGuard) / 2=直接モード / 3=両方
#   3. 直接モードのときはポートとトークン (自動生成も可) を決める
#   4. 常駐化する
#      - Linux (systemd): android-remote-bridge.service を書いて有効化
#      - macOS: ~/Library/LaunchAgents に plist を書いて読み込む
#   5. クライアント側の設定 (remote-client.ini の書き方) を表示する
#
# WireGuard 自体の設定 (鍵・トンネル) はこのスクリプトでは行わない。
# relay 経由を使う場合は wireguard/README.md か home/install.sh を参照。
#
# 値は環境変数でも渡せる:
#   BRIDGE_MODE        relay / direct / both (既定 relay)
#   BRIDGE_LISTEN_HOST bridge の通常待ち受け (既定 10.10.0.2、例示)
#   BRIDGE_LISTEN_PORT (既定 5555)
#   BRIDGE_DIRECT_HOST 直接モードの待ち受け (既定 0.0.0.0 = LAN 全体)
#   BRIDGE_DIRECT_PORT (既定 5556)
#   BRIDGE_DIRECT_TOKEN 直接モードのトークン (未指定なら生成して表示)
#   BRIDGE_WEB_PORT    Web ゲートウェイ (ブラウザから直接) のポート
#                      (既定 8088、0 で無効。認証は BRIDGE_DIRECT_TOKEN と共通)
set -euo pipefail
cd "$(dirname "$0")"
REPO_DIR="$(cd .. && pwd)"
OS="$(uname -s)"
SUDO=""
if [ "$(id -u)" -ne 0 ]; then SUDO="sudo"; fi

ask() { # ask VAR "質問" "既定値"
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

echo "== bridge セットアップ =="

# --- 1. 前提チェックと scrcpy-server ---
command -v python3 >/dev/null 2>&1 || { echo "エラー: python3 が必要です" >&2; exit 1; }
if command -v adb >/dev/null 2>&1; then
  echo "-- adb: $(command -v adb)"
else
  echo "警告: adb が見つかりません。Android platform-tools を入れてください"
  echo "       (Debian/Ubuntu: sudo apt install adb / macOS: brew install android-platform-tools)"
fi

SCRCPY_VERSION="$(sed -n 's/^SCRCPY_VERSION = "\(.*\)"/\1/p' bridge.py)"
if [ -f scrcpy-server ]; then
  echo "-- scrcpy-server は既にあります"
else
  echo "-- scrcpy-server v$SCRCPY_VERSION を取得します"
  URL="https://github.com/Genymobile/scrcpy/releases/download/v$SCRCPY_VERSION/scrcpy-server-v$SCRCPY_VERSION"
  curl -fL -o scrcpy-server "$URL" || wget -O scrcpy-server "$URL"
fi

# --- 2. 接続形態 ---
MODE="${BRIDGE_MODE:-}"
if [ -z "$MODE" ] && [ -t 0 ]; then
  echo "接続形態を選んでください:"
  echo "  1) relay 経由 (WireGuard 越し。外から使うならこちら)"
  echo "  2) 直接モード (同じ LAN 内だけ。relay も WireGuard も不要)"
  echo "  3) 両方"
  read -r -p "番号 [1]: " n || n=""
  case "${n:-1}" in 1) MODE=relay ;; 2) MODE=direct ;; 3) MODE=both ;; *) MODE=relay ;; esac
fi
MODE="${MODE:-relay}"

_LISTEN_HOST_GIVEN=0
[ -n "${BRIDGE_LISTEN_HOST:-}" ] && _LISTEN_HOST_GIVEN=1
BRIDGE_LISTEN_HOST="${BRIDGE_LISTEN_HOST:-10.10.0.2}"
BRIDGE_LISTEN_PORT="${BRIDGE_LISTEN_PORT:-5555}"
if [ "$MODE" != "direct" ]; then
  ask BRIDGE_LISTEN_HOST "通常の待ち受けアドレス (WireGuard 内)" "$BRIDGE_LISTEN_HOST"
  ask BRIDGE_LISTEN_PORT "通常の待ち受けポート" "$BRIDGE_LISTEN_PORT"
elif [ "$_LISTEN_HOST_GIVEN" = "0" ]; then
  # 直接モードだけなら通常リスナーはループバックに寄せる
  # (WG アドレスが無いマシンで bind リトライが回り続けないように)
  BRIDGE_LISTEN_HOST="127.0.0.1"
fi

DIRECT_ENV=""
if [ "$MODE" != "relay" ]; then
  BRIDGE_DIRECT_HOST="${BRIDGE_DIRECT_HOST:-0.0.0.0}"
  BRIDGE_DIRECT_PORT="${BRIDGE_DIRECT_PORT:-5556}"
  ask BRIDGE_DIRECT_PORT "直接モードの待ち受けポート" "$BRIDGE_DIRECT_PORT"
  if [ -z "${BRIDGE_DIRECT_TOKEN:-}" ]; then
    BRIDGE_DIRECT_TOKEN="$(python3 -c 'import secrets; print(secrets.token_hex(24))')"
    echo "-- 直接モードのトークンを自動生成しました:"
    echo "   $BRIDGE_DIRECT_TOKEN"
    echo "   (クライアント側の設定に必要です。この画面を控えてください)"
  fi
  DIRECT_ENV="BRIDGE_DIRECT_HOST=$BRIDGE_DIRECT_HOST BRIDGE_DIRECT_PORT=$BRIDGE_DIRECT_PORT BRIDGE_DIRECT_TOKEN=$BRIDGE_DIRECT_TOKEN"
fi

# Web ゲートウェイ (ブラウザから bridge へ直接)。直接モードのトークンを
# 共通で使うため、直接モード (direct / both) のときだけ有効化できる。
WEB_ENV=""
BRIDGE_WEB_PORT="${BRIDGE_WEB_PORT:-}"
if [ "$MODE" != "relay" ]; then
  if [ -z "$BRIDGE_WEB_PORT" ]; then
    ask BRIDGE_WEB_PORT "Web ゲートウェイのポート (ブラウザから直接つなぐ用。0 で無効)" "8088"
  fi
  if [ "$BRIDGE_WEB_PORT" != "0" ]; then
    WEB_ENV="BRIDGE_WEB_PORT=$BRIDGE_WEB_PORT"
    DIRECT_ENV="$DIRECT_ENV BRIDGE_WEB_PORT=$BRIDGE_WEB_PORT"
  else
    BRIDGE_WEB_PORT=""
  fi
fi

# --- 3. 常駐化 ---
# BRIDGE_LISTEN_HOST は bridge.service テンプレート側に既にあるので、
# ここではポートと直接モード分だけを差し込む (二重定義を避ける)
ENV_LINES="Environment=BRIDGE_LISTEN_PORT=$BRIDGE_LISTEN_PORT"
if [ "$MODE" != "relay" ]; then
  ENV_LINES="$ENV_LINES
Environment=BRIDGE_DIRECT_HOST=$BRIDGE_DIRECT_HOST
Environment=BRIDGE_DIRECT_PORT=$BRIDGE_DIRECT_PORT
Environment=BRIDGE_DIRECT_TOKEN=$BRIDGE_DIRECT_TOKEN"
  if [ -n "$WEB_ENV" ]; then
    ENV_LINES="$ENV_LINES
Environment=BRIDGE_WEB_PORT=$BRIDGE_WEB_PORT"
  fi
fi

if [ "$OS" = "Linux" ] && command -v systemctl >/dev/null 2>&1; then
  echo "-- systemd ユニットを配置"
  RUN_USER="${USER:-$(id -un)}"
  UNIT="$(sed -e "s|@RUN_USER@|$RUN_USER|g" \
              -e "s|@REPO_DIR@|$REPO_DIR|g" \
              -e "s|@HOME_WG_ADDR@|$BRIDGE_LISTEN_HOST|g" bridge.service)"
  # Environment 行 (ポート・直接モード) を ExecStart の前に差し込む
  # (sed の置換文字列に生の改行は入れられないので bash ループで組み立てる)
  NEWUNIT=""
  while IFS= read -r uline; do
    case "$uline" in
      ExecStart=*) NEWUNIT="${NEWUNIT}${ENV_LINES}
" ;;
    esac
    NEWUNIT="${NEWUNIT}${uline}
"
  done <<UNIT_EOF
$UNIT
UNIT_EOF
  UNIT="$NEWUNIT"
  printf '%s\n' "$UNIT" | $SUDO tee /etc/systemd/system/android-remote-bridge.service >/dev/null
  $SUDO systemctl daemon-reload
  $SUDO systemctl enable --now android-remote-bridge.service
  echo "   状態: systemctl status android-remote-bridge"
elif [ "$OS" = "Darwin" ]; then
  echo "-- launchd plist を配置"
  PLIST="$HOME/Library/LaunchAgents/com.android-remote.bridge.plist"
  mkdir -p "$HOME/Library/LaunchAgents"
  ENVD="<key>BRIDGE_LISTEN_HOST</key><string>$BRIDGE_LISTEN_HOST</string>
    <key>BRIDGE_LISTEN_PORT</key><string>$BRIDGE_LISTEN_PORT</string>"
  if [ "$MODE" != "relay" ]; then
    ENVD="$ENVD
    <key>BRIDGE_DIRECT_HOST</key><string>$BRIDGE_DIRECT_HOST</string>
    <key>BRIDGE_DIRECT_PORT</key><string>$BRIDGE_DIRECT_PORT</string>
    <key>BRIDGE_DIRECT_TOKEN</key><string>$BRIDGE_DIRECT_TOKEN</string>"
    if [ -n "$WEB_ENV" ]; then
      ENVD="$ENVD
    <key>BRIDGE_WEB_PORT</key><string>$BRIDGE_WEB_PORT</string>"
    fi
  fi
  cat > "$PLIST" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>com.android-remote.bridge</string>
  <key>ProgramArguments</key>
  <array>
    <string>$(command -v python3)</string><string>$REPO_DIR/home/bridge.py</string>
  </array>
  <key>EnvironmentVariables</key>
  <dict>
    $ENVD
    <key>PATH</key><string>/usr/local/bin:/opt/homebrew/bin:/usr/bin:/bin</string>
  </dict>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key><true/>
  <key>StandardOutPath</key><string>$HOME/.android-remote-bridge.log</string>
  <key>StandardErrorPath</key><string>$HOME/.android-remote-bridge.log</string>
</dict>
</plist>
EOF
  launchctl unload "$PLIST" 2>/dev/null || true
  launchctl load "$PLIST"
else
  echo "-- 常駐化の仕組みが無い環境なので、起動コマンドだけ表示します:"
  echo "   BRIDGE_LISTEN_HOST=$BRIDGE_LISTEN_HOST BRIDGE_LISTEN_PORT=$BRIDGE_LISTEN_PORT $DIRECT_ENV python3 $REPO_DIR/home/bridge.py"
fi

# --- 4. 案内 ---
echo
echo "== セットアップ完了 =="
echo "Android 端末を USB 接続し、端末側で USB デバッグを許可してください"
echo "(adb devices で device と出ることが目安です)"
if [ "$MODE" != "direct" ]; then
  echo
  echo "relay 経由: WireGuard の設定がまだなら wireguard/README.md の手順で"
  echo "トンネルを張り、relay の -target を $BRIDGE_LISTEN_HOST:$BRIDGE_LISTEN_PORT に合わせてください"
fi
if [ "$MODE" != "relay" ]; then
  LAN_IP="$(hostname -I 2>/dev/null | awk '{print $1}')"
  LAN_IP="${LAN_IP:-<このPCのLANアドレス>}"
  cat <<EOF

直接モード: クライアントの remote-client.ini に書く内容:
  mode=direct
  direct_host=$LAN_IP
  direct_port=$BRIDGE_DIRECT_PORT
  direct_token=$BRIDGE_DIRECT_TOKEN
または起動時に: remote-client --direct $LAN_IP:$BRIDGE_DIRECT_PORT --token <トークン>
注意: 直接モードの通信は平文です。信頼できる LAN の中だけで使ってください。
EOF
  if [ -n "$WEB_ENV" ]; then
    cat <<EOF

Web ブラウザから直接: この PC と同じ LAN のブラウザで
  http://$LAN_IP:$BRIDGE_WEB_PORT/
を開くと Web クライアントが表示されます。「bridge 直接」モードで、
アドレスは空欄のまま、トークンに上記の直接モード用トークンを
入れてください (Web ゲートウェイの認証はトークン共通です)。
公開 Web クライアント (https://kirea413.github.io/android-remote/) からは、
LAN の平文には直接つなげません。外から使う場合は下のトンネル公開を
使うか、relay 経由にしてください。
EOF
  fi
fi

# --- 5. トンネルで公開 (任意) ---
if [ -n "$WEB_ENV" ]; then
  echo
  echo "== トンネル公開 (任意) =="
  echo "cloudflared のクイックトンネルを使うと、Web ゲートウェイを"
  echo "https の一時 URL で公開できます。公開 Web クライアントの"
  echo "「bridge 直接」モードにその URL とトークンを入れれば、外の"
  echo "ネットワークからもブラウザだけで使えます。"
  echo "・ポート開放は不要です (外向きの接続だけを使います)"
  echo "・トンネル URL は実質公開されます。防御はトークンだけなので、"
  echo "  URL とトークンは秘密として扱い、使い終わったらトンネルを"
  echo "  閉じてください (URL は起動のたびに変わります)"
  TUNNEL_NOW=""
  if [ -t 0 ]; then
    read -r -p "今すぐトンネルを起動しますか? [y/N]: " TUNNEL_NOW || TUNNEL_NOW=""
  fi
  case "$TUNNEL_NOW" in
    y|Y)
      if command -v cloudflared >/dev/null 2>&1; then
        echo "-- cloudflared を起動します。表示される https://....trycloudflare.com の"
        echo "   URL を、公開 Web クライアント (https://kirea413.github.io/android-remote/)"
        echo "   の「bridge 直接」モードのアドレスに入れてください。"
        echo "   トンネルを止めるには Ctrl+C を押してください。"
        cloudflared tunnel --url "http://localhost:$BRIDGE_WEB_PORT" || true
      else
        echo "cloudflared が見つかりません。先に入れてください:"
        echo "  macOS: brew install cloudflared"
        echo "  Linux: https://github.com/cloudflare/cloudflared/releases から取得"
        echo "入れたあとは次のコマンドで公開できます:"
        echo "  cloudflared tunnel --url http://localhost:$BRIDGE_WEB_PORT"
      fi
      ;;
    *)
      echo "あとから公開するときのコマンド:"
      echo "  cloudflared tunnel --url http://localhost:$BRIDGE_WEB_PORT"
      echo "  (cloudflared が無い場合は https://github.com/cloudflare/cloudflared/releases から取得)"
      ;;
  esac
fi
