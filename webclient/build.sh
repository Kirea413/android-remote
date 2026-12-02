#!/bin/sh
# 公開 Web クライアント (スタンドアロン版) のビルド。
#
# webapp/ のソースを VITE_STANDALONE=1 でビルドし、成果物を
# webclient/dist/ に出す。GitHub Pages のワークフロー
# (.github/workflows/pages.yml) から呼ばれるほか、手元でも実行できる:
#
#   sh webclient/build.sh
#
# 環境変数:
#   PAGES_BASE   配信時のベースパス (既定: ./ = 相対パス)。
#                相対パスにしておくと、GitHub Pages のサブパス
#                (/android-remote/) でも、bridge の Web ゲートウェイが
#                ルートで配信する場合でも、同じ成果物がそのまま動く。
#                絶対パスが必要な場合は /android-remote/ 等を指定する。
set -eu
cd "$(dirname "$0")/../webapp"
[ -d node_modules ] || npm ci
VITE_STANDALONE=1 npm run build -- --base "${PAGES_BASE:-./}" --outDir ../webclient/dist --emptyOutDir
echo "built: webclient/dist (base=${PAGES_BASE:-./})"
