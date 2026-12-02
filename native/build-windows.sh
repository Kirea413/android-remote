#!/bin/sh
# Windows 版 (remote-client.exe) のクロスビルド (Linux + MinGW-w64)。
# 依存SDKは ../dist/win-sdk/ に展開済みのものを使う (SDL2 / SDL2_ttf /
# FFmpeg shared / libcurl)。SDL2_gfx は gfx_shim.h で代替する。
# 成果物: ../dist/windows/remote-client.exe + 実行に必要な DLL 一式
set -e
cd "$(dirname "$0")"
SDK=../dist/win-sdk
OUT=${AR_OUT:-../dist/windows}
REL=../dist/release
VER=$(sed -n 's/^#define APP_VERSION "\(.*\)"$/\1/p' version.h)
MG=x86_64-w64-mingw32
# MSYS2 の新しい binutils は /mingw64/bin に接頭辞なしの名前しか置かない
# (接頭辞付きは対象ディレクトリ配下のみ) ため、実在する方のコマンド名を使う。
# Linux クロス環境では従来どおり接頭辞付きが選ばれる。
pick() { if command -v "$1" >/dev/null 2>&1; then echo "$1"; else echo "$2"; fi; }
WINDRES=$(pick $MG-windres windres)
CC=$(pick $MG-gcc gcc)
STRIP=$(pick $MG-strip strip)
SDL2=$SDK/sdl2-x/SDL2-2.30.9/$MG
TTF=$SDK/sdlttf-x/SDL2_ttf-2.22.0/$MG
FF=$(echo $SDK/ffmpeg-x/ffmpeg-*)
CURL=$(echo $SDK/curl-x/curl-*)


mkdir -p "$OUT"

# アプリケーションマニフェスト (高DPI宣言) をリソース化する
$WINDRES app.rc -O coff -o /tmp/app_res.o

# SDL2_gfx は使わず、main.c が使う4関数だけの自前シム (gfx_shim.h) で置き換える
$CC -O2 -DUSE_GFX_SHIM -DSDL_MAIN_HANDLED -mwindows -o "$OUT/remote-client.exe" main.c /tmp/app_res.o \
  -I"$SDL2/include" -I"$SDL2/include/SDL2" -I"$TTF/include" -I"$TTF/include/SDL2" -I"$FF/include" -I"$CURL/include" \
  -L"$SDL2/lib" -L"$TTF/lib" -L"$FF/lib" -L"$CURL/lib" \
  -lSDL2 -lSDL2_ttf -lavcodec -lavutil -lcurl -lws2_32 -lcrypt32 -lwldap32 -ladvapi32 \
  -pthread -lm -static-libgcc

# 実行に必要な DLL だけを同梱する (exe の import + avcodec の依存分。
# バージョン番号付きの名前は FFmpeg の版で変わるため glob で拾う)
cp "$SDL2/bin/SDL2.dll" "$OUT/"
cp "$TTF/bin/SDL2_ttf.dll" "$OUT/"
cp "$FF"/bin/avcodec-*.dll "$FF"/bin/avutil-*.dll "$FF"/bin/swresample-*.dll "$OUT/"
cp "$CURL/bin/libcurl-x64.dll" "$OUT/"
# 公式DLLはデバッグ情報付きで巨大なため strip して配布サイズを抑える
$STRIP "$OUT/remote-client.exe" "$OUT"/*.dll

# 設定ファイル (ホスト名・ユーザー名・テーマ。パスワードは保存されない)。
# 配布先の既定値は環境変数 AR_DIST_HOST / AR_DIST_USER で渡す。
# 未指定なら値なしの雛形だけを置く (実在の接続先を配布物に含めない)。
{
  echo "# android-remote 設定ファイル"
  echo "# このファイルが exe と同じフォルダにあると、ログイン画面に"
  echo "# 最初から入力された状態になります。書き換え・削除もできます。"
  echo "# 中継モードで設定できるのは host / user / theme だけです"
  echo "# (パスワードは保存されません)。"
  echo "# theme は auto (OS 追従) / light / dark。アプリ内の「外観」ボタンでも変わります。"
  if [ -n "${AR_DIST_HOST:-}" ]; then echo "host=$AR_DIST_HOST"; else echo "#host=example.com"; fi
  if [ -n "${AR_DIST_USER:-}" ]; then echo "user=$AR_DIST_USER"; else echo "#user=your-name"; fi
  echo "#"
  echo "# 直接接続モード (relay を介さず LAN 内の bridge へ直接つなぐ) の場合は"
  echo "# 次の4行を有効にします。トークンは bridge 側の設定と一致させてください。"
  echo "#mode=direct"
  echo "#direct_host=192.168.1.10"
  echo "#direct_port=5556"
  echo "#direct_token=your-token"
} > "$OUT/remote-client.ini"

cat > "$OUT/README.txt" <<'EOF'
android-remote クライアント (Windows版)

【使い方】
1. このフォルダの中身を全部、同じフォルダに置いたまま使ってください
   (DLL が exe と同じフォルダにないと起動しません)
2. remote-client.exe をダブルクリックするとログイン画面が開きます
   - ユーザー名とパスワードを入力してください (パスワードは * で表示)
   - 同じフォルダの remote-client.ini に host と user を書いておくと、
     最初から入力された状態になります (パスワードは保存されません)
   - 接続先ホストを変えるときは、ログイン画面の「詳細設定」を開いてください
3. 「接続」ボタンを押す (または Enter) とデバイス一覧が開きます
   接続したい端末のカードをクリックすると、その端末の画面が開きます
   切断したときもデバイス一覧に戻ります
   ログインに失敗すると、画面の中に赤字で理由が出ます
   一覧では端末の現在の画面がカードに大きく表示されます
   (数秒ごとに更新。自分が使っている端末も自分の画面だけ見えます)
4. 管理者アカウントでログインすると、左メニューの「管理」→
   「ユーザー管理」から、ユーザーの作成・削除、利用中の接続の
   切断・利用権の移譲ができます (F8 キーでも開けます)
5. レイアウトは4種類あります (画面上のボタンかキーで切替):
   F5=左サイドバー / F9=右サイドバー / F6=フローティング / F7=コンソール
   フローティングでは、ツールバーやピルを背景ドラッグで好きな場所へ
   動かせます。ツールバー右寄りの「長方形」ボタンで横並び/縦並びも
   選べます (ボタンには今のバーの形がそのまま出ます)
   ボタンや設定の行にマウスを乗せると色が変わります。
   持ち手にマウスを乗せると開いた手のカーソルになり、掴んで
   ドラッグしている間は握った手のカーソルになります
   (Chrome 本体のカーソルと同じ、Chromium 公式の本物カーソルです)
6. 画面の向き
   - 「画面回転」ボタン (または Ctrl+R) で、端末自体の画面を
     90°ずつ回せます (エミュレータと同じ方式です。端末の自動回転を
     止めて向きを固定します。切断すると自動回転に戻ります)
     ランチャーなど縦向きを要求するアプリが前面でも回ります
     ※ 回転は、スマホがつながっている家のパソコン側で実行されます。
     このパソコンに adb は不要で、adb転送が OFF でも回せます。
     ボタンを押すと表示はその場で回ります。端末の回転が
     確定したら表示は端末の向きにそろいます。回転できなかった
     場合は、表示だけが回転したままになり、理由が画面下部の
     ステータスに表示されます (タッチ座標も合わせて変換されます)
   - 設定の「端末の画面も回す」を OFF にすると、回転ボタンは
     常に表示だけを回すようになります
   - 端末側でアプリが横画面になったり縦に戻ったりすると、
     それに合わせて表示とウィンドウサイズが自動で最適化されます
     (設定の「回転に合わせて最適化」を OFF にすると止められます。
     ウィンドウを最大化している間はサイズ変更しません)
7. 端末の切り替え
   - サイドバーのデバイス欄で、切り替えたい端末をクリックするだけ
   - Ctrl+Tab で次の端末、Ctrl+Shift+Tab で前の端末へ順に切り替え
   - Alt+1〜9 で一覧の順番に直接切り替えもできます
   - フローティング表示では、右上の端末名ピルをクリックすると
     次の端末へ切り替わります
   - 切り替えは裏側で進むので画面は固まりません。切り替え中は
     前の端末の画面が薄暗く残り、新しい端末の映像が来たら
     そのまま置き換わります
   - 接続のたびに操作の回線が生きているか確認しています。
     万一「映像は出るのに操作だけ届かない」状態になったら
     自動で1回つなぎ直し、それでも直らなければ理由を
     表示して切断します (操作できないまま残ることはありません)
8. ロック解除 (画面が真っ黒でも解除できます)
   Android の仕様で、パスワード/PIN の入力画面は映像に映りません
   (真っ黒になります)。これは故障ではなく、盗み見防止の保護です
   「ロック解除」ボタン (または F10) を押すと、画面を起こして
   スワイプし、パスワード入力欄が開きます。表示される入力欄に
   パスワードを打って Enter を押せば、そのまま端末へ送られて
   解除されます (入力は ● で隠れます。このパソコンから外へは
   出ません)
9. クリップボード共有 (テキストのみ)
   - 端末でコピーした文字列は、このパソコンにも入ります
     (コピーしてから概ね1秒ほどで届きます)
   - このパソコンでコピーした文字列は、端末へ送られます
   - 接続中に Ctrl+V を押すと、パソコンのクリップボードの内容が
     端末の入力欄へ貼り付けられます
   - 接続中に Ctrl+C を押すと、端末で選択中の文字列をコピーして
     パソコン側へ取り込みます
   - ※ クリップボード共有は、端末の画面ロックが解除されている間だけ
     効きます (ロック中は読み書きできません)。接続した時点で既に入っていた
     内容は送られず、接続後にコピーしたものが届きます。読み取りの際、
     端末にクリップボードへアクセスした旨の通知が出ることがあります
   - ※ 端末に複数のユーザープロファイルがある場合も、今使っている
     プロファイルとの間で双方向にやり取りできます (実機で確認
     済み)。Android 15 より古い端末では、複数のプロファイルがある場合に
     「パソコン → 端末」が今使っているプロファイルに届かないことが
     あります
10. 音声はこのパソコンから出ます (端末からは出ません)
   接続中、端末の音声出力 (音楽・通知音・アラームなど) は端末の
   スピーカーから出なくなり、全部このパソコンで再生されます
   切断すると端末側に戻ります
   設定の「音声」トグルで OFF にもできます (OFF にすると再接続します。
   その場合、音は端末側だけで鳴ります)
11. 右クリックは「戻る」ではなく、右クリックとして端末に送られます
   画面の文字やボタン類はアンチエイリアス表示で、縁が滑らかになります
   (GPU が使える環境で自動で有効になります)
12. adb転送: 接続中は、このパソコンの adb から遠隔の端末を操作できます
   (このパソコンに adb がインストールされていることが前提です)
   特別な指定は不要で、adb devices と打つだけで接続中の端末が
   一覧に出ます (Android Studio のデバイス一覧にも出ます)。
   adb shell や adb install アプリ.apk もそのまま使えます。
   このパソコンに USB でつないだ端末も、今まで通り一緒に出ます。
   切断すると adb は元の状態に戻ります (端末が消えたときなど、
   予期しない切断でも同じです)。
   設定の「adb転送」トグルで OFF にもできます

13. 外観 (ダーク/ライト) とアップデート
   - 設定の「外観」ボタンで 自動 (OS の設定に追従) / ライト / ダーク を
     切り替えられます。選択は remote-client.ini の theme= に保存されます
   - 起動時に新しいバージョンがないか自動で確認し、あれば画面下部に
     知らせます。設定の「アップデート」ボタンを押すと、その場で
     ダウンロードして更新します (このポータブル版はファイルが
     置き換わり、remote-client.ini はそのまま残ります)。
     インストーラー版ではインストーラーが起動して更新します
   - 現在のバージョンは、ログイン画面の右上と、サイドバー下部の
     ユーザー名の右側に表示されます

【開けないとき】
- 「WindowsによってPCが保護されました」と出たら:
  「詳細情報」→「実行」を押してください (未署名の自作アプリのため出ます)
- エラーダイアログに DLL の名前 (例: ○○.dll が見つかりません) が
  出ていたら、その名前を教えてください
EOF
echo "OK: $OUT/remote-client.exe (v$VER)"
ls -la "$OUT"

# リリース成果物: ポータブル zip (portable.marker 同梱 = 更新時に
# ファイル置き換え方式になる)。インストーラー版はこの $OUT を入力に
# installer/windows.iss (Inno Setup) で作る (GitHub Actions 側)。
mkdir -p "$REL"
RELABS=$(cd "$REL" && pwd)
STAGE=$(mktemp -d)
cp -r "$OUT"/. "$STAGE"/
: > "$STAGE/portable.marker"
rm -f "$RELABS/android-remote-windows-portable.zip"
if command -v zip >/dev/null 2>&1; then
  (cd "$STAGE" && zip -qr "$RELABS/android-remote-windows-portable.zip" .)
else
  (cd "$STAGE" && python3 -m zipfile -c "$RELABS/android-remote-windows-portable.zip" .)
fi
rm -rf "$STAGE"
echo "OK: $REL/android-remote-windows-portable.zip"
