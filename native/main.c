/* android-remote ネイティブクライアント (Windows / Mac / Linux)
 *
 * 依存: SDL2, SDL2_ttf, SDL2_gfx, FFmpeg (libavcodec/libavutil), libcurl
 * ビルド方法は README.md を参照。アイコンは Lucide (ISC) を icons.h に埋め込み。
 *
 * 使い方:
 *   remote-client <VPSのホスト> <ユーザー名> <パスワード> [--device <serial>] [--list]
 *     --device <serial>  接続先の端末を指定 (省略時は最初の端末)
 *     --list             端末一覧を表示して終了
 *   ポートは環境変数 AR_HTTPS_PORT (既定 8444) / AR_TCP_PORT (既定 8443)
 *   フォントは環境変数 AR_FONT で上書き可。
 *
 * 直接接続モード (relay を介さず、LAN 内の bridge へ直接つなぐ):
 *   remote-client --direct <bridgeのホスト>[:<ポート>] [--token <トークン>]
 *                 [--device <serial>] [--list]
 *     トークンは環境変数 AR_DIRECT_TOKEN でも渡せる。ポート既定は 5556。
 *     bridge 側で直接モードを有効化 (BRIDGE_DIRECT_PORT /
 *     BRIDGE_DIRECT_TOKEN) しておくこと。GUI ログイン画面でも
 *     モード切替 (Ctrl+M / ピル) から選べ、ini の mode=direct と
 *     direct_host / direct_port / direct_token でも指定できる。
 *     直接モードでは管理コマンド (--users 等) と管理画面は使えない。
 *
 * UI: 4レイアウト切替 (F5=左サイドバー / F6=フローティング / F7=コンソール / F9=右サイドバー)
 *   A サイドバー: 左にデバイス・操作・設定を集約 (Web版と同構成)
 *   B フローティング: 映像最大、下部に半透明ツールバー
 *   C コンソール: 右に端末情報・実測統計・画質スライダー
 *
 * 処理の流れ:
 *   1. HTTPS で /login し、セッショントークンを得る
 *   2. TCP を2本張り (映像/操作)。先頭行で "SESSION <token> <device> <role> <br> <ms>"
 *      役割はクライアントが宣言する (中継を挟むと到着順が保証できないため)
 *   3. 映像は libavcodec でデコードし SDL に表示、入力は scrcpy 制御形式で送信
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include <SDL.h>
#include <SDL_ttf.h>
#ifdef USE_GFX_SHIM
#include "gfx_shim.h" /* Windows等 SDL2_gfx が無い環境向けの最小代替 */
#else
#include <SDL2_gfxPrimitives.h>
#endif
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <curl/curl.h>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#include "icons.h"
#include "cursors.h"
#include "version.h" /* APP_VERSION / UPDATE_REPO の単一の出所 */
#include "ime_state.h" /* 半角/全角 (IME サブタイプ) の状態判定 */

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
typedef SOCKET sock_t;
#define CLOSESOCK closesocket
#define SOCK_INVALID INVALID_SOCKET
#else
#include <sys/socket.h>
#include <sys/time.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
typedef int sock_t;
#define CLOSESOCK close
#define SOCK_INVALID ((sock_t)-1)
#endif

#include "update.h" /* GitHub Releases による自動アップデート (update.h) */

/* shutdown の方向指定は Windows では SD_BOTH。別スレッドが recv/accept で
   ブロックしているソケットは、close だけでは起きないことがあるため、
   停止時はプラットフォームを問わず shutdown してから close する */
#ifdef _WIN32
#define AR_SHUT_RDWR SD_BOTH
#else
#define AR_SHUT_RDWR SHUT_RDWR
#endif
static void sock_shutdown_close(sock_t s) {
    if (s == SOCK_INVALID) return;
    shutdown((int)s, AR_SHUT_RDWR);
    CLOSESOCK(s);
}

/* ---------- 小物 ---------- */
static uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static uint64_t rd64(const uint8_t *p) {
    return ((uint64_t)rd32(p) << 32) | rd32(p + 4);
}
static void wr16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)(v >> 32)); wr32(p + 4, (uint32_t)v); }

/* 子プロセス (adb 起動など) にソケットを引き継がせない。
   引き継ぐと adb デーモンがポートを掴んだまま離さなくなる。 */
static void set_cloexec(sock_t s) {
#ifndef _WIN32
    int fl = fcntl((int)s, F_GETFD);
    if (fl >= 0) fcntl((int)s, F_SETFD, fl | FD_CLOEXEC);
#else
    (void)s; /* CreateProcess はハンドルを継承しない設定で呼ぶ */
#endif
}

static sock_t tcp_connect(const char *host, int port) {
    char portstr[16];
    snprintf(portstr, sizeof portstr, "%d", port);
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, portstr, &hints, &res) != 0) return SOCK_INVALID;
    sock_t s = SOCK_INVALID;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == SOCK_INVALID) continue;
        set_cloexec(s);
        if (connect(s, ai->ai_addr, (int)ai->ai_addrlen) == 0) break;
        CLOSESOCK(s);
        s = SOCK_INVALID;
    }
    freeaddrinfo(res);
    return s;
}

static bool send_all(sock_t s, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    while (len > 0) {
        int n = send(s, p, (int)len, 0);
        if (n <= 0) return false;
        p += n; len -= n;
    }
    return true;
}

static bool ctrl_recv_exact(sock_t s, void *buf, size_t len) {
    char *p = (char *)buf;
    while (len > 0) {
        int n = recv(s, p, (int)len, 0);
        if (n <= 0) return false;
        p += n; len -= n;
    }
    return true;
}

/* 受信タイムアウトを設定する (sec=0 で解除)。接続の挨拶フェーズで
   相手が無言のまま固まるのを防ぐために使う */
static void set_recv_timeout(sock_t s, int sec) {
#ifdef _WIN32
    DWORD tv = (DWORD)sec * 1000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof tv);
#else
    struct timeval tv = {sec, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
#endif
}

/* ---------- ログイン / 端末一覧 (libcurl) ---------- */
struct strbuf { char *data; size_t len; };
static size_t curl_write(void *ptr, size_t size, size_t nmemb, void *ud) {
    struct strbuf *sb = (struct strbuf *)ud;
    size_t n = size * nmemb;
    sb->data = realloc(sb->data, sb->len + n + 1);
    memcpy(sb->data + sb->len, ptr, n);
    sb->len += n;
    sb->data[sb->len] = 0;
    return n;
}

/* strbuf へバイト列を足す (ソケット受信でも使うための素の追記) */
static void sb_append(struct strbuf *sb, const void *ptr, size_t n) {
    sb->data = realloc(sb->data, sb->len + n + 1);
    memcpy(sb->data + sb->len, ptr, n);
    sb->len += n;
    sb->data[sb->len] = 0;
}

static CURL *curl_base(const char *url, struct strbuf *sb, struct curl_slist **hdr_out) {
    CURL *c = curl_easy_init();
    if (!c) return NULL;
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, sb);
    /* 自己署名証明書を許容 (身内用前提。本格運用では正規証明書を使うこと) */
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
    *hdr_out = NULL;
    return c;
}

static bool login(const char *host, int https_port, const char *user, const char *pass,
                  char *token_out, size_t token_cap) {
    char url[512], body[512];
    snprintf(url, sizeof url, "https://%s:%d/login", host, https_port);
    snprintf(body, sizeof body, "{\"username\":\"%s\",\"password\":\"%s\"}", user, pass);
    struct strbuf sb = {0};
    struct curl_slist *hdr = NULL;
    CURL *c = curl_base(url, &sb, &hdr);
    if (!c) return false;
    hdr = curl_slist_append(hdr, "Content-Type: application/json");
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(hdr);
    curl_easy_cleanup(c);
    if (rc != CURLE_OK || status != 200 || !sb.data) { free(sb.data); return false; }
    const char *p = strstr(sb.data, "\"token\":\"");
    if (!p) { free(sb.data); return false; }
    p += 9;
    const char *e = strchr(p, '"');
    if (!e || (size_t)(e - p) >= token_cap) { free(sb.data); return false; }
    memcpy(token_out, p, e - p);
    token_out[e - p] = 0;
    extern bool g_admin_flag;
    g_admin_flag = strstr(sb.data, "\"admin\":true") != NULL;
    free(sb.data);
    return true;
}

bool g_admin_flag = false;
static bool g_force = false; /* 管理者専用: 使用中でも割り込んで接続する */

/* ---------- 直接接続モード (relay を介さない LAN 内直接接続) ----------
   bridge の直接リスナーへ TCP で直接つなぐ。接続の最初に
   "AUTH <token>\n" を送り、"OK" が返ったら、その接続は bridge の
   先頭行プロトコル (LIST / DEVICE / SNAP / ROTATE / ADB) になる。
   relay のアカウント認証・端末権限・排他ロックは介在しない。
   通信は平文なので、信頼できる LAN の中だけで使うこと。 */
static bool g_direct = false;
static char g_direct_host[256] = "";
static int g_direct_port = 5556;
static char g_direct_token[256] = "";

/* bridge の直接リスナーへ接続し、トークン認証まで済ませる。
   失敗したら SOCK_INVALID。認証後の受信タイムアウトは解除して返す
   (映像ストリーム等の長時間接続で使うため)。 */
static sock_t direct_connect(void) {
    sock_t s = tcp_connect(g_direct_host, g_direct_port);
    if (s == SOCK_INVALID) return SOCK_INVALID;
    set_recv_timeout(s, 10);
    char line[320];
    int n = snprintf(line, sizeof line, "AUTH %s\n", g_direct_token);
    bool ok = n > 0 && send_all(s, line, (size_t)n);
    char resp[64];
    size_t r = 0;
    if (ok) {
        while (r < sizeof resp - 1) {
            char ch;
            if (recv(s, &ch, 1, 0) <= 0) { ok = false; break; }
            if (ch == '\n') break;
            resp[r++] = ch;
        }
    }
    resp[r] = 0;
    if (!ok || strcmp(resp, "OK") != 0) {
        fprintf(stderr, "直接接続: 認証に失敗しました (%s)\n",
                r ? resp : "応答なし");
        CLOSESOCK(s);
        return SOCK_INVALID;
    }
    set_recv_timeout(s, 0);
    return s;
}

/* 直接モードの疎通確認 (認証 + LIST の応答が返れば true)。
   ログイン画面の「接続」判定と CLI の事前確認で使う */
static bool direct_probe(void) {
    sock_t s = direct_connect();
    if (s == SOCK_INVALID) return false;
    set_recv_timeout(s, 10);
    bool ok = send_all(s, "LIST\n", 5);
    if (ok) {
        char ch;
        ok = recv(s, &ch, 1, 0) > 0 && ch == '['; /* 端末一覧 JSON の先頭 */
    }
    CLOSESOCK(s);
    return ok;
}

/* 認証付きAPI (管理/セッション系)。成功したら応答本文を返す */
static bool api_req(const char *host, int https_port, const char *token,
                    const char *path, const char *post_body, struct strbuf *out) {
    char url[512], auth[256];
    snprintf(url, sizeof url, "https://%s:%d%s", host, https_port, path);
    snprintf(auth, sizeof auth, "Authorization: Bearer %s", token);
    struct curl_slist *hdr = NULL;
    CURL *c = curl_base(url, out, &hdr);
    if (!c) return false;
    hdr = curl_slist_append(hdr, auth);
    if (post_body) {
        hdr = curl_slist_append(hdr, "Content-Type: application/json");
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, post_body);
    }
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(hdr);
    curl_easy_cleanup(c);
    if (rc != CURLE_OK || status != 200) {
        fprintf(stderr, "API失敗 (%s): status=%ld %s\n", path, status,
                out->data ? out->data : "");
        return false;
    }
    return true;
}

/* JSON 文字列値の取り出し (雑なパーサ: "key":"value" を探す) */
static bool json_str(const char *p, const char *key, char *out, size_t cap) {
    const char *k = strstr(p, key);
    if (!k) return false;
    const char *colon = strchr(k + strlen(key), ':');
    if (!colon) return false;
    const char *s = strchr(colon, '"');
    if (!s) return false;
    const char *e = strchr(s + 1, '"');
    if (!e) return false;
    size_t n = (size_t)(e - s - 1);
    if (n >= cap) n = cap - 1;
    memcpy(out, s + 1, n);
    out[n] = 0;
    return true;
}

typedef struct {
    char serial[128]; char model[128]; char state[64];
    int battery;        /* 残量 % (has_battery のときだけ有効) */
    bool charging;      /* 充電中 (満充電含む) */
    bool has_battery;   /* 中継の LIST に battery が含まれていたか */
    int ime_hash;       /* IME サブタイプのハッシュ (has_ime_hash のときだけ有効) */
    bool has_ime_hash;  /* 端末情報に ime_hash が含まれていたか */
} DevInfo;
#define MAX_DEVICES 8
static DevInfo g_devices[MAX_DEVICES];
static int g_num_devices = 0;

/* [begin, end) の範囲内で "key": 数値 を探す (端末オブジェクト単位の
   切り分け用。battery は付かない端末もあるため、隣の端末の値を
   拾わないよう範囲を絞る) */
static bool json_num_in(const char *begin, const char *end, const char *key, int *out) {
    const char *k = strstr(begin, key);
    if (!k || (end && k >= end)) return false;
    const char *c = strchr(k + strlen(key), ':');
    if (!c || (end && c >= end)) return false;
    char *e2 = NULL;
    long v = strtol(c + 1, &e2, 10);
    if (e2 == c + 1) return false;
    *out = (int)v;
    return true;
}

static bool json_bool_in(const char *begin, const char *end, const char *key, bool *out) {
    const char *k = strstr(begin, key);
    if (!k || (end && k >= end)) return false;
    const char *c = strchr(k + strlen(key), ':');
    if (!c || (end && c >= end)) return false;
    c++;
    while (*c == ' ' || *c == '\t') c++;
    if (strncmp(c, "true", 4) == 0) { *out = true; return true; }
    if (strncmp(c, "false", 5) == 0) { *out = false; return true; }
    return false;
}

/* 端末一覧 JSON (bridge の LIST 応答そのもの。中継の /devices も同じ
   形式を返す) を解釈して g_devices を更新する */
static void parse_devices_json(const char *data, size_t len) {
    g_num_devices = 0;
    const char *p = data;
    while ((p = strstr(p, "\"serial\"")) != NULL && g_num_devices < MAX_DEVICES) {
        DevInfo *d = &g_devices[g_num_devices];
        memset(d, 0, sizeof *d);
        json_str(p, "\"serial\"", d->serial, sizeof d->serial);
        json_str(p, "\"model\"", d->model, sizeof d->model);
        json_str(p, "\"state\"", d->state, sizeof d->state);
        /* battery / charging はこの端末のオブジェクト範囲内だけで探す */
        const char *next = strstr(p + 9, "\"serial\"");
        const char *obj_end = next ? next : data + len;
        int batt = 0;
        if (json_num_in(p, obj_end, "\"battery\"", &batt)) {
            d->has_battery = true;
            d->battery = batt;
            bool chg = false;
            if (json_bool_in(p, obj_end, "\"charging\"", &chg)) d->charging = chg;
        }
        int ihash = 0;
        if (json_num_in(p, obj_end, "\"ime_hash\"", &ihash)) {
            d->has_ime_hash = true;
            d->ime_hash = ihash;
        }
        if (d->serial[0]) g_num_devices++;
        p += 9;
    }
}

/* 直接モードの端末一覧取得: bridge へ "LIST" を送って JSON を読む */
static bool fetch_devices_direct(void) {
    sock_t s = direct_connect();
    if (s == SOCK_INVALID) return false;
    set_recv_timeout(s, 10);
    struct strbuf sb = {0};
    bool ok = false;
    if (send_all(s, "LIST\n", 5)) {
        char buf[8192];
        for (;;) {
            int n = recv(s, buf, sizeof buf, 0);
            if (n <= 0) break;
            sb_append(&sb, buf, (size_t)n);
            if (sb.len > 0 && sb.data[sb.len - 1] == '\n') break;
            if (sb.len > 262144) break;
        }
        if (sb.data && sb.len > 0) {
            parse_devices_json(sb.data, sb.len);
            ok = true;
        }
    }
    free(sb.data);
    CLOSESOCK(s);
    return ok;
}

/* GET /devices で端末一覧を取得して g_devices を更新する
   (直接モードでは bridge の LIST を直接読む) */
static bool fetch_devices(const char *host, int https_port, const char *token) {
    if (g_direct) return fetch_devices_direct();
    char url[512], auth[256];
    snprintf(url, sizeof url, "https://%s:%d/devices", host, https_port);
    snprintf(auth, sizeof auth, "Authorization: Bearer %s", token);
    struct strbuf sb = {0};
    struct curl_slist *hdr = NULL;
    CURL *c = curl_base(url, &sb, &hdr);
    if (!c) return false;
    hdr = curl_slist_append(hdr, auth);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(hdr);
    curl_easy_cleanup(c);
    if (rc != CURLE_OK || status != 200 || !sb.data) { free(sb.data); return false; }
    parse_devices_json(sb.data, sb.len);
    free(sb.data);
    return true;
}

/* バッテリー表示文字列 ("85%" / "充電中 85%")。情報が無ければ空文字 */
static void battery_str(const DevInfo *d, char *out, size_t cap) {
    if (!d || !d->has_battery) { if (cap) out[0] = 0; return; }
    if (d->charging) snprintf(out, cap, "充電中 %d%%", d->battery);
    else snprintf(out, cap, "%d%%", d->battery);
}

static bool print_devices(const char *host, int https_port, const char *token) {
    if (!fetch_devices(host, https_port, token)) return false;
    if (g_num_devices == 0) { printf("(端末が見つかりません)\n"); return true; }
    for (int i = 0; i < g_num_devices; i++) {
        char batt[32];
        battery_str(&g_devices[i], batt, sizeof batt);
        printf("%-20s %-20s (%s)%s%s\n", g_devices[i].serial, g_devices[i].model,
               g_devices[i].state, batt[0] ? " " : "", batt);
    }
    return true;
}

/* ---------- 制御メッセージ (scrcpy 3.3.1 形式) ---------- */
static SDL_mutex *ctrl_mu;
static sock_t ctrl_sock = SOCK_INVALID;
static int video_w = 0, video_h = 0;
/* video_texture 自身の寸法。再生成の判定はこれとフレーム寸法で行う。
   video_w/h は「現在のストリーム寸法」の表示用で、video_thread が
   ヘッダ受信時点で先に書き換えてしまうため、判定に使うと寸法の違う
   端末へ切り替えたときに再生成が漏れて帯・引き伸ばしになる */
static int tex_w = 0, tex_h = 0;
static SDL_Window *g_win = NULL; /* main のウィンドウ (自動リサイズ用) */

static void ctrl_send(const uint8_t *buf, size_t len) {
    if (!ctrl_mu) return;
    SDL_LockMutex(ctrl_mu);
    if (ctrl_sock != SOCK_INVALID) send_all(ctrl_sock, buf, len);
    SDL_UnlockMutex(ctrl_mu);
}

#define MT_TEXT    1
#define MT_KEYCODE 0
#define MT_TOUCH   2
#define MT_SCROLL  3
#define MT_BACK    4
#define MT_DISPLAY_POWER 10
#define POINTER_MOUSE 0xFFFFFFFFFFFFFFFFULL /* scrcpy のマウス用ポインタ ID は -1 (サーバー側 POINTER_ID_MOUSE)。-2 は指扱いになり右/中ボタンが化ける */

/* act_btn = 押された/離されたボタン (1=左, 2=右), state = 現在のボタン状態 */
static void send_touch2(uint8_t action, int x, int y, uint32_t act_btn, uint32_t state) {
    if (video_w <= 0 || video_h <= 0) return;
    uint8_t b[32] = {0};
    b[0] = MT_TOUCH; b[1] = action;
    wr64(b + 2, POINTER_MOUSE);
    wr32(b + 10, (uint32_t)x); wr32(b + 14, (uint32_t)y);
    wr16(b + 18, (uint16_t)video_w); wr16(b + 20, (uint16_t)video_h);
    wr16(b + 22, action == 1 ? 0 : 0xFFFF);
    wr32(b + 24, act_btn);
    wr32(b + 28, state);
    ctrl_send(b, sizeof b);
}

static void send_touch(uint8_t action, int x, int y, uint32_t buttons) {
    if (action == 0) send_touch2(action, x, y, buttons, buttons);      /* DOWN */
    else if (action == 1) send_touch2(action, x, y, buttons, 0);       /* UP */
    else send_touch2(action, x, y, 0, buttons);                        /* MOVE */
}

/* INJECT_KEYCODE: type(1) action(1) keycode u32 repeat u32 metastate u32 = 14。
   metastate は Android の META_* (SHIFT_ON=0x1 等)。記号の Shift 併用に必須 */
static void send_key_meta(uint8_t action, uint32_t keycode, uint32_t meta) {
    uint8_t b[14] = {0};
    b[0] = MT_KEYCODE; b[1] = action;
    wr32(b + 2, keycode);
    wr32(b + 10, meta);
    ctrl_send(b, sizeof b);
}

static void send_key(uint8_t action, uint32_t keycode) { send_key_meta(action, keycode, 0); }

static void send_key_tap(uint32_t keycode) { send_key(0, keycode); send_key(1, keycode); }

static void send_scroll(int x, int y, int v_notches, int h_notches) {
    /* scrcpy 3.3.1: type(1) x(4) y(4) w(2) h(2) hScroll i16(2) vScroll i16(2) buttons(4) = 21.
       スクロールは i16 固定小数点 (1ノッチ = 2048)。buttons は 0 固定。
       ※i32 で書くと buttons に化けて Android の入力検証が落ちる。 */
    if (video_w <= 0 || video_h <= 0) return;
    uint8_t b[21] = {0};
    b[0] = MT_SCROLL;
    wr32(b + 1, (uint32_t)x); wr32(b + 5, (uint32_t)y);
    wr16(b + 9, (uint16_t)video_w); wr16(b + 11, (uint16_t)video_h);
    wr16(b + 13, (uint16_t)(h_notches * 2048));
    wr16(b + 15, (uint16_t)(v_notches * 2048));
    ctrl_send(b, sizeof b);
}

static void send_back(void) { /* BACK_OR_SCREEN_ON は type+action の2バイト */
    uint8_t d[2] = {MT_BACK, 0}; ctrl_send(d, 2);
    uint8_t u[2] = {MT_BACK, 1}; ctrl_send(u, 2);
}

/* 端末側ディスプレイの電源 (消灯しても映像は流れ続ける) */
static void send_display_power(bool on) {
    uint8_t b[2] = {MT_DISPLAY_POWER, (uint8_t)(on ? 1 : 0)};
    ctrl_send(b, sizeof b);
}

/* INJECT_TEXT: type(1) + 長さ u32 + UTF-8 (上限300バイト、文字境界で切る) */
static void send_text(const char *text) {
    size_t len = strlen(text);
    if (len > 300) {
        len = 300;
        while (len > 0 && (text[len] & 0xC0) == 0x80) len--;
    }
    if (len == 0) return;
    uint8_t *b = malloc(5 + len);
    b[0] = MT_TEXT;
    wr32(b + 1, (uint32_t)len);
    memcpy(b + 5, text, len);
    ctrl_send(b, 5 + len);
    free(b);
}

/* SDL キーシム → Android キーコード。Shift 併用が要る記号は *shift に 1 を返す。
   端末側 IME (Gboard 等) が keycode + metastate から文字を決めるので、
   記号は US 配列の物理キー位置に寄せる。これが無いと '-' (伸ばし棒) や
   '、' '。' の元になる ',' '.' などが丸ごと落ちて入力できなかった */
/* OS のキーボードレイアウトが日本語 (JIS) か。Windows のみ判定する。
   他 OS では SDL がレイアウト通りの keysym を返すので変換は要らない */
static bool jis_layout_active(void) {
#ifdef _WIN32
    return LOWORD((DWORD)(uintptr_t)GetKeyboardLayout(0)) == 0x0411;
#else
    return false;
#endif
}

/* JIS 配列で意図した文字をスキャンコード (物理位置) + Shift 状態から引く。
   SDL は OEM キーの keysym を US 基準で返す (日本語配列の Shift+; は本来
   '+' だが SDLK_SEMICOLON になる) うえ、端末側 (Gboard) も US 配列で
   文字を決めるため、そのまま送ると別の文字になる。ここで意図した文字に
   直してから、文字→キーコード表 (android_keycode_m) に通す。
   変換対象なら true。*out は文字 (SDL_Keycode 値)、0 は「その組合せでは
   文字が出ない」(JIS の Shift+0)、-2 は半角/全角キー。対象外 (英字・
   数字の無印など keysym 経路と一致するもの) は false */
static bool jis_translate(SDL_Scancode scan, bool shift, int *out) {
    if (!jis_layout_active()) return false;
    switch (scan) {
        case SDL_SCANCODE_GRAVE: *out = -2; return true;
        case SDL_SCANCODE_2: if (shift) { *out = '"'; return true; } break;
        case SDL_SCANCODE_6: if (shift) { *out = '&'; return true; } break;
        case SDL_SCANCODE_7: if (shift) { *out = '\''; return true; } break;
        case SDL_SCANCODE_8: if (shift) { *out = '('; return true; } break;
        case SDL_SCANCODE_9: if (shift) { *out = ')'; return true; } break;
        case SDL_SCANCODE_0: if (shift) { *out = 0; return true; } break;
        case SDL_SCANCODE_MINUS: if (shift) { *out = '='; return true; } break;
        case SDL_SCANCODE_EQUALS: *out = shift ? '~' : '^'; return true;
        case SDL_SCANCODE_LEFTBRACKET: *out = shift ? '`' : '@'; return true;
        case SDL_SCANCODE_RIGHTBRACKET: *out = shift ? '{' : '['; return true;
        case SDL_SCANCODE_BACKSLASH: *out = shift ? '}' : ']'; return true;
        case SDL_SCANCODE_SEMICOLON: if (shift) { *out = '+'; return true; } break;
        case SDL_SCANCODE_APOSTROPHE: *out = shift ? '*' : ':'; return true;
        case SDL_SCANCODE_INTERNATIONAL1: *out = shift ? '_' : '\\'; return true;
        case SDL_SCANCODE_INTERNATIONAL3: *out = shift ? '|' : '\\'; return true;
        default: break;
    }
    return false;
}

static int android_keycode_m(SDL_Keycode k, int *shift) {
    *shift = 0;
    if (k >= SDLK_a && k <= SDLK_z) return 29 + (k - SDLK_a);
    if (k >= SDLK_0 && k <= SDLK_9) return 7 + (k - SDLK_0);
    if (k >= SDLK_KP_1 && k <= SDLK_KP_9) return 145 + (k - SDLK_KP_1);
    switch (k) {
        case SDLK_RETURN: return 66;
        case SDLK_BACKSPACE: return 67;
        case SDLK_TAB: return 61;
        case SDLK_SPACE: return 62;
        case SDLK_UP: return 19;
        case SDLK_DOWN: return 20;
        case SDLK_LEFT: return 21;
        case SDLK_RIGHT: return 22;
        case SDLK_HOME: return 3;
        case SDLK_DELETE: return 112;   /* FORWARD_DEL */
        case SDLK_PAGEUP: return 92;
        case SDLK_PAGEDOWN: return 93;
        case SDLK_KP_0: return 144;
        case SDLK_KP_PERIOD: return 158;
        case SDLK_KP_DIVIDE: return 154;
        case SDLK_KP_MULTIPLY: return 155;
        case SDLK_KP_MINUS: return 156;
        case SDLK_KP_PLUS: return 157;
        case SDLK_KP_ENTER: return 160;
        case SDLK_KP_EQUALS: return 161;
        /* 記号 (Shift なし) */
        case ',': return 55;
        case '.': return 56;
        case '-': return 69;
        case '=': return 70;
        case '[': return 71;
        case ']': return 72;
        case '\\': return 73;
        case ';': return 74;
        case '\'': return 75;
        case '/': return 76;
        case '@': return 77;
        case '`': return 68;
        case '#': return 18;
        case '*': return 17;
        case '+': return 81;
        /* 記号 (Shift 併用) */
        case '!': *shift = 1; return 8;    /* 1 */
        case '"': *shift = 1; return 75;   /* ' */
        case '$': *shift = 1; return 11;   /* 4 */
        case '%': *shift = 1; return 12;   /* 5 */
        case '&': *shift = 1; return 14;   /* 7 */
        case '(': *shift = 1; return 16;   /* 9 */
        case ')': *shift = 1; return 7;    /* 0 */
        case '_': *shift = 1; return 69;   /* - */
        case '~': *shift = 1; return 68;   /* ` */
        case '|': *shift = 1; return 73;   /* \ */
        case ':': *shift = 1; return 74;   /* ; */
        case '<': *shift = 1; return 55;   /* , */
        case '>': *shift = 1; return 56;   /* . */
        case '?': *shift = 1; return 76;   /* / */
        case '^': *shift = 1; return 13;   /* 6 */
        case '{': *shift = 1; return 71;   /* [ */
        case '}': *shift = 1; return 72;   /* ] */
        default: return -1;
    }
}


static void set_status(const char *s); /* UI 節で定義 */

/* ---------- クリップボード共有 (scrcpy 3.3.1 形式で公式ソースと照合済み) ----------
   端末→PC: 端末でコピーするとサーバーが制御ソケットへ
     DeviceMessage TYPE_CLIPBOARD(0): type(1) + 長さ u32 + UTF-8 を送ってくる。
     受信スレッドで受け、メインスレッドで PC のクリップボードへ反映する。
   PC→端末: SET_CLIPBOARD(9): type(1) + sequence u64(0=ACK不要) + paste(1)
     + 長さ u32 + UTF-8。paste=1 なら端末側で貼り付けまで実行される。
   取得: GET_CLIPBOARD(8): type(1) + copy_key(1: 0=なし 1=コピー 2=切り取り) */
#define MT_GET_CLIPBOARD 8
#define MT_SET_CLIPBOARD 9
#define CLIP_MAX 100000   /* 送信上限バイト数 (UTF-8境界で切る) */
static void set_status(const char *s); /* UI 節で定義 */
static volatile bool session_alive;     /* 実体はセッション管理節で初期化 */
typedef struct { sock_t s; } CtrlThreadArg;

static SDL_mutex *clip_mu = NULL;
static char *pending_device_clip = NULL;  /* 受信スレッド→メインスレッド */
static char *last_shared_clip = NULL;     /* 両側で一致している内容 (メイン側のみ) */
static char *last_pc_clip = NULL;         /* 最後に確認した PC 側の内容 (メイン側のみ) */

static void clip_remember(char **slot, const char *text) {
    free(*slot);
    *slot = text ? strdup(text) : NULL;
}

static void send_set_clipboard_seq(const char *text, bool paste, uint64_t seq) {
    if (!text) return;
    size_t len = strlen(text);
    if (len > CLIP_MAX) {
        len = CLIP_MAX;
        while (len > 0 && (text[len] & 0xC0) == 0x80) len--;
    }
    if (len == 0 && text[0]) return;
    uint8_t *b = malloc(14 + len);
    if (!b) return;
    b[0] = MT_SET_CLIPBOARD;
    wr64(b + 1, seq);
    b[9] = paste ? 1 : 0;
    wr32(b + 10, (uint32_t)len);
    memcpy(b + 14, text, len);
    ctrl_send(b, 14 + len);
    free(b);
    /* 自分が送った内容は共有済みとして記録する (メインスレッドからのみ呼ぶ) */
    char *copy = malloc(len + 1);
    if (copy) { memcpy(copy, text, len); copy[len] = 0; clip_remember(&last_shared_clip, copy); free(copy); }
}

static void send_get_clipboard(uint8_t copy_key) {
    uint8_t b[2] = {MT_GET_CLIPBOARD, copy_key};
    ctrl_send(b, sizeof b);
}
static void send_set_clipboard(const char *text, bool paste) {
    send_set_clipboard_seq(text, paste, 0);
}

/* 制御チャネルの死活監視。「映像は来るのに操作だけ届かない」状態を
   作らないため、制御接続の予期しない切断 (受信スレッドの終了) と、
   接続直後の ACK プローブ (SET_CLIPBOARD に sequence を付けると
   サーバーが ACK_CLIPBOARD を返す) の失敗を session_poll が拾い、
   1回だけ自動で再接続し、それでも駄目なら明示的に切断する */
#define CTRL_PROBE_SEQ 0xC0FFEEULL
static volatile bool ctrl_dead = false;   /* 受信スレッドが予期せず終わった */
static volatile bool ctrl_ack_ok = false; /* プローブへの ACK が返った */

static volatile bool ctrl_recv_run = false;
static SDL_Thread *ctrl_th = NULL;
static int ctrl_recv_thread(void *arg) {
    sock_t s = ((CtrlThreadArg *)arg)->s;
    free(arg);
    while (ctrl_recv_run) {
        uint8_t type;
        if (!ctrl_recv_exact(s, &type, 1)) break;
        if (type == 0) {                    /* 端末のクリップボード */
            uint8_t hdr[4];
            if (!ctrl_recv_exact(s, hdr, 4)) break;
            uint32_t len = rd32(hdr);
            if (len > (1u << 20)) break;
            char *txt = malloc(len + 1);
            if (!txt) break;
            if (!ctrl_recv_exact(s, (uint8_t *)txt, len)) { free(txt); break; }
            txt[len] = 0;
            if (clip_mu) SDL_LockMutex(clip_mu);
            free(pending_device_clip);
            pending_device_clip = txt;
            if (clip_mu) SDL_UnlockMutex(clip_mu);
        } else if (type == 1) {             /* ACK_CLIPBOARD */
            uint8_t seq[8];
            if (!ctrl_recv_exact(s, seq, 8)) break;
            if (rd64(seq) == CTRL_PROBE_SEQ) ctrl_ack_ok = true;
        } else if (type == 2) {             /* UHID_OUTPUT: id(2)+長さ(2)+データ */
            uint8_t hdr[4];
            if (!ctrl_recv_exact(s, hdr, 4)) break;
            int len = (hdr[2] << 8) | hdr[3];
            uint8_t tmp[256];
            bool ok = true;
            while (len > 0) {
                int chunk = len > (int)sizeof tmp ? (int)sizeof tmp : len;
                if (!ctrl_recv_exact(s, tmp, (size_t)chunk)) { ok = false; break; }
                len -= chunk;
            }
            if (!ok) break;
        } else break;                       /* 未知の形式は安全側で終了 */
    }
    /* 停止指示 (ctrl_recv_run=false) で終わるのは正常。それ以外で
       受信が終わった = 制御接続が切れた/形式が壊れたので印を付ける */
    if (ctrl_recv_run) ctrl_dead = true;
    return 0;
}

/* メインスレッドから毎フレーム呼ぶ: 端末→PC の反映と PC→端末 の自動同期 */
static Uint32 clip_poll_at = 0;
static void clipboard_sync_step(void) {
    if (!session_alive) return;
    /* 端末でコピーされた内容を PC へ反映 */
    char *from_dev = NULL;
    if (clip_mu) SDL_LockMutex(clip_mu);
    from_dev = pending_device_clip;
    pending_device_clip = NULL;
    if (clip_mu) SDL_UnlockMutex(clip_mu);
    if (from_dev) {
        if (!last_shared_clip || strcmp(last_shared_clip, from_dev) != 0) {
            SDL_SetClipboardText(from_dev);
            clip_remember(&last_shared_clip, from_dev);
            clip_remember(&last_pc_clip, from_dev);
            set_status("端末のクリップボードをPCへコピーしました");
        }
        free(from_dev);
    }
    /* PC でコピーされた内容を端末へ同期 (500ms ごとに確認) */
    Uint32 now = SDL_GetTicks();
    if (now - clip_poll_at < 500) return;
    clip_poll_at = now;
    if (!SDL_HasClipboardText()) return;
    char *pc = SDL_GetClipboardText();
    if (!pc) return;
    if (pc[0] && (!last_pc_clip || strcmp(last_pc_clip, pc) != 0)) {
        clip_remember(&last_pc_clip, pc);
        if (!last_shared_clip || strcmp(last_shared_clip, pc) != 0)
            send_set_clipboard(pc, false);
    }
    SDL_free(pc);
}

/* ---------- 音声 (scrcpy 3.3.1 形式で公式ソースと照合済み) ----------
   音声ソケットの先頭はコーデックID 4バイトのみ (opus = 0x6f707573)。
   0 が来たら端末側で音声が無効 (キャプチャ失敗) の合図。
   パケットは映像と同じ形式: pts+flags u64 (bit63=設定パケット) +
   長さ u32 + データ。設定パケットは OpusHead で、デコーダの
   extradata として渡す。音声は 48kHz ステレオ。
   サーバー側の音源は既定の output (REMOTE_SUBMIX) で、端末の音声出力は
   端末側で再生されず、まるごとこちらへ送られる。 */
static sock_t audio_sock = SOCK_INVALID;
static SDL_Thread *audio_th = NULL;
static volatile bool audio_run = false;
static bool ui_audio_on = true;        /* 設定トグル (既定 ON) */
static bool g_audio_active = false;    /* このセッションで音声を要求したか */

static void audio_pcm_convert(AVFrame *fr, uint8_t **out, int *out_len) {
    int ch = fr->ch_layout.nb_channels > 0 ? fr->ch_layout.nb_channels : 2;
    int n = fr->nb_samples;
    int16_t *pcm = malloc((size_t)n * 4);
    if (!pcm) { *out = NULL; *out_len = 0; return; }
    for (int i = 0; i < n; i++) {
        for (int c = 0; c < 2; c++) {
            int src = c < ch ? c : ch - 1;
            float f = 0;
            switch (fr->format) {
                case AV_SAMPLE_FMT_FLTP: f = ((float *)fr->data[src])[i]; break;
                case AV_SAMPLE_FMT_FLT:  f = ((float *)fr->data[0])[i * ch + src]; break;
                case AV_SAMPLE_FMT_S16P: pcm[i * 2 + c] = ((int16_t *)fr->data[src])[i]; continue;
                case AV_SAMPLE_FMT_S16:  pcm[i * 2 + c] = ((int16_t *)fr->data[0])[i * ch + src]; continue;
                default: f = 0; break;
            }
            if (f > 1.0f) f = 1.0f;
            if (f < -1.0f) f = -1.0f;
            pcm[i * 2 + c] = (int16_t)(f * 32767.0f);
        }
    }
    *out = (uint8_t *)pcm;
    *out_len = n * 4;
}

static int audio_thread(void *arg) {
    sock_t s = ((CtrlThreadArg *)arg)->s;
    free(arg);
    uint8_t idb[4];
    if (!ctrl_recv_exact(s, idb, 4)) return 0;
    uint32_t codec_id = rd32(idb);
    if (codec_id == 0) {
        fprintf(stderr, "audio: 端末側で音声が無効化されました\n");
        return 0;
    }
    if (codec_id != 0x6f707573u) {  /* "opus" */
        fprintf(stderr, "audio: 未対応のコーデック %08x\n", codec_id);
        return 0;
    }
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_OPUS);
    if (!codec) return 0;
    AVCodecContext *cc = avcodec_alloc_context3(codec);
    cc->sample_rate = 48000;
    av_channel_layout_default(&cc->ch_layout, 2);
    AVPacket *pkt = av_packet_alloc();
    AVFrame *fr = av_frame_alloc();
    SDL_AudioDeviceID dev = 0;
    bool opened = false;
    while (audio_run) {
        uint8_t hdr[12];
        if (!ctrl_recv_exact(s, hdr, 12)) break;
        uint64_t ptsflags = rd64(hdr);
        uint32_t size = rd32(hdr + 8);
        if (size > (1u << 21)) break;
        uint8_t *buf = malloc(size ? size : 1);
        if (!ctrl_recv_exact(s, buf, size)) { free(buf); break; }
        if (ptsflags >> 63) {  /* 設定パケット (OpusHead) */
            cc->extradata = av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE);
            if (cc->extradata) {
                memcpy(cc->extradata, buf, size);
                cc->extradata_size = (int)size;
                if (avcodec_open2(cc, codec, NULL) == 0) opened = true;
            }
            free(buf);
            if (!opened) break;
            continue;
        }
        if (!opened) { free(buf); continue; }
        pkt->data = buf;
        pkt->size = (int)size;
        if (avcodec_send_packet(cc, pkt) == 0) {
            while (avcodec_receive_frame(cc, fr) == 0) {
                uint8_t *pcm = NULL;
                int pcm_len = 0;
                audio_pcm_convert(fr, &pcm, &pcm_len);
                if (pcm && pcm_len > 0) {
                    if (!dev) {
                        SDL_InitSubSystem(SDL_INIT_AUDIO);
                        SDL_AudioSpec want = {0};
                        want.freq = fr->sample_rate > 0 ? fr->sample_rate : 48000;
                        want.format = AUDIO_S16SYS;
                        want.channels = 2;
                        want.samples = 1024;
                        dev = SDL_OpenAudioDevice(NULL, 0, &want, NULL, 0);
                        if (dev) SDL_PauseAudioDevice(dev, 0);
                    }
                    if (dev) {
                        /* 遅延が溜まったら古い音を捨てて追いつく (0.5秒分まで) */
                        if (SDL_GetQueuedAudioSize(dev) > 48000u * 4u / 2u)
                            SDL_ClearQueuedAudio(dev);
                        SDL_QueueAudio(dev, pcm, (Uint32)pcm_len);
                    }
                }
                free(pcm);
            }
        }
        free(buf);
    }
    if (dev) SDL_CloseAudioDevice(dev);
    avcodec_free_context(&cc);
    av_packet_free(&pkt);
    av_frame_free(&fr);
    return 0;
}

/* ---------- セッション管理 ---------- */
static char g_host[256], g_token[129];
static int g_https_port = 8444, g_tcp_port = 8443;
static char g_cur_serial[128] = "";
/* 半角/全角の推定状態 (実状態が無いときに使う。詳細は UI 節の
   ime_effective_state を参照)。端末切替・セッション開始でリセット */
static ImeState g_ime_estimate = IME_UNKNOWN;
static char g_ime_estimate_serial[128] = "";
static void ime_reset_estimate(void) {
    g_ime_estimate = IME_UNKNOWN;
    g_ime_estimate_serial[0] = 0;
}
static char g_adb_path[512] = ""; /* find_adb が設定 (adb 節) */
static bool run_adb_cmd(const char *path, const char *args);
/* 端末回転の依頼状態。回転の実行は家の PC のブリッジ側 (中継の
   cmd 接続経由) で行う。ワーカースレッドが結果を rot_result に置き、
   UI スレッドが rotate_poll() で拾って表示回転へ同期する。
   rot_result: -2=未依頼/処理済み, -1=失敗, 0..3=端末の user_rotation */
static char rot_serial[128] = "";
static volatile int rot_result = -2;
static volatile bool rot_busy = false;
static char rot_err[160] = ""; /* 失敗理由 (ブリッジ/中継の応答文や接続エラー) */
static int g_bitrate = 16000000;   /* bps */
static int g_maxsize = 1920;
static volatile bool session_alive = false;
static volatile bool app_running = true;
static volatile long stat_bytes = 0, stat_frames = 0;

static SDL_Renderer *renderer;
static SDL_Cursor *cur_arrow = NULL;   /* 通常カーソル */
static SDL_Cursor *cur_grab = NULL;    /* 開いた手 grab (持ち手ホバー用) */
static SDL_Cursor *cur_grabbing = NULL; /* 握った手 grabbing (ドラッグ中用) */

/* 埋め込み PNG からカラーカーソルを作る。grab / grabbing は SDL2 に
   標準カーソルが無いため、Chromium 公式ソースに入っている Chrome の
   本物のカーソル (ui/resources/cursors/hand_grab.cur /
   hand_grabbing.cur) の画像をそのまま cursors.h に埋め込んである
   (出典・形式変換の詳細は cursors-src/README.md)。
   本家は 32x32 の1サイズのみなので表示倍率によらず同じ画像を使い、
   ホットスポットも .cur ヘッダの定義 (13,13) どおりにする */
static SDL_Cursor *make_hand_cursor(bool grabbing, bool big) {
    (void)big;
    const unsigned char *png;
    size_t len;
    int hx, hy;
    if (grabbing) {
        png = cursor_grabbing_png; len = cursor_grabbing_png_len; hx = CURSOR_GRABBING_HOT_X; hy = CURSOR_GRABBING_HOT_Y;
    } else {
        png = cursor_grab_png; len = cursor_grab_png_len; hx = CURSOR_GRAB_HOT_X; hy = CURSOR_GRAB_HOT_Y;
    }
    int w, h, ch;
    unsigned char *px = stbi_load_from_memory(png, (int)len, &w, &h, &ch, 4);
    if (!px) return NULL;
    SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormatFrom(px, w, h, 32, w * 4, SDL_PIXELFORMAT_ABGR8888);
    if (!surf) { stbi_image_free(px); return NULL; }
    SDL_Cursor *cur = SDL_CreateColorCursor(surf, hx, hy);
    SDL_FreeSurface(surf);
    stbi_image_free(px);
    return cur;
}
static int ui_mouse_x = -1, ui_mouse_y = -1;  /* ホバー判定用のマウス位置 (論理座標) */

/* ---------- スーパーサンプリング (UIのアンチエイリアス) ----------
   図形 (角丸・円) はそのままだと縁がギザギザになるので、フレーム全体を
   2倍解像度のターゲットに描いてから縮小表示し、縁を滑らかにする。
   GPU レンダラーが使える場合のみ有効。 */
static SDL_Texture *ss_target = NULL;
static int ss_factor = 1;
static int ss_tw = 0, ss_th = 0;
static Uint32 ss_pixfmt = SDL_PIXELFORMAT_ARGB8888;
/* 論理座標→実ピクセルの倍率 (表示DPI × SS倍率)。文字をこの解像度で
   描くために使う。これをやらないと文字が拡大経由でぼやける */
static double g_raster_scale = 1.0;
static int ss_dw = 0, ss_dh = 0; /* 表示先 (drawable) の実ピクセル寸法 */

static void frame_begin(int W, int H) {
    int dw = W, dh = H;
    if (renderer) SDL_GetRendererOutputSize(renderer, &dw, &dh);
    if (dw <= 0 || dh <= 0) { dw = W; dh = H; }
    ss_dw = dw;
    ss_dh = dh;
    g_raster_scale = (dw / (double)W) * (ss_factor > 1 ? ss_factor : 1);
    if (ss_factor <= 1) return;
    if (!ss_target || ss_tw != dw * ss_factor || ss_th != dh * ss_factor) {
        if (ss_target) SDL_DestroyTexture(ss_target);
        ss_target = SDL_CreateTexture(renderer, ss_pixfmt, SDL_TEXTUREACCESS_TARGET,
                                      dw * ss_factor, dh * ss_factor);
        if (ss_target) {
            SDL_SetTextureScaleMode(ss_target, SDL_ScaleModeBest);
            ss_tw = dw * ss_factor;
            ss_th = dh * ss_factor;
        }
    }
    if (ss_target) {
        SDL_SetRenderTarget(renderer, ss_target);
        SDL_RenderSetScale(renderer, (float)(dw * ss_factor) / (float)W,
                                   (float)(dh * ss_factor) / (float)H);
    }
}

static void frame_present(void) {
    if (ss_factor > 1 && ss_target) {
        SDL_SetRenderTarget(renderer, NULL);
        SDL_RenderSetScale(renderer, 1.0f, 1.0f);
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        /* 縮小コピー1回では環境によってニアレストサンプリングになり
           AA が効かないため、サブピクセルずらした複数パスの加算で
           ボックスフィルタ相当のダウンサンプルを行う */
        int W = ss_dw, H = ss_dh;
        int passes = ss_factor * ss_factor;
        SDL_SetTextureBlendMode(ss_target, SDL_BLENDMODE_ADD);
        SDL_SetTextureAlphaMod(ss_target, (Uint8)(255 / passes));
        for (int i = 0; i < passes; i++) {
            SDL_FRect dst = {(float)(i % ss_factor) / (float)ss_factor,
                             (float)(i / ss_factor) / (float)ss_factor,
                             (float)W, (float)H};
            SDL_RenderCopyF(renderer, ss_target, NULL, &dst);
        }
        SDL_SetTextureAlphaMod(ss_target, 255);
        SDL_SetTextureBlendMode(ss_target, SDL_BLENDMODE_BLEND);
    }
    SDL_RenderPresent(renderer);
}
static SDL_Texture *video_texture;
static SDL_mutex *frame_mu;
static AVFrame *pending_frame;
static sock_t video_sock = SOCK_INVALID;
static SDL_Thread *video_th = NULL;

/* 中継がセッション接続を拒否したときに返す "ERR <理由>" 行の保持場所。
   映像接続の先頭バイトが 'E' の場合にだけ解釈する (実ストリームの
   先頭バイトは 0x00 なので衝突しない)。理由が保持されている間は、
   汎用文言 (「端末との接続が切れました」等) で上書きせずそのまま
   ステータスに出し、自動再接続もしない (再接続しても結果は同じため)。
   session_start2 の開始時にクリアする */
static char sess_fail_reason[256] = "";
static volatile bool sess_fail_has_reason = false;

typedef struct { sock_t s; } ThreadArg;

static int video_thread(void *arg) {
    sock_t vs = ((ThreadArg *)arg)->s;
    free(arg);
    uint8_t tmp[64];
    if (!ctrl_recv_exact(vs, tmp, 1)) goto end;   /* ダミー1バイト (tunnel_forward 仕様) */
    if (tmp[0] == 'E') {
        /* 中継からの拒否理由 "ERR <理由>\n" (権限不足・使用中など)。
           改行か EOF まで (最大255バイト) を1行として読み、
           "ERR " で始まれば理由部分を失敗理由として保持する */
        char line[256];
        int n = 0;
        line[n++] = 'E';
        while (n < (int)sizeof line - 1) {
            uint8_t ch;
            if (!ctrl_recv_exact(vs, &ch, 1)) break;
            if (ch == '\n') break;
            line[n++] = (char)ch;
        }
        line[n] = '\0';
        if (strncmp(line, "ERR ", 4) == 0) {
            snprintf(sess_fail_reason, sizeof sess_fail_reason, "%s", line + 4);
            sess_fail_has_reason = true;
            fprintf(stderr, "video: 中継に拒否されました: %s\n", sess_fail_reason);
        }
        goto end;
    }
    if (!ctrl_recv_exact(vs, tmp, 64)) goto end;  /* 端末名 */
    if (!ctrl_recv_exact(vs, tmp, 12)) goto end;  /* ストリームヘッダ */
    /* video_w/h はここでは書き換えない。寸法の確定は render_frame が
       最初のデコード済みフレームでテクスチャ再生成と一緒に行う。
       ここで先に書き換えると、テクスチャ再生成の条件判定が壊れて
       切替時に旧寸法テクスチャへ新寸法の絵を書いてしまう */
    fprintf(stderr, "video: %dx%d\n", (int)rd32(tmp + 4), (int)rd32(tmp + 8));

    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    AVCodecContext *cc = avcodec_alloc_context3(codec);
    avcodec_open2(cc, codec, NULL);
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();

    while (app_running) {
        uint8_t hdr[12];
        if (!ctrl_recv_exact(vs, hdr, 12)) break;
        uint64_t pts_flags = rd64(hdr);
        uint32_t size = rd32(hdr + 8);
        uint8_t *data = malloc(size);
        if (!ctrl_recv_exact(vs, data, size)) { free(data); break; }
        stat_bytes += (long)size + 12;
        pkt->data = data;
        pkt->size = (int)size;
        pkt->pts = (int64_t)(pts_flags & 0x3FFFFFFFFFFFFFFFULL);
        if (avcodec_send_packet(cc, pkt) == 0) {
            while (avcodec_receive_frame(cc, frame) == 0) {
                SDL_LockMutex(frame_mu);
                /* move_ref は移動先を unref しない。描画側がまだ
                   受け取っていないフレームをそのまま上書きすると
                   フレームバッファ (実機解像度で約2.5MB/枚) が漏れ続け、
                   数分でメモリを食い潰して操作不能・強制終了に至る。
                   ライブ映像では最新フレーム優先で古い方を捨てる */
                av_frame_unref(pending_frame);
                av_frame_move_ref(pending_frame, frame);
                SDL_UnlockMutex(frame_mu);
                stat_frames++;
            }
        }
        free(data);
    }
    avcodec_free_context(&cc);
    av_packet_free(&pkt);
    av_frame_free(&frame);
end:
    session_alive = false;
    return 0;
}

static void adb_start(void);
static void adb_stop(void);

/* 端末の自動回転の復元はブリッジ側がセッション終了時に行うため、
   クライアント側では何もしない (旧 adb プロキシ経由の復元は撤去)。 */

static void session_stop2(bool stop_adb) {
    if (stop_adb) adb_stop();
    audio_run = false;
    if (audio_sock != SOCK_INVALID) {
        sock_shutdown_close(audio_sock); /* 別スレッドの recv を起こすため */
        audio_sock = SOCK_INVALID;
    }
    if (audio_th) { SDL_WaitThread(audio_th, NULL); audio_th = NULL; }
    ctrl_recv_run = false;
    if (ctrl_sock != SOCK_INVALID) {
        sock_shutdown_close(ctrl_sock);
        ctrl_sock = SOCK_INVALID;
    }
    if (ctrl_th) { SDL_WaitThread(ctrl_th, NULL); ctrl_th = NULL; }
    if (video_sock != SOCK_INVALID) {
        sock_shutdown_close(video_sock);
        video_sock = SOCK_INVALID;
    }
    if (video_th) { SDL_WaitThread(video_th, NULL); video_th = NULL; }
    session_alive = false;
    video_w = video_h = 0;
    /* video_texture と tex_w/tex_h は残す。切替中は前の端末の最終フレームを
       薄暗く正しい比率で出すために使い、寸法が違う新フレームが来た時点で
       render_frame が作り直す */
}

static void session_stop(void) { session_stop2(true); }

/* データ接続を1本張り、モード別の挨拶まで済ませる。
   relay 経由: 中継へ "SESSION <token> <device> <role> <br> <ms> [force] [audio]"
   直接モード: bridge へ認証のあと "DEVICE <device> <role> <br> <ms> <audio>"
   役割はクライアント自身が宣言する (中継を挟むと到着順が保証できないため)。
   g_force (管理者の割り込み) と音声有無は relay の SESSION 行でのみ伝える。
   直接モードの音声有無は DEVICE 行の末尾フラグ (中継が送るのと同じ形)。 */
static sock_t open_stream_conn(const char *role) {
    char line[512];
    if (g_direct) {
        sock_t s = direct_connect();
        if (s == SOCK_INVALID) return SOCK_INVALID;
        snprintf(line, sizeof line, "DEVICE %s %s %d %d %d\n",
                 g_cur_serial[0] ? g_cur_serial : "-", role,
                 g_bitrate, g_maxsize, g_audio_active ? 1 : 0);
        if (!send_all(s, line, strlen(line))) { CLOSESOCK(s); return SOCK_INVALID; }
        return s;
    }
    sock_t s = tcp_connect(g_host, g_tcp_port);
    if (s == SOCK_INVALID) return SOCK_INVALID;
    char extra[32] = "";
    /* g_force (管理者のみ) のときは force を付け、使用中でも割り込む。
       音声ありのときは audio を付け、中継がブリッジへ伝える */
    snprintf(extra, sizeof extra, "%s%s", g_force ? " force" : "",
             g_audio_active ? " audio" : "");
    snprintf(line, sizeof line, "SESSION %s %s %s %d %d%s\n",
             g_token, g_cur_serial[0] ? g_cur_serial : "-", role,
             g_bitrate, g_maxsize, extra);
    if (!send_all(s, line, strlen(line))) { CLOSESOCK(s); return SOCK_INVALID; }
    return s;
}

static bool session_start2(const char *serial, bool keep_adb) {
    session_stop2(!keep_adb);
    /* 前セッションの拒否理由はここで消す (旧スレッドは session_stop2 で
       合流済みなので、この後に書くのは新セッションの映像スレッドだけ) */
    sess_fail_has_reason = false;
    sess_fail_reason[0] = '\0';
    if (serial && serial[0]) snprintf(g_cur_serial, sizeof g_cur_serial, "%s", serial);

    g_audio_active = ui_audio_on;

    video_sock = open_stream_conn("video");
    if (video_sock == SOCK_INVALID) { fprintf(stderr, "映像接続失敗\n"); return false; }

    if (g_audio_active) {
        audio_sock = open_stream_conn("audio");
        if (audio_sock == SOCK_INVALID) {
            fprintf(stderr, "音声接続失敗 (音声なしで続行)\n");
            g_audio_active = false;
        }
    }

    ctrl_sock = open_stream_conn("control");
    if (ctrl_sock == SOCK_INVALID) {
        fprintf(stderr, "操作接続失敗\n");
        CLOSESOCK(video_sock); video_sock = SOCK_INVALID;
        if (audio_sock != SOCK_INVALID) { CLOSESOCK(audio_sock); audio_sock = SOCK_INVALID; }
        return false;
    }

    ThreadArg *ta = malloc(sizeof *ta);
    ta->s = video_sock;
    session_alive = true;
    video_th = SDL_CreateThread(video_thread, "video", ta);
    /* 端末からのクリップボード通知を受けるスレッド */
    CtrlThreadArg *ca = malloc(sizeof *ca);
    ca->s = ctrl_sock;
    ctrl_dead = false;
    ctrl_ack_ok = false;
    ctrl_recv_run = true;
    ctrl_th = SDL_CreateThread(ctrl_recv_thread, "ctrl-recv", ca);
    if (g_audio_active && audio_sock != SOCK_INVALID) {
        CtrlThreadArg *aa = malloc(sizeof *aa);
        aa->s = audio_sock;
        audio_run = true;
        audio_th = SDL_CreateThread(audio_thread, "audio", aa);
    }
    adb_start();
    return true;
}

static bool session_start(const char *serial) { return session_start2(serial, false); }

/* ---------- セッション切替ワーカー ----------
   接続/切替/切断を UI スレッドの外でやる (切替中に画面が固まらない)。
   要求は最新のものだけが有効 (連打しても最後の選択に収束する)。
   端末→端末の切替では adb 転送を生かしたままにする (adb チャネルは
   家の adb サーバー宛てで、選択中の端末に依存しないため)。 */
static SDL_mutex *sess_mu = NULL;
static char sess_req[64] = "";
static bool sess_req_disc = false;
static volatile bool sess_pending = false;
static volatile bool ui_switching = false;
static volatile bool sess_done = false;
static volatile bool sess_done_ok = false;
static volatile bool sess_done_disc = false;

static int sess_worker(void *unused) {
    (void)unused;
    for (;;) {
        SDL_LockMutex(sess_mu);
        bool has = sess_pending;
        bool disc = sess_req_disc;
        char target[64];
        snprintf(target, sizeof target, "%s", sess_req);
        if (has) sess_pending = false;
        SDL_UnlockMutex(sess_mu);
        if (!has) { SDL_Delay(15); continue; }
        bool ok = true;
        if (disc) {
            session_stop();
        } else {
            /* 端末を切り替えても回転の復元は旧端末側セッションの終了時に
               ブリッジが行うので、ここでは何もしない */
            ok = session_start2(target, session_alive);
        }
        sess_done_disc = disc;
        sess_done_ok = ok;
        sess_done = true;
        ui_switching = false;
    }
    return 0;
}

static void request_session(const char *serial) {
    /* 端末切替・セッション開始では半角/全角の推定を持ち越さない */
    ime_reset_estimate();
    if (!sess_mu) {
        sess_mu = SDL_CreateMutex();
        SDL_CreateThread(sess_worker, "sess", NULL);
    }
    SDL_LockMutex(sess_mu);
    if (serial) {
        snprintf(sess_req, sizeof sess_req, "%s", serial);
        sess_req_disc = false;
    } else {
        sess_req_disc = true;
    }
    sess_pending = true;
    SDL_UnlockMutex(sess_mu);
    ui_switching = true;
    set_status(serial ? "切り替え中…" : "切断中…");
}

/* ---------- adb 転送 ----------
   接続中、この PC の 127.0.0.1:<g_adb_port> で待ち受け、来た接続を
   中継サーバーの adb チャネル (家の PC の adb サーバー) へ素通しする。
   この PC に adb が入っていれば `adb -P <ポート> devices` で
   遠隔の端末が devices に列挙される (既定ポート 15037、環境変数
   AR_ADB_PORT で変更可)。待ち受けはループバックのみ。 */
static int g_adb_port = 15037;
static bool ui_adb_on = true;              /* 設定トグル (既定 ON) */
static volatile bool adb_on = false;
static volatile bool merge_on = false;     /* adb マージプロキシ (後方で定義) */
static void merge_start(void);
static void merge_stop(void);
static sock_t adb_listen_sock = SOCK_INVALID;
static SDL_Thread *adb_thread = NULL;

typedef struct { sock_t client; } AdbConn;

/* 2つのソケットを双方向に素通しする (どちらかが閉じたら戻る) */
static void splice_socks(sock_t a, sock_t b) {
    for (;;) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(a, &rf);
        FD_SET(b, &rf);
        int mx = (int)(a > b ? a : b);
        if (select(mx + 1, &rf, NULL, NULL, NULL) < 0) break;
        char buf[16384];
        if (FD_ISSET(a, &rf)) {
            int n = recv(a, buf, sizeof buf, 0);
            if (n <= 0 || !send_all(b, buf, (size_t)n)) break;
        }
        if (FD_ISSET(b, &rf)) {
            int n = recv(b, buf, sizeof buf, 0);
            if (n <= 0 || !send_all(a, buf, (size_t)n)) break;
        }
    }
}

/* adb 転送用の上流接続を1本張る
   (relay 経由: "SESSION ... adb" / 直接モード: 認証のあと "ADB") */
static sock_t open_adb_conn(void) {
    if (g_direct) {
        sock_t s = direct_connect();
        if (s == SOCK_INVALID) return SOCK_INVALID;
        if (!send_all(s, "ADB\n", 4)) { CLOSESOCK(s); return SOCK_INVALID; }
        return s;
    }
    sock_t up = tcp_connect(g_host, g_tcp_port);
    if (up == SOCK_INVALID) return SOCK_INVALID;
    char line[384];
    snprintf(line, sizeof line, "SESSION %s %s adb\n",
             g_token, g_cur_serial[0] ? g_cur_serial : "-");
    if (!send_all(up, line, strlen(line))) { CLOSESOCK(up); return SOCK_INVALID; }
    return up;
}

static int adb_conn_thread(void *ud) {
    sock_t client = ((AdbConn *)ud)->client;
    free(ud);
    sock_t up = open_adb_conn();
    if (up == SOCK_INVALID) { CLOSESOCK(client); return 0; }
    splice_socks(client, up);
    CLOSESOCK(client);
    CLOSESOCK(up);
    return 0;
}

static int adb_listen_thread(void *ud) {
    (void)ud;
    while (adb_on) {
        sock_t c = accept(adb_listen_sock, NULL, NULL);
        if (c == SOCK_INVALID) break; /* close されると抜ける */
        set_cloexec(c);
        AdbConn *ac = malloc(sizeof *ac);
        ac->client = c;
        SDL_CreateThread(adb_conn_thread, "adbconn", ac);
    }
    return 0;
}

static void adb_start(void) {
    if (!ui_adb_on || adb_on) return;
    sock_t ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls == SOCK_INVALID) return;
    set_cloexec(ls);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)g_adb_port);
    if (bind(ls, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(ls, 8) != 0) {
        CLOSESOCK(ls);
        fprintf(stderr, "adb転送: ポート %d を開けませんでした\n", g_adb_port);
        return;
    }
    adb_listen_sock = ls;
    adb_on = true;
    adb_thread = SDL_CreateThread(adb_listen_thread, "adb", NULL);
    merge_start();
    if (!merge_on) {
        char msg[128];
        snprintf(msg, sizeof msg, "adb転送中 (adb -P %d devices で端末が見えます)", g_adb_port);
        set_status(msg);
    }
}

static void adb_stop(void) {
    merge_stop();
    if (!adb_on) return;
    adb_on = false;
    if (adb_listen_sock != SOCK_INVALID) {
        sock_shutdown_close(adb_listen_sock); /* accept を起こす */
        adb_listen_sock = SOCK_INVALID;
    }
    if (adb_thread) { SDL_WaitThread(adb_thread, NULL); adb_thread = NULL; }
}

/* ---------- adb マージプロキシ ----------
   127.0.0.1:5037 (adb の既定ポート) を引き受け、ローカルの adb サーバー
   (別ポート 15039 で起動した本物) と、遠隔 (中継経由の家の adb サーバー)
   のデバイス一覧をマージして返す。これでオプションなしの `adb devices`
   や Android Studio に、遠隔の端末がそのまま列挙される。
   - 接続中だけ有効。既存の adb サーバーが 5037 で動いていれば一度
     kill-server して場所を空け、切断時に start-server で元に戻す。
   - transport 要求は、その端末を持つ側のサーバーへ中継する。 */
#define ADB_LOCAL_PORT 15039
static sock_t merge_listen_sock = SOCK_INVALID;
static SDL_Thread *merge_thread = NULL;
static bool merge_local_ok = false;
static bool merge_started = false; /* merge_start が完了した (後片付けが必要) */
static bool merge_dead = false;   /* host:kill を受けて退いた (この接続中は再開しない) */

/* この PC の adb コマンドを探す (見つかれば g_adb_path に入る) */
static bool run_adb_cmd(const char *path, const char *args);

static void find_adb(void) {
    if (g_adb_path[0]) return;
#ifdef _WIN32
    char cand[512];
    const char *local = getenv("LOCALAPPDATA");
    char sdk[512] = "";
    if (local) snprintf(sdk, sizeof sdk, "%s\\Android\\Sdk\\platform-tools\\adb.exe", local);
    const char *cands[3];
    /* exe と同じフォルダ -> SDK 標準場所 -> PATH 任せ */
    char selfdir[512] = "";
    DWORD n = GetModuleFileNameA(NULL, selfdir, sizeof selfdir);
    if (n > 0 && n < sizeof selfdir) {
        char *bs = strrchr(selfdir, '\\');
        if (bs) *bs = 0;
        snprintf(cand, sizeof cand, "%s\\adb.exe", selfdir);
        cands[0] = cand;
    } else cands[0] = "";
    cands[1] = sdk;
    cands[2] = "adb.exe";
    for (int i = 0; i < 3; i++) {
        if (cands[i][0] && run_adb_cmd(cands[i], "version")) {
            snprintf(g_adb_path, sizeof g_adb_path, "%s", cands[i]);
            return;
        }
    }
#else
    const char *home = getenv("HOME");
    char sdk[512] = "";
    if (home) snprintf(sdk, sizeof sdk, "%s/Android/Sdk/platform-tools/adb", home);
    const char *cands[3] = { "adb", sdk, "/usr/lib/android-sdk/platform-tools/adb" };
    for (int i = 0; i < 3; i++) {
        if (cands[i][0] && run_adb_cmd(cands[i], "version")) {
            snprintf(g_adb_path, sizeof g_adb_path, "%s", cands[i]);
            return;
        }
    }
#endif
}

/* adb コマンドを画面なしで実行し、終了コード 0 なら true */
static bool run_adb_cmd(const char *path, const char *args) {
    char cmd[1024];
    snprintf(cmd, sizeof cmd, "\"%s\" %s", path, args);
#ifdef _WIN32
    STARTUPINFOA si = {0};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi = {0};
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
        return false;
    WaitForSingleObject(pi.hProcess, 10000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0;
#else
    char full[1200];
    snprintf(full, sizeof full, "%s >/dev/null 2>&1", cmd);
    return system(full) == 0;
#endif
}

/* 中継経由 (または直接モード) で家の adb サーバーへ接続する */
static sock_t adb_remote_connect(void) {
    return open_adb_conn();
}

/* adb サーバーへ1回だけ問い合わせて OKAY ペイロードを取る (malloc して返す) */
static bool adb_query_payload(sock_t s, const char *svc, char **out) {
    *out = NULL;
    char req[600];
    int rl = snprintf(req, sizeof req, "%04x%s", (unsigned)strlen(svc), svc);
    if (!send_all(s, req, (size_t)rl)) return false;
    char st[4];
    if (!ctrl_recv_exact(s, st, 4)) return false;
    if (memcmp(st, "OKAY", 4) != 0) return false;
    char lb[4];
    if (!ctrl_recv_exact(s, lb, 4)) return false;
    char hex[5] = { lb[0], lb[1], lb[2], lb[3], 0 };
    long n = strtol(hex, NULL, 16);
    if (n < 0 || n > 65536) return false;
    char *buf = malloc((size_t)n + 1);
    if (n > 0 && !ctrl_recv_exact(s, buf, (size_t)n)) { free(buf); return false; }
    buf[n] = 0;
    *out = buf;
    return true;
}

static bool adb_query_from(int remote, const char *svc, char **out) {
    sock_t s = remote ? adb_remote_connect() : tcp_connect("127.0.0.1", ADB_LOCAL_PORT);
    if (s == SOCK_INVALID) { *out = NULL; return false; }
    bool ok = adb_query_payload(s, svc, out);
    CLOSESOCK(s);
    return ok;
}

/* ローカル+遠隔のデバイス一覧をマージする (malloc して返す、失敗時は NULL) */
static char *merged_devices(bool longfmt) {
    const char *svc = longfmt ? "host:devices-l" : "host:devices";
    char *lp = NULL, *rp = NULL;
    if (merge_local_ok) adb_query_from(0, svc, &lp);
    adb_query_from(1, svc, &rp);
    if (!lp && !rp) return NULL;
    char *out = malloc(16384);
    out[0] = 0;
    size_t used = 0;
    char seen[64][128];
    int nseen = 0;
    const char *srcs[2] = { lp, rp };
    for (int i = 0; i < 2; i++) {
        const char *p = srcs[i];
        if (!p) continue;
        while (*p) {
            const char *eol = strchr(p, '\n');
            size_t ll = eol ? (size_t)(eol - p) + 1 : strlen(p);
            /* シリアル = 行頭からタブ/空白まで */
            char serial[128];
            size_t sl = 0;
            while (sl < ll && p[sl] != '\t' && p[sl] != ' ' && p[sl] != '\n' && sl < 127) {
                serial[sl] = p[sl];
                sl++;
            }
            serial[sl] = 0;
            bool dup = false;
            for (int k = 0; k < nseen; k++) if (strcmp(seen[k], serial) == 0) dup = true;
            if (!dup && sl > 0) {
                if (nseen < 64) { snprintf(seen[nseen], 128, "%s", serial); nseen++; }
                if (used + ll < 16380) { memcpy(out + used, p, ll); used += ll; out[used] = 0; }
            }
            p += ll;
            if (!eol) break;
        }
    }
    free(lp);
    free(rp);
    return out;
}

/* 端末がいる側 (any 用: ローカルに端末があれば 1、なければ遠隔 2、どちらも無ければ 0) */
static int any_owner(void) {
    char *lp = NULL, *rp = NULL;
    if (merge_local_ok) adb_query_from(0, "host:devices", &lp);
    adb_query_from(1, "host:devices", &rp);
    int owner = 0;
    if (lp && lp[0]) owner = 1;
    else if (rp && rp[0]) owner = 2;
    free(lp);
    free(rp);
    return owner;
}

/* 指定シリアルを持つ側 (0=なし 1=ローカル 2=遠隔) */
static int device_owner(const char *serial) {
    char *lp = NULL, *rp = NULL;
    if (merge_local_ok) adb_query_from(0, "host:devices", &lp);
    adb_query_from(1, "host:devices", &rp);
    int owner = 0;
    size_t sl = strlen(serial);
    const char *srcs[2] = { lp, rp };
    for (int i = 0; i < 2 && !owner; i++) {
        const char *p = srcs[i];
        if (!p) continue;
        while (*p) {
            if (strncmp(p, serial, sl) == 0 && (p[sl] == '\t' || p[sl] == ' ')) { owner = i + 1; break; }
            const char *eol = strchr(p, '\n');
            if (!eol) break;
            p = eol + 1;
        }
    }
    free(lp);
    free(rp);
    return owner;
}

/* adb サーバーからのリクエスト1件を読む (malloc して返す) */
static char *read_adb_request(sock_t s) {
    char lb[4];
    if (!ctrl_recv_exact(s, lb, 4)) return NULL;
    char hex[5] = { lb[0], lb[1], lb[2], lb[3], 0 };
    long n = strtol(hex, NULL, 16);
    if (n <= 0 || n > 4096) return NULL;
    char *buf = malloc((size_t)n + 1);
    if (!ctrl_recv_exact(s, buf, (size_t)n)) { free(buf); return NULL; }
    buf[n] = 0;
    return buf;
}

static void send_adb_okay_payload(sock_t s, const char *payload) {
    char hdr[16];
    int hl = snprintf(hdr, sizeof hdr, "OKAY%04x", (unsigned)strlen(payload));
    send_all(s, hdr, (size_t)hl);
    send_all(s, payload, strlen(payload));
}

static void send_adb_fail(sock_t s, const char *msg) {
    char hdr[16];
    int hl = snprintf(hdr, sizeof hdr, "FAIL%04x", (unsigned)strlen(msg));
    send_all(s, hdr, (size_t)hl);
    send_all(s, msg, strlen(msg));
}

/* 対象サーバーへ svc を送って OKAY を確認する (transport 用。成功で true) */
static bool adb_open_service(sock_t s, const char *svc) {
    char req[600];
    int rl = snprintf(req, sizeof req, "%04x%s", (unsigned)strlen(svc), svc);
    if (!send_all(s, req, (size_t)rl)) return false;
    char st[4];
    if (!ctrl_recv_exact(s, st, 4)) return false;
    return memcmp(st, "OKAY", 4) == 0;
}

typedef struct { sock_t client; } MergeConn;

static int merge_conn_thread(void *ud) {
    sock_t c = ((MergeConn *)ud)->client;
    free(ud);
    /* track-devices 用ポーリングの状態 */
    char *track_last = NULL;
    bool track_lf = false;
    /* 本物の adb サーバーは1接続につき1リクエストで閉じる。
       クライアントもそれ前提で読むため、問い合わせ系は答えて閉じる。 */
    for (;;) {
        char *svc = read_adb_request(c);
        if (!svc) break;
        if (strcmp(svc, "host:devices") == 0 || strcmp(svc, "host:devices-l") == 0) {
            char *pl = merged_devices(svc[12] == '-');
            if (pl) { send_adb_okay_payload(c, pl); free(pl); }
            else send_adb_fail(c, "no devices");
            free(svc);
            break;
        }
        if (strcmp(svc, "host:track-devices") == 0 || strcmp(svc, "host:track-devices-l") == 0) {
            track_lf = svc[18] == '-';
            send_all(c, "OKAY", 4);
            free(svc);
            /* 変化があるたびにマージ済み一覧を送る (ポーリング式) */
            for (;;) {
                char *pl = merged_devices(track_lf);
                const char *cur = pl ? pl : "";
                if (!track_last || strcmp(track_last, cur) != 0) {
                    free(track_last);
                    track_last = strdup(cur);
                    char hdr[8];
                    int hl = snprintf(hdr, sizeof hdr, "%04x", (unsigned)strlen(cur));
                    if (!send_all(c, hdr, (size_t)hl) || !send_all(c, cur, strlen(cur))) { free(pl); goto track_done; }
                }
                free(pl);
                /* クライアントが閉じたら終わる */
                fd_set rf;
                FD_ZERO(&rf);
                FD_SET(c, &rf);
                struct timeval tv = { 0, 800000 };
                if (select((int)c + 1, &rf, NULL, NULL, &tv) > 0) {
                    char peek;
                    if (recv(c, &peek, 1, MSG_PEEK) <= 0) goto track_done;
                }
            }
        track_done:
            free(track_last);
            track_last = NULL;
            break;
        }
        if (strncmp(svc, "host:transport", 14) == 0) {
            /* 行き先を決める: host:transport:<serial> は所有側へ、
               それ以外 (any/usb/emulator) はローカル優先 */
            int owner = 0;
            const char *colon = strchr(svc + 14, ':');
            if (colon && colon[1]) owner = device_owner(colon + 1);
            else owner = any_owner();
            sock_t up = SOCK_INVALID;
            if (owner == 1) up = tcp_connect("127.0.0.1", ADB_LOCAL_PORT);
            else if (owner == 2) up = adb_remote_connect();
            if (up == SOCK_INVALID) {
                send_adb_fail(c, "device not found");
                free(svc);
                break;
            }
            if (!adb_open_service(up, svc)) {
                CLOSESOCK(up);
                send_adb_fail(c, "device offline");
                free(svc);
                break;
            }
            send_all(c, "OKAY", 4);
            free(svc);
            splice_socks(c, up);
            CLOSESOCK(up);
            break;
        }
        if (strcmp(svc, "host:kill") == 0) {
            /* 本物のサーバーにも kill を伝え、自分は退く */
            if (merge_local_ok) {
                sock_t ls = tcp_connect("127.0.0.1", ADB_LOCAL_PORT);
                if (ls != SOCK_INVALID) {
                    char req[32];
                    int rl = snprintf(req, sizeof req, "%04x%s", 9u, "host:kill");
                    send_all(ls, req, (size_t)rl);
                    CLOSESOCK(ls);
                }
            }
            free(svc);
            merge_dead = true;
            if (merge_listen_sock != SOCK_INVALID) {
                CLOSESOCK(merge_listen_sock);
                merge_listen_sock = SOCK_INVALID;
            }
            merge_on = false;
            break;
        }
        if (strcmp(svc, "host:version") == 0 || strcmp(svc, "host:features") == 0) {
            /* version はサーバー全体の情報なのでローカル優先。
               features は「どれか1台の端末」の情報なので、端末がいる側へ聞く */
            char *pl = NULL;
            bool ok = false;
            if (svc[5] == 'v') {
                if (merge_local_ok) ok = adb_query_from(0, svc, &pl);
                if (!ok) ok = adb_query_from(1, svc, &pl);
            } else {
                int owner = any_owner();
                if (owner) ok = adb_query_from(owner - 1, svc, &pl);
            }
            if (ok && pl) { send_adb_okay_payload(c, pl); free(pl); }
            else send_adb_fail(c, "unavailable");
            free(svc);
            break;
        }
        if (strncmp(svc, "host:tport:", 11) == 0) {
            /* 新しい transport 形式: host:tport:serial:<serial> 等。
               所有側へそのまま中継する (応答の OKAY/FAIL も素通し) */
            int owner = 0;
            if (strncmp(svc + 11, "serial:", 7) == 0 && svc[18]) owner = device_owner(svc + 18);
            else owner = any_owner();
            sock_t up = SOCK_INVALID;
            if (owner == 1) up = tcp_connect("127.0.0.1", ADB_LOCAL_PORT);
            else if (owner == 2) up = adb_remote_connect();
            if (up == SOCK_INVALID) {
                send_adb_fail(c, "device not found");
                free(svc);
                break;
            }
            char *req = malloc(strlen(svc) + 8);
            int rl = snprintf(req, strlen(svc) + 8, "%04x%s", (unsigned)strlen(svc), svc);
            send_all(up, req, (size_t)rl);
            free(req);
            free(svc);
            splice_socks(c, up);
            CLOSESOCK(up);
            break;
        }
        if (strncmp(svc, "host-serial:", 12) == 0) {
            /* host-serial:<serial>:<service> は端末を持つ側へ中継する
               (例: host-serial:X:features, host-serial:X:transport) */
            const char *s0 = svc + 12;
            const char *colon = strchr(s0, ':');
            sock_t up = SOCK_INVALID;
            if (colon && colon > s0) {
                char serial[128];
                size_t n = (size_t)(colon - s0);
                if (n > 127) n = 127;
                memcpy(serial, s0, n);
                serial[n] = 0;
                int owner = device_owner(serial);
                if (owner == 1) up = tcp_connect("127.0.0.1", ADB_LOCAL_PORT);
                else if (owner == 2) up = adb_remote_connect();
            }
            if (up == SOCK_INVALID) {
                send_adb_fail(c, "device not found");
                free(svc);
                break;
            }
            char *req = malloc(strlen(svc) + 8);
            int rl = snprintf(req, strlen(svc) + 8, "%04x%s", (unsigned)strlen(svc), svc);
            send_all(up, req, (size_t)rl);
            free(req);
            free(svc);
            splice_socks(c, up);
            CLOSESOCK(up);
            break;
        }
        /* それ以外はローカル優先でそのまま中継 (connect/disconnect 等) */
        if ((strncmp(svc, "host:connect", 12) == 0 || strncmp(svc, "host:disconnect", 15) == 0) && !merge_local_ok) {
            send_adb_fail(c, "no local adb server");
            free(svc);
            break;
        }
        {
            sock_t up = SOCK_INVALID;
            if (merge_local_ok) up = tcp_connect("127.0.0.1", ADB_LOCAL_PORT);
            if (up == SOCK_INVALID) up = adb_remote_connect();
            if (up == SOCK_INVALID) { free(svc); break; }
            char *req = malloc(strlen(svc) + 8);
            int rl = snprintf(req, strlen(svc) + 8, "%04x%s", (unsigned)strlen(svc), svc);
            send_all(up, req, (size_t)rl);
            free(req);
            free(svc);
            splice_socks(c, up);
            CLOSESOCK(up);
            break;
        }
    }
    free(track_last);
    CLOSESOCK(c);
    return 0;
}

static int merge_listen_thread(void *ud) {
    (void)ud;
    while (merge_on) {
        sock_t c = accept(merge_listen_sock, NULL, NULL);
        if (c == SOCK_INVALID) break;
        set_cloexec(c);
        MergeConn *mc = malloc(sizeof *mc);
        mc->client = c;
        SDL_CreateThread(merge_conn_thread, "adbmerge", mc);
    }
    return 0;
}

static bool probe_adb_server(int port) {
    sock_t s = tcp_connect("127.0.0.1", port);
    if (s == SOCK_INVALID) return false;
    char *pl = NULL;
    bool ok = adb_query_payload(s, "host:version", &pl);
    free(pl);
    CLOSESOCK(s);
    return ok;
}

static bool try_bind_merge(void) {
    sock_t ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls == SOCK_INVALID) return false;
    set_cloexec(ls);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(5037);
    if (bind(ls, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(ls, 16) != 0) {
        CLOSESOCK(ls);
        return false;
    }
    merge_listen_sock = ls;
    return true;
}

static void merge_start(void) {
    if (merge_on || merge_dead) return;
    find_adb();
    if (!try_bind_merge()) {
        /* 5037 が塞がっている: adb サーバーなら一度止めて空ける */
        if (g_adb_path[0] && probe_adb_server(5037)) {
            run_adb_cmd(g_adb_path, "-P 5037 kill-server");
            for (int i = 0; i < 25 && !try_bind_merge(); i++) SDL_Delay(100);
        }
    }
    if (merge_listen_sock == SOCK_INVALID) {
        fprintf(stderr, "adbマージ: 5037 を確保できませんでした\n");
        return;
    }
    /* ローカルの本物サーバーを別ポートで用意する (ローカルUSB端末用) */
    merge_local_ok = false;
    if (g_adb_path[0]) {
        if (probe_adb_server(ADB_LOCAL_PORT)) {
            merge_local_ok = true;
        } else {
            char args[64];
            snprintf(args, sizeof args, "-P %d start-server", ADB_LOCAL_PORT);
            run_adb_cmd(g_adb_path, args);
            for (int i = 0; i < 15 && !merge_local_ok; i++) {
                if (probe_adb_server(ADB_LOCAL_PORT)) merge_local_ok = true;
                else SDL_Delay(100);
            }
        }
    }
    merge_on = true;
    merge_started = true;
    merge_thread = SDL_CreateThread(merge_listen_thread, "adbmerge", NULL);
    set_status("adb: このPCの adb devices に端末が出ます");
}

static void merge_stop(void) {
    if (!merge_started) { merge_dead = false; return; }
    merge_started = false;
    merge_on = false;
    if (merge_listen_sock != SOCK_INVALID) {
        sock_shutdown_close(merge_listen_sock); /* accept を起こす (close だけでは起きない) */
        merge_listen_sock = SOCK_INVALID;
    }
    if (merge_thread) { SDL_WaitThread(merge_thread, NULL); merge_thread = NULL; }
    if (g_adb_path[0]) {
        char args[64];
        /* 自分が 15039 で起動したサーバーを止め、5037 に本物を戻す */
        snprintf(args, sizeof args, "-P %d kill-server", ADB_LOCAL_PORT);
        run_adb_cmd(g_adb_path, args);
        if (!merge_dead) run_adb_cmd(g_adb_path, "-P 5037 start-server");
    }
    merge_local_ok = false;
    merge_dead = false;
}
enum { MODE_A = 0, MODE_B = 1, MODE_C = 2, MODE_AR = 3 };
static int ui_mode = MODE_A;
static TTF_Font *font12, *font13, *font15, *font20;
/* 高解像度描画用に同じフォントを 2倍 / 3倍サイズでも開いておく。
   文字を等倍で描いて拡大するとぼやけるため、描画倍率に合った
   サイズでラスタライズして縮小表示する (網膜表示と同じ考え方) */
static TTF_Font *font_big[4][2]; /* [12,13,15,20][0]=2倍, [1]=3倍 */
static TTF_Font *font_variant(TTF_Font *base, int mult) {
    if (mult <= 1 || !base) return base;
    if (mult > 3) mult = 3;
    int slot = base == font13 ? 1 : base == font15 ? 2 : base == font20 ? 3 : 0;
    TTF_Font *v = font_big[slot][mult - 2];
    return v ? v : base;
}

enum {
    IC_SMARTPHONE, IC_UNDO, IC_HOME, IC_POWER, IC_KEYBOARD, IC_MONITOR,
    IC_MONITOR_OFF, IC_UNPLUG, IC_REFRESH, IC_CHECK, IC_CHEVRON, IC_X,
    IC_PANEL_LEFT, IC_PANEL_RIGHT, IC_MAXIMIZE, IC_ARROW_DOWN_UP, IC_SEND,
    IC_GAUGE, IC_LOGOUT, IC_USERS, IC_ARROW_LEFT_RIGHT,
    IC_RECT_H, IC_RECT_V, IC_VOLUME, IC_LOCK, IC_ROTATE_CW, IC_COUNT
};
static SDL_Texture *icons[IC_COUNT];

static SDL_Texture *load_icon(const unsigned char *png, size_t len) {
    int w, h, ch;
    unsigned char *px = stbi_load_from_memory(png, (int)len, &w, &h, &ch, 4);
    if (!px) return NULL;
    SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormatFrom(px, w, h, 32, w * 4, SDL_PIXELFORMAT_ABGR8888);
    SDL_Texture *tex = SDL_CreateTextureFromSurface(renderer, surf);
    SDL_FreeSurface(surf);
    stbi_image_free(px);
    if (tex) SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    return tex;
}

static void load_icons(void) {
    static const struct { const unsigned char *p; size_t n; } tbl[IC_COUNT] = {
        {icon_smartphone_png, icon_smartphone_png_len},
        {icon_undo_2_png, icon_undo_2_png_len},
        {icon_home_png, icon_home_png_len},
        {icon_power_png, icon_power_png_len},
        {icon_keyboard_png, icon_keyboard_png_len},
        {icon_monitor_png, icon_monitor_png_len},
        {icon_monitor_off_png, icon_monitor_off_png_len},
        {icon_unplug_png, icon_unplug_png_len},
        {icon_refresh_cw_png, icon_refresh_cw_png_len},
        {icon_check_png, icon_check_png_len},
        {icon_chevron_down_png, icon_chevron_down_png_len},
        {icon_x_png, icon_x_png_len},
        {icon_panel_left_png, icon_panel_left_png_len},
        {icon_panel_right_png, icon_panel_right_png_len},
        {icon_maximize_png, icon_maximize_png_len},
        {icon_arrow_down_up_png, icon_arrow_down_up_png_len},
        {icon_send_png, icon_send_png_len},
        {icon_gauge_png, icon_gauge_png_len},
        {icon_log_out_png, icon_log_out_png_len},
        {icon_users_png, icon_users_png_len},
        {icon_arrow_left_right_png, icon_arrow_left_right_png_len},
        {icon_rectangle_horizontal_png, icon_rectangle_horizontal_png_len},
        {icon_rectangle_vertical_png, icon_rectangle_vertical_png_len},
        {icon_volume_2_png, icon_volume_2_png_len},
        {icon_lock_png, icon_lock_png_len},
        {icon_rotate_cw_png, icon_rotate_cw_png_len},
    };
    for (int i = 0; i < IC_COUNT; i++) icons[i] = load_icon(tbl[i].p, tbl[i].n);
}

/* ---------- テーマ (ダーク / ライト) ----------
 * 色は全てこのパレット経由で引く。描画コードに RGB リテラルを直書きしない
 * (映像まわりの黒とスクリムだけはテーマ共通なので例外)。
 * ダークは従来の zinc ダーク、ライトは zinc ライト。
 * 設定は ini の theme= (auto/light/dark) で永続化し、既定は OS 追従。 */
typedef struct {
    SDL_Color bg;            /* ウィンドウ背景 */
    SDL_Color panel;         /* サイドバー/コンソールの面 */
    SDL_Color surface;       /* カード面 */
    SDL_Color surface2;      /* 入力欄・ドロップダウン面 */
    SDL_Color card;          /* 未選択カード面 */
    SDL_Color raised;        /* 選択中行・ボタンの塗り */
    SDL_Color border;        /* 枠線・区切り */
    SDL_Color border_strong; /* 強めの枠線・入力枠 (非フォーカス) */
    SDL_Color text, sub, faint;
    SDL_Color primary_bg, primary_fg; /* 主要ボタン (反転) の地と文字 */
    SDL_Color accent, accent_stroke;
    SDL_Color danger, danger_border;
    SDL_Color green, red;
    SDL_Color veil;         /* ホバー等のベール (アルファは呼び出し側) */
    SDL_Color glass_stroke; /* 映像上のピルの枠線 */
    SDL_Color switch_on, switch_on_knob, switch_off, switch_off_knob;
} Palette;

static const Palette PAL_DARK = {
    {9, 9, 11, 255}, {16, 16, 18, 255}, {24, 24, 27, 255}, {32, 32, 36, 255},
    {30, 30, 34, 255}, {39, 39, 42, 255}, {39, 39, 42, 255}, {63, 63, 70, 255},
    {250, 250, 250, 255}, {161, 161, 170, 255}, {113, 113, 122, 255},
    {250, 250, 250, 255}, {24, 24, 27, 255},
    {37, 99, 235, 255}, {59, 130, 246, 255},
    {220, 38, 38, 255}, {120, 60, 60, 255},
    {34, 197, 94, 255}, {248, 113, 113, 255},
    {250, 250, 250, 255}, {255, 255, 255, 255},
    {250, 250, 250, 255}, {24, 24, 27, 255}, {63, 63, 70, 255}, {250, 250, 250, 255},
};
static const Palette PAL_LIGHT = {
    {244, 244, 245, 255}, {255, 255, 255, 255}, {255, 255, 255, 255}, {244, 244, 245, 255},
    {244, 244, 245, 255}, {228, 228, 231, 255}, {212, 212, 216, 255}, {161, 161, 170, 255},
    {24, 24, 27, 255}, {82, 82, 91, 255}, {113, 113, 122, 255},
    {24, 24, 27, 255}, {250, 250, 250, 255},
    {37, 99, 235, 255}, {59, 130, 246, 255},
    {220, 38, 38, 255}, {248, 113, 113, 255},
    {22, 163, 74, 255}, {220, 38, 38, 255},
    {24, 24, 27, 255}, {24, 24, 27, 255},
    {24, 24, 27, 255}, {250, 250, 250, 255}, {212, 212, 216, 255}, {255, 255, 255, 255},
};
static Palette P; /* 現在のテーマ (theme_refresh で設定) */

/* テーマ設定: 0=自動 (OS 追従) / 1=ライト / 2=ダーク */
static int g_theme_pref = 0;
static bool g_os_dark = false; /* 起動時に検出した OS の外観 */

static bool ci_contains(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return false;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] &&
               (p[i] == needle[i] ||
                (p[i] >= 'A' && p[i] <= 'Z' && p[i] + 32 == needle[i]) ||
                (needle[i] >= 'A' && needle[i] <= 'Z' && needle[i] + 32 == p[i])))
            i++;
        if (i == nl) return true;
    }
    return false;
}

/* OS の外観設定を読む。取れない環境ではライト扱い */
static bool os_detect_dark(void) {
#ifdef _WIN32
    DWORD val = 1, sz = sizeof val;
    /* AppsUseLightTheme: 1=ライト / 0=ダーク */
    if (RegGetValueA(HKEY_CURRENT_USER,
                     "Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     "AppsUseLightTheme", RRF_RT_REG_DWORD, NULL, &val, &sz) == ERROR_SUCCESS)
        return val == 0;
    return false;
#elif defined(__APPLE__)
    FILE *fp = popen("defaults read -g AppleInterfaceStyle 2>/dev/null", "r");
    if (!fp) return false;
    char buf[64] = "";
    if (!fgets(buf, sizeof buf, fp)) buf[0] = 0;
    pclose(fp);
    return ci_contains(buf, "dark");
#else
    FILE *fp = popen("gsettings get org.gnome.desktop.interface color-scheme 2>/dev/null", "r");
    if (fp) {
        char buf[128] = "";
        if (!fgets(buf, sizeof buf, fp)) buf[0] = 0;
        pclose(fp);
        if (ci_contains(buf, "prefer-dark")) return true;
        if (ci_contains(buf, "prefer-light")) return false;
    }
    fp = popen("gsettings get org.gnome.desktop.interface gtk-theme 2>/dev/null", "r");
    if (fp) {
        char buf[128] = "";
        if (!fgets(buf, sizeof buf, fp)) buf[0] = 0;
        pclose(fp);
        return ci_contains(buf, "dark");
    }
    return false;
#endif
}

static void theme_refresh(void) {
    bool dark = (g_theme_pref == 2) || (g_theme_pref == 0 && g_os_dark);
    P = dark ? PAL_DARK : PAL_LIGHT;
}
static const char *theme_pref_name(void) {
    return g_theme_pref == 1 ? "ライト" : g_theme_pref == 2 ? "ダーク" : "自動";
}

/* アップデート確認の状態 (処理の実体はアップデート節。描画側が先に参照する) */
enum {
    UPD_IDLE, UPD_CHECKING, UPD_AVAILABLE, UPD_DOWNLOADING,
    UPD_APPLYING, UPD_LATEST, UPD_ERROR
};
static volatile int upd_state = UPD_IDLE;
static const char *upd_button_label(void); /* アップデート節で定義 */

/* 従来の色名はパレットへの別名として残す (COL_DARK は主要ボタンの文字色) */
#define COL_TEXT (P.text)
#define COL_SUB (P.sub)
#define COL_FAINT (P.faint)
#define COL_DARK (P.primary_fg)
#define COL_GREEN (P.green)
#define COL_RED (P.red)

static void fill_round(SDL_Rect r, int rad, Uint8 red, Uint8 g, Uint8 b, Uint8 a) {
    if (rad > r.h / 2) rad = r.h / 2;
    if (rad > r.w / 2) rad = r.w / 2;
    roundedBoxRGBA(renderer, r.x, r.y, r.x + r.w, r.y + r.h, rad, red, g, b, a);
}
static void stroke_round(SDL_Rect r, int rad, Uint8 red, Uint8 g, Uint8 b, Uint8 a) {
    if (rad > r.h / 2) rad = r.h / 2;
    roundedRectangleRGBA(renderer, r.x, r.y, r.x + r.w - 1, r.y + r.h - 1, rad, red, g, b, a);
}

/* パレット色で描くラッパー (fill_pc/stroke_pc は色のアルファそのまま、
   fill_pa/stroke_pa/box_pa はアルファだけ差し替える) */
static void fill_pc(SDL_Rect r, int rad, SDL_Color c) { fill_round(r, rad, c.r, c.g, c.b, c.a); }
static void fill_pa(SDL_Rect r, int rad, SDL_Color c, int a) { fill_round(r, rad, c.r, c.g, c.b, (Uint8)a); }
static void stroke_pc(SDL_Rect r, int rad, SDL_Color c) { stroke_round(r, rad, c.r, c.g, c.b, c.a); }
static void stroke_pa(SDL_Rect r, int rad, SDL_Color c, int a) { stroke_round(r, rad, c.r, c.g, c.b, (Uint8)a); }
static void box_pc(int x1, int y1, int x2, int y2, SDL_Color c) { boxRGBA(renderer, x1, y1, x2, y2, c.r, c.g, c.b, c.a); }
static void box_pa(int x1, int y1, int x2, int y2, SDL_Color c, int a) { boxRGBA(renderer, x1, y1, x2, y2, c.r, c.g, c.b, (Uint8)a); }
static void circle_pc(int x, int y, int rad, SDL_Color c) { filledCircleRGBA(renderer, x, y, rad, c.r, c.g, c.b, c.a); }

static int text_w(const char *s, TTF_Font *f) {
    int w = 0;
    if (f) TTF_SizeUTF8(f, s, &w, NULL);
    return w;
}
static void draw_text(int x, int y, const char *s, TTF_Font *f, SDL_Color col, int align) {
    if (!f || !s || !s[0]) return;
    /* 描画倍率に合ったサイズのフォントでラスタライズする。
       等倍フォントを拡大して描くと文字がぼやけるため */
    int mult = (int)(g_raster_scale + 0.5);
    if (mult < 1) mult = 1;
    if (mult > 3) mult = 3;
    TTF_Font *rf = font_variant(f, mult);
    if (rf == f) mult = 1;
    SDL_Surface *surf = TTF_RenderUTF8_Blended(rf, s, col);
    if (!surf) return;
    SDL_Texture *tex = SDL_CreateTextureFromSurface(renderer, surf);
    int w = (surf->w + mult / 2) / mult, h = (surf->h + mult / 2) / mult;
    SDL_FreeSurface(surf);
    if (!tex) return;
    if (tex) SDL_SetTextureScaleMode(tex, SDL_ScaleModeBest);
    int dx = (align == 1) ? x - w / 2 : (align == 2) ? x - w : x;
    SDL_Rect dst = {dx, y, w, h};
    SDL_RenderCopy(renderer, tex, NULL, &dst);
    SDL_DestroyTexture(tex);
}
static void draw_text_vcenter(int x, int cy, const char *s, TTF_Font *f, SDL_Color col, int align) {
    int h = f ? TTF_FontHeight(f) : 14;
    draw_text(x, cy - h / 2, s, f, col, align);
}

static void draw_icon(int idx, int cx, int cy, int size, SDL_Color col) {
    SDL_Texture *tex = icons[idx];
    if (!tex) return;
    SDL_SetTextureColorMod(tex, col.r, col.g, col.b);
    SDL_Rect dst = {cx - size / 2, cy - size / 2, size, size};
    SDL_RenderCopy(renderer, tex, NULL, &dst);
}

/* ヒット領域 (描画順 = 重なり順。クリック時は後ろから探す) */
enum {
    ACT_NONE, ACT_DISCONNECT, ACT_CONNECT, ACT_DEVICE, ACT_REFRESH, ACT_BACK,
    ACT_HOME, ACT_POWER, ACT_TEXT, ACT_TEXT_SEND, ACT_TEXT_CLOSE, ACT_TOG_DISP,
    ACT_TOG_INV, ACT_MODE, ACT_DEV_MENU, ACT_QUIT, ACT_SLIDER_BR, ACT_SLIDER_MS,
    ACT_ADMIN, ACT_TOG_ORIENT, ACT_DRAG_BAR, ACT_DRAG_PILL, ACT_DRAG_TR, ACT_TOG_ADB,
    ACT_TOG_AUDIO, ACT_UNLOCK, ACT_CYCLE_DEV, ACT_ROTATE, ACT_TOG_AUTOROT, ACT_TOG_ROTDEV,
    ACT_THEME, ACT_UPDATE, ACT_ZENHAN
};
typedef struct { SDL_Rect r; int action; int arg; } Hit;
static Hit hits[192];
static int nhits = 0;
/* 設定中は add_hit の矩形をこの範囲と交差させる (サイドバーの
   スクロール領域用。はみ出した部分はクリックできないようにする) */
static bool hit_clip_on = false;
static SDL_Rect hit_clip_rect;
static void add_hit(SDL_Rect r, int action, int arg) {
    if (hit_clip_on) {
        int x1 = r.x > hit_clip_rect.x ? r.x : hit_clip_rect.x;
        int y1 = r.y > hit_clip_rect.y ? r.y : hit_clip_rect.y;
        int x2 = r.x + r.w < hit_clip_rect.x + hit_clip_rect.w ? r.x + r.w : hit_clip_rect.x + hit_clip_rect.w;
        int y2 = r.y + r.h < hit_clip_rect.y + hit_clip_rect.h ? r.y + r.h : hit_clip_rect.y + hit_clip_rect.h;
        if (x2 <= x1 || y2 <= y1) return;
        r = (SDL_Rect){x1, y1, x2 - x1, y2 - y1};
    }
    if (nhits < (int)(sizeof hits / sizeof hits[0])) {
        hits[nhits].r = r; hits[nhits].action = action; hits[nhits].arg = arg; nhits++;
    }
}
static bool in_rect(int x, int y, SDL_Rect r) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}
static bool ui_hover(SDL_Rect r) {
    return ui_mouse_x >= 0 && in_rect(ui_mouse_x, ui_mouse_y, r);
}

/* UI 状態 */
static bool ui_disp_on = false;       /* 端末画面が点いているか */
static bool ui_scroll_invert = false;
static int ui_rotate = 0;          /* 表示の回転 (0..3 = 0/90/180/270° 時計回り) */
static bool ui_auto_orient = true; /* 端末側の回転に合わせてウィンドウを自動調整 */
static bool ui_rotate_device = true; /* 回転ボタンで端末自体も回す (ブリッジ側で実行) */
/* サイドバー中段 (デバイス〜設定〜管理) のスクロール状態。
   ウィンドウが低いと内容が下部のユーザーチップに重なるため、
   中段だけをクリップしてホイールでスクロールできるようにする */
static int sb_scroll = 0;
static int sb_max_scroll = 0;
static SDL_Rect sb_view = {0, 0, 0, 0};
static bool ui_text_open = false;
static bool ui_text_secret = false;   /* ロック解除用: 入力を伏字にし、送信時に Enter も送る */
static int unlock_stage = 0;          /* ロック解除シーケンス (1=スワイプ待ち) */
static uint32_t unlock_at = 0;
static char ui_text_buf[512] = "";
static bool ui_dropdown = false;
static int ui_sel_dev = -1;           /* g_devices の選択中インデックス */
static char ui_status[256] = "";
static Uint32 ui_status_until = 0;
static bool ui_connected = false; /* セッション確立済み (予期しない切断の検出に使う) */
static int ui_fps = 0;
static double ui_mbps = 0;
static int drag_slider = 0;           /* 0=なし 1=ビットレート 2=最大サイズ */
/* フローティング (モードB) のドラッグ移動と向き */
static int fb_drag = 0;               /* 0=なし 1=ツールバー 2=ステータスピル 3=右上グループ */
static int fb_grab_dx = 0, fb_grab_dy = 0;
static int fb_bar_x = -1, fb_bar_y = -1;   /* ツールバー左上 (-1 = 既定位置) */
static int fb_pill_x = 16, fb_pill_y = 16; /* ステータスピル左上 */
static int fb_tr_x = -1, fb_tr_y = 16;     /* 右上グループ (モードピル) 左上 */
static bool fb_vertical = false;           /* ツールバーを縦に並べる */
static SDL_Rect fb_bar_eff;                /* ツールバーの実描画位置 (ドラッグ用) */
static int fb_tr_eff_x = 0;                /* 右上グループの実描画 x (ドラッグ用) */
static int drag_br = 16000000, drag_ms = 1920;
static bool slider_dirty = false;
static Uint32 disp_off_at = 0;        /* 接続後に自動消灯する時刻 (1回目) */
static Uint32 disp_off2_at = 0;       /* 同 (2回目: サーバー再起動時の競合対策) */
static bool auto_off_pending = false;

static void set_status(const char *s) {
    snprintf(ui_status, sizeof ui_status, "%s", s);
    ui_status_until = SDL_GetTicks() + 5000;
}

/* スタイル付きボタン: 0=ghost 1=選択中 2=primary 3=danger 4=secondary。
   どのスタイルでもホバーで明るさが変わるよう統一する */
static void ui_button(SDL_Rect r, int icon, const char *label, int style, int action, int arg) {
    switch (style) {
        case 1: fill_pc(r, 8, P.raised); break;
        case 2: fill_pc(r, 8, P.primary_bg); break;
        case 3: fill_pc(r, 8, P.danger); break;
        case 4: fill_pc(r, 8, P.raised); break;
        default: break;
    }
    if (ui_hover(r)) {
        /* ghost は素地が透明なのでベールを薄く重ね、塗りつぶし系は
           テーマに応じたベールを重ねてホバーを示す */
        if (style == 2) fill_pa(r, 8, P.primary_fg, 28);
        else fill_pa(r, 8, P.veil, style == 0 ? 28 : 30);
    }
    SDL_Color fg = (style == 2) ? COL_DARK : (style == 3) ? COL_TEXT : COL_TEXT;
    int cx = r.x + 16;
    if (icon >= 0) { draw_icon(icon, cx, r.y + r.h / 2, 16, fg); cx += 16; }
    if (label) draw_text_vcenter(cx, r.y + r.h / 2, label, font13, fg, 0);
    add_hit(r, action, arg);
}

static void ui_switch(int x, int y, bool on) {
    SDL_Rect r = {x, y, 32, 19};
    if (on) fill_pc(r, 9, P.switch_on);
    else fill_pc(r, 9, P.switch_off);
    int kx = on ? x + 32 - 9 : x + 9;
    circle_pc(kx, y + 9, 7, on ? P.switch_on_knob : P.switch_off_knob);
}

static void ui_toggle_row(SDL_Rect r, int icon, const char *label, bool on, int action) {
    if (ui_hover(r)) fill_pa(r, 8, P.veil, 22);
    int cx = r.x + 10;
    if (icon >= 0) { draw_icon(icon, cx + 8, r.y + r.h / 2, 16, COL_TEXT); cx += 26; }
    draw_text_vcenter(cx, r.y + r.h / 2, label, font13, COL_TEXT, 0);
    ui_switch(r.x + r.w - 42, r.y + (r.h - 19) / 2, on);
    add_hit(r, action, 0);
}

/* バッジ: 左端 x, 中央 y を渡す。描画幅を返す */
static int ui_badge(int x, int cy, const char *label, bool light, bool with_dot) {
    int w = text_w(label, font12) + 16 + (with_dot ? 12 : 0);
    SDL_Rect r = {x, cy - 10, w, 20};
    if (light) fill_pc(r, 6, P.primary_bg);
    else fill_pc(r, 6, P.raised);
    int tx = x + 8;
    if (with_dot) {
        circle_pc(tx + 3, cy, 3, P.green);
        tx += 12;
    }
    draw_text_vcenter(tx, cy, label, font12, light ? COL_DARK : COL_SUB, 0);
    return w;
}

/* レイアウト切替の4ボタン (現在モードを反転表示)。並びはモード番号順:
   A=左サイドバー / B=フローティング / C=コンソール / AR=右サイドバー */
static void ui_mode_switcher(int x, int y) {
    static const int ic[4] = {IC_PANEL_LEFT, IC_MAXIMIZE, IC_GAUGE, IC_PANEL_RIGHT};
    for (int i = 0; i < 4; i++) {
        SDL_Rect r = {x + i * 30, y, 28, 28};
        if (i == ui_mode) fill_pc(r, 7, P.raised);
        else if (ui_hover(r)) fill_pa(r, 7, P.veil, 40);
        draw_icon(ic[i], r.x + 14, r.y + 14, 15, i == ui_mode ? COL_TEXT : COL_FAINT);
        add_hit(r, ACT_MODE, i);
    }
}

static const char *cur_model(void) {
    for (int i = 0; i < g_num_devices; i++)
        if (strcmp(g_devices[i].serial, g_cur_serial) == 0) return g_devices[i].model;
    return g_cur_serial[0] ? g_cur_serial : "端末";
}

static const DevInfo *find_device(const char *serial) {
    for (int i = 0; i < g_num_devices; i++)
        if (strcmp(g_devices[i].serial, serial) == 0) return &g_devices[i];
    return NULL;
}

/* ---------- 半角/全角の状態表示 ----------
   実状態 (bridge が載せる ime_hash 由来) があればそれを表示し、
   無ければトグル操作から反転させた推定状態を表示する。どちらも
   無ければ「不明」として嘘を付かない。推定は端末ごとに持ち、
   端末切替・セッション開始 (request_session) でリセットする */
static Uint32 g_ime_fetch_due = 0; /* 0 以外: この時刻に端末情報を前倒し取得する */

/* 現在の端末の実状態 (ハッシュ由来)。判定できなければ IME_UNKNOWN */
static ImeState ime_real_state(void) {
    const DevInfo *d = find_device(g_cur_serial);
    if (d && d->has_ime_hash) return ime_state_from_hash(d->ime_hash);
    return IME_UNKNOWN;
}

/* 表示に使う状態: 実状態 > 推定状態 > 不明 */
static ImeState ime_effective_state(void) {
    ImeState real = ime_real_state();
    if (real != IME_UNKNOWN) return real;
    if (g_cur_serial[0] &&
        strcmp(g_ime_estimate_serial, g_cur_serial) == 0)
        return g_ime_estimate;
    return IME_UNKNOWN;
}

/* 操作ボタン用ラベル ("半角/全角：日本語" 等) */
static void zenhan_label(char *out, size_t cap) {
    snprintf(out, cap, "半角/全角：%s",
             ime_state_short(ime_effective_state()));
}

/* 半角/全角トグルの実行 (ボタン・F4・物理キー共通)。
   KEYCODE_ZENKAKU_HANKAKU=211 を送り (85 はメディア再生/停止なので
   不可)、推定状態を反転させてステータスに表示する。約1.5秒後に
   端末情報を前倒し取得し、実状態で表示を上書き・訂正できるように
   する (メインループが g_ime_fetch_due を見る) */
static void do_zenhan(void) {
    ImeState before = ime_effective_state();
    send_key_tap(211);
    ImeState after = ime_state_toggled(before);
    if (after != IME_UNKNOWN) {
        g_ime_estimate = after;
        snprintf(g_ime_estimate_serial, sizeof g_ime_estimate_serial,
                 "%s", g_cur_serial);
        char msg[96];
        snprintf(msg, sizeof msg, "%sに切り替えました",
                 ime_state_long(after));
        set_status(msg);
    } else {
        set_status("半角/全角を切り替えました");
    }
    g_ime_fetch_due = SDL_GetTicks() + 1500;
}

/* デバイスドロップダウン (B/C用)。(ax, ay) の下に開く */
static void draw_dropdown(int ax, int ay) {
    int w = 248;
    int h = 8 + (g_num_devices > 0 ? g_num_devices * 40 : 34);
    SDL_Rect panel = {ax, ay, w, h};
    fill_pa(panel, 10, P.surface, 250);
    stroke_pc(panel, 10, P.border_strong);
    int y = ay + 4;
    if (g_num_devices == 0) {
        draw_text_vcenter(ax + 12, y + 17, "接続された端末がありません", font12, COL_SUB, 0);
        return;
    }
    for (int i = 0; i < g_num_devices; i++) {
        SDL_Rect row = {ax + 4, y, w - 8, 38};
        bool sel = strcmp(g_devices[i].serial, g_cur_serial) == 0;
        bool usable = strcmp(g_devices[i].state, "device") == 0;
        if (sel) fill_pc(row, 8, P.raised);
        else if (usable && ui_hover(row)) fill_pa(row, 8, P.veil, 28);
        draw_icon(IC_SMARTPHONE, row.x + 16, row.y + 19, 15, usable ? COL_TEXT : COL_FAINT);
        draw_text_vcenter(row.x + 30, row.y + 19, g_devices[i].model, font13, usable ? COL_TEXT : COL_FAINT, 0);
        /* 右側: バッテリー残量 (あれば)、選択中チェックはその左 */
        char batt[32];
        battery_str(&g_devices[i], batt, sizeof batt);
        int right = row.x + row.w - 8;
        if (batt[0]) {
            draw_text_vcenter(right, row.y + 19, batt, font12,
                              g_devices[i].charging ? COL_GREEN : COL_SUB, 2);
            right -= text_w(batt, font12) + 6;
        }
        if (sel) draw_icon(IC_CHECK, right - 7, row.y + 19, 14, COL_TEXT);
        if (usable) add_hit(row, ACT_DEVICE, i);
        y += 40;
    }
}

/* スライダー (C用)。frac は 0..1 */
static void draw_slider(SDL_Rect track_area, const char *label, const char *valstr, double frac, int action) {
    draw_text(track_area.x, track_area.y, label, font12, COL_SUB, 0);
    draw_text(track_area.x + track_area.w, track_area.y, valstr, font12, COL_TEXT, 2);
    int ty = track_area.y + 24;
    SDL_Rect track = {track_area.x, ty, track_area.w, 6};
    fill_pc(track, 3, P.border_strong);
    SDL_Rect fill = {track_area.x, ty, (int)(track_area.w * frac), 6};
    if (fill.w > 0) fill_pc(fill, 3, P.primary_bg);
    int kx = track_area.x + (int)(track_area.w * frac);
    circle_pc(kx, ty + 3, 8, P.primary_bg);
    SDL_Rect hit = {track_area.x - 4, ty - 10, track_area.w + 8, 26};
    add_hit(hit, action, 0);
}

/* ---------- レイアウト描画 ---------- */
static char g_user[128] = "";
static SDL_Rect g_stage, g_fit;
static int last_vw = 0, last_vh = 0; /* 切替中もレイアウトを保つための最終フレームサイズ */
static Uint32 g_connected_since = 0;
static SDL_Rect slider_track[2]; /* 0=br 1=ms の実描画位置 (ドラッグ用) */

static void draw_placeholder(void) {
    const char *msg = ui_switching ? "切り替え中…" : session_alive ? "接続中…" : "切断されています";
    draw_text(g_fit.x + g_fit.w / 2, g_fit.y + g_fit.h / 2 - 10, msg, font15, COL_SUB, 1);
    if (SDL_GetTicks() < ui_status_until && ui_status[0])
        draw_text(g_fit.x + g_fit.w / 2, g_fit.y + g_fit.h / 2 + 16, ui_status, font12, COL_FAINT, 1);
}

/* ---------- デバイス一覧のプレビュー (中央オーバーレイ用) ----------
   中継の GET /preview (Bearer) で端末画面の PNG を取り、縮小して
   一覧のカードに大きく表示する。取得はワーカースレッドで数秒おきに
   行い、デコードと縮小までワーカー側で済ませる (UI を止めない)。
   取れない端末はアイコン+「プレビューなし」表示になる */
typedef struct {
    char serial[128];
    unsigned char *px; /* 縮小済み RGBA (ワーカーが差し替える) */
    int w, h;
    int version;       /* px を差し替えるたびに増える */
    SDL_Texture *tex;  /* UI スレッド専用 */
    int tex_version;
} PreviewSlot;
static PreviewSlot previews[MAX_DEVICES];
static SDL_mutex *preview_mu = NULL;
static volatile bool preview_busy = false;
static Uint32 preview_last_start = 0;

/* 直接モードのプレビュー取得: bridge の "SNAP <serial>" で PNG を取る。
   応答は "OK <bytes>\n" + PNG バイト列 (中継の /preview と同じ中身) */
static bool fetch_preview_direct(const char *serial, struct strbuf *sb) {
    sock_t s = direct_connect();
    if (s == SOCK_INVALID) return false;
    set_recv_timeout(s, 15);
    char line[256];
    snprintf(line, sizeof line, "SNAP %s\n", serial);
    bool ok = false;
    if (send_all(s, line, strlen(line))) {
        char head[64];
        size_t hn = 0;
        bool head_ok = false;
        while (hn < sizeof head - 1) {
            char ch;
            if (recv(s, &ch, 1, 0) <= 0) break;
            if (ch == '\n') { head_ok = true; break; }
            head[hn++] = ch;
        }
        head[hn] = 0;
        long total = -1;
        if (head_ok && sscanf(head, "OK %ld", &total) == 1 &&
            total > 0 && total <= 32L * 1024 * 1024) {
            char buf[16384];
            long got = 0;
            ok = true;
            while (got < total) {
                long want = total - got;
                if (want > (long)sizeof buf) want = (long)sizeof buf;
                int r = recv(s, buf, (int)want, 0);
                if (r <= 0) { ok = false; break; }
                sb_append(sb, buf, (size_t)r);
                got += r;
            }
        }
    }
    CLOSESOCK(s);
    return ok;
}

static int preview_fetch_thread(void *ud) {
    (void)ud;
    char serials[MAX_DEVICES][128];
    int n = 0;
    for (int i = 0; i < g_num_devices && n < MAX_DEVICES; i++) {
        if (strcmp(g_devices[i].state, "device") == 0) {
            snprintf(serials[n], sizeof serials[n], "%s", g_devices[i].serial);
            n++;
        }
    }
    for (int k = 0; k < n; k++) {
        struct strbuf sb = {0};
        bool got;
        if (g_direct) {
            got = fetch_preview_direct(serials[k], &sb);
        } else {
            char path[256];
            snprintf(path, sizeof path, "/preview?device=%s", serials[k]);
            got = api_req(g_host, g_https_port, g_token, path, NULL, &sb);
        }
        if (!got) { free(sb.data); continue; }
        if (sb.len < 8 || memcmp(sb.data, "\x89PNG\r\n\x1a\n", 8) != 0) { free(sb.data); continue; }
        int w, h, ch;
        unsigned char *px = stbi_load_from_memory((const unsigned char *)sb.data, (int)sb.len, &w, &h, &ch, 4);
        free(sb.data);
        if (!px || w <= 0 || h <= 0) { if (px) stbi_image_free(px); continue; }
        /* カード表示用に縮小 (最大 256x456)。カードの主役として大きく
           見せるため、エリア平均で縮小して画質を保つ */
        double sc = 256.0 / w < 456.0 / h ? 256.0 / w : 456.0 / h;
        if (sc > 1.0) sc = 1.0;
        int tw = (int)(w * sc), th = (int)(h * sc);
        if (tw < 1) tw = 1;
        if (th < 1) th = 1;
        unsigned char *tp = malloc((size_t)tw * th * 4);
        if (tp) {
            for (int y = 0; y < th; y++) {
                int sy0 = (int)(y / sc), sy1 = (int)((y + 1) / sc);
                if (sy1 <= sy0) sy1 = sy0 + 1;
                if (sy1 > h) sy1 = h;
                for (int x = 0; x < tw; x++) {
                    int sx0 = (int)(x / sc), sx1 = (int)((x + 1) / sc);
                    if (sx1 <= sx0) sx1 = sx0 + 1;
                    if (sx1 > w) sx1 = w;
                    unsigned int acc0 = 0, acc1 = 0, acc2 = 0, acc3 = 0;
                    for (int sy = sy0; sy < sy1; sy++)
                        for (int sx = sx0; sx < sx1; sx++) {
                            const unsigned char *sp = px + ((size_t)sy * w + sx) * 4;
                            acc0 += sp[0]; acc1 += sp[1]; acc2 += sp[2]; acc3 += sp[3];
                        }
                    int cnt = (sx1 - sx0) * (sy1 - sy0);
                    unsigned char *dp = tp + ((size_t)y * tw + x) * 4;
                    dp[0] = (unsigned char)(acc0 / cnt);
                    dp[1] = (unsigned char)(acc1 / cnt);
                    dp[2] = (unsigned char)(acc2 / cnt);
                    dp[3] = (unsigned char)(acc3 / cnt);
                }
            }
            SDL_LockMutex(preview_mu);
            for (int i = 0; i < MAX_DEVICES; i++) {
                if (strcmp(previews[i].serial, serials[k]) == 0 || previews[i].serial[0] == 0) {
                    snprintf(previews[i].serial, sizeof previews[i].serial, "%s", serials[k]);
                    free(previews[i].px);
                    previews[i].px = tp;
                    previews[i].w = tw;
                    previews[i].h = th;
                    previews[i].version++;
                    tp = NULL;
                    break;
                }
            }
            SDL_UnlockMutex(preview_mu);
            free(tp);
        }
        stbi_image_free(px);
    }
    preview_busy = false;
    return 0;
}

/* 未接続時 (切断後・接続前) にステージ中央へ出す端末一覧。
   Web 版と同じカード型レイアウト: カード上部に大きなプレビュー
   (縦長・黒背景に contain 表示)、下部に機種名+シリアル末尾と状態。
   カードをクリックするとその端末へ接続する (ACT_DEVICE) */
static void draw_device_list(void) {
    /* プレビュー取得の開始 (3秒間隔、一覧表示中だけ) */
    if (!preview_mu) preview_mu = SDL_CreateMutex();
    if (!preview_busy && SDL_GetTicks() - preview_last_start > 3000) {
        preview_last_start = SDL_GetTicks();
        preview_busy = true;
        SDL_Thread *th = SDL_CreateThread(preview_fetch_thread, "preview", NULL);
        if (th) SDL_DetachThread(th);
        else preview_busy = false;
    }
    const int HDR = 56;    /* タイトル行の高さ */
    const int PAD = 16;    /* パネル内パディング */
    const int GAP = 14;    /* カード間隔 */
    const int INFO_H = 56; /* カード下部の情報エリア */
    int n = g_num_devices;
    int pw, ph, cols = 1, grows = 0, card_w = 0, prev_h = 0;
    if (n == 0) {
        pw = 430;
        if (pw > g_stage.w - 32) pw = g_stage.w - 32;
        ph = 62 + 46 + 12;
    } else {
        int avail_w = g_stage.w - 32;
        if (avail_w < 240) avail_w = g_stage.w;
        /* 列数: カード幅の目標 216px で入るだけ横に並べる */
        cols = (avail_w - 2 * PAD + GAP) / (216 + GAP);
        if (cols > n) cols = n;
        if (cols < 1) cols = 1;
        grows = (n + cols - 1) / cols;
        pw = avail_w;
        card_w = (pw - 2 * PAD - (cols - 1) * GAP) / cols;
        /* 台数が少ないときにカードが横に広がりすぎないよう上限を
           かける (Web 版のグリッド1列分の幅に相当)。余った分は
           パネル幅を詰めて中央寄せにする */
        if (card_w > 300) {
            card_w = 300;
            pw = 2 * PAD + cols * card_w + (cols - 1) * GAP;
        }
        /* プレビュー高さ: 理想は 9:16。縦長になりすぎない上限と、
           パネル全体がステージに収まる上限をかけ、画像はエリア内に
           contain 表示する */
        int avail_h = g_stage.h - 24;
        int max_prev = (avail_h - HDR - PAD - grows * INFO_H - (grows - 1) * GAP) / grows;
        prev_h = card_w * 16 / 9;
        if (prev_h > 420) prev_h = 420;
        if (prev_h > max_prev) prev_h = max_prev;
        if (prev_h < 110) prev_h = 110;
        ph = HDR + grows * (prev_h + INFO_H) + (grows - 1) * GAP + PAD;
    }
    int px = g_stage.x + (g_stage.w - pw) / 2;
    int py = g_stage.y + (g_stage.h - ph) / 2;
    if (py < g_stage.y + 12) py = g_stage.y + 12;
    SDL_Rect panel = {px, py, pw, ph};
    fill_pc(panel, 14, P.surface);
    stroke_pc(panel, 14, P.border_strong);
    draw_text(px + 20, py + 15, "デバイス一覧", font15, COL_TEXT, 0);
    SDL_Rect rb = {px + pw - 50, py + 11, 38, 34};
    if (ui_hover(rb)) fill_pa(rb, 8, P.veil, 35);
    draw_icon(IC_REFRESH, rb.x + 19, rb.y + 17, 16, COL_SUB);
    add_hit(rb, ACT_REFRESH, 0);
    if (n == 0) {
        draw_text_vcenter(px + 20, py + 56 + 21, "接続された端末がありません", font13, COL_SUB, 0);
    }
    for (int i = 0; i < n; i++) {
        int cx = px + PAD + (i % cols) * (card_w + GAP);
        int cy = py + HDR + (i / cols) * (prev_h + INFO_H + GAP);
        SDL_Rect card = {cx, cy, card_w, prev_h + INFO_H};
        bool sel = strcmp(g_devices[i].serial, g_cur_serial) == 0;
        bool usable = strcmp(g_devices[i].state, "device") == 0;
        bool conn = (session_alive || ui_connected) && sel;
        if (sel) fill_pc(card, 12, P.raised);
        else fill_pc(card, 12, P.card);
        if (usable && !conn && ui_hover(card)) fill_pa(card, 12, P.veil, 28);
        stroke_pc(card, 12, P.border_strong);
        /* プレビューエリア (カード上部いっぱい、黒背景) */
        SDL_Rect parea = {cx, cy, card_w, prev_h};
        fill_round(parea, 12, 0, 0, 0, 160);
        SDL_Texture *pt = NULL;
        int ptw = 0, pth = 0;
        SDL_LockMutex(preview_mu);
        for (int j = 0; j < MAX_DEVICES; j++) {
            if (previews[j].px && strcmp(previews[j].serial, g_devices[i].serial) == 0) {
                if (previews[j].tex_version != previews[j].version) {
                    if (previews[j].tex) SDL_DestroyTexture(previews[j].tex);
                    previews[j].tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888,
                                                        SDL_TEXTUREACCESS_STATIC,
                                                        previews[j].w, previews[j].h);
                    if (previews[j].tex) {
                        SDL_UpdateTexture(previews[j].tex, NULL, previews[j].px, previews[j].w * 4);
                        SDL_SetTextureBlendMode(previews[j].tex, SDL_BLENDMODE_BLEND);
                        SDL_SetTextureScaleMode(previews[j].tex, SDL_ScaleModeBest);
                    }
                    previews[j].tex_version = previews[j].version;
                }
                pt = previews[j].tex;
                ptw = previews[j].w;
                pth = previews[j].h;
                break;
            }
        }
        SDL_UnlockMutex(preview_mu);
        if (pt) {
            /* 縦長アスペクトを保ってエリア内に contain 表示 */
            double sc = (double)parea.w / ptw < (double)parea.h / pth
                      ? (double)parea.w / ptw : (double)parea.h / pth;
            int dw = (int)(ptw * sc), dh = (int)(pth * sc);
            if (dw < 1) dw = 1;
            if (dh < 1) dh = 1;
            SDL_Rect dst = {parea.x + (parea.w - dw) / 2, parea.y + (parea.h - dh) / 2, dw, dh};
            SDL_RenderCopy(renderer, pt, NULL, &dst);
        } else {
            draw_icon(IC_SMARTPHONE, parea.x + parea.w / 2, parea.y + parea.h / 2 - 12, 26,
                      usable ? COL_SUB : COL_FAINT);
            draw_text(parea.x + parea.w / 2, parea.y + parea.h / 2 + 6, "プレビューなし",
                      font12, COL_FAINT, 1);
        }
        /* 情報エリア: 機種名 + シリアル末尾4桁 (Web 版の構成) と状態 */
        int iy = cy + prev_h;
        draw_icon(IC_SMARTPHONE, cx + 20, iy + 17, 15, usable ? COL_TEXT : COL_FAINT);
        char name[192];
        const char *serial = g_devices[i].serial;
        size_t slen = strlen(serial);
        const char *tail = slen > 4 ? serial + slen - 4 : serial;
        snprintf(name, sizeof name, "%s …%s", g_devices[i].model, tail);
        draw_text_vcenter(cx + 32, iy + 17, name, font13, usable ? COL_TEXT : COL_FAINT, 0);
        {
            const char *base = conn ? "接続中" : usable ? "接続できます" : g_devices[i].state;
            char batt[32], st[160];
            battery_str(&g_devices[i], batt, sizeof batt);
            if (batt[0]) snprintf(st, sizeof st, "%s · %s", base, batt);
            else snprintf(st, sizeof st, "%s", base);
            draw_text(cx + 12, iy + 34, st, font12,
                      (conn || usable) ? COL_GREEN : COL_FAINT, 0);
        }
        if (usable && !conn) add_hit(card, ACT_DEVICE, i);
    }
    if (SDL_GetTicks() < ui_status_until && ui_status[0])
        draw_text(px + pw / 2, py + ph + 20, ui_status, font12, COL_FAINT, 1);
}

static void section_label(int x, int y, const char *s) {
    draw_text(x, y, s, font12, COL_SUB, 0);
}

static void draw_sidebar(int winW, int H) {
    const int OX = (ui_mode == MODE_AR) ? winW - 252 : 0;
    const int X = OX + 14, W = 252 - 28;
    fill_pc((SDL_Rect){OX, 0, 252, H}, 0, P.panel);
    int divx = (ui_mode == MODE_AR) ? OX : OX + 252;
    box_pc(divx, 0, divx, H, P.border);
    int y = 14;
    draw_icon(IC_SMARTPHONE, X + 8, y + 11, 17, COL_TEXT);
    draw_text_vcenter(X + 22, y + 11, "android-remote", font15, COL_TEXT, 0);
    y += 30;
    ui_mode_switcher(OX + 252 - 14 - 118, y);
    y += 40;
    int bx = X;
    bx += ui_badge(bx, y + 10, session_alive ? "接続中" : "切断", session_alive, session_alive) + 6;
    if (video_w > 0 && session_alive) {
        char rb[32];
        snprintf(rb, sizeof rb, "%d×%d", video_w, video_h);
        ui_badge(bx, y + 10, rb, false, false);
    }
    y += 32;
    SDL_Rect cbtn = {X, y, W, 38};
    if (session_alive) ui_button(cbtn, IC_UNPLUG, "切断する", 3, ACT_DISCONNECT, 0);
    else ui_button(cbtn, IC_SMARTPHONE, "接続する", 2, ACT_CONNECT, 0);
    y += 46;
    if (SDL_GetTicks() < ui_status_until && ui_status[0]) {
        draw_text(X + 2, y, ui_status, font12, COL_SUB, 0);
        y += 20;
    }
    box_pc(X, y + 2, X + W, y + 2, P.border);
    y += 14;
    /* 中段 (デバイス〜管理) は下部ブロック (by = H-76) の手前までで
       クリップし、入りきらない分はホイールでスクロールする。
       ユーザーチップと重なってトグルが見えなく/押せなくなるのを防ぐ */
    int sb_top = y;
    int sb_bottom = H - 76 - 4;
    if (sb_bottom < sb_top) sb_bottom = sb_top;
    int sb_content_h = 22 + (g_num_devices == 0 ? 24 : g_num_devices * 40)
                     + 6 + 22 + 6 * 38 + 6 + 22 + 6 * 38
                     + (g_admin_flag ? 6 + 22 + 38 : 0);
    sb_max_scroll = sb_content_h > sb_bottom - sb_top ? sb_content_h - (sb_bottom - sb_top) : 0;
    if (sb_scroll > sb_max_scroll) sb_scroll = sb_max_scroll;
    if (sb_scroll < 0) sb_scroll = 0;
    sb_view = (SDL_Rect){OX, sb_top, 252, sb_bottom - sb_top};
    SDL_Rect sb_clip = {OX, sb_top, 252, sb_bottom - sb_top};
    SDL_RenderSetClipRect(renderer, &sb_clip);
    hit_clip_on = true;
    hit_clip_rect = sb_clip;
    y -= sb_scroll;
    section_label(X + 2, y, "デバイス");
    SDL_Rect rf = {OX + 252 - 14 - 28, y - 4, 28, 28};
    if (ui_hover(rf)) fill_pa(rf, 7, P.veil, 35);
    draw_icon(IC_REFRESH, rf.x + 14, rf.y + 14, 15, COL_SUB);
    add_hit(rf, ACT_REFRESH, 0);
    y += 22;
    if (g_num_devices == 0) {
        draw_text(X + 2, y + 2, "接続された端末がありません", font12, COL_FAINT, 0);
        y += 24;
    }
    for (int i = 0; i < g_num_devices; i++) {
        SDL_Rect row = {X, y, W, 38};
        bool sel = strcmp(g_devices[i].serial, g_cur_serial) == 0;
        bool usable = strcmp(g_devices[i].state, "device") == 0;
        if (sel) fill_pc(row, 8, P.raised);
        else if (usable && ui_hover(row)) fill_pa(row, 8, P.veil, 28);
        draw_icon(IC_SMARTPHONE, row.x + 16, row.y + 19, 15, usable ? COL_TEXT : COL_FAINT);
        draw_text_vcenter(row.x + 30, row.y + 19, g_devices[i].model, font13, usable ? COL_TEXT : COL_FAINT, 0);
        /* 右側: バッテリー残量 (あれば最優先)、選択中チェックはその左。
           バッテリーが無い端末は従来どおり状態 / シリアル末尾を出す */
        {
            char batt[32];
            battery_str(&g_devices[i], batt, sizeof batt);
            int right = row.x + row.w - 8;
            if (batt[0]) {
                draw_text_vcenter(right, row.y + 19, batt, font12,
                                  g_devices[i].charging ? COL_GREEN : COL_SUB, 2);
                right -= text_w(batt, font12) + 6;
            }
            if (sel && usable) {
                draw_icon(IC_CHECK, right - 7, row.y + 19, 14, COL_TEXT);
            } else if (!batt[0] && !usable) {
                draw_text_vcenter(right, row.y + 19, g_devices[i].state, font12, COL_FAINT, 2);
            } else if (!batt[0]) {
                char tail[16];
                const char *s = g_devices[i].serial;
                snprintf(tail, sizeof tail, "…%s", strlen(s) > 4 ? s + strlen(s) - 4 : s);
                draw_text_vcenter(right, row.y + 19, tail, font12, COL_FAINT, 2);
            }
        }
        if (usable) add_hit(row, ACT_DEVICE, i);
        y += 40;
    }
    y += 6;
    section_label(X + 2, y, "操作");
    y += 22;
    static const struct { int icon; const char *label; int act; } ops[] = {
        {IC_UNDO, "戻る", ACT_BACK}, {IC_HOME, "ホーム", ACT_HOME},
        {IC_POWER, "電源", ACT_POWER}, {IC_KEYBOARD, "文字入力", ACT_TEXT},
        {IC_LOCK, "ロック解除", ACT_UNLOCK},
        {IC_ROTATE_CW, "画面回転", ACT_ROTATE},
        {IC_ARROW_LEFT_RIGHT, "半角/全角", ACT_ZENHAN},
    };
    char zen_label[64];
    zenhan_label(zen_label, sizeof zen_label);
    for (int i = 0; i < (int)(sizeof ops / sizeof ops[0]); i++) {
        SDL_Rect row = {X, y, W, 36};
        const char *label = ops[i].act == ACT_ZENHAN ? zen_label : ops[i].label;
        ui_button(row, ops[i].icon, label, 0, ops[i].act, 0);
        y += 38;
    }
    y += 6;
    section_label(X + 2, y, "設定");
    y += 22;
    {
        /* テーマ切替は設定の一番上 (スクロールなしで届く位置に) */
        char lbl[96];
        snprintf(lbl, sizeof lbl, "テーマ: %s", theme_pref_name());
        SDL_Rect tt = {X, y, W, 36};
        ui_button(tt, IC_MONITOR, lbl, 0, ACT_THEME, 0);
        y += 38;
    }
    SDL_Rect t1 = {X, y, W, 36};
    ui_toggle_row(t1, IC_MONITOR, "端末画面", ui_disp_on, ACT_TOG_DISP);
    y += 38;
    SDL_Rect t2 = {X, y, W, 36};
    ui_toggle_row(t2, IC_ARROW_DOWN_UP, "スクロール反転", ui_scroll_invert, ACT_TOG_INV);
    y += 38;
    SDL_Rect t3 = {X, y, W, 36};
    ui_toggle_row(t3, IC_SMARTPHONE, "adb転送", ui_adb_on, ACT_TOG_ADB);
    y += 38;
    SDL_Rect t4 = {X, y, W, 36};
    ui_toggle_row(t4, IC_VOLUME, "音声 (端末は無音)", ui_audio_on, ACT_TOG_AUDIO);
    y += 38;
    SDL_Rect t5 = {X, y, W, 36};
    ui_toggle_row(t5, IC_ROTATE_CW, "回転に合わせて最適化", ui_auto_orient, ACT_TOG_AUTOROT);
    y += 38;
    SDL_Rect t6 = {X, y, W, 36};
    ui_toggle_row(t6, IC_SMARTPHONE, "端末の画面も回す", ui_rotate_device, ACT_TOG_ROTDEV);
    y += 38;
    {
        SDL_Rect t8 = {X, y, W, 36};
        ui_button(t8, IC_REFRESH, upd_button_label(),
                  upd_state == UPD_AVAILABLE ? 2 : 0, ACT_UPDATE, 0);
        y += 38;
    }

    if (g_admin_flag) {
        y += 6;
        section_label(X + 2, y, "管理");
        y += 22;
        SDL_Rect adm = {X, y, W, 36};
        ui_button(adm, IC_USERS, "ユーザー管理", 0, ACT_ADMIN, 0);
        y += 38;
    }
    SDL_RenderSetClipRect(renderer, NULL);
    hit_clip_on = false;

    int by = H - 76;
    box_pc(X, by, X + W, by, P.border);
    draw_text(X + 10, by + 12, g_user, font12, COL_SUB, 0);
    draw_text(X + W - 2, by + 12, "v" APP_VERSION, font12, COL_FAINT, 2);
    SDL_Rect quit = {X, by + 30, W, 36};
    ui_button(quit, IC_LOGOUT, "終了", 0, ACT_QUIT, 0);
}

static void draw_console(int W, int H) {
    const int X0 = W - 300, X = X0 + 16, CW = 300 - 32;
    fill_pc((SDL_Rect){X0, 0, 300, H}, 0, P.panel);
    box_pc(X0, 0, X0, H, P.border);
    int y = 14;
    draw_icon(IC_GAUGE, X + 8, y + 11, 16, COL_TEXT);
    draw_text_vcenter(X + 22, y + 11, "コンソール", font15, COL_TEXT, 0);
    ui_mode_switcher(W - 14 - 118, y);
    y += 42;

    /* デバイスカード */
    SDL_Rect card = {X, y, CW, 118};
    fill_pc(card, 12, P.surface);
    stroke_pc(card, 12, P.border);
    draw_text(X + 14, y + 10, "デバイス", font12, COL_SUB, 0);
    SDL_Rect chev = {X + CW - 38, y + 4, 28, 28};
    draw_icon(IC_CHEVRON, chev.x + 14, chev.y + 14, 15, COL_SUB);
    add_hit(chev, ACT_DEV_MENU, 0);
    static const char *keys[4] = {"機種", "解像度", "シリアル", "状態"};
    char vals[4][64];
    snprintf(vals[0], 64, "%s", cur_model());
    if (video_w > 0) snprintf(vals[1], 64, "%d × %d", video_w, video_h);
    else snprintf(vals[1], 64, "—");
    const char *s = g_cur_serial;
    snprintf(vals[2], 64, "…%s", strlen(s) > 6 ? s + strlen(s) - 6 : s);
    {
        char batt[32];
        battery_str(find_device(g_cur_serial), batt, sizeof batt);
        if (batt[0])
            snprintf(vals[3], 64, "%s · %s", session_alive ? "接続中" : "切断", batt);
        else
            snprintf(vals[3], 64, "%s", session_alive ? "接続中" : "切断");
    }
    for (int i = 0; i < 4; i++) {
        int ry = y + 34 + i * 21;
        draw_text(X + 14, ry, keys[i], font12, COL_SUB, 0);
        draw_text(X + CW - 14, ry, vals[i], font12, i == 3 && session_alive ? COL_GREEN : COL_TEXT, 2);
    }
    y += 130;

    /* 実測統計 (FPS・流量・接続時間はクライアント側で実測できる値だけ出す) */
    char sv[3][32];
    snprintf(sv[0], 32, "%d", ui_fps);
    snprintf(sv[1], 32, "%.1f", ui_mbps);
    if (session_alive && g_connected_since) {
        unsigned sec = (SDL_GetTicks() - g_connected_since) / 1000;
        snprintf(sv[2], 32, "%u:%02u", sec / 60, sec % 60);
    } else snprintf(sv[2], 32, "—");
    static const char *slab[3] = {"FPS", "Mbps", "接続時間"};
    for (int i = 0; i < 3; i++) {
        SDL_Rect st = {X + i * (CW / 3 + 4) - (i ? 2 : 0), y, CW / 3 - 4, 58};
        fill_pc(st, 12, P.surface);
        stroke_pc(st, 12, P.border);
        draw_text(st.x + st.w / 2, st.y + 8, sv[i], font20, COL_TEXT, 1);
        draw_text(st.x + st.w / 2, st.y + 36, slab[i], font12, COL_SUB, 1);
    }
    y += 70;

    /* 操作グリッド */
    static const struct { int icon; const char *label; int act; } gops[] = {
        {IC_UNDO, "戻る", ACT_BACK}, {IC_HOME, "ホーム", ACT_HOME},
        {IC_POWER, "電源", ACT_POWER}, {IC_KEYBOARD, "文字入力", ACT_TEXT},
        {IC_ARROW_LEFT_RIGHT, "半角/全角", ACT_ZENHAN},
        {IC_LOCK, "ロック解除", ACT_UNLOCK},
    };
    char zen_label[64];
    zenhan_label(zen_label, sizeof zen_label);
    for (int i = 0; i < 6; i++) {
        SDL_Rect cell = {X + (i % 2) * (CW / 2 + 4) - (i % 2 ? 2 : 0), y + (i / 2) * 64, CW / 2 - 4, 58};
        fill_pc(cell, 10, P.raised);
        if (ui_hover(cell)) fill_pa(cell, 10, P.veil, 30);
        draw_icon(gops[i].icon, cell.x + cell.w / 2, cell.y + 20, 18, COL_TEXT);
        const char *label = gops[i].act == ACT_ZENHAN ? zen_label : gops[i].label;
        draw_text(cell.x + cell.w / 2, cell.y + 34, label, font12, COL_TEXT, 1);
        add_hit(cell, gops[i].act, 0);
    }
    y += 200;
    SDL_Rect rot = {X, y, CW, 36};
    ui_button(rot, IC_ROTATE_CW, "画面回転", 0, ACT_ROTATE, 0);
    y += 44;

    /* 画質カード */
    SDL_Rect qc = {X, y, CW, 168};
    fill_pc(qc, 12, P.surface);
    stroke_pc(qc, 12, P.border);
    draw_text(X + 14, y + 10, "画質", font12, COL_SUB, 0);
    char bstr[32], mstr[32];
    snprintf(bstr, sizeof bstr, "%d Mbps", drag_br / 1000000);
    snprintf(mstr, sizeof mstr, "%d", drag_ms);
    SDL_Rect sa = {X + 14, y + 32, CW - 28, 40};
    draw_slider(sa, "ビットレート", bstr, (drag_br / 1000000.0 - 2) / 22.0, ACT_SLIDER_BR);
    slider_track[0] = (SDL_Rect){sa.x, sa.y + 24, sa.w, 6};
    SDL_Rect sb = {X + 14, y + 82, CW - 28, 40};
    draw_slider(sb, "最大サイズ", mstr, (drag_ms - 720) / 1200.0, ACT_SLIDER_MS);
    slider_track[1] = (SDL_Rect){sb.x, sb.y + 24, sb.w, 6};
    draw_text(X + 14, y + 132, "変更すると再接続して適用します", font12, COL_FAINT, 0);
    y += 180;

    {
        /* テーマ切替は設定群の一番上に (サイドバーと同仕様) */
        char lbl[96];
        snprintf(lbl, sizeof lbl, "テーマ: %s", theme_pref_name());
        SDL_Rect tt = {X, y, CW, 36};
        ui_button(tt, IC_MONITOR, lbl, 0, ACT_THEME, 0);
        y += 38;
    }
    SDL_Rect t1 = {X, y, CW, 36};
    ui_toggle_row(t1, IC_MONITOR, "端末画面", ui_disp_on, ACT_TOG_DISP);
    y += 38;
    SDL_Rect t2 = {X, y, CW, 36};
    ui_toggle_row(t2, IC_ARROW_DOWN_UP, "スクロール反転", ui_scroll_invert, ACT_TOG_INV);
    y += 38;
    SDL_Rect t3 = {X, y, CW, 36};
    ui_toggle_row(t3, IC_SMARTPHONE, "adb転送", ui_adb_on, ACT_TOG_ADB);
    y += 38;
    SDL_Rect t4 = {X, y, CW, 36};
    ui_toggle_row(t4, IC_VOLUME, "音声 (端末は無音)", ui_audio_on, ACT_TOG_AUDIO);
    y += 38;
    SDL_Rect t5 = {X, y, CW, 36};
    ui_toggle_row(t5, IC_ROTATE_CW, "回転に合わせて最適化", ui_auto_orient, ACT_TOG_AUTOROT);
    y += 38;
    SDL_Rect t6 = {X, y, CW, 36};
    ui_toggle_row(t6, IC_SMARTPHONE, "端末の画面も回す", ui_rotate_device, ACT_TOG_ROTDEV);
    y += 38;
    {
        SDL_Rect t8 = {X, y, CW, 36};
        ui_button(t8, IC_REFRESH, upd_button_label(),
                  upd_state == UPD_AVAILABLE ? 2 : 0, ACT_UPDATE, 0);
        y += 38;
    }

    SDL_Rect cbtn = {X, H - 54, CW, 40};
    if (session_alive) ui_button(cbtn, IC_UNPLUG, "切断する", 3, ACT_DISCONNECT, 0);
    else ui_button(cbtn, IC_SMARTPHONE, "接続する", 2, ACT_CONNECT, 0);
    if (SDL_GetTicks() < ui_status_until && ui_status[0])
        draw_text(X + CW / 2, H - 78, ui_status, font12, COL_SUB, 1);
}

static void pill(int x, int y, const char *text, bool dot) {
    int w = text_w(text, font12) + 28 + (dot ? 12 : 0);
    SDL_Rect r = {x, y, w, 30};
    fill_pa(r, 15, P.surface, 200);
    stroke_pa(r, 15, P.glass_stroke, 36);
    int tx = x + 14;
    if (dot) { circle_pc(tx + 3, y + 15, 3, P.green); tx += 12; }
    draw_text_vcenter(tx, y + 15, text, font12, COL_TEXT, 0);
}

static SDL_Rect dev_pill_rect;
static void draw_floating(int W, int H) {
    char st[128];
    if (session_alive) {
        char batt[32];
        battery_str(find_device(g_cur_serial), batt, sizeof batt);
        if (batt[0])
            snprintf(st, sizeof st, "接続中 · %d fps · %.1f Mbps · %s", ui_fps, ui_mbps, batt);
        else
            snprintf(st, sizeof st, "接続中 · %d fps · %.1f Mbps", ui_fps, ui_mbps);
    }
    else snprintf(st, sizeof st, "切断");
    /* 左上ピル群 (背景を掴んでドラッグで移動できる。先にドラッグ領域を
       登録しておき、後から描くボタンがクリックで勝つようにする) */
    bool show_status = SDL_GetTicks() < ui_status_until && ui_status[0];
    add_hit((SDL_Rect){fb_pill_x, fb_pill_y, 280, show_status ? 76 : 34}, ACT_DRAG_PILL, 0);
    pill(fb_pill_x, fb_pill_y, st, session_alive);
    if (show_status) pill(fb_pill_x, fb_pill_y + 38, ui_status, false);

    /* 右上: モード切替ピル + デバイスピル (グループごとドラッグ可) */
    int trx = fb_tr_x >= 0 ? fb_tr_x : W - 16 - 128;
    fb_tr_eff_x = trx;
    const char *model = cur_model();
    int dw = text_w(model, font12) + 62;
    dev_pill_rect = (SDL_Rect){trx - 8 - dw, fb_tr_y, dw, 30};
    add_hit((SDL_Rect){dev_pill_rect.x, fb_tr_y, 128 + 8 + dw, 34}, ACT_DRAG_TR, 0);
    SDL_Rect mp = {trx, fb_tr_y, 128, 30};
    fill_pa(mp, 15, P.surface, 200);
    stroke_pa(mp, 15, P.glass_stroke, 36);
    static const int mic[4] = {IC_PANEL_LEFT, IC_MAXIMIZE, IC_GAUGE, IC_PANEL_RIGHT};
    for (int i = 0; i < 4; i++) {
        SDL_Rect b = {trx + 4 + i * 30, fb_tr_y + 2, 28, 26};
        if (i == ui_mode) fill_pa(b, 13, P.veil, ui_hover(b) ? 75 : 40);
        else if (ui_hover(b)) fill_pa(b, 13, P.veil, 40);
        draw_icon(mic[i], b.x + 14, b.y + 13, 14, i == ui_mode ? COL_TEXT : COL_SUB);
        add_hit(b, ACT_MODE, i);
    }
    fill_pa(dev_pill_rect, 15, P.surface, 200);
    if (ui_hover(dev_pill_rect)) fill_pa(dev_pill_rect, 15, P.veil, 30);
    stroke_pa(dev_pill_rect, 15, P.glass_stroke, 36);
    draw_icon(IC_SMARTPHONE, dev_pill_rect.x + 16, fb_tr_y + 15, 14, COL_TEXT);
    draw_text_vcenter(dev_pill_rect.x + 28, fb_tr_y + 15, model, font12, COL_TEXT, 0);
    draw_icon(IC_CHEVRON, dev_pill_rect.x + dw - 14, fb_tr_y + 15, 13, COL_SUB);
    add_hit(dev_pill_rect, ACT_CYCLE_DEV, 0); /* ピルを押すと次の端末へ即切替 */

    if (!session_alive) return; /* 接続先はステージ中央の端末一覧から選ぶ */
    /* フローティングツールバー (ドラッグで移動可、横/縦の切替可) */
    static const struct { int icon; int act; int style; } tb[] = {
        {IC_UNDO, ACT_BACK, 0}, {IC_HOME, ACT_HOME, 1}, {IC_POWER, ACT_POWER, 0},
        {IC_KEYBOARD, ACT_TEXT, 0}, {IC_ARROW_LEFT_RIGHT, ACT_ZENHAN, 0},
        {IC_MONITOR, ACT_TOG_DISP, 0},
        {IC_ARROW_DOWN_UP, ACT_TOG_INV, 0}, {IC_RECT_H, ACT_TOG_ORIENT, 0},
        {IC_ROTATE_CW, ACT_ROTATE, 0},
        {IC_UNPLUG, ACT_DISCONNECT, 2},
    };
    const int n = 10, bw = 46, gap = 4, div = 13;
    int blen = n * bw + (n - 1) * gap + 2 * div + 16;
    int tw = fb_vertical ? 60 : blen;
    int th = fb_vertical ? blen : 60;
    int tx0 = fb_bar_x >= 0 ? fb_bar_x : (fb_vertical ? W - 76 : W / 2 - tw / 2);
    int ty = fb_bar_y >= 0 ? fb_bar_y : (fb_vertical ? H / 2 - th / 2 : H - 76);
    SDL_Rect bar = {tx0, ty, tw, th};
    fb_bar_eff = bar;
    add_hit(bar, ACT_DRAG_BAR, 0);
    fill_pa(bar, 30, P.surface, 210);
    stroke_pa(bar, 30, P.glass_stroke, 36);
    int cx = tx0 + 8, cy = ty + 7;
    for (int i = 0; i < n; i++) {
        if (i == 3 || i == 9) {
            if (fb_vertical) {
                box_pa(tx0 + 17, cy + 2, tx0 + 43, cy + 2, P.veil, 40);
                cy += div;
            } else {
                box_pa(cx + 2, ty + 17, cx + 2, ty + 43, P.veil, 40);
                cx += div;
            }
        }
        SDL_Rect b = fb_vertical ? (SDL_Rect){tx0 + 7, cy, bw, bw}
                                 : (SDL_Rect){cx, ty + 7, bw, bw};
        int icon = tb[i].icon;
        SDL_Color fg = COL_TEXT;
        if (tb[i].act == ACT_TOG_DISP && !ui_disp_on) icon = IC_MONITOR_OFF;
        if (tb[i].act == ACT_TOG_ORIENT)
            /* バーの形そのものを描いたアイコンにする (矢印系と混同しない) */
            icon = fb_vertical ? IC_RECT_V : IC_RECT_H;
        bool hov = ui_hover(b);
        if (tb[i].style == 1) {
            fill_pc(b, 23, P.primary_bg);
            if (hov) fill_pa(b, 23, P.primary_fg, 45);  /* 反転ボタンは逆の色を薄く重ねて示す */
            fg = COL_DARK;
        } else if ((tb[i].act == ACT_TOG_INV && ui_scroll_invert) ||
                   (tb[i].act == ACT_ROTATE && ui_rotate != 0)) {
            fill_pa(b, 23, P.veil, hov ? 80 : 40);
        } else if (hov) {
            fill_pa(b, 23, P.veil, 45);          /* ホバー中だと分かる強調 */
        }
        if (tb[i].style == 2) fg = COL_RED;
        draw_icon(icon, b.x + bw / 2, b.y + bw / 2, 19, fg);
        add_hit(b, tb[i].act, 0);
        if (fb_vertical) cy += bw + gap; else cx += bw + gap;
    }
    const char *hint = "Ctrl+Tab：端末切替　Esc：戻る";
    int hw = text_w(hint, font12) + 20;
    SDL_Rect hr = {W - 16 - hw, H - 62, hw, 26};
    fill_pa(hr, 8, P.surface, 160);
    draw_text_vcenter(hr.x + 10, hr.y + 13, hint, font12, COL_SUB, 0);
}

/* 文字入力バー (ステージ下部に重ねる) */
static void draw_text_bar(void) {
    SDL_Rect bar = {g_stage.x + 12, g_stage.y + g_stage.h - 64, g_stage.w - 24, 52};
    fill_pa(bar, 12, P.surface, 245);
    stroke_pc(bar, 12, P.border_strong);
    if (ui_text_buf[0]) {
        if (ui_text_secret) {
            /* 伏字表示 (文字数分の ●) */
            char mask[160];
            int n = 0;
            for (const unsigned char *p = (const unsigned char *)ui_text_buf; *p && n < 48; p++)
                if ((*p & 0xC0) != 0x80) n++;
            int pos = 0;
            for (int i = 0; i < n && pos < (int)sizeof mask - 4; i++) {
                memcpy(mask + pos, "●", 3);
                pos += 3;
            }
            mask[pos] = 0;
            draw_text_vcenter(bar.x + 14, bar.y + 26, mask, font13, COL_TEXT, 0);
            if ((SDL_GetTicks() / 500) % 2 == 0) {
                int cx = bar.x + 14 + text_w(mask, font13) + 2;
                box_pa(cx, bar.y + 14, cx, bar.y + 38, P.text, 200);
            }
        } else {
            draw_text_vcenter(bar.x + 14, bar.y + 26, ui_text_buf, font13, COL_TEXT, 0);
            if ((SDL_GetTicks() / 500) % 2 == 0) {
                int cx = bar.x + 14 + text_w(ui_text_buf, font13) + 2;
                box_pa(cx, bar.y + 14, cx, bar.y + 38, P.text, 200);
            }
        }
    } else {
        draw_text_vcenter(bar.x + 14, bar.y + 26,
                          ui_text_secret ? "パスワードを入力 (Enterで送信)" : "テキストを入力 (Enterで送信)",
                          font13, COL_FAINT, 0);
    }
    SDL_Rect send = {bar.x + bar.w - 88, bar.y + 8, 36, 36};
    fill_pc(send, 8, P.raised);
    if (ui_hover(send)) fill_pa(send, 8, P.veil, 30);
    draw_icon(IC_SEND, send.x + 18, send.y + 18, 16, COL_TEXT);
    add_hit(send, ACT_TEXT_SEND, 0);
    SDL_Rect close = {bar.x + bar.w - 44, bar.y + 8, 36, 36};
    if (ui_hover(close)) fill_pa(close, 8, P.veil, 28);
    draw_icon(IC_X, close.x + 18, close.y + 18, 16, COL_SUB);
    add_hit(close, ACT_TEXT_CLOSE, 0);
}

static bool adm_open; /* 管理者パネル表示中 (実体は管理者パネル節) */
static void draw_admin_overlay(int W, int H);

static void draw_device_list(void); /* 未接続時の端末一覧 (後方で定義) */
/* 端末側の回転でストリームの縦横が入れ替わったら、ステージの縦横も
   入れ替えて表示スケールが落ちないようにする (最大化/全画面時は触らない) */
static void auto_orient_resize(int W, int H) {
    if (!ui_auto_orient) return;
    if (!g_win) return;
    Uint32 flags = SDL_GetWindowFlags(g_win);
    if (flags & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN_DESKTOP)) return;
    int chrome = (ui_mode == MODE_A || ui_mode == MODE_AR) ? 252 : (ui_mode == MODE_C ? 300 : 0);
    int nw = H + chrome, nh = W - chrome;
    if (nw < 480) nw = 480;
    if (nh < 360) nh = 360;
    SDL_Rect ub;
    if (SDL_GetDisplayUsableBounds(0, &ub) == 0) {
        if (nw > ub.w) nw = ub.w;
        if (nh > ub.h) nh = ub.h;
    }
    if (nw == W && nh == H) return;
    SDL_SetWindowSize(g_win, nw, nh);
    SDL_SetWindowPosition(g_win, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
}

static void render_frame(int W, int H) {
    nhits = 0;
    SDL_GetMouseState(&ui_mouse_x, &ui_mouse_y);
    frame_begin(W, H);
    SDL_SetRenderDrawColor(renderer, P.bg.r, P.bg.g, P.bg.b, 255);
    SDL_RenderClear(renderer);

    /* 最新フレームをテクスチャへ */
    SDL_LockMutex(frame_mu);
    if (pending_frame->data[0]) {
        /* タッチ座標空間は常に最新フレームの寸法に追随させる。
           テクスチャ作成時だけにすると、切替前のセッションと同じ
           解像度の端末へ切り替えた/再接続したときに video_w が
           session_stop2 で 0 に戻されたまま復元されず、映像は
           流れるのにタッチだけ永久に効かなくなる */
        video_w = pending_frame->width;
        video_h = pending_frame->height;
        if (!video_texture || pending_frame->width != tex_w || pending_frame->height != tex_h) {
            int pw = pending_frame->width, ph = pending_frame->height;
            /* 端末側で回転した (縦横が入れ替わった) らウィンドウも合わせる */
            if (tex_w > 0 && (tex_w > tex_h) != (pw > ph))
                auto_orient_resize(W, H);
            tex_w = pw; tex_h = ph;
            video_w = pw; video_h = ph; /* タッチ座標空間も新しい寸法に追随 */
            if (video_texture) SDL_DestroyTexture(video_texture);
            video_texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_IYUV,
                                              SDL_TEXTUREACCESS_STREAMING,
                                              pw, ph);
            if (video_texture) SDL_SetTextureScaleMode(video_texture, SDL_ScaleModeBest);
        }
        if (video_texture)
            SDL_UpdateYUVTexture(video_texture, NULL,
                                 pending_frame->data[0], pending_frame->linesize[0],
                                 pending_frame->data[1], pending_frame->linesize[1],
                                 pending_frame->data[2], pending_frame->linesize[2]);
        av_frame_unref(pending_frame);
    }
    SDL_UnlockMutex(frame_mu);

    /* ステージと映像のフィット矩形 */
    if (ui_mode == MODE_A) g_stage = (SDL_Rect){252, 0, W - 252, H};
    else if (ui_mode == MODE_AR) g_stage = (SDL_Rect){0, 0, W - 252, H};
    else if (ui_mode == MODE_C) g_stage = (SDL_Rect){0, 0, W - 300, H};
    else g_stage = (SDL_Rect){0, 0, W, H};
    if (video_w > 0) { last_vw = video_w; last_vh = video_h; }
    int vw = video_w > 0 ? video_w : (last_vw > 0 ? last_vw : 576);
    int vh = video_h > 0 ? video_h : (last_vh > 0 ? last_vh : 1280);
    if (ui_rotate % 2 == 1) { int t = vw; vw = vh; vh = t; } /* 表示回転で見かけの縦横が入れ替わる */
    int pad = ui_mode == MODE_B ? 12 : 20;
    int aw = g_stage.w - pad * 2, ah = g_stage.h - pad * 2;
    double scale = aw / (double)vw < ah / (double)vh ? aw / (double)vw : ah / (double)vh;
    g_fit.w = (int)(vw * scale); g_fit.h = (int)(vh * scale);
    g_fit.x = g_stage.x + (g_stage.w - g_fit.w) / 2;
    g_fit.y = g_stage.y + (g_stage.h - g_fit.h) / 2;
    /* 映像のレターボックスだけは黒 (テーマ共通)。未接続時はステージも
       テーマ背景のままにする (ライト外観で真っ黒になるのを防ぐ) */
    if (session_alive || ui_switching) {
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderFillRect(renderer, &g_stage);
    }
    if (video_texture && (session_alive || ui_switching)) {
        if (ui_rotate == 0) {
            SDL_RenderCopy(renderer, video_texture, NULL, &g_fit);
        } else if (ui_rotate == 2) {
            SDL_RenderCopyEx(renderer, video_texture, NULL, &g_fit, 180.0, NULL, SDL_FLIP_NONE);
        } else {
            /* 90/270°: 回転前の矩形 (縦横を戻した形) を中心に置いて回す */
            SDL_Rect dst = {g_fit.x + (g_fit.w - g_fit.h) / 2, g_fit.y + (g_fit.h - g_fit.w) / 2,
                            g_fit.h, g_fit.w};
            SDL_RenderCopyEx(renderer, video_texture, NULL, &dst, ui_rotate * 90.0, NULL, SDL_FLIP_NONE);
        }
        if (ui_switching) {
            /* 切替中は前の端末の最終フレームを薄暗く残す */
            boxRGBA(renderer, g_fit.x, g_fit.y, g_fit.x + g_fit.w, g_fit.y + g_fit.h, 0, 0, 0, 150);
            draw_text(g_fit.x + g_fit.w / 2, g_fit.y + g_fit.h / 2 - 10, "切り替え中…", font15, COL_TEXT, 1);
        }
    } else if (session_alive || ui_switching || ui_connected) {
        draw_placeholder();
    } else {
        draw_device_list();
    }

    if (ui_mode == MODE_A || ui_mode == MODE_AR) draw_sidebar(W, H);
    else if (ui_mode == MODE_C) draw_console(W, H);
    else draw_floating(W, H);

    if (ui_dropdown) {
        if (ui_mode == MODE_B) draw_dropdown(dev_pill_rect.x + dev_pill_rect.w - 248, dev_pill_rect.y + 38);
        else if (ui_mode == MODE_C) draw_dropdown(W - 300 + 16, 62);
    }
    if (ui_text_open) draw_text_bar();
    if (adm_open) draw_admin_overlay(W, H);
    frame_present();
}

/* ---------- アクションとイベント ---------- */
static bool start_session_ui(const char *serial) {
    /* 実接続はワーカースレッドで。自動消灯などの後処理は session_poll() で */
    request_session(serial);
    drag_br = g_bitrate;
    drag_ms = g_maxsize;
    return true;
}

/* 制御チャネル異常時の後処理: 1回だけ自動で再接続し、それでも
   駄目なら明示的に切断する (adb の後片付けもワーカー側で行う)。
   「映像だけ流れて操作できない」状態を放置しないためのもの */
static int ctrl_retry_count = 0;
static bool ctrl_probe_pending = false;
static Uint32 ctrl_probe_at = 0;
static bool ctrl_verify_pending = false;
static Uint32 ctrl_verify_deadline = 0;
static bool disc_error_status = false; /* 異常切断時は「切断しました」で上書きしない */

static void on_ctrl_broken(const char *reason) {
    ctrl_probe_pending = false;
    ctrl_verify_pending = false;
    /* 中継から拒否理由 (権限不足・使用中など) が届いている場合は、
       自動再接続しても結果は変わらない。理由をそのまま表示して
       正式に切断し、理由表示で終える */
    if (sess_fail_has_reason) {
        ctrl_retry_count = 0;
        disc_error_status = true;
        request_session(NULL);
        set_status(sess_fail_reason);
        return;
    }
    char msg[256];
    if (ctrl_retry_count < 1 && g_cur_serial[0]) {
        ctrl_retry_count++;
        request_session(g_cur_serial);
        snprintf(msg, sizeof msg, "%s。自動で再接続します", reason);
        set_status(msg);
    } else {
        ctrl_retry_count = 0;
        disc_error_status = true;
        request_session(NULL);
        snprintf(msg, sizeof msg, "%s。再接続できませんでした", reason);
        set_status(msg);
    }
}

/* ワーカーの完了を UI 側で拾って後処理する (毎フレーム呼ぶ)。
   自動消灯は2回送る。scrcpy サーバーは起動時に画面を点けることがあり、
   画質変更でサーバーが再起動した場合は1回目の OFF が先行して負けるため */
static void session_poll(void) {
    if (sess_done) {
        sess_done = false;
        if (sess_done_disc) {
            ui_connected = false;
            ctrl_probe_pending = false;
            ctrl_verify_pending = false;
            if (disc_error_status) disc_error_status = false;
            else set_status("切断しました");
        } else if (sess_done_ok) {
            ui_connected = true;
            disc_error_status = false;
            g_connected_since = SDL_GetTicks();
            disp_off_at = SDL_GetTicks() + 800;
            disp_off2_at = SDL_GetTicks() + 3000;
            auto_off_pending = true;
            set_status("接続しました");
            /* 制御チャネルの疎通確認 (ACK プローブ) を予約する */
            ctrl_probe_at = SDL_GetTicks() + 1200;
            ctrl_probe_pending = true;
            ctrl_verify_pending = false;
        } else {
            ctrl_probe_pending = false;
            ctrl_verify_pending = false;
            /* 中継の拒否理由があれば汎用文言よりそちらを優先する */
            if (sess_fail_has_reason) set_status(sess_fail_reason);
            else set_status("接続に失敗しました");
        }
        return;
    }
    /* 接続直後の制御プローブ: 共有済みテキストか PC のクリップボードを
       sequence 付きで送り、サーバーからの ACK で疎通を確認する。
       送るテキストが無いときはプローブを省略する (この場合は制御接続の
       切断検出だけが安全網になる)。ACK が制限時間内に返らなければ、
       制御バイトが虚空に吸われている (映像だけ来て操作できない) 状態
       とみなして on_ctrl_broken で立て直す */
    if (ctrl_probe_pending && session_alive && !ui_switching &&
        (int32_t)(SDL_GetTicks() - ctrl_probe_at) >= 0) {
        ctrl_probe_pending = false;
        const char *t = last_shared_clip;
        char *pc = NULL;
        if (!t && SDL_HasClipboardText()) {
            pc = SDL_GetClipboardText();
            if (pc && !pc[0]) { SDL_free(pc); pc = NULL; }
            if (pc) t = pc;
        }
        if (t) {
            send_set_clipboard_seq(t, false, CTRL_PROBE_SEQ);
            ctrl_verify_deadline = SDL_GetTicks() + 6000;
            ctrl_verify_pending = true;
        } else {
            ctrl_retry_count = 0;
        }
        if (pc) SDL_free(pc);
    }
    if (ctrl_verify_pending && session_alive && !ui_switching) {
        if (ctrl_ack_ok) {
            ctrl_verify_pending = false;
            ctrl_retry_count = 0;
        } else if ((int32_t)(SDL_GetTicks() - ctrl_verify_deadline) >= 0) {
            on_ctrl_broken("操作接続が応答しません");
            return;
        }
    }
    /* 制御接続の予期しない切断 (中継の拒否・ブリッジ側の不整合など)。
       映像が流れていても操作できないので、セッションごと立て直す */
    if (ctrl_dead && session_alive && !ui_switching && !sess_pending) {
        ctrl_dead = false;
        on_ctrl_broken("操作接続が切れました");
        return;
    }
    /* 予期しない切断の検出: 確立済みなのに映像スレッドが終わっていたら、
       直前の「接続しました」表示が残って「接続中なのに一覧が出ている」
       ような矛盾した見た目にならないよう、その場で知らせる。
       あわせてワーカー経由で正式に切断し、adb 転送とマージプロキシも
       止める (切断したのに adb だけ残る状態を作らない) */
    if (ui_connected && !session_alive && !ui_switching && !sess_pending) {
        ui_connected = false;
        disc_error_status = true;
        request_session(NULL);
        /* 中継の拒否理由 (権限不足・使用中など) があれば、汎用文言ではなく
           その理由をそのまま出す */
        if (sess_fail_has_reason) set_status(sess_fail_reason);
        else set_status("端末との接続が切れました");
    }
}

static void adm_open_panel(void); /* 管理者パネル (後方で定義) */
static void adm_handle_action(int action, int arg);

/* ロック解除シーケンスの後半: 画面が起きた頃に下から上へスワイプして
   パスワード入力欄を出し、伏字の入力バーを開く。
   Android 12 以降、ロック解除画面は secure フラグで映像に映らない
   (真っ黒になる) が、タッチとキー入力は通常通り届く。 */
static void unlock_step(void) {
    if (unlock_stage != 1) return;
    if ((int32_t)(SDL_GetTicks() - unlock_at) < 0) return;
    unlock_stage = 0;
    if (!session_alive || video_w <= 0 || video_h <= 0) return;
    int cx = video_w / 2;
    int y1 = video_h * 85 / 100, y2 = video_h * 35 / 100;
    send_touch(0, cx, y1, 1);
    for (int i = 1; i <= 4; i++)
        send_touch(2, cx, y1 + (y2 - y1) * i / 5, 1);
    send_touch(1, cx, y2, 1);
    ui_text_secret = true;
    ui_text_open = true;
    SDL_StartTextInput();
    set_status("パスワードを入力して Enter (画面は真っ黒でも入力は届いています)");
}

static void do_action(int action, int arg);

/* 使える端末を順に切り替える (dir=+1 次 / -1 前) */
static void cycle_device(int dir) {
    if (g_num_devices == 0) { set_status("端末がありません"); return; }
    int cur = -1;
    for (int i = 0; i < g_num_devices; i++)
        if (strcmp(g_devices[i].serial, g_cur_serial) == 0) cur = i;
    for (int step = 1; step <= g_num_devices; step++) {
        int idx = ((cur + dir * step) % g_num_devices + g_num_devices) % g_num_devices;
        if (strcmp(g_devices[idx].state, "device") != 0) continue;
        if (idx == cur && session_alive) { set_status("他の端末がありません"); return; }
        do_action(ACT_DEVICE, idx);
        return;
    }
    set_status("接続できる端末がありません");
}

/* 端末回転をブリッジへ依頼するワーカー。中継へ cmd 接続を張り、
   "SESSION <token> <serial> cmd" + "ROTATE" を送ると、ブリッジが
   家の PC のローカル adb で回転を実行し、"OK <n>" が返ってくる
   (直接モードでは bridge へ "ROTATE <serial>" を直接送る)。
   クライアント側の adb は一切使わない (adb転送 OFF でも動く)。 */
static int rotate_cmd_thread(void *ud) {
    (void)ud;
    int result = -1;
    const char *peer = g_direct ? "ブリッジ" : "中継";
    snprintf(rot_err, sizeof rot_err, "%sへ接続できませんでした", peer);
    /* relay 経由: cmd 接続で "ROTATE" を送る (中継が "ROTATE <serial>" に変換)。
       直接モード: 認証のあと bridge へ "ROTATE <serial>" を直接送る。
       応答形式 ("OK <n>" / "ERR <理由>") はどちらも同じ */
    sock_t s;
    char line[512];
    bool sent = false;
    if (g_direct) {
        s = direct_connect();
        if (s != SOCK_INVALID) {
            set_recv_timeout(s, 8);
            snprintf(line, sizeof line, "ROTATE %s\n", rot_serial);
            sent = send_all(s, line, strlen(line));
        }
    } else {
        s = tcp_connect(g_host, g_tcp_port);
        if (s != SOCK_INVALID) {
            set_recv_timeout(s, 8);
            snprintf(line, sizeof line, "SESSION %s %s cmd\n", g_token, rot_serial);
            sent = send_all(s, line, strlen(line)) && send_all(s, "ROTATE\n", 7);
        }
    }
    if (s != SOCK_INVALID) {
        snprintf(rot_err, sizeof rot_err, "%sから応答がありませんでした", peer);
        if (sent) {
            char resp[256];
            size_t n = 0;
            while (n < sizeof resp - 1) {
                char ch;
                int r = recv(s, &ch, 1, 0);
                if (r <= 0) break;
                if (ch == '\n') break;
                resp[n++] = ch;
            }
            resp[n] = 0;
            int v;
            if (sscanf(resp, "OK %d", &v) == 1 && v >= 0 && v <= 3) result = v;
            else if (strncmp(resp, "ERR", 3) == 0 && resp[3]) {
                /* ブリッジ/中継の拒否理由をそのまま拾う */
                snprintf(rot_err, sizeof rot_err, "%s", resp + 3 + (resp[3] == ' ' ? 1 : 0));
            } else if (n > 0) {
                snprintf(rot_err, sizeof rot_err, "%sの応答が不正です (%s)", peer, resp);
            }
        }
        CLOSESOCK(s);
    }
    rot_result = result;
    rot_busy = false;
    return 0;
}

static void request_device_rotate(void) {
    if (rot_busy) return;
    snprintf(rot_serial, sizeof rot_serial, "%s", g_cur_serial);
    rot_result = -2;
    rot_err[0] = 0;
    rot_busy = true;
    SDL_Thread *th = SDL_CreateThread(rotate_cmd_thread, "rotate", NULL);
    if (th) SDL_DetachThread(th);
    else { rot_busy = false; rot_result = -1; snprintf(rot_err, sizeof rot_err, "依頼スレッドを開始できませんでした"); }
}

/* 回転依頼の結果を UI スレッドで拾う (毎フレーム呼ぶ)。
   ボタンを押した時点で表示回転は先に進めてある (即時反応)。
   成功したら、端末自体が回ったので表示回転は 0 に戻す (端末の回転は
   ストリームの絵そのものに反映される。寸法の入替はテクスチャ再生成が
   検知して追随する)。user_rotation が 2 のように絵が逆さになる場合も、
   端末の表示どおり (エミュレータと同じ) が正しい。
   失敗したら、先に進めた表示回転をそのまま使い (表示だけ回転)、
   理由をステータスに出す。 */
static void rotate_poll(void) {
    if (rot_busy || rot_result == -2) return;
    int r = rot_result;
    rot_result = -2;
    if (r >= 0) {
        ui_rotate = 0;
        set_status("端末の画面を回転しました");
    } else {
        char rs[256];
        if (rot_err[0])
            snprintf(rs, sizeof rs, "端末の回転に失敗 (%s) のため表示だけを回転しました", rot_err);
        else
            snprintf(rs, sizeof rs, "端末の回転に失敗したため表示だけを回転しました");
        set_status(rs);
    }
}

/* ---------- アップデート確認・適用 (GitHub Releases) ----------
 * 起動時に1回だけ自動で確認し、新しいバージョンがあれば知らせる。
 * ダウンロードと適用はユーザーが設定の「アップデート」ボタンを
 * 押したときだけ行う (勝手に再起動しない)。 */
static void save_theme_pref(void); /* ini 節で定義 */

static char upd_tag[64] = "";    /* 利用可能な新しいバージョン (tag) */
static char upd_url[1200] = "";  /* そのアセットの URL */
static char upd_pkg[1400] = "";  /* ダウンロード済みファイル */
static char upd_msg[256] = "";   /* 失敗理由など */
static bool upd_notified = false;

static int upd_check_thread(void *ud) {
    (void)ud;
    char tag[64], url[1200], err[256];
    if (ar_fetch_latest(ar_detect_channel(), tag, sizeof tag, url, sizeof url,
                        err, sizeof err)) {
        if (ar_version_cmp(tag, APP_VERSION) > 0) {
            snprintf(upd_tag, sizeof upd_tag, "%s", tag);
            snprintf(upd_url, sizeof upd_url, "%s", url);
            upd_state = UPD_AVAILABLE;
        } else {
            upd_state = UPD_LATEST;
        }
    } else {
        snprintf(upd_msg, sizeof upd_msg, "%s", err);
        upd_state = UPD_ERROR;
    }
    return 0;
}
static void upd_start_check(void) {
    if (upd_state == UPD_CHECKING || upd_state == UPD_DOWNLOADING ||
        upd_state == UPD_APPLYING)
        return;
    upd_state = UPD_CHECKING;
    upd_notified = false;
    SDL_Thread *th = SDL_CreateThread(upd_check_thread, "updchk", NULL);
    if (th) SDL_DetachThread(th);
    else {
        snprintf(upd_msg, sizeof upd_msg, "確認スレッドを開始できません");
        upd_state = UPD_ERROR;
    }
}
static int upd_dl_thread(void *ud) {
    (void)ud;
    char tmp[1200], err[256];
    ar_temp_dir(tmp, sizeof tmp);
    ar_join(upd_pkg, sizeof upd_pkg, tmp, ar_asset_name(ar_detect_channel()));
    if (!ar_download(upd_url, upd_pkg, err, sizeof err)) {
        snprintf(upd_msg, sizeof upd_msg, "%s", err);
        upd_state = UPD_ERROR;
        return 0;
    }
    upd_state = UPD_APPLYING; /* 適用は UI スレッド (update_poll) で行う */
    return 0;
}
static void upd_start_download(void) {
    if (upd_state != UPD_AVAILABLE) return;
    upd_state = UPD_DOWNLOADING;
    set_status("アップデートをダウンロードしています…");
    SDL_Thread *th = SDL_CreateThread(upd_dl_thread, "upddl", NULL);
    if (th) SDL_DetachThread(th);
    else {
        snprintf(upd_msg, sizeof upd_msg, "ダウンロードを開始できません");
        upd_state = UPD_ERROR;
    }
}
/* 毎フレーム呼ばれる。通知と、ダウンロード完了後の適用・終了を行う */
static void update_poll(void) {
    if (upd_state == UPD_AVAILABLE && !upd_notified) {
        upd_notified = true;
        char m[160];
        snprintf(m, sizeof m, "新しいバージョン %s があります (設定の「アップデート」から更新できます)", upd_tag);
        set_status(m);
    }
    if (upd_state == UPD_APPLYING) {
        char err[256];
        if (ar_apply_update(upd_pkg, ar_detect_channel(), err, sizeof err)) {
            app_running = false; /* 置き換え/インストーラーは終了後に走る */
        } else {
            snprintf(upd_msg, sizeof upd_msg, "%s", err);
            upd_state = UPD_ERROR;
            set_status("アップデートの適用に失敗しました");
        }
    }
}
static const char *upd_button_label(void) {
    static char buf[128];
    switch (upd_state) {
        case UPD_CHECKING: return "アップデート確認中…";
        case UPD_AVAILABLE:
            snprintf(buf, sizeof buf, "更新があります (%s)", upd_tag);
            return buf;
        case UPD_DOWNLOADING: return "ダウンロード中…";
        case UPD_APPLYING: return "更新を適用しています…";
        case UPD_LATEST:
            snprintf(buf, sizeof buf, "最新版です (v%s)", APP_VERSION);
            return buf;
        case UPD_ERROR: return "アップデート確認 (再試行)";
        default: return "アップデート確認";
    }
}

static void do_action(int action, int arg) {
    switch (action) {
        case ACT_CYCLE_DEV: cycle_device(1); break;
        case ACT_THEME: {
            g_theme_pref = (g_theme_pref + 1) % 3;
            theme_refresh();
            save_theme_pref();
            char m[96];
            snprintf(m, sizeof m, "テーマ: %s%s", theme_pref_name(),
                     g_theme_pref == 0 ? (g_os_dark ? " (ダーク)" : " (ライト)") : "");
            set_status(m);
            break;
        }
        case ACT_UPDATE:
            if (upd_state == UPD_AVAILABLE) upd_start_download();
            else upd_start_check();
            break;
        case ACT_ROTATE: {
            if (ui_rotate_device && session_alive && g_cur_serial[0]) {
                /* 端末自体を回す。実行は家の PC のブリッジ側 (中継の
                   cmd 接続経由) なので、クライアント側の adb や
                   adb転送トグルの状態には依存しない。
                   押した瞬間に表示回転を先に進めて即座に反応させ、
                   結果は rotate_poll() で拾って補正する (成功したら
                   端末の回転が正になるので表示回転は 0 に戻る)。
                   「押しても無反応」を絶対に作らないための設計 */
                if (rot_busy) {
                    set_status("端末の画面を回転しています…");
                } else {
                    ui_rotate = (ui_rotate + 1) % 4;
                    request_device_rotate();
                    set_status("端末の画面を回転しています…");
                }
            } else {
                /* 表示だけ回転 (未接続時・設定 OFF 時) */
                ui_rotate = (ui_rotate + 1) % 4;
                char rs[80];
                snprintf(rs, sizeof rs, "画面を %d° 回転しました", ui_rotate * 90);
                set_status(rs);
            }
            break;
        }
        case ACT_TOG_AUTOROT: ui_auto_orient = !ui_auto_orient; break;
        case ACT_TOG_ROTDEV: ui_rotate_device = !ui_rotate_device; break;
        case ACT_DISCONNECT:
            ctrl_retry_count = 0;
            request_session(NULL);
            break;
        case ACT_CONNECT: {
            ctrl_retry_count = 0;
            const char *s = g_cur_serial;
            if (!s[0]) {
                for (int i = 0; i < g_num_devices; i++)
                    if (strcmp(g_devices[i].state, "device") == 0) { s = g_devices[i].serial; break; }
            }
            start_session_ui(s);
            break;
        }
        case ACT_DEVICE:
            ui_dropdown = false;
            ui_sel_dev = arg;
            ctrl_retry_count = 0;
            if (strcmp(g_devices[arg].serial, g_cur_serial) != 0 || !session_alive)
                start_session_ui(g_devices[arg].serial);
            break;
        case ACT_REFRESH:
            if (fetch_devices(g_host, g_https_port, g_token)) set_status("端末一覧を更新しました");
            else set_status("端末一覧の取得に失敗");
            break;
        case ACT_BACK: send_back(); break;
        case ACT_HOME: send_key_tap(3); break;
        case ACT_POWER: send_key_tap(26); break;
        case ACT_ZENHAN: do_zenhan(); break;
        case ACT_TEXT:
            ui_text_secret = false;
            ui_text_open = true;
            SDL_StartTextInput();
            break;
        case ACT_UNLOCK:
            if (!session_alive) { set_status("接続していません"); break; }
            /* BACK_OR_SCREEN_ON: 画面が消えていれば点ける、点いていれば戻る
               (ロック画面では無害)。少し待ってからスワイプする */
            auto_off_pending = false;
            disp_off_at = disp_off2_at = 0;
            ui_disp_on = true;
            send_back();
            unlock_stage = 1;
            unlock_at = SDL_GetTicks() + 600;
            set_status("ロック解除: 画面を起こしています");
            break;
        case ACT_TEXT_SEND:
            if (ui_text_secret) {
                if (ui_text_buf[0]) {
                    send_text(ui_text_buf);
                    send_key_tap(66);  /* Enter */
                    set_status("パスワードを送信しました");
                }
                ui_text_buf[0] = 0;
                ui_text_secret = false;
                ui_text_open = false;
                SDL_StopTextInput();
            } else {
                send_text(ui_text_buf);
                ui_text_buf[0] = 0;
                set_status("テキストを送信しました");
            }
            break;
        case ACT_TEXT_CLOSE:
            ui_text_open = false;
            ui_text_secret = false;
            ui_text_buf[0] = 0;
            SDL_StopTextInput();
            break;
        case ACT_TOG_DISP:
            auto_off_pending = false;
            disp_off_at = disp_off2_at = 0;
            ui_disp_on = !ui_disp_on;
            send_display_power(ui_disp_on);
            break;
        case ACT_TOG_INV:
            ui_scroll_invert = !ui_scroll_invert;
            break;
        case ACT_TOG_ADB:
            ui_adb_on = !ui_adb_on;
            if (ui_adb_on) {
                if (session_alive) adb_start();
            } else {
                adb_stop();
            }
            break;
        case ACT_TOG_AUDIO:
            ui_audio_on = !ui_audio_on;
            /* 音声の有無はサーバー起動条件なので、接続中は再接続して反映する */
            if (session_alive) start_session_ui(g_cur_serial);
            break;
        case ACT_MODE: ui_mode = arg; break;
        case ACT_TOG_ORIENT: fb_vertical = !fb_vertical; break;
        case ACT_DEV_MENU: ui_dropdown = !ui_dropdown; break;
        case ACT_QUIT: app_running = false; break;
        case ACT_ADMIN: if (g_admin_flag) adm_open_panel(); break;
        default: break;
    }
}

static void apply_slider(int which, int mx) {
    SDL_Rect t = slider_track[which];
    double frac = t.w > 0 ? (mx - t.x) / (double)t.w : 0;
    if (frac < 0) frac = 0;
    if (frac > 1) frac = 1;
    if (which == 0) {
        int mbps = 2 + (int)(frac * 22 + 0.5);
        drag_br = mbps * 1000000;
        if (drag_br != g_bitrate) slider_dirty = true;
    } else {
        int ms = 720 + (int)(frac * 1200 / 60 + 0.5) * 60;
        if (ms > 1920) ms = 1920;
        drag_ms = ms;
        if (drag_ms != g_maxsize) slider_dirty = true;
    }
}

static bool map_to_video(int mx, int my, int *vx, int *vy) {
    if (video_w <= 0 || g_fit.w <= 0) return false;
    double u = (mx - g_fit.x) / (double)g_fit.w;  /* 表示空間 (0..1) */
    double v = (my - g_fit.y) / (double)g_fit.h;
    double tu = u, tv = v;
    switch (ui_rotate) {  /* 表示回転の逆変換で端末座標へ */
        case 1: tu = v;     tv = 1 - u; break;  /* 90°時計回り */
        case 2: tu = 1 - u; tv = 1 - v; break;  /* 180° */
        case 3: tu = 1 - v; tv = u;     break;  /* 270°時計回り */
        default: break;
    }
    int x = (int)(tu * video_w), y = (int)(tv * video_h);
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= video_w) x = video_w - 1;
    if (y >= video_h) y = video_h - 1;
    *vx = x; *vy = y;
    return true;
}

static void utf8_pop(char *buf) {
    size_t len = strlen(buf);
    if (len == 0) return;
    len--;
    while (len > 0 && (buf[len] & 0xC0) == 0x80) len--;
    buf[len] = 0;
}

static TTF_Font *open_font_any(int size) {
    const char *env = getenv("AR_FONT");
    const char *paths[] = {
        env,
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "C:\\Windows\\Fonts\\YuGothM.ttc",
        "C:\\Windows\\Fonts\\meiryo.ttc",
        "/System/Library/Fonts/Helvetica.ttc",
        NULL,
    };
    for (int i = 0; i < (int)(sizeof paths / sizeof paths[0]); i++) {
        if (!paths[i] || !paths[i][0]) continue;
        TTF_Font *f = TTF_OpenFont(paths[i], size);
        if (f) return f;
    }
    return NULL;
}

/* ---------- 管理者パネル (オーバーレイ) ---------- */
static int utf8_count(const char *s); /* ログイン画面側で定義 */
static bool adm_open = false;
static char adm_users[32][64];
static int adm_nusers = 0;
typedef struct { char device[80]; char owner[64]; char grant[64]; } AdmLock;
static AdmLock adm_locks[16];
static int adm_nlocks = 0;
static char adm_msg[256] = "";
static bool adm_msg_err = false;
static char adm_new_user[64] = "";
static char adm_new_pass[128] = "";
static int adm_focus = 0; /* 0=新規ユーザー名 1=新規パスワード */
static char adm_confirm[64] = "";
static Uint32 adm_confirm_until = 0;
static char adm_tname[16][64]; /* ロックごとの移譲先 (ユーザー名) */
static int adm_dd_lock = -1;    /* 移譲先ドロップダウンを開いているロック (-1=閉) */
static SDL_Rect adm_dd_anchor;  /* 開いているドロップダウンの対象フィールド */

enum { ADM_NONE, ADM_CLOSE, ADM_DEL, ADM_CREATE, ADM_FIELD, ADM_KICK, ADM_TDROP, ADM_TPICK, ADM_TRANSFER, ADM_REFRESH };
typedef struct { SDL_Rect r; int action; int arg; } AdmHit;
static AdmHit adm_hits[128];
static int adm_nhits = 0;
static void adm_add_hit(SDL_Rect r, int action, int arg) {
    if (adm_nhits < (int)(sizeof adm_hits / sizeof adm_hits[0])) {
        adm_hits[adm_nhits].r = r; adm_hits[adm_nhits].action = action; adm_hits[adm_nhits].arg = arg; adm_nhits++;
    }
}
static void adm_set_msg(const char *s, bool err) {
    snprintf(adm_msg, sizeof adm_msg, "%s", s);
    adm_msg_err = err;
}
static bool json_get_str(const char *p, const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *k = strstr(p, pat);
    if (!k) return false;
    const char *c = strchr(k + strlen(pat), ':');
    if (!c) return false;
    const char *q1 = strchr(c, '"');
    if (!q1) return false;
    const char *q2 = strchr(q1 + 1, '"');
    if (!q2) return false;
    size_t n = (size_t)(q2 - q1 - 1);
    if (n >= cap) n = cap - 1;
    memcpy(out, q1 + 1, n);
    out[n] = 0;
    return true;
}
static void adm_refresh(void) {
    struct strbuf sb = {0};
    adm_nusers = 0;
    if (api_req(g_host, g_https_port, g_token, "/admin/users", NULL, &sb) && sb.data) {
        const char *p = strstr(sb.data, "\"users\"");
        const char *lb = p ? strchr(p, '[') : NULL;
        const char *rb = lb ? strchr(lb, ']') : NULL;
        if (lb && rb) {
            const char *q = lb;
            while (adm_nusers < 32) {
                const char *q1 = strchr(q, '"');
                if (!q1 || q1 > rb) break;
                const char *q2 = strchr(q1 + 1, '"');
                if (!q2 || q2 > rb) break;
                size_t n = (size_t)(q2 - q1 - 1);
                if (n > 63) n = 63;
                memcpy(adm_users[adm_nusers], q1 + 1, n);
                adm_users[adm_nusers][n] = 0;
                adm_nusers++;
                q = q2 + 1;
            }
        }
    }
    free(sb.data);
    struct strbuf sb2 = {0};
    adm_nlocks = 0;
    if (api_req(g_host, g_https_port, g_token, "/session", NULL, &sb2) && sb2.data) {
        const char *p = strstr(sb2.data, "\"locks\"");
        if (p) {
            const char *q = p;
            while (adm_nlocks < 16) {
                const char *ob = strchr(q, '{');
                if (!ob) break;
                const char *oe = strchr(ob, '}');
                if (!oe) break;
                char chunk[512];
                size_t n = (size_t)(oe - ob + 1);
                if (n > sizeof chunk - 1) n = sizeof chunk - 1;
                memcpy(chunk, ob, n);
                chunk[n] = 0;
                AdmLock *L = &adm_locks[adm_nlocks];
                L->device[0] = L->owner[0] = L->grant[0] = 0;
                if (json_get_str(chunk, "device", L->device, sizeof L->device) && L->device[0]) {
                    json_get_str(chunk, "owner", L->owner, sizeof L->owner);
                    json_get_str(chunk, "grant", L->grant, sizeof L->grant);
                    adm_nlocks++;
                }
                q = oe + 1;
            }
        }
    }
    free(sb2.data);
    /* 移譲先の検証: 空 / 所有者本人 / 存在しないユーザーなら先頭候補に直す */
    for (int i = 0; i < adm_nlocks; i++) {
        const char *owner = adm_locks[i].owner;
        bool ok = adm_tname[i][0] && strcmp(adm_tname[i], owner) != 0;
        if (ok) {
            ok = false;
            for (int u = 0; u < adm_nusers; u++)
                if (strcmp(adm_users[u], adm_tname[i]) == 0) { ok = true; break; }
        }
        if (!ok) {
            adm_tname[i][0] = 0;
            for (int u = 0; u < adm_nusers; u++) {
                if (strcmp(adm_users[u], owner) != 0) {
                    snprintf(adm_tname[i], sizeof adm_tname[i], "%s", adm_users[u]);
                    break;
                }
            }
        }
    }
    if (adm_dd_lock >= adm_nlocks) adm_dd_lock = -1;
}
static void json_escape(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; in[i] && o + 2 < cap; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c < 0x20) out[o++] = ' ';
        else out[o++] = (char)c;
    }
    out[o] = 0;
}
static void adm_open_panel(void) {
    adm_open = true;
    adm_msg[0] = 0;
    adm_confirm[0] = 0;
    adm_dd_lock = -1;
    adm_refresh();
}
static void adm_do_create(void) {
    if (!adm_new_user[0] || !adm_new_pass[0]) {
        adm_set_msg("ユーザー名とパスワードを入力してください", true);
        return;
    }
    char eu[192], ep[384], body[900];
    json_escape(adm_new_user, eu, sizeof eu);
    json_escape(adm_new_pass, ep, sizeof ep);
    snprintf(body, sizeof body, "{\"username\":\"%s\",\"password\":\"%s\"}", eu, ep);
    struct strbuf sb = {0};
    if (api_req(g_host, g_https_port, g_token, "/admin/users", body, &sb)) {
        adm_set_msg("ユーザーを作成しました", false);
        adm_new_user[0] = adm_new_pass[0] = 0;
        adm_focus = 0;
    } else {
        adm_set_msg("作成に失敗 (名前は英数字と _-. のみ / パスワード8文字以上)", true);
    }
    free(sb.data);
    adm_refresh();
}
static void adm_do_delete(const char *name) {
    char en[192], body[300];
    json_escape(name, en, sizeof en);
    snprintf(body, sizeof body, "{\"username\":\"%s\"}", en);
    struct strbuf sb = {0};
    if (api_req(g_host, g_https_port, g_token, "/admin/users/delete", body, &sb))
        adm_set_msg("ユーザーを削除しました", false);
    else
        adm_set_msg("削除に失敗しました", true);
    free(sb.data);
    adm_confirm[0] = 0;
    adm_refresh();
}
static void adm_do_kick(int li) {
    char ed[256], body[400];
    json_escape(adm_locks[li].device, ed, sizeof ed);
    snprintf(body, sizeof body, "{\"device\":\"%s\"}", ed);
    struct strbuf sb = {0};
    if (api_req(g_host, g_https_port, g_token, "/admin/kick", body, &sb))
        adm_set_msg("接続を切断しました", false);
    else
        adm_set_msg("切断に失敗しました", true);
    free(sb.data);
    adm_refresh();
}
static void adm_do_transfer(int li) {
    const char *to = adm_tname[li];
    if (!to[0]) {
        adm_set_msg("移譲先のユーザーを選んでください", true);
        return;
    }
    char ed[256], et[192], body[600];
    json_escape(adm_locks[li].device, ed, sizeof ed);
    json_escape(to, et, sizeof et);
    snprintf(body, sizeof body, "{\"device\":\"%s\",\"to\":\"%s\"}", ed, et);
    struct strbuf sb = {0};
    if (api_req(g_host, g_https_port, g_token, "/admin/transfer", body, &sb)) {
        char m[256];
        snprintf(m, sizeof m, "%s へ移譲しました (10分以内に接続で有効)", to);
        adm_set_msg(m, false);
    } else {
        adm_set_msg("移譲に失敗しました", true);
    }
    free(sb.data);
    adm_refresh();
}
static void adm_handle_action(int action, int arg) {
    if (action != ADM_TDROP && action != ADM_TPICK) adm_dd_lock = -1;
    switch (action) {
        case ADM_CLOSE: adm_open = false; break;
        case ADM_REFRESH: adm_refresh(); adm_set_msg("更新しました", false); break;
        case ADM_FIELD: adm_focus = arg; break;
        case ADM_CREATE: adm_do_create(); break;
        case ADM_DEL: {
            const char *name = adm_users[arg];
            if (strcmp(adm_confirm, name) == 0 && SDL_GetTicks() < adm_confirm_until) {
                adm_do_delete(name);
            } else {
                snprintf(adm_confirm, sizeof adm_confirm, "%s", name);
                adm_confirm_until = SDL_GetTicks() + 3000;
                adm_set_msg("もう一度押すと削除します", true);
            }
            break;
        }
        case ADM_KICK: adm_do_kick(arg); break;
        case ADM_TDROP:
            adm_dd_lock = (adm_dd_lock == arg) ? -1 : arg;
            break;
        case ADM_TPICK:
            if (adm_dd_lock >= 0 && adm_dd_lock < adm_nlocks && arg >= 0 && arg < adm_nusers)
                snprintf(adm_tname[adm_dd_lock], sizeof adm_tname[adm_dd_lock], "%s", adm_users[arg]);
            adm_dd_lock = -1;
            break;
        case ADM_TRANSFER: adm_do_transfer(arg); break;
    }
}
static void draw_admin_overlay(int W, int H) {
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    boxRGBA(renderer, 0, 0, W - 1, H - 1, 0, 0, 0, 170);
    adm_nhits = 0;
    int cw = 560, ch = 600;
    if (ch > H - 32) ch = H - 32;
    SDL_Rect card = {(W - cw) / 2, (H - ch) / 2, cw, ch};
    fill_pc(card, 14, P.surface);
    stroke_pc(card, 14, P.border);
    int cx = card.x + 24, cwd = cw - 48;
    int y = card.y + 20;
    draw_icon(IC_USERS, cx + 9, y + 11, 17, COL_TEXT);
    draw_text_vcenter(cx + 24, y + 11, "ユーザー管理", font20, COL_TEXT, 0);
    SDL_Rect rf = {card.x + cw - 88, y - 2, 28, 28};
    draw_icon(IC_REFRESH, rf.x + 14, rf.y + 14, 14, COL_SUB);
    adm_add_hit(rf, ADM_REFRESH, 0);
    SDL_Rect xr = {card.x + cw - 52, y - 2, 28, 28};
    draw_icon(IC_X, xr.x + 14, xr.y + 14, 15, COL_SUB);
    adm_add_hit(xr, ADM_CLOSE, 0);
    y += 40;
    if (adm_msg[0]) {
        draw_text(cx, y, adm_msg, font13, adm_msg_err ? COL_RED : COL_GREEN, 0);
        y += 22;
    }
    section_label(cx, y, "ユーザー");
    y += 24;
    if (adm_nusers == 0) {
        draw_text(cx + 4, y, "(取得できませんでした)", font13, COL_FAINT, 0);
        y += 24;
    }
    for (int i = 0; i < adm_nusers; i++) {
        draw_text_vcenter(cx + 4, y + 14, adm_users[i], font15, COL_TEXT, 0);
        if (strcmp(adm_users[i], g_user) == 0) {
            draw_text_vcenter(cx + cwd - 4, y + 14, "自分 (管理者)", font12, COL_FAINT, 2);
        } else {
            bool conf = strcmp(adm_confirm, adm_users[i]) == 0 && SDL_GetTicks() < adm_confirm_until;
            SDL_Rect db = {cx + cwd - 92, y, 92, 28};
            if (conf) {
                fill_pc(db, 7, P.danger);
                draw_text_vcenter(db.x + db.w / 2, y + 14, "本当に削除", font13, COL_TEXT, 1);
            } else {
                stroke_pc(db, 7, P.danger_border);
                draw_text_vcenter(db.x + db.w / 2, y + 14, "削除", font13, COL_RED, 1);
            }
            adm_add_hit(db, ADM_DEL, i);
        }
        y += 34;
    }
    y += 8;
    section_label(cx, y, "新規ユーザー");
    y += 24;
    {
        const char *labs[2] = {"ユーザー名", "パスワード"};
        char *vals[2] = {adm_new_user, adm_new_pass};
        for (int i = 0; i < 2; i++) {
            draw_text(cx, y, labs[i], font12, COL_SUB, 0);
            SDL_Rect fr = {cx + 92, y - 4, cwd - 92 - 100, 30};
            fill_pc(fr, 7, P.surface2);
            if (adm_focus == i) stroke_pc(fr, 7, P.accent_stroke);
            else stroke_pc(fr, 7, P.border_strong);
            char disp[160];
            if (i == 1) {
                int n = utf8_count(vals[1]);
                if (n > 60) n = 60;
                memset(disp, '*', n);
                disp[n] = 0;
            } else {
                snprintf(disp, sizeof disp, "%s", vals[i]);
            }
            draw_text_vcenter(fr.x + 10, y + 11, disp, font13, COL_TEXT, 0);
            adm_add_hit(fr, ADM_FIELD, i);
            if (i == 0) {
                SDL_Rect cb = {cx + cwd - 92, y - 4, 92, 30};
                fill_pc(cb, 7, P.accent);
                draw_text_vcenter(cb.x + cb.w / 2, y + 11, "作成", font13, COL_TEXT, 1);
                adm_add_hit(cb, ADM_CREATE, 0);
            }
            y += 36;
        }
    }
    y += 8;
    section_label(cx, y, "利用状況");
    y += 24;
    if (adm_nlocks == 0) {
        draw_text(cx + 4, y, "利用中の端末はありません", font13, COL_FAINT, 0);
        y += 24;
    }
    for (int i = 0; i < adm_nlocks; i++) {
        AdmLock *L = &adm_locks[i];
        const char *ds = strlen(L->device) > 6 ? L->device + strlen(L->device) - 6 : L->device;
        char line[256];
        if (L->owner[0]) snprintf(line, sizeof line, "端末 …%s : %s が使用中", ds, L->owner);
        else if (L->grant[0]) snprintf(line, sizeof line, "端末 …%s : %s へ移譲予約中", ds, L->grant);
        else snprintf(line, sizeof line, "端末 …%s : 空き", ds);
        draw_text_vcenter(cx + 4, y + 14, line, font13, COL_TEXT, 0);
        if (L->owner[0]) {
            SDL_Rect tf = {cx + cwd - 64 - 8 - 120 - 8 - 56, y, 56, 28};
            stroke_pc(tf, 7, P.border_strong);
            draw_text_vcenter(tf.x + tf.w / 2, y + 14, "移譲", font13, COL_TEXT, 1);
            adm_add_hit(tf, ADM_TRANSFER, i);
            SDL_Rect tc = {cx + cwd - 64 - 8 - 120, y, 120, 28};
            stroke_pc(tc, 7, P.border_strong);
            if (adm_tname[i][0]) {
                draw_text_vcenter(tc.x + 8, y + 14, adm_tname[i], font12, COL_TEXT, 0);
            } else {
                draw_text_vcenter(tc.x + 8, y + 14, "移譲先…", font12, COL_FAINT, 0);
            }
            draw_icon(IC_CHEVRON, tc.x + tc.w - 12, y + 14, 11, COL_SUB);
            adm_add_hit(tc, ADM_TDROP, i);
            if (adm_dd_lock == i) adm_dd_anchor = tc;
            SDL_Rect kb = {cx + cwd - 64, y, 64, 28};
            stroke_pc(kb, 7, P.danger_border);
            draw_text_vcenter(kb.x + kb.w / 2, y + 14, "切断", font13, COL_RED, 1);
            adm_add_hit(kb, ADM_KICK, i);
        }
        y += 34;
    }
    SDL_Rect close = {card.x + cw / 2 - 60, card.y + ch - 46, 120, 32};
    stroke_pc(close, 8, P.border_strong);
    draw_text_vcenter(close.x + 60, close.y + 16, "閉じる", font13, COL_TEXT, 1);
    adm_add_hit(close, ADM_CLOSE, 0);
    /* 移譲先ドロップダウン (最前面: ヒット判定は逆順スキャンなので最後に登録) */
    if (adm_dd_lock >= 0 && adm_dd_lock < adm_nlocks) {
        AdmLock *L = &adm_locks[adm_dd_lock];
        int cand[32], ncand = 0;
        for (int i = 0; i < adm_nusers; i++)
            if (strcmp(adm_users[i], L->owner) != 0) cand[ncand++] = i;
        if (ncand > 0) {
            const int rowh = 30, ddw = 180;
            int ddx = adm_dd_anchor.x + adm_dd_anchor.w - ddw;
            if (ddx < card.x + 8) ddx = card.x + 8;
            int limit_bottom = card.y + ch - 54;
            int space_below = limit_bottom - (adm_dd_anchor.y + adm_dd_anchor.h + 4);
            int space_above = adm_dd_anchor.y - 4 - (card.y + 8);
            bool up = space_below < ncand * rowh && space_above > space_below;
            int avail = up ? space_above : space_below;
            int rows = ncand;
            if (rows * rowh > avail) rows = avail / rowh;
            if (rows > 0) {
                int ddh = rows * rowh + 8;
                int ddy = up ? adm_dd_anchor.y - 4 - ddh
                             : adm_dd_anchor.y + adm_dd_anchor.h + 4;
                SDL_Rect dd = {ddx, ddy, ddw, ddh};
                fill_pc(dd, 8, P.surface2);
                stroke_pc(dd, 8, P.border_strong);
                for (int r = 0; r < rows; r++) {
                    SDL_Rect row = {ddx + 4, ddy + 4 + r * rowh, ddw - 8, rowh - 2};
                    if (ui_hover(row)) fill_pa(row, 6, P.veil, 28);
                    draw_text_vcenter(row.x + 8, row.y + row.h / 2,
                                      adm_users[cand[r]], font13, COL_TEXT, 0);
                    adm_add_hit(row, ADM_TPICK, cand[r]);
                }
            }
        }
    }
}

/* ---------- GUI ログイン画面 ---------- */
/* 項目は接続モードで変わる:
   中継モード:   0=ユーザー名 1=パスワード 2=接続先ホスト (詳細設定の中)
   直接モード:   0=接続先ホスト 1=トークン 2=ポート (全部表示)
   どちらのモードでも項目1が秘密 (マスク表示) */
static char lg_host[256] = "";
static char lg_user[128] = "";
static char lg_pass[256] = "";
static char lg_dhost[256] = "";    /* 直接モードの接続先ホスト */
static char lg_dport[16] = "5556"; /* 直接モードのポート (文字列で編集) */
static char lg_dtoken[256] = "";   /* 直接モードのトークン */
static int lg_mode = 0;            /* 0=中継サーバー経由 1=直接接続 */
static int lg_focus = 0;
static char lg_error[256] = "";
static bool lg_busy = false;
static bool lg_adv = false; /* 詳細設定 (ホスト入力) を開いているか */
static SDL_Rect lg_rects[3];
static SDL_Rect lg_btn, lg_adv_rect;
static SDL_Rect lg_mode_rects[2]; /* モード切替ピルの当たり判定 */

static char *lg_field(int i) {
    if (lg_mode == 1) return i == 0 ? lg_dhost : i == 1 ? lg_dtoken : lg_dport;
    return i == 0 ? lg_user : i == 1 ? lg_pass : lg_host;
}
static size_t lg_cap(int i) {
    if (lg_mode == 1)
        return i == 0 ? sizeof lg_dhost : i == 1 ? sizeof lg_dtoken : sizeof lg_dport;
    return i == 0 ? sizeof lg_user : i == 1 ? sizeof lg_pass : sizeof lg_host;
}
/* マスク表示する秘密文字列 (中継=パスワード / 直接=トークン) */
static const char *lg_secret(void) { return lg_mode == 1 ? lg_dtoken : lg_pass; }
static int utf8_count(const char *s) {
    int n = 0;
    for (; *s; s++) if ((*s & 0xC0) != 0x80) n++;
    return n;
}

/* --- テキスト編集 (カーソル+選択範囲つき) --- */
static int lg_caret = 0;  /* バイト位置 */
static int lg_anchor = 0; /* 選択の起点。caret と異なれば選択中 */

static int u8_prev(const char *s, int pos) {
    if (pos <= 0) return 0;
    pos--;
    while (pos > 0 && (s[pos] & 0xC0) == 0x80) pos--;
    return pos;
}
static int u8_next(const char *s, int pos) {
    int n = (int)strlen(s);
    if (pos >= n) return n;
    pos++;
    while (pos < n && (s[pos] & 0xC0) == 0x80) pos++;
    return pos;
}
static int lg_sel_lo(void) { return lg_caret < lg_anchor ? lg_caret : lg_anchor; }
static int lg_sel_hi(void) { return lg_caret < lg_anchor ? lg_anchor : lg_caret; }
static void lg_del_range(char *s, int a, int b) {
    if (a < b) memmove(s + a, s + b, strlen(s + b) + 1);
}
/* pos に t を挿入し、挿入できたバイト数を返す (容量に収まる分だけ) */
static int lg_insert(char *s, size_t cap, int pos, const char *t) {
    size_t sl = strlen(s), room = (cap - 1 > sl) ? cap - 1 - sl : 0, tl = 0;
    while (t[tl] && tl < room) {
        unsigned char c = (unsigned char)t[tl];
        size_t cl = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : (c >= 0xC0) ? 2 : 1;
        if (tl + cl > room) break;
        tl += cl;
    }
    if (!tl) return 0;
    memmove(s + pos + tl, s + pos, sl - pos + 1);
    memcpy(s + pos, t, tl);
    return (int)tl;
}
static void lg_replace_sel(const char *t) {
    char *s = lg_field(lg_focus);
    int a = lg_sel_lo(), b = lg_sel_hi();
    lg_del_range(s, a, b);
    int ins = lg_insert(s, lg_cap(lg_focus), a, t);
    lg_caret = lg_anchor = a + ins;
}
static void lg_set_focus(int i) {
    lg_focus = i;
    lg_caret = lg_anchor = (int)strlen(lg_field(i));
}
/* 表示文字列 (秘密の項目はマスク) を作る */
static void lg_disp(int idx, char *out, size_t cap) {
    if (idx == 1) {
        int n = utf8_count(lg_secret());
        if (n > (int)cap - 1) n = (int)cap - 1;
        memset(out, '*', n);
        out[n] = 0;
    } else {
        snprintf(out, cap, "%s", lg_field(idx));
    }
}
/* 元のバイト位置 -> 表示文字列でのバイト位置 (マスク時は文字数) */
static int lg_disp_pos(int idx, int bytepos) {
    if (idx != 1) return bytepos;
    const char *sec = lg_secret();
    int c = 0;
    for (int i = 0; i < bytepos && sec[i]; i++)
        if ((sec[i] & 0xC0) != 0x80) c++;
    return c;
}
static int str_w_prefix(const char *s, int nbytes, TTF_Font *f) {
    char tmp[640];
    if (nbytes > (int)sizeof tmp - 1) nbytes = (int)sizeof tmp - 1;
    if (nbytes < 0) nbytes = 0;
    memcpy(tmp, s, nbytes);
    tmp[nbytes] = 0;
    return text_w(tmp, f);
}
/* クリック位置 -> バイト位置 (最も近い文字境界) */
static int lg_pos_from_x(int idx, SDL_Rect fr, int mx) {
    char disp[640];
    lg_disp(idx, disp, sizeof disp);
    const char *s = lg_field(idx);
    int n = (int)strlen(s), rel = mx - (fr.x + 12), best = 0, bestd = 1 << 30;
    for (int p = 0;;) {
        int w = str_w_prefix(disp, lg_disp_pos(idx, p), font15);
        int d = rel - w;
        if (d < 0) d = -d;
        if (d < bestd) { bestd = d; best = p; }
        if (p >= n) break;
        p = u8_next(s, p);
    }
    return best;
}

/* 設定ファイル remote-client.ini の場所 (exe と同じフォルダ優先)。
 * 書式: 1行に host=... / user=... / theme=... (# や ; で始まる行はコメント)。
 * 中継モードのパスワードは保存しない。直接モードでは mode=direct と
 * direct_host / direct_port / direct_token も書ける (トークンは bridge と
 * 共有する合言葉で、セットアップが書き込む想定)。 */
static void ini_path(char *path, size_t cap) {
    snprintf(path, cap, "remote-client.ini");
#ifdef _WIN32
    {
        char exe[1024];
        DWORD n = GetModuleFileNameA(NULL, exe, sizeof exe);
        if (n > 0 && n < sizeof exe) {
            char *s = strrchr(exe, '\\');
            if (s) {
                s[1] = 0;
                snprintf(path, cap, "%sremote-client.ini", exe);
            }
        }
    }
#elif defined(__linux__)
    {
        char exe[1024];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (n > 0) {
            exe[n] = 0;
            char *s = strrchr(exe, '/');
            if (s) {
                s[1] = 0;
                snprintf(path, cap, "%sremote-client.ini", exe);
            }
        }
    }
#endif
}

static void load_config(void) {
    char path[1100];
    ini_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f && strcmp(path, "remote-client.ini") != 0)
        f = fopen("remote-client.ini", "r"); /* カレントにも無ければ諦める */
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == ';' || *p == '\n' || *p == 0) continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = p, *val = eq + 1;
        /* key/val の前後空白と改行を落とす */
        size_t kl = strlen(key);
        while (kl && (key[kl - 1] == ' ' || key[kl - 1] == '\t')) key[--kl] = 0;
        while (*val == ' ' || *val == '\t') val++;
        val[strcspn(val, "\r\n")] = 0;
        size_t vl = strlen(val);
        while (vl && (val[vl - 1] == ' ' || val[vl - 1] == '\t')) val[--vl] = 0;
        if (strcmp(key, "host") == 0) snprintf(lg_host, sizeof lg_host, "%s", val);
        else if (strcmp(key, "user") == 0 || strcmp(key, "username") == 0)
            snprintf(lg_user, sizeof lg_user, "%s", val);
        else if (strcmp(key, "mode") == 0) {
            if (strcmp(val, "direct") == 0) lg_mode = 1;
            else if (strcmp(val, "relay") == 0) lg_mode = 0;
        }
        else if (strcmp(key, "direct_host") == 0)
            snprintf(lg_dhost, sizeof lg_dhost, "%s", val);
        else if (strcmp(key, "direct_port") == 0)
            snprintf(lg_dport, sizeof lg_dport, "%s", val);
        else if (strcmp(key, "direct_token") == 0)
            snprintf(lg_dtoken, sizeof lg_dtoken, "%s", val);
        else if (strcmp(key, "theme") == 0) {
            if (strcmp(val, "dark") == 0) g_theme_pref = 2;
            else if (strcmp(val, "light") == 0) g_theme_pref = 1;
            else g_theme_pref = 0;
            theme_refresh();
        }
    }
    fclose(f);
}

/* テーマ設定だけを ini へ書き戻す (他の行・コメントはそのまま保持する) */
static void save_theme_pref(void) {
    char path[1100];
    ini_path(path, sizeof path);
    const char *val = g_theme_pref == 1 ? "light" : g_theme_pref == 2 ? "dark" : "auto";
    char buf[8192] = "";
    FILE *f = fopen(path, "r");
    if (f) {
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        buf[n] = 0;
        fclose(f);
    }
    /* 既存の theme= 行を取り除いて末尾に付け直す */
    char out[8192] = "";
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        char t[512];
        snprintf(t, sizeof t, "%s", line);
        char *p = t;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "theme", 5) == 0) {
            char *q = p + 5;
            while (*q == ' ' || *q == '\t') q++;
            if (*q == '=') continue; /* 古い theme 行は落とす */
        }
        strncat(out, line, sizeof out - strlen(out) - 1);
        strncat(out, "\n", sizeof out - strlen(out) - 1);
    }
    char tail[64];
    snprintf(tail, sizeof tail, "theme=%s\n", val);
    strncat(out, tail, sizeof out - strlen(out) - 1);
    f = fopen(path, "w");
    if (f) {
        fputs(out, f);
        fclose(f);
    }
}

/* 項目ラベルはモードで変わる (描画は lg_labels を見る) */
static const char *lg_labels[3];
static void lg_refresh_labels(void) {
    if (lg_mode == 1) {
        lg_labels[0] = "接続先ホスト"; lg_labels[1] = "トークン"; lg_labels[2] = "ポート";
    } else {
        lg_labels[0] = "ユーザー名"; lg_labels[1] = "パスワード"; lg_labels[2] = "接続先ホスト";
    }
}

/* 接続モードの切替 (ピルのクリック / Ctrl+M)。項目の意味が変わるので
   フォーカスは先頭へ戻し、エラー表示は消す */
static void lg_set_mode(int m) {
    if (lg_mode == m) return;
    lg_mode = m;
    lg_refresh_labels();
    lg_error[0] = 0;
    lg_set_focus(0);
}

/* ログイン画面。成功したら接続先グローバル (中継: g_host/g_user/g_token、
   直接: g_direct_* と g_direct) を設定して true */
static bool gui_login_screen(SDL_Window *win) {
    load_config();
    /* ラベルは ini 読み込み後のモードで決める (mode=direct の場合がある) */
    lg_refresh_labels();
    /* 入力済みの項目があれば次の項目から始める */
    lg_set_focus(lg_mode == 1 ? (lg_dhost[0] ? 1 : 0) : (lg_user[0] ? 1 : 0));
    SDL_StartTextInput();
    bool done = false, ok = false, attempt = false;
    while (!done) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) { done = true; break; }
            if (lg_busy) continue;
            if (e.type == SDL_TEXTINPUT) {
                lg_replace_sel(e.text.text);
            } else if (e.type == SDL_KEYDOWN) {
                SDL_Keycode k = e.key.keysym.sym;
                Uint16 mod = e.key.keysym.mod;
                bool ctrl = (mod & (KMOD_CTRL | KMOD_GUI)) != 0;
                bool shift = (mod & KMOD_SHIFT) != 0;
                char *s = lg_field(lg_focus);
                if (k == SDLK_TAB) {
                    /* 見えている項目だけを巡回する (直接モードは全部表示) */
                    int nf = lg_focus;
                    do { nf = (nf + 1) % 3; } while (nf == 2 && lg_mode == 0 && !lg_adv);
                    lg_set_focus(nf);
                } else if (ctrl && k == SDLK_m) {
                    lg_set_mode(lg_mode ^ 1); /* 接続モードの切替 */
                } else if (ctrl && (k == SDLK_a)) {
                    lg_anchor = 0;
                    lg_caret = (int)strlen(s);
                } else if (ctrl && (k == SDLK_c || k == SDLK_x)) {
                    /* コピー/切り取り (パスワードはコピー不可、切り取りは削除のみ) */
                    int a = lg_sel_lo(), b = lg_sel_hi();
                    if (a < b) {
                        if (lg_focus != 1 || k == SDLK_x) {
                            if (lg_focus != 1) {
                                char tmp[600];
                                int n = b - a;
                                if (n > (int)sizeof tmp - 1) n = (int)sizeof tmp - 1;
                                memcpy(tmp, s + a, n);
                                tmp[n] = 0;
                                SDL_SetClipboardText(tmp);
                            }
                        }
                        if (k == SDLK_x) {
                            lg_del_range(s, a, b);
                            lg_caret = lg_anchor = a;
                        }
                    }
                } else if (ctrl && k == SDLK_v) {
                    char *clip = SDL_GetClipboardText();
                    if (clip) {
                        char filt[1024];
                        int n = 0;
                        for (char *p = clip; *p && n < (int)sizeof filt - 1; p++)
                            if (*p != '\r' && *p != '\n') filt[n++] = *p;
                        filt[n] = 0;
                        lg_replace_sel(filt);
                        SDL_free(clip);
                    }
                } else if (k == SDLK_BACKSPACE) {
                    int a = lg_sel_lo(), b = lg_sel_hi();
                    if (a < b) { lg_del_range(s, a, b); lg_caret = lg_anchor = a; }
                    else if (lg_caret > 0) {
                        int p = u8_prev(s, lg_caret);
                        lg_del_range(s, p, lg_caret);
                        lg_caret = lg_anchor = p;
                    }
                } else if (k == SDLK_DELETE) {
                    int a = lg_sel_lo(), b = lg_sel_hi();
                    if (a < b) { lg_del_range(s, a, b); lg_caret = lg_anchor = a; }
                    else if (s[lg_caret]) {
                        lg_del_range(s, lg_caret, u8_next(s, lg_caret));
                        lg_anchor = lg_caret;
                    }
                } else if (k == SDLK_LEFT) {
                    if (!shift && lg_sel_lo() < lg_sel_hi()) lg_caret = lg_sel_lo();
                    else lg_caret = u8_prev(s, lg_caret);
                    if (!shift) lg_anchor = lg_caret;
                } else if (k == SDLK_RIGHT) {
                    if (!shift && lg_sel_lo() < lg_sel_hi()) lg_caret = lg_sel_hi();
                    else lg_caret = u8_next(s, lg_caret);
                    if (!shift) lg_anchor = lg_caret;
                } else if (k == SDLK_HOME) {
                    lg_caret = 0;
                    if (!shift) lg_anchor = lg_caret;
                } else if (k == SDLK_END) {
                    lg_caret = (int)strlen(s);
                    if (!shift) lg_anchor = lg_caret;
                } else if (k == SDLK_RETURN || k == SDLK_KP_ENTER) attempt = true;
            } else if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_LEFT) {
                int mx = e.button.x, my = e.button.y;
                for (int i = 0; i < 2; i++) {
                    if (in_rect(mx, my, lg_mode_rects[i])) lg_set_mode(i);
                }
                for (int i = 0; i < 3; i++) {
                    if (i == 2 && lg_mode == 0 && !lg_adv) continue;
                    if (in_rect(mx, my, lg_rects[i])) {
                        if (lg_focus != i) lg_set_focus(i);
                        lg_caret = lg_anchor = lg_pos_from_x(i, lg_rects[i], mx);
                    }
                }
                if (lg_mode == 0 && in_rect(mx, my, lg_adv_rect)) {
                    lg_adv = !lg_adv;
                    if (!lg_adv && lg_focus == 2) lg_set_focus(1);
                }
                if (in_rect(mx, my, lg_btn)) attempt = true;
            }
        }
        if (done) break;

        int W, H;
        SDL_GetWindowSize(win, &W, &H);
        frame_begin(W, H);
        SDL_SetRenderDrawColor(renderer, P.bg.r, P.bg.g, P.bg.b, 255);
        SDL_RenderClear(renderer);
        int card_h = 136 + 76 * 2 + (lg_mode == 1 ? 76 : 34 + (lg_adv ? 76 : 0))
                     + 14 + 42 + (lg_error[0] ? 28 : 0) + 34;
        SDL_Rect card = {(W - 400) / 2, (H - card_h) / 2, 400, card_h};
        if (card.x < 8) card.x = 8;
        if (card.y < 8) card.y = 8;
        fill_pc(card, 14, P.surface);
        stroke_pc(card, 14, P.border);
        int cx = card.x + 28, cw = card.w - 56;
        draw_text(cx, card.y + 24, "android-remote", font20, COL_TEXT, 0);
        draw_text(card.x + card.w - 28, card.y + 30, "v" APP_VERSION, font12, COL_FAINT, 2);
        draw_text(cx, card.y + 56,
                  lg_mode == 1 ? "ブリッジへ直接接続します (LAN 内)"
                               : "接続先にログインしてください",
                  font13, COL_SUB, 0);

        /* 接続モード切替ピル (中継サーバー経由 / 直接接続) */
        {
            const char *mlabels[2] = {"中継サーバー経由", "直接接続"};
            int mw = (cw - 8) / 2;
            for (int i = 0; i < 2; i++) {
                SDL_Rect pr = {cx + i * (mw + 8), card.y + 82, mw, 30};
                lg_mode_rects[i] = pr;
                if (i == lg_mode) {
                    fill_pc(pr, 8, P.accent);
                } else {
                    fill_pc(pr, 8, P.surface2);
                    stroke_pc(pr, 8, P.border_strong);
                }
                draw_text_vcenter(pr.x + pr.w / 2, pr.y + pr.h / 2, mlabels[i],
                                  font13, i == lg_mode ? COL_TEXT : COL_SUB, 1);
            }
        }

        /* 1項目分 (ラベル+入力欄+選択ハイライト+カーソル) を描く */
        int fy = card.y + 136;
        for (int i = 0; i < 2; i++) { /* 項目0・1 (モードで意味が変わる) */
            draw_text(cx, fy, lg_labels[i], font13, COL_SUB, 0);
            SDL_Rect fr = {cx, fy + 20, cw, 38};
            lg_rects[i] = fr;
            fill_pc(fr, 8, P.surface2);
            if (i == lg_focus) stroke_pc(fr, 8, P.accent_stroke);
            else stroke_pc(fr, 8, P.border_strong);
            char disp[640];
            lg_disp(i, disp, sizeof disp);
            if (i == lg_focus && lg_sel_lo() < lg_sel_hi()) {
                int x1 = fr.x + 12 + str_w_prefix(disp, lg_disp_pos(i, lg_sel_lo()), font15);
                int x2 = fr.x + 12 + str_w_prefix(disp, lg_disp_pos(i, lg_sel_hi()), font15);
                SDL_Rect sel = {x1, fr.y + 6, x2 - x1, fr.h - 12};
                SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
                SDL_SetRenderDrawColor(renderer, P.accent.r, P.accent.g, P.accent.b, 120);
                SDL_RenderFillRect(renderer, &sel);
            }
            draw_text_vcenter(fr.x + 12, fr.y + fr.h / 2, disp, font15, COL_TEXT, 0);
            if (i == lg_focus && lg_sel_lo() == lg_sel_hi() && (SDL_GetTicks() / 500) % 2 == 0) {
                int cxp = fr.x + 12 + str_w_prefix(disp, lg_disp_pos(i, lg_caret), font15);
                SDL_Rect caret = {cxp + 1, fr.y + 9, 2, fr.h - 18};
                SDL_SetRenderDrawColor(renderer, P.text.r, P.text.g, P.text.b, 255);
                SDL_RenderFillRect(renderer, &caret);
            }
            fy += 76;
        }

        /* 詳細設定 (折りたたみ。中継モードだけ) */
        if (lg_mode == 0) {
            lg_adv_rect = (SDL_Rect){cx, fy + 2, cw, 26};
            draw_text_vcenter(cx, lg_adv_rect.y + 13, "詳細設定", font13, COL_SUB, 0);
            if (icons[IC_CHEVRON]) {
                SDL_Texture *tex = icons[IC_CHEVRON];
                SDL_SetTextureColorMod(tex, COL_SUB.r, COL_SUB.g, COL_SUB.b);
                SDL_Rect dst = {lg_adv_rect.x + cw - 16, lg_adv_rect.y + 5, 16, 16};
                SDL_RenderCopyEx(renderer, tex, NULL, &dst, lg_adv ? 0 : -90, NULL, SDL_FLIP_NONE);
            }
            fy += 34;
        } else {
            lg_adv_rect = (SDL_Rect){0, 0, 0, 0};
        }

        if (lg_mode == 1 || lg_adv) { /* 項目2 (直接=ポート / 中継=接続先ホスト) */
            int i = 2;
            const char *fv = lg_field(2);
            draw_text(cx, fy, lg_labels[i], font13, COL_SUB, 0);
            SDL_Rect fr = {cx, fy + 20, cw, 38};
            lg_rects[i] = fr;
            fill_pc(fr, 8, P.surface2);
            if (i == lg_focus) stroke_pc(fr, 8, P.accent_stroke);
            else stroke_pc(fr, 8, P.border_strong);
            if (i == lg_focus && lg_sel_lo() < lg_sel_hi()) {
                int x1 = fr.x + 12 + str_w_prefix(fv, lg_sel_lo(), font15);
                int x2 = fr.x + 12 + str_w_prefix(fv, lg_sel_hi(), font15);
                SDL_Rect sel = {x1, fr.y + 6, x2 - x1, fr.h - 12};
                SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
                SDL_SetRenderDrawColor(renderer, P.accent.r, P.accent.g, P.accent.b, 120);
                SDL_RenderFillRect(renderer, &sel);
            }
            draw_text_vcenter(fr.x + 12, fr.y + fr.h / 2, fv, font15, COL_TEXT, 0);
            if (i == lg_focus && lg_sel_lo() == lg_sel_hi() && (SDL_GetTicks() / 500) % 2 == 0) {
                int cxp = fr.x + 12 + str_w_prefix(fv, lg_caret, font15);
                SDL_Rect caret = {cxp + 1, fr.y + 9, 2, fr.h - 18};
                SDL_SetRenderDrawColor(renderer, P.text.r, P.text.g, P.text.b, 255);
                SDL_RenderFillRect(renderer, &caret);
            }
            fy += 76;
        }

        lg_btn = (SDL_Rect){cx, fy + 12, cw, 42};
        fill_pc(lg_btn, 8, P.accent);
        draw_text_vcenter(lg_btn.x + lg_btn.w / 2, lg_btn.y + lg_btn.h / 2,
                          lg_busy ? "接続中..." : "接続", font15, COL_TEXT, 1);
        if (lg_error[0])
            draw_text(card.x + card.w / 2, lg_btn.y + 54, lg_error, font13, COL_RED, 1);
        draw_text(card.x + card.w / 2, card.y + card.h - 24,
                  "Tab: 移動 / Enter: 接続 / Ctrl+M: モード切替", font12, COL_FAINT, 1);
        frame_present();

        if (attempt && !lg_busy) {
            attempt = false;
            if (lg_mode == 1) {
                int p = lg_dport[0] ? atoi(lg_dport) : 5556;
                if (!lg_dhost[0]) {
                    snprintf(lg_error, sizeof lg_error, "接続先ホストを入力してください");
                } else if (!lg_dtoken[0]) {
                    snprintf(lg_error, sizeof lg_error, "トークンを入力してください");
                } else if (p <= 0 || p > 65535) {
                    snprintf(lg_error, sizeof lg_error, "ポート番号が不正です");
                } else {
                    lg_busy = true;
                    continue; /* 「接続中...」を1フレーム描いてから疎通確認 */
                }
            } else if (!lg_user[0] || !lg_pass[0]) {
                snprintf(lg_error, sizeof lg_error, "未入力の項目があります");
            } else if (!lg_host[0]) {
                lg_adv = true;
                lg_focus = 2;
                snprintf(lg_error, sizeof lg_error,
                         "接続先ホストを入力してください (詳細設定)");
            } else {
                lg_busy = true;
                continue; /* 「接続中...」を1フレーム描いてから同期ログイン */
            }
        } else if (lg_busy) {
            if (lg_mode == 1) {
                /* 直接モード: bridge へ認証 + LIST が通れば接続成功 */
                snprintf(g_direct_host, sizeof g_direct_host, "%s", lg_dhost);
                g_direct_port = lg_dport[0] ? atoi(lg_dport) : 5556;
                snprintf(g_direct_token, sizeof g_direct_token, "%s", lg_dtoken);
                if (direct_probe()) {
                    g_direct = true;
                    snprintf(g_host, sizeof g_host, "%s", lg_dhost);
                    snprintf(g_user, sizeof g_user, "direct");
                    ok = true;
                    done = true;
                } else {
                    snprintf(lg_error, sizeof lg_error,
                             "直接接続に失敗しました。ホスト・ポート・トークンを確認してください");
                    lg_busy = false;
                }
            } else if (login(lg_host, g_https_port, lg_user, lg_pass, g_token, sizeof g_token)) {
                snprintf(g_host, sizeof g_host, "%s", lg_host);
                snprintf(g_user, sizeof g_user, "%s", lg_user);
                ok = true;
                done = true;
            } else {
                snprintf(lg_error, sizeof lg_error,
                         "ログインに失敗しました。入力を確認してください");
                lg_busy = false;
            }
        }
        SDL_Delay(10);
    }
    SDL_StopTextInput();
    return ok;
}

/* SDL/フォント/アイコンの初期化 (GUIログイン前にも使う) */
static bool sdl_setup(SDL_Window **out_win, int w, int h) {
#ifdef _WIN32
    /* 高DPI: Windows に拡大縮小 (ぼやけ) をさせず、実ピクセルで描く */
    SDL_SetHint("SDL_WINDOWS_DPI_AWARENESS", "permonitorv2");
    SDL_SetHint("SDL_WINDOWS_DPI_SCALING", "1");
#endif
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
    /* テクスチャの拡大縮小を高品質にする (既定の補間だと映像が粗く見える) */
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "2");
    TTF_Init();
    SDL_Window *win = SDL_CreateWindow(APP_NAME " v" APP_VERSION, SDL_WINDOWPOS_CENTERED,
                                       SDL_WINDOWPOS_CENTERED, w, h,
                                       SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    renderer = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!renderer) renderer = SDL_CreateRenderer(win, -1, 0);
    if (!cur_arrow) cur_arrow = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_ARROW);
    if (!cur_grab || !cur_grabbing) {
        /* 本家カーソルは 32x32 のみ。big は互換のため残すが使わない */
        bool big = false;
        if (renderer) {
            int ow = 0, oh = 0;
            if (SDL_GetRendererOutputSize(renderer, &ow, &oh) == 0 && w > 0 && ow > 0)
                big = (ow / (double)w) >= 1.4;
        }
        if (!cur_grab) {
            cur_grab = make_hand_cursor(false, big);
            if (!cur_grab) cur_grab = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_HAND);
        }
        if (!cur_grabbing) {
            cur_grabbing = make_hand_cursor(true, big);
            if (!cur_grabbing) cur_grabbing = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_SIZEALL);
        }
    }
    /* GPU レンダラーなら UI のスーパーサンプリングを有効にする */
    {
        SDL_RendererInfo info;
        if (renderer && SDL_GetRendererInfo(renderer, &info) == 0) {
            if (info.flags & SDL_RENDERER_ACCELERATED) ss_factor = 2;
            if (info.num_texture_formats > 0) ss_pixfmt = info.texture_formats[0];
        }
        const char *ssenv = getenv("AR_SS"); /* 検証/調整用: 1=無効 2=2倍 3=3倍 */
        if (ssenv) { int v = atoi(ssenv); if (v >= 1 && v <= 3) ss_factor = v; }
    }
    ctrl_mu = SDL_CreateMutex();
    clip_mu = SDL_CreateMutex();
    frame_mu = SDL_CreateMutex();
    pending_frame = av_frame_alloc();
    font12 = open_font_any(12);
    font13 = open_font_any(13);
    font15 = open_font_any(15);
    font20 = open_font_any(20);
    {
        static const int base_sz[4] = {12, 13, 15, 20};
        for (int i = 0; i < 4; i++) {
            font_big[i][0] = open_font_any(base_sz[i] * 2);
            font_big[i][1] = open_font_any(base_sz[i] * 3);
        }
    }
    if (!font13) fprintf(stderr, "警告: フォントが見つかりません (AR_FONT で指定可)\n");
    load_icons();
    *out_win = win;
    return true;
}

/* ---------- main ---------- */
int main(int argc, char **argv) {
#ifdef SDL_MAIN_HANDLED
    SDL_SetMainReady(); /* Windows クロスビルド用 (main を自前で持つ構成) */
#endif
    /* 直接接続モードの CLI 指定 (--direct <host[:port]> [--token <token>]) を
       先に拾う。通常の <host> <user> <pass> 形式とは排他 */
    const char *direct_arg = NULL, *token_arg = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--direct") == 0 && i + 1 < argc) direct_arg = argv[i + 1];
        else if (strcmp(argv[i], "--token") == 0 && i + 1 < argc) token_arg = argv[i + 1];
    }
    bool gui_mode = (argc < 4) && !direct_arg; /* 引数なし = GUIログインから */
    const char *pass = NULL;
    const char *device = NULL;
    bool want_list = false;
    const char *cmd = NULL, *cmd_a1 = NULL, *cmd_a2 = NULL;
    if (direct_arg) {
        /* host[:port] を分解 (ポート省略時は 5556) */
        snprintf(g_direct_host, sizeof g_direct_host, "%s", direct_arg);
        char *colon = strrchr(g_direct_host, ':');
        if (colon && colon[1]) {
            int p = atoi(colon + 1);
            if (p > 0 && p <= 65535) { g_direct_port = p; *colon = 0; }
        }
        if (token_arg)
            snprintf(g_direct_token, sizeof g_direct_token, "%s", token_arg);
        else if (getenv("AR_DIRECT_TOKEN"))
            snprintf(g_direct_token, sizeof g_direct_token, "%s", getenv("AR_DIRECT_TOKEN"));
        snprintf(g_host, sizeof g_host, "%s", g_direct_host);
        snprintf(g_user, sizeof g_user, "direct");
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) device = argv[++i];
            else if (strcmp(argv[i], "--list") == 0) want_list = true;
            else if (strcmp(argv[i], "--force") == 0) g_force = true;
            /* 管理コマンド (--users 等) は直接モードでは受け付けない */
        }
    } else if (!gui_mode) {
        snprintf(g_host, sizeof g_host, "%s", argv[1]);
        snprintf(g_user, sizeof g_user, "%s", argv[2]);
        pass = argv[3];
        for (int i = 4; i < argc; i++) {
            if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) device = argv[++i];
            else if (strcmp(argv[i], "--list") == 0) want_list = true;
            else if (strcmp(argv[i], "--force") == 0) g_force = true;
            else if (strcmp(argv[i], "--who") == 0 || strcmp(argv[i], "--users") == 0) cmd = argv[i];
            else if ((strcmp(argv[i], "--deluser") == 0 || strcmp(argv[i], "--kick") == 0) && i + 1 < argc) {
                cmd = argv[i]; cmd_a1 = argv[++i];
            } else if ((strcmp(argv[i], "--adduser") == 0 || strcmp(argv[i], "--transfer") == 0) && i + 2 < argc) {
                cmd = argv[i]; cmd_a1 = argv[++i]; cmd_a2 = argv[++i];
            }
        }
    }
    g_https_port = getenv("AR_HTTPS_PORT") ? atoi(getenv("AR_HTTPS_PORT")) : 8444;
    g_tcp_port = getenv("AR_TCP_PORT") ? atoi(getenv("AR_TCP_PORT")) : 8443;
    g_adb_port = getenv("AR_ADB_PORT") ? atoi(getenv("AR_ADB_PORT")) : 15037;

    /* テーマ: OS の外観を検出し、ini の theme= を読んで最初の描画から適用する
       (load_config はログイン画面でも再度呼ばれる) */
    g_os_dark = os_detect_dark();
    theme_refresh();
    load_config();

#ifdef _WIN32
    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    curl_global_init(CURL_GLOBAL_DEFAULT);

    SDL_Window *win = NULL;
    bool sdl_ready = false;
    if (gui_mode) {
        /* GUI: 小さめのウィンドウでログイン画面を出し、
         * ログインできたら操作画面のサイズに広げる */
        if (!sdl_setup(&win, 880, 620)) return 1;
        sdl_ready = true;
        g_win = win;
        upd_start_check(); /* 起動時の自動アップデート確認 (通知のみ) */
        if (!gui_login_screen(win)) return 0; /* 閉じられた */
        fprintf(stderr, "%s\n", g_direct ? "直接接続OK" : "ログインOK");
        SDL_SetWindowSize(win, 1180, 780);
        SDL_SetWindowPosition(win, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    } else if (direct_arg) {
        /* 直接モード: ログインの代わりに bridge への疎通確認 */
        g_direct = true;
        if (!direct_probe()) {
            fprintf(stderr, "直接接続に失敗 (接続先・ポート・トークンを確認してください)\n");
            return 1;
        }
        fprintf(stderr, "直接接続OK (bridge %s:%d)\n", g_direct_host, g_direct_port);
    } else {
        if (!login(g_host, g_https_port, g_user, pass, g_token, sizeof g_token)) {
            fprintf(stderr, "ログイン失敗 (接続先・ユーザー名・パスワードを確認してください)\n");
            return 1;
        }
        fprintf(stderr, "ログインOK\n");
    }

    if (want_list) {
        if (!print_devices(g_host, g_https_port, g_token)) {
            fprintf(stderr, "端末一覧の取得に失敗\n");
            return 1;
        }
        return 0;
    }

    /* 管理/セッション系のCLIコマンド (実行して終了) */
    if (cmd) {
        struct strbuf sb = {0};
        char body[512];
        bool ok = false;
        if (strcmp(cmd, "--who") == 0) {
            ok = api_req(g_host, g_https_port, g_token, "/session", NULL, &sb);
            if (ok) printf("利用状況: %s\n", sb.data ? sb.data : "(なし)");
        } else if (strcmp(cmd, "--users") == 0) {
            ok = api_req(g_host, g_https_port, g_token, "/admin/users", NULL, &sb);
            if (ok) printf("ユーザー: %s\n", sb.data ? sb.data : "");
        } else if (strcmp(cmd, "--adduser") == 0) {
            snprintf(body, sizeof body, "{\"username\":\"%s\",\"password\":\"%s\"}", cmd_a1, cmd_a2);
            ok = api_req(g_host, g_https_port, g_token, "/admin/users", body, &sb);
            if (ok) printf("ユーザー %s を作成しました\n", cmd_a1);
        } else if (strcmp(cmd, "--deluser") == 0) {
            snprintf(body, sizeof body, "{\"username\":\"%s\"}", cmd_a1);
            ok = api_req(g_host, g_https_port, g_token, "/admin/users/delete", body, &sb);
            if (ok) printf("ユーザー %s を削除しました\n", cmd_a1);
        } else if (strcmp(cmd, "--kick") == 0) {
            snprintf(body, sizeof body, "{\"device\":\"%s\"}", cmd_a1);
            ok = api_req(g_host, g_https_port, g_token, "/admin/kick", body, &sb);
            if (ok) printf("切断しました: %s\n", sb.data ? sb.data : "");
        } else if (strcmp(cmd, "--transfer") == 0) {
            snprintf(body, sizeof body, "{\"device\":\"%s\",\"to\":\"%s\"}", cmd_a1, cmd_a2);
            ok = api_req(g_host, g_https_port, g_token, "/admin/transfer", body, &sb);
            if (ok) printf("利用権を %s へ移しました (10分以内に接続してください)\n", cmd_a2);
        }
        free(sb.data);
        return ok ? 0 : 1;
    }
    if (g_admin_flag) fprintf(stderr, "管理者としてログインしています\n");

    fetch_devices(g_host, g_https_port, g_token);
    const char *initial = device;
    if (!initial) {
        for (int i = 0; i < g_num_devices; i++)
            if (strcmp(g_devices[i].state, "device") == 0) { initial = g_devices[i].serial; ui_sel_dev = i; break; }
    } else {
        for (int i = 0; i < g_num_devices; i++)
            if (strcmp(g_devices[i].serial, initial) == 0) ui_sel_dev = i;
    }
    if (initial) snprintf(g_cur_serial, sizeof g_cur_serial, "%s", initial);

    if (!sdl_ready && !sdl_setup(&win, 1180, 780)) return 1;
    if (!g_win) g_win = win;
    if (!gui_mode) upd_start_check(); /* CLI 起動時も自動確認 (通知のみ) */

    /* 端末が明示指定された場合だけ自動接続する。それ以外は
       端末一覧を出して、ユーザーが選んでから接続する */
    if (initial && device) start_session_ui(initial);
    else if (initial) set_status("一覧から接続する端末を選んでください");
    else set_status("端末が見つかりません");

    bool pressing = false;
    bool rpressing = false;
    double scroll_acc = 0;
    Uint32 stat_tick = SDL_GetTicks();
    Uint32 dev_refresh_tick = SDL_GetTicks();
    long prev_bytes = 0, prev_frames = 0;

    while (app_running) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) {
                app_running = false;
            } else if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_LEFT) {
                int mx = e.button.x, my = e.button.y;
                bool consumed = false;
                if (adm_open) {
                    /* 管理パネル表示中はパネルのボタンだけ受ける */
                    for (int i = adm_nhits - 1; i >= 0; i--) {
                        if (in_rect(mx, my, adm_hits[i].r)) {
                            adm_handle_action(adm_hits[i].action, adm_hits[i].arg);
                            break;
                        }
                    }
                    consumed = true;
                }
                for (int i = nhits - 1; i >= 0 && !consumed; i--) {
                    if (!in_rect(mx, my, hits[i].r)) continue;
                    int a = hits[i].action;
                    if (ui_dropdown && a != ACT_DEVICE && a != ACT_DEV_MENU) break;
                    if (a == ACT_DRAG_BAR || a == ACT_DRAG_PILL || a == ACT_DRAG_TR) {
                        fb_drag = (a == ACT_DRAG_BAR) ? 1 : (a == ACT_DRAG_PILL) ? 2 : 3;
                        int ax = (a == ACT_DRAG_BAR) ? fb_bar_eff.x
                               : (a == ACT_DRAG_PILL) ? fb_pill_x : fb_tr_eff_x;
                        int ay = (a == ACT_DRAG_BAR) ? fb_bar_eff.y
                               : (a == ACT_DRAG_PILL) ? fb_pill_y : fb_tr_y;
                        fb_grab_dx = mx - ax;
                        fb_grab_dy = my - ay;
                    } else if (a == ACT_SLIDER_BR || a == ACT_SLIDER_MS) {
                        drag_slider = (a == ACT_SLIDER_BR) ? 1 : 2;
                        apply_slider(drag_slider - 1, mx);
                    } else {
                        do_action(a, hits[i].arg);
                    }
                    consumed = true;
                }
                if (ui_dropdown && !consumed) { ui_dropdown = false; consumed = true; }
                if (!consumed && session_alive && in_rect(mx, my, g_fit)) {
                    int vx, vy;
                    if (map_to_video(mx, my, &vx, &vy)) {
                        pressing = true;
                        send_touch2(0, vx, vy, 1, 1);
                    }
                }
            } else if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_RIGHT) {
                /* 右クリックは「戻る」ではなく、右クリックとして端末へ送る */
                if (session_alive && in_rect(e.button.x, e.button.y, g_fit)) {
                    int vx, vy;
                    if (map_to_video(e.button.x, e.button.y, &vx, &vy)) {
                        rpressing = true;
                        send_touch2(0, vx, vy, 2, 2);
                    }
                }
            } else if (e.type == SDL_MOUSEBUTTONUP && e.button.button == SDL_BUTTON_RIGHT) {
                if (rpressing) {
                    rpressing = false;
                    int vx, vy;
                    if (map_to_video(e.button.x, e.button.y, &vx, &vy)) send_touch2(1, vx, vy, 2, 0);
                }
            } else if (e.type == SDL_MOUSEBUTTONUP && e.button.button == SDL_BUTTON_LEFT) {
                fb_drag = 0;
                if (drag_slider) {
                    drag_slider = 0;
                    if (slider_dirty) {
                        slider_dirty = false;
                        g_bitrate = drag_br;
                        g_maxsize = drag_ms;
                        if (session_alive) start_session_ui(g_cur_serial);
                        set_status("画質を変更して再接続しました");
                    }
                }
                if (pressing) {
                    pressing = false;
                    int vx, vy;
                    if (map_to_video(e.button.x, e.button.y, &vx, &vy)) send_touch2(1, vx, vy, 1, 0);
                }
            } else if (e.type == SDL_MOUSEMOTION) {
                if (fb_drag) {
                    int ww, hh;
                    SDL_GetWindowSize(win, &ww, &hh);
                    int nx = e.motion.x - fb_grab_dx, ny = e.motion.y - fb_grab_dy;
                    if (nx < 0) nx = 0;
                    if (ny < 0) ny = 0;
                    if (fb_drag == 1) {
                        if (nx > ww - fb_bar_eff.w) nx = ww - fb_bar_eff.w;
                        if (ny > hh - fb_bar_eff.h) ny = hh - fb_bar_eff.h;
                        fb_bar_x = nx; fb_bar_y = ny;
                    } else if (fb_drag == 2) {
                        if (nx > ww - 60) nx = ww - 60;
                        if (ny > hh - 34) ny = hh - 34;
                        fb_pill_x = nx; fb_pill_y = ny;
                    } else {
                        if (nx > ww - 128) nx = ww - 128;
                        if (ny > hh - 34) ny = hh - 34;
                        fb_tr_x = nx; fb_tr_y = ny;
                    }
                } else if (drag_slider) {
                    apply_slider(drag_slider - 1, e.motion.x);
                } else if (pressing) {
                    int vx, vy;
                    if (map_to_video(e.motion.x, e.motion.y, &vx, &vy)) send_touch2(2, vx, vy, 0, 1);
                } else if (rpressing) {
                    int vx, vy;
                    if (map_to_video(e.motion.x, e.motion.y, &vx, &vy)) send_touch2(2, vx, vy, 0, 2);
                }
            } else if (e.type == SDL_MOUSEWHEEL) {
                int wmx, wmy;
                SDL_GetMouseState(&wmx, &wmy);
                if ((ui_mode == MODE_A || ui_mode == MODE_AR) && sb_max_scroll > 0
                        && in_rect(wmx, wmy, sb_view)) {
                    /* サイドバー中段のスクロール (端末へは送らない) */
                    sb_scroll -= (int)(e.wheel.preciseY * 38);
                    if (sb_scroll < 0) sb_scroll = 0;
                    if (sb_scroll > sb_max_scroll) sb_scroll = sb_max_scroll;
                } else if (session_alive && !ui_text_open) {
                    int mx, my;
                    SDL_GetMouseState(&mx, &my);
                    if (in_rect(mx, my, g_fit)) {
                        scroll_acc += e.wheel.preciseY;
                        int total = (int)scroll_acc;
                        if (total != 0) {
                            scroll_acc -= total;
                            int v = -total;
                            if (ui_scroll_invert) v = -v;
                            int vx, vy;
                            if (map_to_video(mx, my, &vx, &vy)) send_scroll(vx, vy, v, 0);
                        }
                    }
                }
            } else if (e.type == SDL_TEXTINPUT) {
                if (adm_open) {
                    char *f = adm_focus == 0 ? adm_new_user : adm_new_pass;
                    size_t cap = adm_focus == 0 ? sizeof adm_new_user : sizeof adm_new_pass;
                    if (strlen(f) + strlen(e.text.text) < cap) strcat(f, e.text.text);
                } else if (ui_text_open) {
                    size_t cur = strlen(ui_text_buf), add = strlen(e.text.text);
                    if (cur + add < sizeof ui_text_buf) strcat(ui_text_buf, e.text.text);
                }
            } else if (e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) {
                SDL_Keycode sym = e.key.keysym.sym;
                bool down = e.type == SDL_KEYDOWN;
                if (down && sym == SDLK_F8 && g_admin_flag) {
                    if (adm_open) adm_open = false;
                    else adm_open_panel();
                }
                else if (adm_open) {
                    if (down) {
                        char *f = adm_focus == 0 ? adm_new_user : adm_new_pass;
                        if (sym == SDLK_ESCAPE) adm_open = false;
                        else if (sym == SDLK_TAB) adm_focus = 1 - adm_focus;
                        else if (sym == SDLK_BACKSPACE) {
                            int n = (int)strlen(f);
                            if (n) f[u8_prev(f, n)] = 0;
                        } else if (sym == SDLK_RETURN || sym == SDLK_KP_ENTER) {
                            if (adm_focus == 0) adm_focus = 1;
                            else adm_do_create();
                        } else if (sym == SDLK_v && (e.key.keysym.mod & (KMOD_CTRL | KMOD_GUI))) {
                            char *clip = SDL_GetClipboardText();
                            if (clip) {
                                size_t cap = adm_focus == 0 ? sizeof adm_new_user : sizeof adm_new_pass;
                                size_t cur = strlen(f);
                                for (char *p = clip; *p && cur < cap - 1; p++)
                                    if (*p != '\r' && *p != '\n') f[cur++] = *p;
                                f[cur] = 0;
                                SDL_free(clip);
                            }
                        }
                    }
                }
                else if (down && sym == SDLK_F5) ui_mode = MODE_A;
                else if (down && sym == SDLK_F6) ui_mode = MODE_B;
                else if (down && sym == SDLK_F7) ui_mode = MODE_C;
                else if (down && sym == SDLK_F9) ui_mode = MODE_AR;
                else if (down && sym == SDLK_F2) do_action(ACT_TOG_DISP, 0);
                else if (down && sym == SDLK_F4) do_action(ACT_ZENHAN, 0);
                else if (down && sym == SDLK_F10) do_action(ACT_UNLOCK, 0);
                else if (down && sym == SDLK_r && (e.key.keysym.mod & KMOD_CTRL)) do_action(ACT_ROTATE, 0);
                else if (down && sym == SDLK_TAB && (e.key.keysym.mod & KMOD_CTRL))
                    cycle_device((e.key.keysym.mod & KMOD_SHIFT) ? -1 : 1);
                else if (down && (e.key.keysym.mod & KMOD_ALT) && sym >= SDLK_1 && sym <= SDLK_9) {
                    int idx = (int)(sym - SDLK_1);
                    if (idx < g_num_devices) do_action(ACT_DEVICE, idx);
                }
                else if (ui_text_open) {
                    if (down && (sym == SDLK_RETURN || sym == SDLK_KP_ENTER)) do_action(ACT_TEXT_SEND, 0);
                    else if (down && sym == SDLK_BACKSPACE) utf8_pop(ui_text_buf);
                    else if (down && sym == SDLK_ESCAPE) do_action(ACT_TEXT_CLOSE, 0);
                    else if (down && sym == SDLK_v && (e.key.keysym.mod & (KMOD_CTRL | KMOD_GUI))) {
                        /* 貼り付け (Ctrl+V): 改行は落として末尾に足す */
                        char *clip = SDL_GetClipboardText();
                        if (clip) {
                            size_t cur = strlen(ui_text_buf);
                            for (char *p = clip; *p && cur < sizeof ui_text_buf - 1; p++)
                                if (*p != '\r' && *p != '\n') ui_text_buf[cur++] = *p;
                            ui_text_buf[cur] = 0;
                            SDL_free(clip);
                        }
                    }
                } else if (session_alive && sym == SDLK_v && (e.key.keysym.mod & (KMOD_CTRL | KMOD_GUI))) {
                    /* Ctrl+V: PC のクリップボードを端末へ送って貼り付ける。
                       キーを離したときもここで消費し、端末へ素のキーアップを送らない */
                    if (down) {
                        char *clip = SDL_GetClipboardText();
                        if (clip && clip[0]) {
                            send_set_clipboard(clip, true);
                            clip_remember(&last_pc_clip, clip);
                            set_status("PCのクリップボードを端末へ貼り付けました");
                        }
                        if (clip) SDL_free(clip);
                    }
                } else if (session_alive && sym == SDLK_c && (e.key.keysym.mod & (KMOD_CTRL | KMOD_GUI))) {
                    /* Ctrl+C: 端末でコピーさせて PC のクリップボードへ取り込む */
                    if (down) {
                        send_get_clipboard(1);
                        set_status("端末のクリップボードを取り込んでいます");
                    }
                } else if (sym == SDLK_ESCAPE) {
                    if (down) {
                        if (ui_dropdown) ui_dropdown = false;
                        else send_back();
                    }
                } else {
                    Uint16 m = e.key.keysym.mod;
                    int need_shift = 0;
                    int kc = -1;
                    bool translated = false;
                    /* JIS 配列: 物理位置から意図した文字を復元する。
                       Ctrl/Alt/GUI 併用時はショートカット優先で変換しない */
                    if (!(m & (KMOD_CTRL | KMOD_ALT | KMOD_GUI))) {
                        int tc = 0;
                        if (jis_translate(e.key.keysym.scancode,
                                          (m & KMOD_SHIFT) != 0, &tc)) {
                            translated = true;
                            if (tc == -2) {
                                /* 半角/全角キー: ボタンと同じ経路を通し、
                                   推定状態の反転とステータス表示も揃える。
                                   キーアップでは送らず、押下で tap を送る */
                                if (down) do_zenhan();
                                kc = -1;
                            }
                            else if (tc > 0)
                                kc = android_keycode_m((SDL_Keycode)tc, &need_shift);
                            /* tc == 0 は文字が出ない組合せなので送らない */
                        }
                    }
                    if (!translated) kc = android_keycode_m(sym, &need_shift);
                    if (kc >= 0) {
                        uint32_t meta = 0;
                        /* 変換時は変換先の組合せが要る Shift だけを付ける
                           (物理 Shift をそのまま付けると文字が化ける) */
                        bool shift = translated ? (need_shift != 0)
                                                : ((m & KMOD_SHIFT) || need_shift);
                        if (shift) meta |= 0x1 | 0x40;              /* SHIFT_ON|LEFT */
                        if (m & KMOD_CTRL) meta |= 0x1000 | 0x2000;  /* CTRL_ON|LEFT */
                        if (m & KMOD_ALT) meta |= 0x2 | 0x10;        /* ALT_ON|LEFT */
                        send_key_meta(down ? 0 : 1, (uint32_t)kc, meta);
                    }
                }
            }
        }

        session_poll();
        rotate_poll();
        unlock_step();
        clipboard_sync_step();
        update_poll();

        /* 接続直後の自動消灯 (2回送ってサーバー起動時の点灯に勝つ) */
        if (auto_off_pending && disp_off_at && SDL_GetTicks() >= disp_off_at) {
            disp_off_at = 0;
            if (session_alive) {
                send_display_power(false);
                ui_disp_on = false;
            }
        }
        if (auto_off_pending && disp_off2_at && SDL_GetTicks() >= disp_off2_at) {
            disp_off2_at = 0;
            auto_off_pending = false;
            if (session_alive) {
                send_display_power(false);
                ui_disp_on = false;
            }
        }
        /* 統計 (500ms ごと) */
        Uint32 now = SDL_GetTicks();
        if (now - stat_tick >= 500) {
            double dt = (now - stat_tick) / 1000.0;
            ui_fps = (int)((stat_frames - prev_frames) / dt);
            ui_mbps = (stat_bytes - prev_bytes) * 8.0 / dt / 1000000.0;
            prev_frames = stat_frames;
            prev_bytes = stat_bytes;
            stat_tick = now;
        }
        /* 半角/全角トグル後の前倒し更新 (約1.5秒後): 実状態を取得して
           推定表示を上書き・訂正する */
        if (g_ime_fetch_due && (int32_t)(now - g_ime_fetch_due) >= 0) {
            g_ime_fetch_due = 0;
            dev_refresh_tick = now;
            fetch_devices(g_host, g_https_port, g_token);
        }
        /* 端末一覧の定期更新 (15秒ごと)。バッテリー残量などの変化を
           操作中でもサイドバーやカードへ反映するため。中継側にも
           キャッシュがあるので負荷は小さい */
        if (now - dev_refresh_tick >= 15000) {
            dev_refresh_tick = now;
            fetch_devices(g_host, g_https_port, g_token);
        }

        /* 持ち手カーソル: ホバー中は開いた手、ドラッグ中は掴んだ手、
           それ以外は矢印。ホバー判定は前フレームのヒット一覧を
           クリックと同じ優先順位 (逆順 = 最前面が勝つ) で走査し、
           最前面の要素がドラッグ領域のときだけ開いた手にする。
           ドラッグ領域はフローティング (モードB) にしか無い */
        {
            static SDL_Cursor *cur_active = NULL;
            SDL_Cursor *want = cur_arrow;
            if (fb_drag != 0) {
                want = cur_grabbing;
            } else if (ui_mode == MODE_B && !adm_open) {
                for (int i = nhits - 1; i >= 0; i--) {
                    SDL_Rect r = hits[i].r;
                    if (ui_mouse_x < r.x || ui_mouse_x >= r.x + r.w ||
                        ui_mouse_y < r.y || ui_mouse_y >= r.y + r.h)
                        continue;
                    if (hits[i].action == ACT_DRAG_BAR ||
                        hits[i].action == ACT_DRAG_PILL ||
                        hits[i].action == ACT_DRAG_TR)
                        want = cur_grab;
                    break;
                }
            }
            if (want && want != cur_active) {
                SDL_SetCursor(want);
                cur_active = want;
            }
        }

        int W, H;
        SDL_GetWindowSize(win, &W, &H);
        render_frame(W, H);
        SDL_Delay(5);
    }

    app_running = false;
    session_stop();
    for (int i = 0; i < IC_COUNT; i++) if (icons[i]) SDL_DestroyTexture(icons[i]);
    if (video_texture) SDL_DestroyTexture(video_texture);
    if (font12) TTF_CloseFont(font12);
    if (font13) TTF_CloseFont(font13);
    if (font15) TTF_CloseFont(font15);
    if (font20) TTF_CloseFont(font20);
    TTF_Quit();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}

#ifdef _WIN32
/* Windows GUIサブシステム用エントリ (コンソールを出さない) */
#include <windows.h>
int WINAPI WinMain(HINSTANCE h, HINSTANCE p, LPSTR c, int s) {
    (void)h; (void)p; (void)c; (void)s;
    return main(__argc, __argv);
}
#endif
