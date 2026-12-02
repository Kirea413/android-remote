#!/bin/sh
# Linux 版のビルド + ポータブル tar.gz の生成。
# 依存: gcc, pkg-config, SDL2 / SDL2_ttf / (SDL2_gfx が無ければ同梱シム),
# FFmpeg (libavcodec/libavutil), libcurl
# 例: sudo apt install gcc pkg-config libsdl2-dev libsdl2-ttf-dev \
# libsdl2-gfx-dev libavcodec-dev libavutil-dev libcurl4-openssl-dev
# 成果物:../dist/linux/remote-client と
#../dist/release/android-remote-linux.tar.gz (portable.marker 同梱)
set -e
cd "$(dirname "$0")"
OUT=${AR_OUT:-../dist/linux}
REL=../dist/release
VER=$(sed -n 's/^#define APP_VERSION "\(.*\)"$/\1/p' version.h)
mkdir -p "$OUT" "$REL"

PKGS="sdl2 SDL2_ttf libavcodec libavutil libcurl"
GFXDEF=""
if pkg-config --exists SDL2_gfx 2>/dev/null; then
PKGS="$PKGS SDL2_gfx"
else
GFXDEF="-DUSE_GFX_SHIM" # SDL2_gfx が無い環境では同梱シムで代替
fi

gcc -O2 $GFXDEF -o "$OUT/remote-client" main.c \
$(pkg-config --cflags --libs $PKGS) -pthread -lm
echo "OK: $OUT/remote-client (v$VER)"

# 設定ファイルの雛形 (実在の接続先は配布物に含めない)
cat > "$OUT/remote-client.ini" <<'EOF'
# android-remote 設定ファイル
# このファイルが実行ファイルと同じフォルダにあると、ログイン画面に
# 最初から入力された状態になります。書き換え・削除もできます。
# 中継モードで設定できるのは host / user / theme だけです
# (パスワードは保存されません)。
# theme は auto (OS 追従) / light / dark。アプリ内の「外観」ボタンでも変わります。
#host=example.com
#user=your-name
#
# 直接接続モード (relay を介さず LAN 内の bridge へ直接つなぐ) の場合は
# 次の4行を有効にします。トークンは bridge 側の設定と一致させてください。
#mode=direct
#direct_host=192.168.1.10
#direct_port=5556
#direct_token=your-token
EOF

cat > "$OUT/README.txt" <<'EOF'
android-remote クライアント (Linux版)


1. remote-client を実行するとログイン画面が開きます
- ユーザー名とパスワードを入力してください (パスワードは * で表示)
- 同じフォルダの remote-client.ini に host と user を書いておくと、
最初から入力された状態になります (パスワードは保存されません)
- 接続先ホストを変えるときは、ログイン画面の「詳細設定」を開いてください
- 同じ LAN 内の bridge へ直接つなぐ場合は、ログイン画面で「直接接続」
(Ctrl+M で切替) を選び、ホスト・ポート・トークンを入力してください
(bridge 側で直接モードが有効な場合のみ)
2. 「接続」ボタン (または Enter) でデバイス一覧が開きます
接続したい端末のカードをクリックすると、その端末の画面が開きます
その他の操作は Windows 版と同じです
3. 外観 (ダーク/ライト) は設定の「外観」ボタンで切り替えます
(自動 = OS の設定に追従)。選択は remote-client.ini に保存されます
4. 起動時に新しいバージョンがないか自動で確認し、あれば知らせます。
設定の「アップデート」ボタンを押すと、ダウンロードしてこの
フォルダのファイルを置き換え、再起動します
(remote-client.ini はそのまま残ります)
EOF

# ポータブル tar.gz (portable.marker 同梱 = 更新はファイル置き換え方式)
STAGE=$(mktemp -d)
cp "$OUT/remote-client" "$OUT/remote-client.ini" "$OUT/README.txt" "$STAGE"/
: > "$STAGE/portable.marker"
RELABS=$(cd "$REL" && pwd)
tar -czf "$RELABS/android-remote-linux.tar.gz" -C "$STAGE" .
rm -rf "$STAGE"
echo "OK: $REL/android-remote-linux.tar.gz"
