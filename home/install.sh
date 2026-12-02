#!/bin/bash
# 家の PC (ブリッジ) の常駐化セットアップ。管理者が1回だけ sudo で実行する。
#   sudo bash home/install.sh
#
# 環境変数で上書きできるもの (既定値はすべて例示・汎用値):
#   TARGET_USER   bridge を動かすユーザー        (既定: sudo したユーザー)
#   REPO_DIR      このリポジトリの場所            (既定: $TARGET_USER のホーム/android-remote)
#   WG_HOME_ADDR  家の PC の WireGuard アドレス   (既定: 10.10.0.2)
#   WG_VPS_ADDR   VPS の WireGuard アドレス       (既定: 10.10.0.1)
#   WG_PORT       WireGuard の UDP ポート         (既定: 51820)
#   VPS_ENDPOINT  VPS の公開 IP またはホスト名    (未指定なら wg0.conf にプレースホルダを残す)
#
# やること:
#   1. wireguard-tools をインストール
#   2. WireGuard 鍵を生成し /etc/wireguard/wg0.conf を作る (VPS の公開鍵は後で埋める)
#   3. bridge サービスを systemd に登録し、自動起動を有効化
set -euo pipefail

TARGET_USER="${TARGET_USER:-${SUDO_USER:-$USER}}"
USER_HOME="$(getent passwd "$TARGET_USER" | cut -d: -f6)"
REPO_DIR="${REPO_DIR:-$USER_HOME/android-remote}"
WG_HOME_ADDR="${WG_HOME_ADDR:-10.10.0.2}"
WG_VPS_ADDR="${WG_VPS_ADDR:-10.10.0.1}"
WG_PORT="${WG_PORT:-51820}"
VPS_ENDPOINT="${VPS_ENDPOINT:-<VPS_PUBLIC_IP_OR_HOST>}"

echo "== wireguard-tools をインストール"
apt-get update -qq && apt-get install -y -qq wireguard-tools

echo "== WireGuard 設定"
mkdir -p /etc/wireguard
if [ ! -f /etc/wireguard/wg0.conf ]; then
  umask 077
  PRIV=$(wg genkey)
  cat > /etc/wireguard/wg0.conf <<EOF
[Interface]
Address = $WG_HOME_ADDR/24
PrivateKey = $PRIV

[Peer]
# TODO: VPS側のセットアップ後に埋める
PublicKey = <VPS_PUBLIC_KEY>
Endpoint = $VPS_ENDPOINT:$WG_PORT
AllowedIPs = $WG_VPS_ADDR/32
PersistentKeepalive = 25
EOF
  echo "wg0.conf を新規作成しました"
else
  echo "wg0.conf は既にあるので触りません"
fi
echo "このマシンの WireGuard 公開鍵 (VPS側に登録する):"
echo "  $(grep PrivateKey /etc/wireguard/wg0.conf | awk '{print $3}' | wg pubkey)"

echo "== bridge サービス登録"
sed -e "s|@RUN_USER@|$TARGET_USER|g" \
    -e "s|@REPO_DIR@|$REPO_DIR|g" \
    -e "s|@HOME_WG_ADDR@|$WG_HOME_ADDR|g" \
    "$REPO_DIR/home/bridge.service" > /etc/systemd/system/android-remote-bridge.service
systemctl daemon-reload
systemctl enable android-remote-bridge.service
systemctl enable wg-quick@wg0.service || true
systemctl restart android-remote-bridge.service

echo "== 状態"
systemctl --no-pager status android-remote-bridge.service | head -8 || true
echo "完了。VPS側の公開鍵とエンドポイントが分かったら wg0.conf の <VPS_PUBLIC_KEY> と"
echo "エンドポイントを置き換えて"
echo "  sudo systemctl restart wg-quick@wg0"
echo "を実行してください。"
