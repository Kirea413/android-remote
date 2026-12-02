#!/usr/bin/env python3
"""bridge: 家の Linux PC で動く橋渡しデーモン (複数台対応)。

WireGuard の内側アドレス (既定は例示の 10.10.0.2:5555。
環境変数 BRIDGE_LISTEN_HOST / BRIDGE_LISTEN_PORT で変更する) でだけ待ち受け、
中継サーバーからの接続を、指定された Android 端末上の
scrcpy-server へつなぐ。USB で複数台つないでおけば台ごとに
独立したセッションを持てる。

接続プロトコル (中継サーバーが先頭に1行送る):
  LIST\n                     -> 端末一覧を JSON 1行で返して切断
  DEVICE <serial> <role>\n   -> その端末へのデータ接続として扱う
                                role は video / control のどちらか
  DEVICE -\n                 -> 利用可能な最初の端末
  ROTATE <serial>\n          -> その端末の画面回転を1段階進める
                                (user_rotation を 0→1→2→3 と巡回させ、
                                自動回転は止めたまま固定する)。
                                応答は "OK <next>\n" / "ERR <理由>\n" の1行。
                                回転の実行は家の PC のローカル adb で行う
                                (クライアント PC 側の adb は使わない)。

直接接続モード (relay を介さない LAN 内直接接続):
  環境変数 BRIDGE_DIRECT_PORT を設定したときだけ、もう1つのリスナーを
  開く (既定は OFF)。このリスナーへの接続は、最初に
    AUTH <token>\n            -> "OK\n" を返し、以降は通常の先頭行
                                 プロトコル (LIST / DEVICE / SNAP /
                                 ROTATE / ADB) として扱う。
                                 トークンが違う場合は "ERR auth\n" を
                                 返して切断する。
  を要求する。トークンは BRIDGE_DIRECT_TOKEN で指定する共有の合言葉で、
  relay のアカウント認証の代わりになる。通信自体は平文 (暗号化は
  WireGuard 経由の通常経路が担う) なので、信頼できる LAN の中だけで
  使うこと。トークンは推測されにくい長いランダム文字列にすること。

直接 Web モード (ブラウザから bridge へ直接接続):
  環境変数 BRIDGE_WEB_PORT を設定したときだけ、HTTP/WebSocket の
  ゲートウェイを開く (既定は OFF、認証トークンは直接接続モードと
  共通の BRIDGE_DIRECT_TOKEN。トークンが空なら開かない)。
  ブラウザは生 TCP を開けないため、TCP の先頭行プロトコルの代わりに
  relay の Web API と同じ形 (POST ではなく GET /me・/devices・
  /preview + /ws の WebSocket) を bridge 自身が提供する。
  あわせて Web クライアントの静的ページも配信するので、LAN 内では
    http://<bridge の IP>:<BRIDGE_WEB_PORT>/
  を開けば、そのまま直接モードで使える (同一オリジンの ws:// 接続)。
  配信ページの置き場所は BRIDGE_WEB_DIR (既定はリポジトリの
  webclient/dist)。公開ページ (https) からは平文のこのゲートウェイへ
  mixed content で接続できないため、外から使う場合は cloudflared 等の
  トンネルで https 化した URL をクライアントの直接モードに入れる。
  平文である点は直接接続モードと同じなので、信頼できる範囲でのみ
  使うこと。トンネル URL は実質公開アドレスになるため、URL と
  トークンの両方を秘密として扱うこと。

セッション (DEVICE の接続一式) が終わったら、その端末の
accelerometer_rotation を 1 (自動回転) に戻す。クライアントが
落ちてもブリッジ側で必ず復元される。切断直後の再接続で誤って
戻さないよう、数秒の猶予を置いてから復元する。

クライアントは端末ごとに2本接続する (scrcpy の仕様):
  1本目 = 映像 (H.264), 2本目 = 操作チャネル。
  中継を挟むと到着順が入れ替わることがあるため、役割は到着順ではなく
  中継が付けた role で決める。

使い方:
  - Android を USB 接続し、USB デバッグを許可しておく
  - scrcpy-server (scrcpy 公式リリースの server バイナリ) を
    このファイルと同じ場所に置く
  - python3 bridge.py

バッテリー情報:
  LIST 応答の各端末に battery (残量 %) と charging (充電中か) を
  付ける。取得は dumpsys battery で、端末ごとに15秒キャッシュする
  (LIST のたびに adb を叩かない)。取れない端末では付けないだけで、
  端末行自体は落とさない。

端末消失の即時切断:
  在席監視スレッドが1秒間隔で adb devices を確認し、セッション中の
  端末が消えた (電源切れ・バッテリー切れ・USB 抜け等) ことを検知
  したら、そのセッションの全ソケットを即座に閉じて中継・クライアント
  へ EOF を返す。クライアントが最後のフレームで固まったままにならず、
  すぐに切断して一覧へ戻れるようにするため。映像フレームの無受信は
  切断の根拠にしない (静止画面では間隔が空くため誤切断になる)。

端末→PC クリップボード同期の補完:
  Android 16 では scrcpy-server (shell 権限) のクリップボード読み
  取りが null になり、純正の端末→PC 同期が動かない。代わりに制御
  セッション中だけ、com.android.shell の権限
  (READ_CLIPBOARD_IN_BACKGROUND) で IClipboard.getPrimaryClip を
  adb 経由で約1秒間隔に読み、変化を DeviceMessage TYPE_CLIPBOARD
  として制御ストリームのフレーム境界に注入する。端末がロック中は
  読めない (その間は注入しない)。クライアント自身が設定した値の
  echo と送信済みの値の再送はしない。詳細は ClipboardSync 参照。

PC→端末 クリップボードのマルチユーザー補完:
  scrcpy-server は user 0 文脈で動くため、マルチユーザー端末では
  クライアントの SET_CLIPBOARD が現在のユーザーのクリップに届か
  ない。制御タップが SET_CLIPBOARD を観測したら、同じテキストを
  IClipboard.setPrimaryClip で現在のユーザーへも書く (元のメッ
  セージはそのままサーバーへ流す)。単一ユーザー端末では従来と
  等価。書き込みは SDK 35 以上でのみ行い、失敗は静かに無視する。
"""

import base64
import hashlib
import hmac
import http.server
import json
import mimetypes
import os
import select
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
SERVER_JAR = os.path.join(HERE, "scrcpy-server")
# ↓ scrcpy-server のバージョンに合わせる (server バイナリと必ず一致させる)
SCRCPY_VERSION = "3.3.1"

# WireGuard 内アドレスでのみ待ち受ける。既定値は例示アドレスなので、
# 実環境では環境変数で自分の WireGuard アドレスを指定すること。
LISTEN_HOST = os.environ.get("BRIDGE_LISTEN_HOST", "10.10.0.2")
LISTEN_PORT = int(os.environ.get("BRIDGE_LISTEN_PORT", "5555"))
BASE_FORWARD_PORT = 27183   # 台ごとに +1 していく
RESTORE_DELAY = 3.0         # セッション終了後、回転復元までの猶予 (秒)

# 直接接続モード (relay を介さない LAN 内直接接続)。既定は OFF で、
# BRIDGE_DIRECT_PORT と BRIDGE_DIRECT_TOKEN の両方を設定したときだけ
# 有効になる。ポートだけ設定してトークンが空の場合は有効化しない
# (素通しになる構成を誤って公開しないため)。
DIRECT_HOST = os.environ.get("BRIDGE_DIRECT_HOST", "0.0.0.0")
_direct_port = os.environ.get("BRIDGE_DIRECT_PORT", "").strip()
DIRECT_PORT = int(_direct_port) if _direct_port else None
DIRECT_TOKEN = os.environ.get("BRIDGE_DIRECT_TOKEN", "")
DIRECT_ENABLED = DIRECT_PORT is not None and DIRECT_TOKEN != ""

# 直接 Web モード (ブラウザ向け HTTP/WebSocket ゲートウェイ)。既定は OFF で、
# BRIDGE_WEB_PORT と BRIDGE_DIRECT_TOKEN (直接接続と共通) の両方が
# 設定されたときだけ有効になる。待ち受けは BRIDGE_WEB_HOST で変更できる。
WEB_HOST = os.environ.get("BRIDGE_WEB_HOST", "0.0.0.0")
_web_port = os.environ.get("BRIDGE_WEB_PORT", "").strip()
WEB_PORT = int(_web_port) if _web_port else None
WEB_ENABLED = WEB_PORT is not None and DIRECT_TOKEN != ""


def _web_dir():
    """Web クライアントの静的ページの置き場所。無ければ None
    (ゲートウェイは API と WebSocket だけを提供し、ルートには
    案内ページを返す)。"""
    env = os.environ.get("BRIDGE_WEB_DIR", "").strip()
    if env:
        return env if os.path.isdir(env) else None
    for cand in (os.path.join(HERE, "..", "webclient", "dist"),
                 os.path.join(HERE, "webclient", "dist")):
        cand = os.path.normpath(cand)
        if os.path.isdir(cand):
            return cand
    return None


def _direct_auth_ok(line: str) -> bool:
    """直接接続の認証行 "AUTH <token>" を検証する (定数時間比較)。"""
    if not line.startswith("AUTH "):
        return False
    return hmac.compare_digest(line[5:], DIRECT_TOKEN)


def adb(*args, **kw):
    return subprocess.run(["adb", *args], capture_output=True, text=True, **kw)


def _adb_devices_raw():
    """adb devices -l の標準出力。adb 自体が失敗したら None。"""
    r = adb("devices", "-l")
    if r.returncode != 0:
        return None
    return r.stdout or ""


_battery_cache = {}  # serial -> (取得時刻, {"battery": int, "charging": bool} | None)
BATTERY_TTL = 15.0    # バッテリー情報のキャッシュ秒数


def battery_info(serial: str):
    """端末のバッテリー残量と充電状態を返す。取れなければ None。
    dumpsys battery の level と status / powered を読む。
    status: 2=充電中, 5=満充電 (どちらも給電ありとして charging=True)。
    端末ごとに BATTERY_TTL 秒キャッシュし、LIST のたびに叩かない。"""
    now = time.time()
    ent = _battery_cache.get(serial)
    if ent is not None and now - ent[0] < BATTERY_TTL:
        return ent[1]
    info = None
    r = adb("-s", serial, "shell", "dumpsys", "battery")
    if r.returncode == 0:
        level = None
        status = None
        powered = False
        for line in (r.stdout or "").splitlines():
            line = line.strip()
            if line.startswith("level:"):
                try:
                    level = int(line.split(":", 1)[1].strip())
                except ValueError:
                    pass
            elif line.startswith("status:"):
                try:
                    status = int(line.split(":", 1)[1].strip())
                except ValueError:
                    pass
            elif "powered: true" in line:
                powered = True
        if level is not None:
            info = {"battery": level,
                    "charging": bool(powered or status in (2, 5))}
    _battery_cache[serial] = (now, info)
    return info


# --- 端末→PC クリップボード同期の補完 (Android 16 対策) ---
#
# Android 16 では scrcpy-server (shell 権限) からの
# クリップボード読み取りが ClipboardService に null を返され、
# 純正の GET_CLIPBOARD / autosync では端末→PC 方向が動かない。
# 一方 com.android.shell は READ_CLIPBOARD_IN_BACKGROUND を保持して
# おり (ClipboardService の clipboardAccessAllowed がこの権限で
# 読み取りを許可する。コメントにも "Shell can access the clipboard
# for testing purposes." とある)、Binder 越しに
# IClipboard.getPrimaryClip を呼ぶ経路 (adb shell service call) は、
# 端末がロック解除状態のときに限り現在クリップを返す
# (ロック中は isDeviceLocked のゲートで null になる)。
# そこで制御セッションがアクティブな間だけ、ブリッジが約1秒間隔で
# この経路をポーリングし、変化を検知したら正式な DeviceMessage
# TYPE_CLIPBOARD を制御ストリームのフレーム境界にだけ注入する。
# クリップボードは Android ユーザーごとに別なので、ポーリング対象は
# セッション開始時に解決した「現在のユーザー」 (current_user_id)。
# user 0 固定だと、別プロファイルが現在の端末では現在のユーザーの
# コピーが読めない (ロック状態もユーザーごとに違う)。
# クライアント (ネイティブ版) は TYPE_CLIPBOARD の処理を既に持つ
# ので、クライアント側の変更は要らない。Web 版は制御ソケットの
# バイナリを受信しても無視する実装のため影響しない。
#
# PC→端末方向の補完 (マルチユーザー対策):
# scrcpy-server は shell = user 0 の文脈でクリップを設定するため、
# 現在のユーザーが user 0 でない端末 (例: user 10 が
# 現在のユーザー) では、アプリ側に貼り付けが届かない。そこで制御
# タップが観測した SET_CLIPBOARD のテキストを、setPrimaryClip で
# 現在のユーザーへも書き込む。書き込み Parcel (ClipData) は
# service call の引数で組み立てる: CLI には String8 型が無いため、
# CharSequence の文字列部は i32 ワードに詰めて運ぶ。レイアウトは
# 読み取りで検証済みの実機形式のミラー (Android 16 ではアイテム
# 数の前に余分な 0 ワードが1つ入る。Android 15 の AOSP ソースでは
# このワードは無いため SDK で切り替える)。confidences は null だと
# ClipDescription の読み取りが NPE になる (実機で確認) ため空の
# Bundle を入れる。引数に deviceId がある AIDL 世代 (SDK 35 以上)
# だけを対象とし、それ未満では書き込まない (失敗しても従来動作は
# 壊れない: 元の SET_CLIPBOARD は常にサーバーへ素通しする)。

CLIP_POLL_INTERVAL = 1.0     # クリップボードのポーリング間隔 (秒)
CLIP_MAX_BYTES = 1_000_000   # 注入するテキストの上限 (UTF-8 バイト数)
CLIP_WRITE_MIN_SDK = 35      # 書き込み対象の最小 SDK (Android 15)
CLIP_WRITE_EXTRA_WORD_SDK = 36  # 余分な 0 ワードが入る SDK (Android 16)
CLIP_WRITE_MAX_BYTES = 16_384   # 書き込みテキストの上限 (argv で運ぶため)
CLIP_SET_RECENT = 8          # echo 抑制で覚えるクライアント設定値の数


def _parcel_bytes_from_service_output(out: str):
    """`adb shell service call` の16進ダンプ出力から Parcel の
    バイト列を復元する。ダンプは4バイトごとの単語表示で、各行末に
    ASCII 列が付くため、引用符より前だけを見て単語を拾う。
    行頭のオフセット (0x00000000:) は値ではないので除く。"""
    words = []
    for line in (out or "").splitlines():
        seg = line.split("'", 1)[0]
        seg = seg.replace("Result: Parcel(", " ")
        parts = seg.split()
        for i, tok in enumerate(parts):
            if tok.startswith("0x") and tok.endswith(":"):
                continue  # 行頭オフセット
            if len(tok) == 8 and all(c in "0123456789abcdefABCDEF" for c in tok):
                words.append(int(tok, 16))
    if not words:
        return None
    return b"".join(struct.pack("<I", w) for w in words)


class _ParcelError(Exception):
    pass


class _ParcelReader:
    """Android Parcel のリトルエンディアン読み取り (必要分だけ)。
    形式は AOSP の ClipData / ClipDescription の writeToParcel に合わせる。"""

    def __init__(self, data: bytes):
        self.d = data
        self.o = 0
        self.last_charseq_spanned = False

    def i32(self):
        if self.o + 4 > len(self.d):
            raise _ParcelError("eof i32")
        v = struct.unpack_from("<i", self.d, self.o)[0]
        self.o += 4
        return v

    def i64(self):
        if self.o + 8 > len(self.d):
            raise _ParcelError("eof i64")
        v = struct.unpack_from("<q", self.d, self.o)[0]
        self.o += 8
        return v

    def string16(self):
        """Parcel.writeString16: 文字数 (i32、-1=null) + UTF-16LE +
        終端 NUL。位置は4バイト境界に揃う。"""
        n = self.i32()
        if n < 0:
            return None
        nbytes = (n + 1) * 2
        if nbytes > 64 * 1024 * 1024 or self.o + nbytes > len(self.d):
            raise _ParcelError("string16 too long")
        raw = self.d[self.o:self.o + n * 2]
        self.o += nbytes
        self.o = (self.o + 3) & ~3
        return raw.decode("utf-16-le", "replace")

    def char_sequence(self):
        """TextUtils.writeToParcel (Android 16 で確認): kind (i32) の
        後に writeString8 で文字列が続く。kind 1 = String、kind 0 =
        Spanned (本文の後ろにスパン列が続く)、null の CharSequence は
        kind 1 + String8 の null (-1) で書かれる。Spanned のスパン列は
        安全に読み飛ばせないので、直後に続くフィールドを読む呼び出し
        側が判断できるよう self.last_charseq_spanned に記録する
        (本文そのものはこのメソッドで読める)。"""
        kind = self.i32()
        if kind not in (0, 1):
            raise _ParcelError(f"char_sequence kind {kind}")
        self.last_charseq_spanned = (kind == 0)
        return self.string8()

    def string8(self):
        """Parcel.writeString8: バイト数 (i32、-1=null) + UTF-8 + 終端 NUL。"""
        n = self.i32()
        if n < 0:
            return None
        if n > 64 * 1024 * 1024 or self.o + n + 1 > len(self.d):
            raise _ParcelError("string8 too long")
        raw = self.d[self.o:self.o + n]
        self.o += n + 1
        self.o = (self.o + 3) & ~3
        return raw.decode("utf-8", "replace")

    def string_list(self):
        n = self.i32()
        if n < 0:
            return None
        if n > 10000:
            raise _ParcelError("string_list too long")
        return [self.string16() for _ in range(n)]

    def skip_length_prefixed(self):
        """Bundle / PersistableBundle: 先頭 i32 = マジック "BNDL" の
        後ろに続くデータのバイト数 (Parcel.writeBundle の仕様で、
        長さにマジックの4バイトは含まれない。実機 Parcel で検証済み)。
        対象が null の場合は -1 だけが書かれ、後続データはない。"""
        n = self.i32()
        if n == -1:
            return
        if n < 0 or self.o + n > len(self.d):
            raise _ParcelError("bundle length")
        if self.o + 4 <= len(self.d) and \
                struct.unpack_from("<I", self.d, self.o)[0] == 0x4C444E42:
            n += 4  # "BNDL" マジック分 (長さには含まれていない)
            if self.o + n > len(self.d):
                raise _ParcelError("bundle length")
        self.o += n

    def skip_typed_object(self):
        """writeTypedObject: i32 フラグのみ。非 null (1) の中身は
        解析できないので呼び出し側で失敗扱いにできるよう例外にする。"""
        flag = self.i32()
        if flag != 0:
            raise _ParcelError("non-null typed object")


def _parse_clipdata_text(data: bytes):
    """getPrimaryClip の応答 Parcel から最初のテキストを取り出す。
    取れなければ None (例外応答・null クリップ・非テキスト・解析失敗)。"""
    try:
        r = _ParcelReader(data)
        if r.i32() != 0:
            return None  # Binder 例外応答
        if r.i32() == 0:
            return None  # ClipData が null (ロック中・権限なし・空)
        # ClipDescription
        r.char_sequence()        # label
        if r.last_charseq_spanned:
            raise _ParcelError("spanned label")  # スパン列を読み飛ばせない
        r.string_list()          # mimeTypes
        r.skip_length_prefixed()  # extras (PersistableBundle)
        ts = r.i64()             # timeStamp
        if ts < 0 or ts > (1 << 62):
            raise _ParcelError("timestamp sanity")
        r.i32()                  # isStyledText (boolean)
        status = r.i32()         # classificationStatus
        if status < 0 or status > 100:
            raise _ParcelError("classification sanity")
        r.skip_length_prefixed()  # confidences (Bundle)
        # ClipData 本体
        if r.i32() != 0:
            return None  # アイコン付きクリップは対象外 (安全側)
        count = r.i32()
        if count == 0:
            # Android 16 の実機応答では、アイコンとアイテム数の間に
            # 余分な 0 が1ワード入る場合がある (実機 Parcel で確認)。
            count = r.i32()
        if count < 1 or count > 10000:
            raise _ParcelError("item count sanity")
        for _ in range(count):
            text = r.char_sequence()
            if text:
                return text  # 後続 (html・typed object 群) は読まない
            if r.last_charseq_spanned:
                return None  # スパン列を読み飛ばせず次へ進めない
            r.string8()          # htmlText
            for _ in range(5):   # intent / intentSender / uri / activityInfo / textLinks
                r.skip_typed_object()
        return None
    except (_ParcelError, struct.error, IndexError):
        return None


def current_user_id(serial: str):
    """端末の現在の Android ユーザー ID (取れなければ 0)。
    クリップボードはユーザーごとに別管理で、IClipboard の呼び出しに
    渡す userId が違うと別プロファイルのクリップを見てしまう
    (マルチユーザー端末では user 0 固定だと現在のユーザーのコピーが
    永遠に読めない)。`am get-current-user` で解決する。"""
    try:
        r = adb("-s", serial, "shell", "am", "get-current-user", timeout=5)
    except (OSError, subprocess.TimeoutExpired):
        return 0
    if r.returncode != 0:
        return 0
    try:
        uid = int((r.stdout or "").strip())
    except ValueError:
        return 0
    return uid if uid >= 0 else 0


def read_clipboard_text(serial: str, user_id: int = 0):
    """端末の現在クリップボードのテキストを読む (取れなければ None)。
    IClipboard.getPrimaryClip (トランザクション 4) を com.android.shell
    の身分で呼ぶ。引数の attributionTag に文字列リテラルを渡すのは、
    service call の "null" が null 文字列ではなく null バインダー
    オブジェクト (24バイト) として書かれてしまうため。
    user_id は対象端末の現在のユーザー (current_user_id で解決した値)。
    引数レイアウトは (pkg, attributionTag, userId, deviceId) の順で、
    deviceId は既定デバイスの 0 固定。"""
    try:
        r = adb("-s", serial, "shell", "service", "call", "clipboard", "4",
                "s16", "com.android.shell", "s16", "com.android.shell",
                "i32", str(user_id), "i32", "0", timeout=5)
    except (OSError, subprocess.TimeoutExpired):
        return None
    if r.returncode != 0:
        return None
    data = _parcel_bytes_from_service_output(r.stdout or "")
    if data is None:
        return None
    return _parse_clipdata_text(data)


def _clip_string8_words(text: str):
    """Parcel.writeString8 相当を i32 ワード列 (符号付き10進文字列)
    にする: 先頭がバイト数、続いて UTF-8 バイト列 + 終端 NUL を
    4バイト境界に詰めたもの。service call の CLI には s8 型が無い
    ため、文字列を i32 引数の列として運ぶのに使う。"""
    raw = text.encode("utf-8")
    payload = raw + b"\x00"
    while len(payload) % 4:
        payload += b"\x00"
    words = [str(len(raw))]
    for off in range(0, len(payload), 4):
        words.append(str(struct.unpack_from("<i", payload, off)[0]))
    return words


def _set_clipboard_args(user_id: int, text: str, sdk: int, now_ms: int):
    """IClipboard.setPrimaryClip (トランザクション 1) の service call
    引数列 (adb の "shell" 以降) を組み立てる。レイアウトは読み取りで
    検証済みの ClipData / ClipDescription の writeToParcel 形式の
    ミラー。ラベルは null、mime は text/plain のみ、extras は null、
    confidences は空 Bundle (null は実機で NPE になるため)。"""
    a = ["service", "call", "clipboard", "1"]
    a += ["i32", "1"]                        # ClipData present
    # ClipDescription
    a += ["i32", "1", "i32", "-1"]           # label: kind=1 + String8 null
    a += ["i32", "1", "s16", "text/plain"]   # mimeTypes
    a += ["i32", "-1"]                       # extras (PersistableBundle null)
    a += ["i64", str(now_ms)]                # timeStamp
    a += ["i32", "0"]                        # isStyledText
    a += ["i32", "0"]                        # classificationStatus
    # confidences: 空 Bundle = 長さ4 + magic "BNDL" + エントリ数 0
    a += ["i32", "4", "i32", str(0x4C444E42), "i32", "0"]
    # ClipData 本体
    a += ["i32", "0"]                        # icon なし
    if sdk >= CLIP_WRITE_EXTRA_WORD_SDK:
        a += ["i32", "0"]                    # Android 16 実機形式の余分な 0
    a += ["i32", "1"]                        # item 1件
    a += ["i32", "1"]                        # item text: kind=1 (String)
    for w in _clip_string8_words(text):
        a += ["i32", w]
    a += ["i32", "-1"]                       # htmlText null
    a += ["i32", "0"] * 5                    # intent/intentSender/uri/activityInfo/textLinks
    # 呼び出し引数 (pkg, attributionTag, userId, deviceId)
    a += ["s16", "com.android.shell", "s16", "com.android.shell",
          "i32", str(user_id), "i32", "0"]
    return a


def write_clipboard_text(serial: str, user_id: int, sdk: int, text: str):
    """現在のユーザーのクリップボードへテキストを書く (成功で True)。
    IClipboard.setPrimaryClip を com.android.shell の身分で呼ぶ。
    SDK 35 未満と大きすぎるテキストは試みない。失敗はすべて静かに
    False を返す (呼び出し側は従来動作を続ける)。応答 Parcel の
    先頭が例外ヘッダ 0 のときだけ成功とみなす。"""
    if not sdk or sdk < CLIP_WRITE_MIN_SDK:
        return False
    if len(text.encode("utf-8")) > CLIP_WRITE_MAX_BYTES:
        return False
    args = _set_clipboard_args(user_id, text, sdk, int(time.time() * 1000))
    try:
        r = adb("-s", serial, "shell", *args, timeout=10)
    except (OSError, subprocess.TimeoutExpired):
        return False
    if r.returncode != 0:
        return False
    data = _parcel_bytes_from_service_output(r.stdout or "")
    if data is None or len(data) < 4:
        return False
    return struct.unpack_from("<i", data, 0)[0] == 0


class _DeviceMessageFramer:
    """サーバー→クライアント方向 (DeviceMessage) のフレーム分割。
    完全なフレームだけを取り出し、未知の type が来たら raw モードに
    落ちる (その場合は呼び出し側が以後素通しに切り替え、注入を止める)。
      type 0 (CLIPBOARD): u32 長 + 本文
      type 1 (ACK_CLIPBOARD): u64 シーケンス (計9バイト)
      type 2 (UHID_OUTPUT): u16 id + u16 長 + 本文"""

    def __init__(self):
        self.buf = bytearray()
        self.raw = False

    def feed(self, data: bytes):
        self.buf += data

    def next_frame(self):
        """完全なフレームがあればそのバイト列を返す。なければ None。
        raw モードでは常に None (バッファは呼び出し側がそのまま流す)。"""
        if self.raw or not self.buf:
            return None
        t = self.buf[0]
        if t == 0:
            if len(self.buf) < 5:
                return None
            ln = struct.unpack_from(">I", self.buf, 1)[0]
            if ln > 64 * 1024 * 1024:
                self.raw = True
                return None
            if len(self.buf) < 5 + ln:
                return None
            frame = bytes(self.buf[:5 + ln])
            del self.buf[:5 + ln]
            return frame
        if t == 1:
            if len(self.buf) < 9:
                return None
            frame = bytes(self.buf[:9])
            del self.buf[:9]
            return frame
        if t == 2:
            if len(self.buf) < 5:
                return None
            ln = struct.unpack_from(">H", self.buf, 3)[0]
            if len(self.buf) < 5 + ln:
                return None
            frame = bytes(self.buf[:5 + ln])
            del self.buf[:5 + ln]
            return frame
        self.raw = True
        return None

    def take_rest(self):
        rest = bytes(self.buf)
        self.buf.clear()
        return rest


# クライアント→サーバー方向 (ControlMessage) の固定長テーブル。
# 可変長のものは _control_message_len でフィールドから求める。
_CONTROL_FIXED_LEN = {
    0: 14,   # INJECT_KEYCODE
    2: 32,   # INJECT_TOUCH_EVENT
    3: 21,   # INJECT_SCROLL_EVENT
    4: 2,    # BACK_OR_SCREEN_ON
    5: 1,    # EXPAND_NOTIFICATION_PANEL
    6: 1,    # EXPAND_SETTINGS_PANEL
    7: 1,    # COLLAPSE_PANELS
    8: 2,    # GET_CLIPBOARD
    10: 2,   # SET_DISPLAY_POWER
    11: 1,   # ROTATE_DEVICE
    14: 3,   # UHID_DESTROY
    15: 1,   # OPEN_HARD_KEYBOARD_SETTINGS
    17: 1,   # RESET_VIDEO
}


def _control_message_len(buf):
    """先頭メッセージの全長を返す。まだ足りなければ 0、
    未知の type や不整合なら -1 (タップを諦める合図)。"""
    if not buf:
        return 0
    t = buf[0]
    if t in _CONTROL_FIXED_LEN:
        return _CONTROL_FIXED_LEN[t]
    if t == 1:   # INJECT_TEXT: u32 長 + 本文
        if len(buf) < 5:
            return 0
        return 5 + struct.unpack_from(">I", buf, 1)[0]
    if t == 9:   # SET_CLIPBOARD: seq u64 + paste u8 + u32 長 + 本文
        if len(buf) < 14:
            return 0
        return 14 + struct.unpack_from(">I", buf, 10)[0]
    if t == 12:  # UHID_CREATE: id/vendor/product u16 + 名前 u8 長 + u16 長の説明
        if len(buf) < 8:
            return 0
        name_len = buf[7]
        desc_off = 8 + name_len
        if len(buf) < desc_off + 2:
            return 0
        desc_len = struct.unpack_from(">H", buf, desc_off)[0]
        return desc_off + 2 + desc_len
    if t == 13:  # UHID_INPUT: id u16 + u16 長 + 本文
        if len(buf) < 5:
            return 0
        return 5 + struct.unpack_from(">H", buf, 3)[0]
    if t == 16:  # START_APP: u8 長 + 名前
        if len(buf) < 2:
            return 0
        return 2 + buf[1]
    return -1


class _ControlTap:
    """クライアント→サーバー方向を観測だけして、クライアント自身が
    SET_CLIPBOARD で設定した最新テキストを記録する (echo 防止用)。
    流れるバイト列には一切触らない。解析が合わなくなったら静かに諦める。"""

    def __init__(self, on_set_clipboard):
        self.buf = bytearray()
        self.dead = False
        self.on_set_clipboard = on_set_clipboard

    def feed(self, data: bytes):
        if self.dead:
            return
        self.buf += data
        while True:
            n = _control_message_len(self.buf)
            if n == 0:
                return
            if n < 0 or n > 16 * 1024 * 1024:
                self.dead = True
                self.buf.clear()
                return
            if len(self.buf) < n:
                return
            if self.buf[0] == 9:
                ln = struct.unpack_from(">I", self.buf, 10)[0]
                try:
                    text = bytes(self.buf[14:14 + ln]).decode("utf-8")
                except UnicodeDecodeError:
                    text = None
                if text is not None:
                    self.on_set_clipboard(text)
            del self.buf[:n]


class ClipboardSync:
    """制御セッション中のクリップボード双方向補完。
    端末→PC: ポーリングで変化を検知し、注入待ちテキストを1つ保持
    する。実際の注入は splice のサーバー→クライアント pump が
    フレーム境界で行う。クライアント自身が設定した値 (echo) と、
    送信済みの値は再送しない。セッション開始直後の最初の読み取り
    は基準値として記録するだけで注入しない (接続しただけで PC 側
    のクリップボードを上書きしないため)。
    PC→端末: 制御タップが SET_CLIPBOARD を観測したら、同じテキ
    ストを現在のユーザーへも書き込む (write_clipboard_text)。
    書き込みは専用スレッドで行い、制御ストリームの転送は止めない。
    自分が書いた値がポーリングで読み戻されても、クライアント設定
    値の履歴で echo として抑制する。"""

    def __init__(self, serial: str):
        self.serial = serial
        self.user_id = 0     # セッション開始時に現在のユーザーへ解決する
        self.sdk = 0         # 同じく開始時に解決する (書き込み可否の判定)
        self.lock = threading.Lock()
        self.stop_event = threading.Event()
        self.baseline_done = False
        self.last_device = None    # 端末側で最後に読めたテキスト
        self.client_set = None     # クライアントが SET_CLIPBOARD した最新値
        self.client_set_recent = []  # echo 抑制用の履歴 (新しい順、最大 CLIP_SET_RECENT)
        self.pending = None        # 注入待ちテキスト (最新1件のみ)
        self.sent_last = None      # 最後に注入したテキスト
        self.tap = _ControlTap(self._note_client_set)
        self.thread = None
        # PC→端末の書き込み (最新1件だけを保持して専用スレッドで実行)
        self._write_pending = None
        self._write_event = threading.Event()
        self._written_last = None  # 最後に書き込み成功したテキスト
        self.writer_thread = None

    def _note_client_set(self, text: str):
        with self.lock:
            self.client_set = text
            if text in self.client_set_recent:
                self.client_set_recent.remove(text)
            self.client_set_recent.insert(0, text)
            del self.client_set_recent[CLIP_SET_RECENT:]
            need_write = (text != self._written_last
                          and text != self.last_device)
            if need_write:
                self._write_pending = text
        if need_write:
            self._write_event.set()

    def start(self):
        # 現在のユーザーと SDK はセッション単位で1回だけ解決する
        # (毎秒のポーリングで余計な adb を叩かないため)。
        # device_sdk は回転処理と共用の既存関数 (失敗時は None)。
        self.user_id = current_user_id(self.serial)
        try:
            self.sdk = device_sdk(self.serial) or 0
        except Exception:
            self.sdk = 0
        self.thread = threading.Thread(target=self._poll_loop, daemon=True)
        self.thread.start()
        self.writer_thread = threading.Thread(target=self._writer_loop,
                                              daemon=True)
        self.writer_thread.start()

    def stop(self):
        self.stop_event.set()
        self._write_event.set()

    def _writer_loop(self):
        while not self.stop_event.is_set():
            self._write_event.wait(0.5)
            self._write_event.clear()
            with self.lock:
                text = self._write_pending
                self._write_pending = None
            if text is None:
                continue
            try:
                ok = write_clipboard_text(self.serial, self.user_id,
                                          self.sdk, text)
            except Exception:
                ok = False
            if ok:
                with self.lock:
                    self._written_last = text
            elif self.sdk >= CLIP_WRITE_MIN_SDK:
                # 書き込み対象の世代で実際に試みて失敗したときだけ記録
                # (対象外の SDK では毎回出てしまうため出さない)。
                print(f"bridge: 現在のユーザーへのクリップボード書き込み"
                      f"に失敗 (serial={self.serial} user={self.user_id} "
                      f"sdk={self.sdk})", flush=True)

    def _poll_loop(self):
        while not self.stop_event.is_set():
            try:
                text = read_clipboard_text(self.serial, self.user_id)
            except Exception:
                text = None
            if text is not None:
                self._on_device_text(text)
            self.stop_event.wait(CLIP_POLL_INTERVAL)

    def _on_device_text(self, text: str):
        with self.lock:
            if not self.baseline_done:
                self.baseline_done = True
                self.last_device = text
                return
            if text == self.last_device:
                return
            self.last_device = text
            if text == self.client_set or text in self.client_set_recent:
                return  # クライアント自身が設定した値の echo
            if text == self.sent_last:
                return  # 送信済み
            if len(text.encode("utf-8")) > CLIP_MAX_BYTES:
                print(f"bridge: クリップボードが大きすぎるため注入を省略 "
                      f"({self.serial})", flush=True)
                return
            self.pending = text

    def take_pending(self):
        """注入待ちがあれば取り出して送信済みに記録する。"""
        with self.lock:
            text = self.pending
            if text is not None:
                self.pending = None
                self.sent_last = text
            return text


def _clipboard_frame(text: str) -> bytes:
    payload = text.encode("utf-8")
    return b"\x00" + struct.pack(">I", len(payload)) + payload


def list_devices():
    """adb devices -l を [{serial, model, state, battery?, charging?}] にして返す。
    battery / charging は取れた端末にだけ付ける (後方互換な追加フィールド)。"""
    out = []
    raw = _adb_devices_raw()
    if raw is None:
        return out
    for line in raw.splitlines():
        line = line.strip()
        if not line or line.startswith("List of devices"):
            continue
        parts = line.split()
        if len(parts) < 2:
            continue
        serial, state = parts[0], parts[1]
        model = serial
        for p in parts[2:]:
            if p.startswith("model:"):
                model = p[len("model:"):].replace("_", " ")
        out.append({"serial": serial, "model": model, "state": state})
    for d in out:
        if d["state"] == "device":
            info = battery_info(d["serial"])
            if info:
                d.update(info)
    return out


def _present_serials():
    """state=device で見えている端末の serial 集合。
    adb 自体が失敗した場合は None (「全端末が消えた」と誤判定しない)。"""
    raw = _adb_devices_raw()
    if raw is None:
        return None
    present = set()
    for line in raw.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[1] == "device":
            present.add(parts[0])
    return present


_sdk_cache = {}


def device_sdk(serial: str):
    """端末の Android SDK レベルを返す (取得できなければ None)。
    セッション中に変わることはないのでキャッシュする。"""
    if serial not in _sdk_cache:
        sdk = None
        r = adb("-s", serial, "shell", "getprop", "ro.build.version.sdk")
        if r.returncode == 0:
            try:
                sdk = int((r.stdout or "").strip())
            except ValueError:
                sdk = None
        _sdk_cache[serial] = sdk
    return _sdk_cache[serial]


def rotate_device(serial: str):
    """端末の画面回転を1段階進める。成功したら (True, next) を返す。
    ローカル adb で user_rotation を読み、次値 (0→1→2→3 巡回) を
    自動回転オフのまま書き込む (エミュレータと同じ方式)。

    fixed-to-user-rotation の扱いは Android の世代で分ける:
    - 新しい Android (SDK 35 以上): 設定だけでは前面アプリ (ランチャー
      等) が要求する向きが優先され、横向きに固定しても表示が回らない
      (Android 16 端末で実測)。cmd window
      fixed-to-user-rotation を有効にするとアプリの要求より
      user_rotation が優先され、実際に画面が回る。
    - 古い Android (SDK 34 以下): 設定だけで画面が回る (Android 12 の
      端末で実測)。逆に fixed を有効にすると、縦固定アプリ
      (ランチャー) が横画面の中でレターボックス表示になり、横画面
      アプリも user_rotation の向きから動けなくなる。fixed は使わず、
      過去に有効化された残りがあれば既定へ戻して掃除する。"""
    r = adb("-s", serial, "shell", "settings", "get", "system", "user_rotation")
    if r.returncode != 0:
        return False, f"get user_rotation failed: {r.stderr.strip()[:80]}"
    try:
        cur = int((r.stdout or "").strip())
    except ValueError:
        cur = 0  # 未設定 (null) は 0 として扱う
    nxt = (cur + 1) % 4
    for key, val in (("accelerometer_rotation", "0"), ("user_rotation", str(nxt))):
        r = adb("-s", serial, "shell", "settings", "put", "system", key, val)
        if r.returncode != 0:
            return False, f"put {key} failed: {r.stderr.strip()[:80]}"
    sdk = device_sdk(serial)
    if sdk is not None and sdk >= 35:
        r = adb("-s", serial, "shell", "cmd", "window",
                "fixed-to-user-rotation", "-d", "0", "enabled")
        if r.returncode != 0:
            print(f"bridge: fixed-to-user-rotation 有効化に失敗 ({serial}): "
                  f"{r.stderr.strip()[:80]}", flush=True)
    else:
        r = adb("-s", serial, "shell", "cmd", "window",
                "fixed-to-user-rotation", "-d", "0", "default")
        if r.returncode != 0:
            print(f"bridge: fixed-to-user-rotation の解除に失敗 ({serial}): "
                  f"{r.stderr.strip()[:80]}", flush=True)
    return True, nxt


def restore_auto_rotation(serial: str):
    """端末の自動回転を元に戻す (セッション終了時にブリッジ側で呼ぶ)。
    回転時に有効にした fixed-to-user-rotation も既定へ戻す。"""
    r = adb("-s", serial, "shell", "cmd", "window",
            "fixed-to-user-rotation", "-d", "0", "default")
    if r.returncode != 0:
        print(f"bridge: fixed-to-user-rotation の復元に失敗 ({serial}): "
              f"{r.stderr.strip()[:80]}", flush=True)
    r = adb("-s", serial, "shell", "settings", "put", "system",
            "accelerometer_rotation", "1")
    if r.returncode != 0:
        print(f"bridge: 自動回転の復元に失敗 ({serial}): {r.stderr.strip()[:80]}", flush=True)
    else:
        print(f"bridge: 自動回転を復元 ({serial})", flush=True)


def _close_sock(s):
    """recv でブロック中のスレッドを起こすため shutdown してから閉じる。"""
    try:
        s.shutdown(socket.SHUT_RDWR)
    except OSError:
        pass
    try:
        s.close()
    except OSError:
        pass


# ペアリング待ちの制限時間 (秒)。片方だけ接続して相手が来ない接続が
# 無期限に残ると、後から来た別セッションの接続と誤ってペアになる
# 恐れがあるため、この時間を過ぎた待ち接続は破棄する。通常の
# クライアントは全ロールをほぼ同時に接続するので 10 秒で十分。
PAIR_WAIT_TIMEOUT = 10.0


class DeviceSession:
    """1台分の scrcpy-server と接続ペアリングを管理する。"""

    def __init__(self, serial: str, slot: int):
        self.serial = serial
        self.slot = slot
        self.scid = f"{slot + 1:08d}"
        self.forward_port = BASE_FORWARD_PORT + slot
        self.server_proc = None
        self.cur_opts = None  # 起動中サーバーの (bit_rate, max_size, audio)
        self.lock = threading.Lock()
        self.waiting = {"video": None, "control": None, "audio": None}  # role -> (client, reader, opts)
        self.waiting_since = {"video": None, "control": None, "audio": None}  # role -> 待ち始めた時刻 (monotonic)
        # 生存中の splice 数 (セッション終了の検出と回転復元に使う)
        self.splice_lock = threading.Lock()
        self.active_splices = 0
        self.restore_timer = None
        # 稼働中の splice の (client, upstream) ソケット対。
        # 端末消失時に全部閉じて中継側へ即 EOF を返すために保持する
        self.live_lock = threading.Lock()
        self.live_socks = set()

    def _register_live(self, client, upstream):
        with self.live_lock:
            self.live_socks.add((client, upstream))

    def _unregister_live(self, client, upstream):
        with self.live_lock:
            self.live_socks.discard((client, upstream))

    def has_activity(self) -> bool:
        """セッションが生きているか (splice 稼働中・接続待ち・サーバー起動中)。"""
        with self.splice_lock:
            if self.active_splices > 0:
                return True
        with self.lock:
            if any(v is not None for v in self.waiting.values()):
                return True
        return self.server_proc is not None and self.server_proc.poll() is None

    def teardown(self):
        """端末消失時の即時切断。接続待ち・接続中の全ソケットを閉じて
        中継・クライアントへ即 EOF を返し、scrcpy-server も止める。
        ソケットが閉じれば splice は自然に終わり、回転復元などの
        既存の後処理 (note_splice_end) がそのまま走る。"""
        with self.lock:
            waiting = [v for v in self.waiting.values() if v is not None]
            self.waiting = {"video": None, "control": None, "audio": None}
            self.waiting_since = {"video": None, "control": None, "audio": None}
        for c, _, _ in waiting:
            _close_sock(c)
        with self.live_lock:
            live = list(self.live_socks)
        for c, u in live:
            _close_sock(c)
            _close_sock(u)
        if self.server_proc is not None:
            try:
                self.server_proc.terminate()
            except OSError:
                pass
            self.server_proc = None
            self.cur_opts = None

    def note_splice_start(self):
        """splice 開始。保留中の回転復元があれば取り消す (再接続)。"""
        with self.splice_lock:
            self.active_splices += 1
            if self.restore_timer is not None:
                self.restore_timer.cancel()
                self.restore_timer = None

    def note_splice_end(self):
        """splice 終了。全部終わったら猶予付きで自動回転を復元する。
        この端末のセッションだけが対象で、他の端末には影響しない。"""
        with self.splice_lock:
            self.active_splices -= 1
            if self.active_splices > 0:
                return
            if self.restore_timer is not None:
                self.restore_timer.cancel()
            self.restore_timer = threading.Timer(RESTORE_DELAY, self._restore_now)
            self.restore_timer.daemon = True
            self.restore_timer.start()

    def _restore_now(self):
        with self.splice_lock:
            if self.active_splices > 0:
                return  # 猶予の間に再接続した
            self.restore_timer = None
        restore_auto_rotation(self.serial)

    def adb(self, *args, **kw):
        return adb("-s", self.serial, *args, **kw)

    def ready(self) -> bool:
        return self.adb("get-state").stdout.strip() == "device"

    def start_server(self, opts) -> bool:
        """scrcpy-server を端末上で起動し、adb forward を張る。
        opts = (video_bit_rate, max_size)。起動中でも画質が違えば再起動する。"""
        if self.server_proc and self.server_proc.poll() is None:
            if self.cur_opts == opts:
                return True
            # 画質変更: 旧サーバーを止めて新しい設定で起動し直す
            self.server_proc.terminate()
            try:
                self.server_proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.server_proc.kill()
            self.server_proc = None
        if not self.ready():
            print(f"bridge: 端末 {self.serial} が見つかりません", flush=True)
            return False
        if not os.path.exists(SERVER_JAR):
            print(f"bridge: {SERVER_JAR} がありません", flush=True)
            return False
        bit_rate, max_size, audio = opts
        opts_list = [
            f"video_bit_rate={bit_rate}",
            f"max_size={max_size}",
            "max_fps=60",
            "tunnel_forward=true",
            # audio=true (既定の source=output) のとき、端末の音声出力は
            # 端末側で再生されず、こちらへ送られてくる (REMOTE_SUBMIX)
            f"audio={'true' if audio else 'false'}",
            "control=true",
            "cleanup=false",
            f"scid={self.scid}",
        ]
        self.adb("push", SERVER_JAR, "/data/local/tmp/scrcpy-server.jar")
        cmd = (
            "CLASSPATH=/data/local/tmp/scrcpy-server.jar "
            "app_process / com.genymobile.scrcpy.Server "
            + SCRCPY_VERSION + " " + " ".join(opts_list)
        )
        logf = open(f"/tmp/scrcpy-server-{self.slot}.log", "ab")
        self.server_proc = subprocess.Popen(
            ["adb", "-s", self.serial, "shell", cmd],
            stdout=logf, stderr=subprocess.STDOUT,
        )
        self.adb("forward", f"tcp:{self.forward_port}",
                 f"localabstract:scrcpy_{self.scid}")
        # サーバーが受け付け可能になるまで待つ。
        # ここで実際に接続して確認すると、その接続が scrcpy の
        # 「1本目=映像ソケット」として消費されてしまい、本物の映像が
        # 来なくなる。なので接続はせず、abstract ソケットが
        # /proc/net/unix に現れるかで判定する。
        for _ in range(50):
            r = self.adb("shell", "cat", "/proc/net/unix")
            if f"@scrcpy_{self.scid}" in r.stdout:
                self.cur_opts = opts
                return True
            if self.server_proc.poll() is not None:
                print(f"bridge: scrcpy-server ({self.serial}) が異常終了", flush=True)
                return False
            time.sleep(0.2)
        print(f"bridge: scrcpy-server ({self.serial}) の起動待ちタイムアウト", flush=True)
        return False

    def connect_upstream(self):
        """scrcpy へ接続する。サーバー側の受け付けは「接続した順」に
        映像→操作の役割が決まるため、必ずペアリング処理 (ロック内) から
        順番に呼ぶこと。"""
        last_err = None
        for _ in range(25):
            try:
                s = socket.create_connection(("127.0.0.1", self.forward_port), timeout=5)
                # create_connection の timeout が残ると、無通信の制御
                # ソケットが5秒でタイムアウトしてセッション全体が落ちる。
                s.settimeout(None)
                return s
            except OSError as e:
                last_err = e
                time.sleep(0.2)
        print(f"bridge: scrcpy ({self.serial}) へ接続失敗: {last_err}", flush=True)
        return None

    def _expire_waiting_locked(self, now):
        """制限時間を過ぎたペアリング待ち接続を破棄する (self.lock 保持中に呼ぶ)。
        片方だけ接続して相手が来なかった接続が残り続けると、後から来た
        別セッションの接続と誤ってペアになり「映像だけ流れる」等の
        原因になる。"""
        for role, ent in list(self.waiting.items()):
            if ent is None:
                continue
            since = self.waiting_since.get(role)
            if since is not None and now - since > PAIR_WAIT_TIMEOUT:
                print(f"bridge: ペアリング待ちタイムアウト ({self.serial} {role})、"
                      "接続を破棄します", flush=True)
                _close_sock(ent[0])
                self.waiting[role] = None
                self.waiting_since[role] = None

    def expire_waiting(self):
        """ペアリング待ちの制限時間チェック (在席監視ループから毎秒呼ばれる)。"""
        with self.lock:
            self._expire_waiting_locked(time.monotonic())

    def add_connection(self, client: socket.socket, reader, role: str, opts):
        """データ接続を受け付け、必要な役割が揃ったらセッション開始。
        upstream への接続順 (映像→音声→操作) で scrcpy 側の役割が決まるため、
        クライアント側の到着順ではなく role を使って順序を固定する。
        画質・音声 (opts) は映像側の接続のものを採用する。
        音声ありの場合は音声接続も揃うまで待つ (音声なしの旧クライアントや
        Web 版は映像+操作だけで従来通り開始する)。"""
        with self.lock:
            now = time.monotonic()
            self._expire_waiting_locked(now)
            old = self.waiting.get(role)
            if old is not None:
                old[0].close()  # 同じ役割の古い接続は捨てる (新しい方が有効)
            self.waiting[role] = (client, reader, opts)
            self.waiting_since[role] = now
            v = self.waiting["video"]
            c = self.waiting["control"]
            a = self.waiting["audio"]
            if v is None or c is None:
                return
            want_audio = len(v[2]) > 2 and bool(v[2][2])
            if want_audio and a is None:
                return
            pair = [v, a, c] if want_audio else [v, c]
            roles = ["video", "audio", "control"] if want_audio else ["video", "control"]
            self.waiting = {"video": None, "control": None, "audio": None}
            self.waiting_since = {"video": None, "control": None, "audio": None}
            if not self.start_server(pair[0][2]):
                for c2, _, _ in pair:
                    c2.close()
                return
            upstreams = [self.connect_upstream() for _ in pair]
            if any(up is None for up in upstreams):
                # 片方でも失敗したらペア全体を閉じる (役割のズレ防止)
                for c, _, _ in pair:
                    c.close()
                for up in upstreams:
                    if up is not None:
                        up.close()
                return
            for idx, ((c, r, _), up) in enumerate(zip(pair, upstreams)):
                self.note_splice_start()
                kw = {"on_done": self.note_splice_end, "sess": self}
                if roles[idx] == "control":
                    # 端末→PC クリップボード同期の補完 (制御接続の間だけ)
                    clip = ClipboardSync(self.serial)
                    clip.start()
                    kw["clip"] = clip
                threading.Thread(target=splice, args=(c, up, r),
                                 kwargs=kw, daemon=True).start()
            print(f"bridge: セッション開始 ({self.serial}) opts={pair[0][2]}", flush=True)


# 端末ごとのセッション管理 (シリアル -> DeviceSession)
sessions = {}
sessions_lock = threading.Lock()
next_slot = [0]


def get_session(serial: str) -> DeviceSession:
    with sessions_lock:
        sess = sessions.get(serial)
        if sess is None:
            sess = DeviceSession(serial, next_slot[0])
            next_slot[0] += 1
            sessions[serial] = sess
        return sess


# --- 端末の在席監視 (電源切れ・USB 抜けでの即時切断) ---
_watch_misses = {}  # serial -> 連続で見えなかった回数


def presence_check_once():
    """セッション中の端末が見えなくなっていたら、そのセッションを即切断する。
    判定は1回分だけ行う (テストから直接呼べるよう分離)。
    adb の一時的な失敗 (None) では何もしない。端末が見えない状態が
    2回続いたら切断する。scrcpy-server のプロセスが既に死んでいる
    場合は強い証拠なので1回で切断する。"""
    present = _present_serials()
    if present is None:
        return
    with sessions_lock:
        items = list(sessions.items())
    for serial, sess in items:
        if not sess.has_activity():
            _watch_misses.pop(serial, None)
            continue
        if serial in present:
            _watch_misses[serial] = 0
            continue
        _watch_misses[serial] = _watch_misses.get(serial, 0) + 1
        proc_dead = (sess.server_proc is not None
                     and sess.server_proc.poll() is not None)
        if _watch_misses[serial] >= 2 or proc_dead:
            print(f"bridge: 端末 {serial} の消失を検知、セッションを即時切断します",
                  flush=True)
            sess.teardown()
            _watch_misses[serial] = 0


def presence_watchdog():
    while True:
        time.sleep(1.0)
        try:
            presence_check_once()
        except Exception as e:  # 監視自体は落とさない
            print(f"bridge: 在席監視でエラー: {e}", flush=True)
        try:
            # ペアリング待ちの掃除 (新しい接続が来なくても期限切れを破棄する)
            with sessions_lock:
                all_sessions = list(sessions.values())
            for sess in all_sessions:
                sess.expire_waiting()
        except Exception as e:  # 監視自体は落とさない
            print(f"bridge: ペアリング待ち掃除でエラー: {e}", flush=True)


def splice(client: socket.socket, upstream: socket.socket, reader, on_done=None, sess=None,
           clip: ClipboardSync = None):
    """client <-> upstream を双方向に素通しする。
    reader は先頭行を読み終えたバッファ付きリーダーで、
    残りのバッファ分も順序通り流すために使う。
    on_done は splice 終了時に1回だけ呼ばれる (セッション終了検出用)。
    sess があればソケット対をセッションに登録し、端末消失時の
    teardown でまとめて閉じられるようにする。
    clip (ClipboardSync) があれば制御接続として扱い、クライアント→
    サーバー方向は観測 (SET_CLIPBOARD の記録) し、サーバー→クライアント
    方向は DeviceMessage のフレーム境界でのみクリップボード注入を行う。"""
    if sess is not None:
        sess._register_live(client, upstream)
    def pump_client_to_upstream():
        try:
            while True:
                # read1: バッファの残り+1回の受信分だけを返す。
                # read(n) は n バイト溜まるまで待つことがあり、
                # 小さい制御メッセージが遅延してしまう。
                data = reader.read1(65536)
                if not data:
                    break
                if clip is not None:
                    clip.tap.feed(data)  # 観測のみ (バイト列は変えない)
                upstream.sendall(data)
        except OSError:
            pass
        finally:
            try:
                upstream.shutdown(socket.SHUT_WR)
            except OSError:
                pass

    def pump_upstream_to_client():
        try:
            while True:
                data = upstream.recv(65536)
                if not data:
                    break
                client.sendall(data)
        except OSError:
            pass
        finally:
            try:
                client.shutdown(socket.SHUT_WR)
            except OSError:
                pass

    def pump_upstream_to_client_framed():
        """クリップボード注入つきのサーバー→クライアント pump。
        完全なフレーム単位で中継し、フレームとフレームの間にだけ
        注入する。未知のフレーム形式が来たら以後は素通しに切り替え、
        注入を止める (バイト列を壊さないための安全側フォールバック)。"""
        framer = _DeviceMessageFramer()
        try:
            while True:
                while True:
                    frame = framer.next_frame()
                    if frame is None:
                        break
                    pending = clip.take_pending()
                    if pending is not None:
                        client.sendall(_clipboard_frame(pending))
                    client.sendall(frame)
                if framer.raw:
                    rest = framer.take_rest()
                    if rest:
                        client.sendall(rest)
                    while True:
                        data = upstream.recv(65536)
                        if not data:
                            return
                        client.sendall(data)
                if not framer.buf:
                    # バッファが空 = フレーム境界上。アイドル中でも注入できる
                    pending = clip.take_pending()
                    if pending is not None:
                        client.sendall(_clipboard_frame(pending))
                r, _, _ = select.select([upstream], [], [], 0.25)
                if not r:
                    continue
                data = upstream.recv(65536)
                if not data:
                    rest = framer.take_rest()
                    if rest:
                        client.sendall(rest)
                    return
                framer.feed(data)
        except OSError:
            pass
        finally:
            if clip is not None:
                clip.stop()
            try:
                client.shutdown(socket.SHUT_WR)
            except OSError:
                pass

    if clip is not None:
        t = threading.Thread(target=pump_upstream_to_client_framed, daemon=True)
    else:
        t = threading.Thread(target=pump_upstream_to_client, daemon=True)
    t.start()
    pump_client_to_upstream()
    for s in (client, upstream):
        try:
            s.close()
        except OSError:
            pass
    if clip is not None:
        clip.stop()
    if sess is not None:
        sess._unregister_live(client, upstream)
    if on_done is not None:
        on_done()


def handle_connection(client: socket.socket, addr, direct: bool = False):
    """先頭行を読んで LIST / DEVICE を振り分ける。
    direct=True の接続 (直接接続モード) は、最初に "AUTH <token>" の
    認証行を要求する。認証が済めば通常と同じ先頭行プロトコルになる。"""
    try:
        client.settimeout(10)
        reader = client.makefile("rb")
        if direct:
            auth = reader.readline(1024).decode("utf-8", "replace").strip()
            if not _direct_auth_ok(auth):
                # 総当たりを遅くするため少し待ってから切る
                print(f"bridge: 直接接続の認証失敗 {addr}", flush=True)
                try:
                    client.sendall(b"ERR auth\n")
                except OSError:
                    pass
                time.sleep(0.5)
                client.close()
                return
            client.sendall(b"OK\n")
            print(f"bridge: 直接接続の認証OK {addr}", flush=True)
        line = reader.readline(1024).decode("utf-8", "replace").strip()
        client.settimeout(None)
    except OSError:
        client.close()
        return

    if line == "LIST":
        try:
            payload = json.dumps(list_devices()).encode() + b"\n"
            client.sendall(payload)
        except OSError:
            pass
        client.close()
        return

    if line.startswith("SNAP "):
        # 画面プレビュー用スナップショット: SNAP <serial>
        # 応答: "OK <bytes>\n" + PNG バイト列 / "ERR <msg>\n"
        serial = line.split()[1] if len(line.split()) > 1 else "-"
        if serial in ("", "-"):
            devs = [d for d in list_devices() if d["state"] == "device"]
            serial = devs[0]["serial"] if devs else ""
        try:
            if not serial:
                client.sendall(b"ERR no device\n")
            else:
                png = subprocess.run(
                    ["adb", "-s", serial, "exec-out", "screencap", "-p"],
                    capture_output=True, timeout=10,
                )
                if png.returncode == 0 and png.stdout:
                    client.sendall(f"OK {len(png.stdout)}\n".encode() + png.stdout)
                else:
                    client.sendall(b"ERR screencap failed\n")
        except (OSError, subprocess.TimeoutExpired):
            try:
                client.sendall(b"ERR screencap error\n")
            except OSError:
                pass
        client.close()
        return

    if line.startswith("ROTATE "):
        # 画面回転: ROTATE <serial> -> "OK <next>\n" / "ERR <理由>\n"
        # 実行は家の PC のローカル adb (クライアント側 adb は使わない)。
        parts = line.split()
        serial = parts[1] if len(parts) > 1 else "-"
        if serial in ("", "-"):
            devs = [d for d in list_devices() if d["state"] == "device"]
            serial = devs[0]["serial"] if devs else ""
        try:
            if not serial:
                client.sendall(b"ERR no device\n")
            else:
                ok, res = rotate_device(serial)
                if ok:
                    client.sendall(f"OK {res}\n".encode())
                    print(f"bridge: 回転 {serial} -> user_rotation={res}", flush=True)
                else:
                    client.sendall(f"ERR {res}\n".encode())
                    print(f"bridge: 回転失敗 {serial}: {res}", flush=True)
        except OSError:
            pass
        client.close()
        return

    if line == "ADB":
        # adb 転送: 家の PC の adb サーバー (127.0.0.1:5037) へ素通しする。
        # クライアント側 PC の adb がこの adb サーバーを遠隔で使うことで、
        # USB 接続中の端末がその PC の `adb devices` に列挙される。
        try:
            adb = socket.create_connection(("127.0.0.1", 5037), timeout=5)
        except OSError as e:
            print(f"bridge: adb サーバーへ接続できません: {e}", flush=True)
            client.close()
            return
        print(f"bridge: adb 転送 {addr}", flush=True)
        splice(client, adb, reader)
        return

    if line.startswith("DEVICE "):
        parts = line.split()
        serial = parts[1] if len(parts) > 1 else "-"
        role = parts[2] if len(parts) > 2 and parts[2] in ("video", "control", "audio") else None
        def _num(i, default):
            if len(parts) > i and parts[i].isdigit():
                return int(parts[i])
            return default
        audio = len(parts) > 5 and parts[5] == "1"
        opts = (_num(3, 12000000), _num(4, 1280), audio)  # (bit_rate, max_size, audio)
        if serial in ("", "-"):
            devs = [d for d in list_devices() if d["state"] == "device"]
            if not devs:
                print("bridge: 利用可能な端末がありません", flush=True)
                client.close()
                return
            serial = devs[0]["serial"]
        sess = get_session(serial)
        if role is None:
            # role が無い旧式の接続は空いている方で補う
            role = "video" if sess.waiting["video"] is None else "control"
        print(f"bridge: 接続 {addr} -> {serial} ({role})", flush=True)
        sess.add_connection(client, reader, role, opts)
        return

    print(f"bridge: 不明な先頭行: {line!r}", flush=True)
    client.close()


def _accept_loop(ls, direct: bool):
    while True:
        client, addr = ls.accept()
        threading.Thread(target=handle_connection, args=(client, addr, direct), daemon=True).start()


def _direct_listener_thread():
    """直接接続モードのリスナー。WireGuard 側の待ち受けとは独立に動かす
    (直接モードだけ使う構成では WG アドレスが無く、通常リスナーの
    bind リトライが終わらないため、こちらが巻き込まれないようにする)。"""
    while True:
        dls = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        dls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            dls.bind((DIRECT_HOST, DIRECT_PORT))
            break
        except OSError as e:
            print(f"bridge: 直接接続モードの bind 失敗 ({e})、5秒後に再試行", flush=True)
            dls.close()
            time.sleep(5)
    dls.listen(16)
    print(f"bridge: 直接接続モード {DIRECT_HOST}:{DIRECT_PORT} で待受中"
          " (トークン認証)", flush=True)
    _accept_loop(dls, True)


# --- 直接 Web モード: HTTP/WebSocket ゲートウェイ ---
#
# ブラウザは生 TCP を開けないため、先頭行プロトコルをそのままでは
# 使えない。ここでは relay の Web API と同じ形の受け口を用意する:
#   GET  /              Web クライアントの静的ページ (BRIDGE_WEB_DIR)
#   GET  /me            Bearer トークン認証 -> 許可情報 (全端末 operator)
#   GET  /devices       Bearer トークン認証 -> 端末一覧 (LIST と同じ JSON)
#   GET  /preview       Bearer トークン認証 -> スクリーンショット PNG
#   GET  /ws            WebSocket。最初のメッセージは relay と同じ
#                       JSON {token, device, role, br, ms, audio}。
#                       認証が通れば、仮想ソケット経由で既存の
#                       handle_connection (DEVICE 処理) へそのまま渡す。
# 認証トークンは直接接続モードと共通 (BRIDGE_DIRECT_TOKEN)。

_WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


class _WSConn:
    """最小限の WebSocket サーバー実装 (標準ライブラリのみ)。
    relay/ws.go と同じ範囲: バイナリ/テキスト、断片化の連結、
    ping->pong、close。送信はスレッドセーフ。"""

    def __init__(self, sock, rfile):
        self.sock = sock
        self.rfile = rfile
        self._send_lock = threading.Lock()
        self._closed = False

    def _read_exact(self, n):
        data = self.rfile.read(n)
        if data is None or len(data) < n:
            raise OSError("ws: unexpected EOF")
        return data

    def read_message(self):
        """1メッセージ分を (opcode, bytes) で返す。切断時は (None, b"")。
        ping には自動で pong を返し、close には close で応答する。"""
        payload = bytearray()
        opcode = None
        while True:
            hdr = self._read_exact(2)
            fin = hdr[0] & 0x80 != 0
            op = hdr[0] & 0x0F
            masked = hdr[1] & 0x80 != 0
            length = hdr[1] & 0x7F
            if length == 126:
                length = struct.unpack(">H", self._read_exact(2))[0]
            elif length == 127:
                length = struct.unpack(">Q", self._read_exact(8))[0]
            if length > 64 << 20:
                raise OSError("ws: frame too large")
            mask = self._read_exact(4) if masked else None
            data = bytearray(self._read_exact(length)) if length else bytearray()
            if mask:
                for i in range(len(data)):
                    data[i] ^= mask[i % 4]
            if op == 0x9:  # ping
                self._send_frame(0xA, bytes(data))
                continue
            if op == 0xA:  # pong
                continue
            if op == 0x8:  # close
                self.close()
                return None, b""
            if opcode is None:
                opcode = op
            payload += data
            if fin:
                return opcode, bytes(payload)

    def _send_frame(self, opcode, data):
        hdr = bytearray([0x80 | opcode])
        n = len(data)
        if n < 126:
            hdr.append(n)
        elif n <= 0xFFFF:
            hdr.append(126)
            hdr += struct.pack(">H", n)
        else:
            hdr.append(127)
            hdr += struct.pack(">Q", n)
        with self._send_lock:
            if self._closed:
                raise OSError("ws: closed")
            self.sock.sendall(bytes(hdr) + data)

    def send_binary(self, data):
        self._send_frame(0x2, data)

    def send_text(self, text):
        self._send_frame(0x1, text.encode())

    def close(self):
        with self._send_lock:
            if self._closed:
                return
            self._closed = True
            try:
                self.sock.sendall(b"\x88\x00")  # close フレーム
            except OSError:
                pass
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        try:
            self.sock.close()
        except OSError:
            pass


class _WSStreamReader:
    """仮想ソケットのバッファ付きリーダー。handle_connection と splice が
    使う readline / read1 だけを実装する。タイムアウト時は
    socket.timeout (= OSError) を送出する。"""

    def __init__(self, owner):
        self._owner = owner

    def _wait_data(self, deadline):
        o = self._owner
        with o._cond:
            while not o._buf and not o._eof:
                if deadline is None:
                    o._cond.wait()
                else:
                    remain = deadline - time.monotonic()
                    if remain <= 0:
                        raise socket.timeout("ws read timeout")
                    o._cond.wait(remain)

    def readline(self, limit=1024):
        o = self._owner
        deadline = None if o._timeout is None else time.monotonic() + o._timeout
        out = bytearray()
        while len(out) < limit:
            self._wait_data(deadline)
            with o._cond:
                if not o._buf:
                    break  # EOF
                nl = o._buf.find(b"\n", 0, limit - len(out))
                if nl >= 0:
                    out += o._buf[:nl + 1]
                    del o._buf[:nl + 1]
                    break
                take = min(len(o._buf), limit - len(out))
                out += o._buf[:take]
                del o._buf[:take]
                if take == 0:
                    break
        return bytes(out)

    def read1(self, n):
        o = self._owner
        deadline = None if o._timeout is None else time.monotonic() + o._timeout
        self._wait_data(deadline)
        with o._cond:
            if not o._buf:
                return b""
            take = min(len(o._buf), n)
            out = bytes(o._buf[:take])
            del o._buf[:take]
            return out


class _WSClientSocket:
    """handle_connection から見て通常の TCP ソケットのように振る舞う
    WebSocket アダプタ。受信した WS バイナリをバイトストリームとして
    蓄え、sendall は WS バイナリフレームとして送る。
    preload には DEVICE 行を入れておき、既存の先頭行ディスパッチを
    そのまま再利用する (認証はゲートウェイ側で済ませているため、
    relay が WireGuard 接続を信頼するのと同じ位置づけ)。"""

    def __init__(self, ws: _WSConn, preload: bytes):
        self._ws = ws
        self._buf = bytearray(preload)
        self._cond = threading.Condition()
        self._eof = False
        self._timeout = None
        self._closed = False
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self):
        try:
            while True:
                op, data = self._ws.read_message()
                if op is None:
                    break
                if op in (0x1, 0x2) and data:
                    with self._cond:
                        self._buf += data
                        self._cond.notify_all()
        except OSError:
            pass
        with self._cond:
            self._eof = True
            self._cond.notify_all()

    # --- ソケット風 API (handle_connection / splice / DeviceSession が使う) ---
    def settimeout(self, t):
        self._timeout = t

    def makefile(self, mode):
        return _WSStreamReader(self)

    def sendall(self, data):
        if self._closed:
            raise OSError("ws client closed")
        self._ws.send_binary(data)

    def shutdown(self, how):
        self.close()

    def close(self):
        if self._closed:
            return
        self._closed = True
        with self._cond:
            self._eof = True
            self._cond.notify_all()
        self._ws.close()

    def wait_closed(self):
        """セッション側 (splice / teardown / 待ち期限切れ) でこのアダプタが
        閉じられるまで待つ。DEVICE 接続では handle_connection が即座に
        返ってくるが、実セッションは splice スレッドで続くため、
        ゲートウェイ側はここで寿命を見届ける。"""
        with self._cond:
            while not self._closed:
                self._cond.wait(1.0)


def _web_screencap_png(serial: str):
    """プレビュー用スクリーンショット (SNAP と同じ取得方法)。"""
    try:
        r = subprocess.run(
            ["adb", "-s", serial, "exec-out", "screencap", "-p"],
            capture_output=True, timeout=10,
        )
        if r.returncode == 0 and r.stdout:
            return r.stdout
    except (OSError, subprocess.TimeoutExpired):
        pass
    return None


_WEB_NOTICE_HTML = """<!doctype html>
<html lang="ja"><head><meta charset="utf-8">
<title>android-remote bridge</title></head>
<body style="font-family: sans-serif; margin: 2em; line-height: 1.7">
<h1>android-remote bridge Web ゲートウェイ</h1>
<p>Web クライアントのファイルが見つからないため、API と WebSocket
だけが有効です。リポジトリの <code>webclient/dist</code> を置くか、
環境変数 <code>BRIDGE_WEB_DIR</code> で場所を指定してください。</p>
</body></html>
"""


class _WebGatewayHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "android-remote-bridge"

    def log_message(self, fmt, *args):  # アクセスログは bridge の流儀で抑制
        pass

    # ---------- 共通 ----------
    def _cors(self):
        origin = self.headers.get("Origin")
        if origin:
            self.send_header("Access-Control-Allow-Origin", origin)
            self.send_header("Vary", "Origin")
            self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
            self.send_header("Access-Control-Allow-Headers",
                             "Authorization, Content-Type")
            self.send_header("Access-Control-Max-Age", "86400")

    def _send(self, code, body, ctype="application/json; charset=utf-8"):
        if isinstance(body, str):
            body = body.encode()
        self.send_response(code)
        self._cors()
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if body:
            self.wfile.write(body)

    def _authed(self):
        auth = self.headers.get("Authorization", "")
        if auth.startswith("Bearer "):
            return hmac.compare_digest(auth[7:], DIRECT_TOKEN)
        return False

    def _require_auth(self):
        if self._authed():
            return True
        self._send(401, json.dumps({"error": "unauthorized"}))
        return False

    # ---------- HTTP ----------
    def do_OPTIONS(self):
        self.send_response(204)
        self._cors()
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_POST(self):
        self._send(404, json.dumps({"error": "not found"}))

    def do_GET(self):
        parsed = urllib.parse.urlparse(self.path)
        path = parsed.path
        if path == "/ws":
            self._handle_ws()
            return
        if path == "/me":
            if not self._require_auth():
                return
            devices = {d["serial"]: "operator" for d in list_devices()}
            self._send(200, json.dumps({
                "user": "direct", "admin": False, "role": "user",
                "devices": devices,
            }))
            return
        if path == "/devices":
            if not self._require_auth():
                return
            self._send(200, json.dumps(list_devices()))
            return
        if path == "/preview":
            if not self._require_auth():
                return
            serial = urllib.parse.parse_qs(parsed.query).get("device", [""])[0]
            if not serial:
                devs = [d for d in list_devices() if d["state"] == "device"]
                serial = devs[0]["serial"] if devs else ""
            png = _web_screencap_png(serial) if serial else None
            if png is None:
                self._send(502, json.dumps({"error": "screencap failed"}))
                return
            self._send(200, png, "image/png")
            return
        self._serve_static(path)

    def _serve_static(self, path):
        webdir = _web_dir()
        if webdir is None:
            if path in ("/", ""):
                self._send(200, _WEB_NOTICE_HTML, "text/html; charset=utf-8")
            else:
                self._send(404, json.dumps({"error": "not found"}))
            return
        rel = "index.html" if path in ("/", "") else path.lstrip("/")
        full = os.path.normpath(os.path.join(webdir, rel))
        if not full.startswith(os.path.abspath(webdir)):
            self._send(404, json.dumps({"error": "not found"}))
            return
        if not os.path.isfile(full):
            # SPA のため、拡張子のないパスは index.html に寄せる
            if "." not in os.path.basename(rel):
                full = os.path.join(webdir, "index.html")
            if not os.path.isfile(full):
                self._send(404, json.dumps({"error": "not found"}))
                return
        try:
            with open(full, "rb") as f:
                data = f.read()
        except OSError:
            self._send(404, json.dumps({"error": "not found"}))
            return
        ctype = mimetypes.guess_type(full)[0] or "application/octet-stream"
        if full.endswith(".js"):
            ctype = "text/javascript; charset=utf-8"
        elif full.endswith(".html"):
            ctype = "text/html; charset=utf-8"
        elif full.endswith(".css"):
            ctype = "text/css; charset=utf-8"
        self.send_response(200)
        self._cors()
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        if os.path.basename(full) in ("index.html", "version.json"):
            self.send_header("Cache-Control", "no-cache")
        self.end_headers()
        self.wfile.write(data)

    # ---------- WebSocket ----------
    def _handle_ws(self):
        if self.headers.get("Upgrade", "").lower() != "websocket":
            self._send(400, json.dumps({"error": "not websocket"}))
            return
        key = self.headers.get("Sec-WebSocket-Key", "")
        if not key:
            self._send(400, json.dumps({"error": "missing key"}))
            return
        accept = base64.b64encode(
            hashlib.sha1((key + _WS_GUID).encode()).digest()).decode()
        self.close_connection = True
        raw = self.connection
        raw.sendall((
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            f"Sec-WebSocket-Accept: {accept}\r\n\r\n").encode())
        ws = _WSConn(raw, self.rfile)
        addr = self.client_address
        try:
            raw.settimeout(5)
            op, msg = ws.read_message()
            if op is None:
                return
            hello = {}
            if op == 0x1:
                try:
                    hello = json.loads(msg.decode("utf-8", "replace"))
                except ValueError:
                    hello = {}
            token = hello.get("token") or (msg.decode("utf-8", "replace")
                                           if op == 0x1 else "")
            if not token or not hmac.compare_digest(str(token), DIRECT_TOKEN):
                print(f"bridge: Web ゲートウェイの認証失敗 {addr}", flush=True)
                return
            role = hello.get("role")
            if role not in ("video", "control", "audio"):
                return
            device = hello.get("device") or "-"

            def _num(key, default="-"):
                v = hello.get(key)
                return str(v) if isinstance(v, int) and v > 0 else default

            audio = "1" if hello.get("audio") else "0"
            line = (f"DEVICE {device} {role} {_num('br')} {_num('ms')} "
                    f"{audio}\n").encode()
            raw.settimeout(None)
            print(f"bridge: Web 接続 {addr} -> {device} ({role})", flush=True)
            adapter = _WSClientSocket(ws, line)
            handle_connection(adapter, addr, direct=False)
            # DEVICE の場合、実セッションは splice スレッドで続いており、
            # ソケットの寿命はセッション側が管理する (終了時に splice が
            # client を閉じる)。ここで先に WS を閉じると映像が即切れる
            # ため、アダプタが閉じられるまで待つ。
            adapter.wait_closed()
        except OSError:
            pass
        finally:
            try:
                ws.close()
            except Exception:
                pass


def _web_gateway_thread():
    """直接 Web モードのゲートウェイ。直接リスナーと同様、通常リスナーの
    bind リトライに巻き込まれないよう独立スレッドで起動する。"""
    while True:
        try:
            httpd = http.server.ThreadingHTTPServer((WEB_HOST, WEB_PORT),
                                                    _WebGatewayHandler)
            break
        except OSError as e:
            print(f"bridge: Web ゲートウェイの bind 失敗 ({e})、5秒後に再試行",
                  flush=True)
            time.sleep(5)
    httpd.daemon_threads = True
    webdir = _web_dir()
    print(f"bridge: Web ゲートウェイ http://{WEB_HOST}:{WEB_PORT}/ で待受中"
          f" (トークン認証、配信ページ: {webdir or 'なし (API のみ)'})",
          flush=True)
    httpd.serve_forever()


def main():
    threading.Thread(target=presence_watchdog, daemon=True).start()
    if DIRECT_PORT is not None and not DIRECT_TOKEN:
        print("bridge: BRIDGE_DIRECT_PORT が設定されていますが BRIDGE_DIRECT_TOKEN が"
              "空のため、直接接続モードは無効です", flush=True)
    if DIRECT_ENABLED:
        threading.Thread(target=_direct_listener_thread, daemon=True).start()
    if WEB_PORT is not None and not DIRECT_TOKEN:
        print("bridge: BRIDGE_WEB_PORT が設定されていますが BRIDGE_DIRECT_TOKEN が"
              "空のため、Web ゲートウェイは無効です", flush=True)
    if WEB_ENABLED:
        threading.Thread(target=_web_gateway_thread, daemon=True).start()
    ls = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    # 再起動直後は WireGuard のアドレスがまだ無いことがあるので、
    # バインドできるまで待ち続ける (systemd の Restart と合わせて常駐化)
    while True:
        try:
            ls.bind((LISTEN_HOST, LISTEN_PORT))
            break
        except OSError as e:
            print(f"bridge: bind 失敗 ({e})、5秒後に再試行", flush=True)
            time.sleep(5)
    ls.listen(16)
    print(f"bridge: {LISTEN_HOST}:{LISTEN_PORT} で待受中 (複数台対応)", flush=True)
    while True:
        client, addr = ls.accept()
        threading.Thread(target=handle_connection, args=(client, addr), daemon=True).start()


if __name__ == "__main__":
    sys.exit(main())
