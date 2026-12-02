#!/bin/sh
# macOS 版 (RemoteClient.app) のビルド。Mac 上で実行すること。
#   brew install sdl2 sdl2_ttf sdl2_gfx ffmpeg curl pkg-config
# 成果物: ../dist/macos/RemoteClient.app と
#         ../dist/release/android-remote-macos.zip (portable.marker 同梱)
#   ダブルクリックすると接続先・ユーザー名・パスワードを聞いて起動する。
#   ターミナルからは .app 内の remote-client.bin を直接叩いてもよい。
set -e
cd "$(dirname "$0")"
OUT=../dist/macos
REL=../dist/release
APP=$OUT/RemoteClient.app
VER=$(sed -n 's/^#define APP_VERSION "\(.*\)"$/\1/p' version.h)
BUNDLE_ID=app.android-remote.client

# Homebrew の sdl2_gfx bottle には SDL2_gfx.pc が含まれないため、
# pkg-config で見つからない場合は実ライブラリを直接指定する
# (ヘッダは include/SDL2 配下にあり、sdl2 の cflags でも辿れる)。
if pkg-config --exists SDL2_gfx 2>/dev/null; then
  GFX=$(pkg-config --cflags --libs SDL2_gfx)
else
  BREW_PREFIX=$(command -v brew >/dev/null 2>&1 && brew --prefix || echo /opt/homebrew)
  GFX="-I$BREW_PREFIX/include/SDL2 -L$BREW_PREFIX/lib -lSDL2_gfx"
fi

clang -O2 -o /tmp/remote-client-bin main.c \
  $(pkg-config --cflags --libs sdl2 SDL2_ttf libavcodec libavutil libcurl) $GFX -pthread

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" "$REL"
cp /tmp/remote-client-bin "$APP/Contents/MacOS/remote-client.bin"
# ポータブル判定マーカー (更新時は .app ごと置き換える方式になる)
: > "$APP/Contents/MacOS/portable.marker"

cat > "$APP/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>RemoteClient</string>
  <key>CFBundleDisplayName</key><string>android-remote</string>
  <key>CFBundleIdentifier</key><string>$BUNDLE_ID</string>
  <key>CFBundleVersion</key><string>$VER</string>
  <key>CFBundleShortVersionString</key><string>$VER</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleExecutable</key><string>RemoteClient</string>
  <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
PLIST

cat > "$APP/Contents/MacOS/RemoteClient" <<LAUNCH
#!/bin/sh
# ダブルクリック起動用ランチャー: 接続情報をダイアログで聞いて本体を起動する。
# 前回値は defaults に保存する (パスワードは保存しない)。
DIR=\$(dirname "\$0")
HOST=\$(osascript -e 'text returned of (display dialog "接続先ホスト (VPS)" default answer (do shell script "defaults read $BUNDLE_ID host 2>/dev/null || echo \\"\\""))' 2>/dev/null) || exit 0
USER=\$(osascript -e 'text returned of (display dialog "ユーザー名" default answer (do shell script "defaults read $BUNDLE_ID user 2>/dev/null || echo \\"\\""))' 2>/dev/null) || exit 0
PASS=\$(osascript -e 'text returned of (display dialog "パスワード" default answer "" with hidden answer)' 2>/dev/null) || exit 0
[ -n "\$HOST" ] && defaults write $BUNDLE_ID host "\$HOST"
[ -n "\$USER" ] && defaults write $BUNDLE_ID user "\$USER"
exec "\$DIR/remote-client.bin" "\$HOST" "\$USER" "\$PASS"
LAUNCH
chmod +x "$APP/Contents/MacOS/RemoteClient" "$APP/Contents/MacOS/remote-client.bin"
echo "OK: $APP (v$VER)"

# リリース成果物 (zip)。macOS では ditto が .app の属性を保てるので優先する
RELABS=$(cd "$REL" && pwd)
rm -f "$RELABS/android-remote-macos.zip"
if command -v ditto >/dev/null 2>&1; then
  ditto -c -k --sequesterRsrc --keepParent "$APP" "$RELABS/android-remote-macos.zip"
else
  (cd "$OUT" && zip -qry "$RELABS/android-remote-macos.zip" RemoteClient.app)
fi
echo "OK: $REL/android-remote-macos.zip"
