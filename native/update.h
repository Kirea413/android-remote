/* update.h — GitHub Releases ベースの自動アップデート。
 * 単一 TU 構成 (main.c だけをコンパイルする) に合わせたヘッダ実装。
 *
 * 仕組み:
 *   - 確認: GET https://api.github.com/repos/<UPDATE_REPO>/releases/latest
 *     の tag_name と APP_VERSION を比べ、新しいものがある場合だけ知らせる。
 *     勝手にダウンロードや再起動はしない (適用はユーザーの明示操作から)。
 *   - チャネル判定: 実行ファイルの近くのマーカーで判別する。
 *       installer.marker → インストーラー版
 *       portable.marker  → ポータブル版
 *     探す場所は exe と同じフォルダから最大4階層上まで (.app バンドル内や
 *     バンドルの隣に置かれた場合にも対応)。
 *     どちらも無ければポータブル版として扱う (従来の zip 配布互換)。
 *   - ポータブルの適用: アセット (zip / tar.gz) をダウンロードし、
 *     本体終了後にファイルを置き換えて再起動する小さなヘルパー
 *     (Windows は .bat、POSIX は .sh) を起動して本体は終了する。
 *     remote-client.ini はユーザーの設定なので置き換え対象から外す。
 *   - インストーラー (Windows) の適用: インストーラー exe を
 *     ダウンロードして起動し、本体は終了する (置き換えは Inno Setup 側)。
 *   - 通信は libcurl のみ。証明書検証は既定 (有効) のまま使う。
 */
#ifndef AR_UPDATE_H
#define AR_UPDATE_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <curl/curl.h>
#include "version.h"

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#define AR_SEP '\\'
#else
#include <unistd.h>
#define AR_SEP '/'
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

typedef enum { AR_CH_PORTABLE = 0, AR_CH_INSTALLER = 1 } ar_channel_t;

/* ---------- バージョン比較 ("v1.2.0" / "1.2" 等、欠けた要素は 0) ---------- */
static void ar_parse_ver(const char *s, int out[4]) {
    for (int i = 0; i < 4; i++) out[i] = 0;
    if (!s) return;
    if (*s == 'v' || *s == 'V') s++;
    for (int i = 0; i < 4 && *s; i++) {
        int n = 0;
        bool any = false;
        while (*s >= '0' && *s <= '9') { n = n * 10 + (*s - '0'); s++; any = true; }
        out[i] = any ? n : 0;
        if (*s == '.') s++;
        else break;
    }
}
static int ar_version_cmp(const char *a, const char *b) {
    int va[4], vb[4];
    ar_parse_ver(a, va);
    ar_parse_ver(b, vb);
    for (int i = 0; i < 4; i++)
        if (va[i] != vb[i]) return va[i] < vb[i] ? -1 : 1;
    return 0;
}

/* ---------- 配布アセット名 (ワークフローの成果物名と一致させる) ---------- */
static const char *ar_asset_name(ar_channel_t ch) {
#if defined(_WIN32)
    return ch == AR_CH_INSTALLER ? "android-remote-windows-installer.exe"
                                 : "android-remote-windows-portable.zip";
#elif defined(__APPLE__)
    (void)ch;
    return "android-remote-macos.zip";
#else
    (void)ch;
    return "android-remote-linux.tar.gz";
#endif
}

/* ---------- 実行ファイルの場所 ---------- */
static bool ar_exe_path(char *out, size_t cap) {
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, out, (DWORD)cap);
    return n > 0 && n < cap;
#elif defined(__APPLE__)
    uint32_t sz = (uint32_t)cap;
    return _NSGetExecutablePath(out, &sz) == 0;
#else
    ssize_t n = readlink("/proc/self/exe", out, cap - 1);
    if (n <= 0) return false;
    out[n] = 0;
    return true;
#endif
}
static bool ar_exe_dir(char *out, size_t cap) {
    if (!ar_exe_path(out, cap)) return false;
    char *s = strrchr(out, '/');
    char *s2 = strrchr(out, '\\');
    if (s2 && (!s || s2 > s)) s = s2;
    if (!s) return false;
    s[1] = 0; /* 末尾の区切りを残す */
    return true;
}
static void ar_exe_name(char *out, size_t cap) {
    char p[1200];
    if (!ar_exe_path(p, sizeof p)) { snprintf(out, cap, "remote-client"); return; }
    const char *s = strrchr(p, '/');
    const char *s2 = strrchr(p, '\\');
    if (s2 && (!s || s2 > s)) s = s2;
    snprintf(out, cap, "%s", s ? s + 1 : p);
}
static void ar_join(char *out, size_t cap, const char *dir, const char *name) {
    size_t n = strlen(dir);
    if (n && dir[n - 1] != '/' && dir[n - 1] != '\\')
        snprintf(out, cap, "%s%c%s", dir, AR_SEP, name);
    else
        snprintf(out, cap, "%s%s", dir, name);
}
static void ar_temp_dir(char *out, size_t cap) {
#ifdef _WIN32
    DWORD n = GetTempPathA((DWORD)cap, out);
    if (!n || n >= cap) snprintf(out, cap, ".\\");
#else
    const char *t = getenv("TMPDIR");
    snprintf(out, cap, "%s", (t && *t) ? t : "/tmp");
#endif
}
static bool ar_file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f) { fclose(f); return true; }
    return false;
}

/* ---------- チャネル判定 ---------- */
static void ar_parent_dir(char *dir) { /* その場で1つ上へ (末尾の区切りは残す) */
    size_t n = strlen(dir);
    while (n > 1 && (dir[n - 1] == '/' || dir[n - 1] == '\\')) dir[--n] = 0;
    char *s = strrchr(dir, '/');
    char *s2 = strrchr(dir, '\\');
    if (s2 && (!s || s2 > s)) s = s2;
    if (s) s[1] = 0;
    else dir[0] = 0;
}
static ar_channel_t ar_detect_channel_in(const char *dir) {
    char cur[1200];
    snprintf(cur, sizeof cur, "%s", dir);
    size_t n = strlen(cur);
    if (n && cur[n - 1] != '/' && cur[n - 1] != '\\' && n + 2 < sizeof cur) {
        cur[n] = AR_SEP;
        cur[n + 1] = 0;
    }
    for (int i = 0; i < 4; i++) {
        char p[1400];
        ar_join(p, sizeof p, cur, "installer.marker");
        if (ar_file_exists(p)) return AR_CH_INSTALLER;
        ar_join(p, sizeof p, cur, "portable.marker");
        if (ar_file_exists(p)) return AR_CH_PORTABLE;
        char before[1200];
        snprintf(before, sizeof before, "%s", cur);
        ar_parent_dir(cur);
        if (!cur[0] || strcmp(before, cur) == 0) break;
    }
    return AR_CH_PORTABLE; /* マーカー無しは従来の zip 配布 = ポータブル扱い */
}
static ar_channel_t ar_detect_channel(void) {
    char dir[1200];
    if (!ar_exe_dir(dir, sizeof dir)) return AR_CH_PORTABLE;
    return ar_detect_channel_in(dir);
}

/* ---------- GitHub Releases の応答パース (簡易) ---------- */
static bool ar_json_str_after(const char *p, const char *key, char *out, size_t cap) {
    char pat[128];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *k = strstr(p, pat);
    if (!k) return false;
    const char *c = strchr(k + strlen(pat), ':');
    if (!c) return false;
    const char *q = strchr(c, '"');
    if (!q) return false;
    q++;
    size_t i = 0;
    while (*q && *q != '"' && i + 1 < cap) {
        if (*q == '\\' && q[1]) q++; /* エスケープは素通しで落とす */
        out[i++] = *q++;
    }
    out[i] = 0;
    return i > 0;
}
static bool ar_parse_release(const char *json, const char *asset_name,
                             char *tag, size_t tcap, char *url, size_t ucap) {
    if (!ar_json_str_after(json, "tag_name", tag, tcap)) return false;
    /* 対象アセットの "name" の後ろにある browser_download_url を引く */
    char pat[300];
    snprintf(pat, sizeof pat, "\"%s\"", asset_name);
    const char *a = strstr(json, pat);
    if (!a) return false;
    return ar_json_str_after(a, "browser_download_url", url, ucap);
}

/* ---------- HTTP (libcurl。証明書検証は有効のまま) ---------- */
struct ar_sbuf { char *buf; size_t len, cap; };
static size_t ar_write_cb(void *ptr, size_t size, size_t nmemb, void *ud) {
    struct ar_sbuf *sb = (struct ar_sbuf *)ud;
    size_t add = size * nmemb;
    if (sb->len + add + 1 > sb->cap) {
        size_t nc = (sb->len + add + 1) * 2;
        char *nb = (char *)realloc(sb->buf, nc);
        if (!nb) return 0;
        sb->buf = nb;
        sb->cap = nc;
    }
    memcpy(sb->buf + sb->len, ptr, add);
    sb->len += add;
    sb->buf[sb->len] = 0;
    return add;
}
static void ar_curl_common(CURL *c) {
    char ua[64];
    snprintf(ua, sizeof ua, APP_NAME "/" APP_VERSION);
    curl_easy_setopt(c, CURLOPT_USERAGENT, ua);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
    /* SSL の検証は無効化しない (既定値のまま) */
}
static bool ar_fetch_latest(ar_channel_t ch, char *tag, size_t tcap,
                            char *url, size_t ucap, char *err, size_t ecap) {
    bool ok = false;
    CURL *c = curl_easy_init();
    if (!c) { snprintf(err, ecap, "curl を初期化できません"); return false; }
    struct ar_sbuf sb = {NULL, 0, 0};
    struct curl_slist *hdr = NULL;
    hdr = curl_slist_append(hdr, "Accept: application/vnd.github+json");
    curl_easy_setopt(c, CURLOPT_URL, UPDATE_API_URL);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, ar_write_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &sb);
    ar_curl_common(c);
    CURLcode rc = curl_easy_perform(c);
    if (rc != CURLE_OK) {
        snprintf(err, ecap, "更新確認の通信に失敗 (%s)", curl_easy_strerror(rc));
    } else {
        long http = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
        if (http != 200) {
            snprintf(err, ecap, "更新確認に失敗 (HTTP %ld)", http);
        } else if (sb.buf && ar_parse_release(sb.buf, ar_asset_name(ch), tag, tcap, url, ucap)) {
            ok = true;
        } else {
            snprintf(err, ecap, "リリース情報の解析に失敗");
        }
    }
    curl_slist_free_all(hdr);
    curl_easy_cleanup(c);
    free(sb.buf);
    return ok;
}
static bool ar_download(const char *url, const char *dest, char *err, size_t ecap) {
    FILE *f = fopen(dest, "wb");
    if (!f) { snprintf(err, ecap, "一時ファイルを作れません"); return false; }
    CURL *c = curl_easy_init();
    if (!c) { fclose(f); snprintf(err, ecap, "curl を初期化できません"); return false; }
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L); /* 署名付き URL へ転送される */
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
    ar_curl_common(c);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 300L);
    CURLcode rc = curl_easy_perform(c);
    curl_easy_cleanup(c);
    fclose(f);
    if (rc != CURLE_OK) {
        snprintf(err, ecap, "ダウンロードに失敗 (%s)", curl_easy_strerror(rc));
        remove(dest);
        return false;
    }
    return true;
}

/* ---------- 更新の適用 ---------- */
#ifdef _WIN32
static bool ar_spawn_detached(char *cmdline) {
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    memset(&pi, 0, sizeof pi);
    if (!CreateProcessA(NULL, cmdline, NULL, NULL, FALSE,
                        CREATE_NEW_PROCESS_GROUP | DETACHED_PROCESS,
                        NULL, NULL, &si, &pi))
        return false;
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return true;
}
#endif

static bool ar_apply_portable(const char *pkg, char *err, size_t ecap) {
    char dir[1200], name[256], tmp[1200];
    if (!ar_exe_dir(dir, sizeof dir)) { snprintf(err, ecap, "実行ファイルの場所が分かりません"); return false; }
    ar_exe_name(name, sizeof name);
    ar_temp_dir(tmp, sizeof tmp);
    long pid =
#ifdef _WIN32
        (long)GetCurrentProcessId();
#else
        (long)getpid();
#endif
#ifdef _WIN32
    char script[1400], work[1400];
    ar_join(script, sizeof script, tmp, "ar_update.bat");
    ar_join(work, sizeof work, tmp, "ar_update_work");
    /* 末尾の区切りを落とした DEST を作る */
    char dest[1200];
    snprintf(dest, sizeof dest, "%s", dir);
    size_t dn = strlen(dest);
    while (dn > 1 && (dest[dn - 1] == '/' || dest[dn - 1] == '\\')) dest[--dn] = 0;
    FILE *f = fopen(script, "w");
    if (!f) { snprintf(err, ecap, "更新用スクリプトを作れません"); return false; }
    fprintf(f, "@echo off\r\n");
    fprintf(f, "powershell -NoProfile -Command \"while (Get-Process -Id %ld -ErrorAction SilentlyContinue) { Start-Sleep -Milliseconds 300 }\"\r\n", pid);
    fprintf(f, "powershell -NoProfile -Command \"Expand-Archive -Force -LiteralPath '%s' -DestinationPath '%s'\"\r\n", pkg, work);
    fprintf(f, "robocopy \"%s\" \"%s\" /E /XF remote-client.ini >nul\r\n", work, dest);
    fprintf(f, "start \"\" \"%s\\%s\"\r\n", dest, name);
    fclose(f);
    char cmd[1600];
    snprintf(cmd, sizeof cmd, "cmd.exe /c \"%s\"", script);
    if (!ar_spawn_detached(cmd)) { snprintf(err, ecap, "更新用スクリプトを起動できません"); return false; }
    return true;
#else
    char script[1400];
    ar_join(script, sizeof script, tmp, "ar_update.sh");
    FILE *f = fopen(script, "w");
    if (!f) { snprintf(err, ecap, "更新用スクリプトを作れません"); return false; }
    fprintf(f, "#!/bin/sh\n");
    fprintf(f, "PID=%ld\nPKG=\"%s\"\nDEST=\"%s\"\nEXE=\"%s\"\n", pid, pkg, dir, name);
    fprintf(f, "while kill -0 \"$PID\" 2>/dev/null; do sleep 0.3; done\n");
    fprintf(f, "WORK=$(mktemp -d)\n");
    fprintf(f, "case \"$PKG\" in\n");
    fprintf(f, "  *.zip) unzip -o -q \"$PKG\" -d \"$WORK\" ;;\n");
    fprintf(f, "  *.tar.gz) tar -xzf \"$PKG\" -C \"$WORK\" ;;\n");
    fprintf(f, "esac\n");
#ifdef __APPLE__
    /* .app バンドルごと差し替える (DEST は Contents/MacOS の中) */
    fprintf(f, "if [ -d \"$WORK/RemoteClient.app\" ]; then\n");
    fprintf(f, "  APPDIR=$(dirname \"$(dirname \"$(dirname \"$DEST\")\")\")\n");
    fprintf(f, "  rm -rf \"$APPDIR/RemoteClient.app\"\n");
    fprintf(f, "  cp -R \"$WORK/RemoteClient.app\" \"$APPDIR/\"\n");
    fprintf(f, "  open \"$APPDIR/RemoteClient.app\"\n");
    fprintf(f, "  exit 0\n");
    fprintf(f, "fi\n");
#endif
    /* remote-client.ini は保持する (ユーザーの接続先・テーマ設定) */
    fprintf(f, "(cd \"$WORK\" && tar cf - --exclude=remote-client.ini .) | (cd \"$DEST\" && tar xf -)\n");
    fprintf(f, "chmod +x \"$DEST$EXE\" 2>/dev/null\n");
    fprintf(f, "nohup \"$DEST$EXE\" >/dev/null 2>&1 &\n");
    fclose(f);
    char cmd[1600];
    snprintf(cmd, sizeof cmd, "nohup /bin/sh \"%s\" >/dev/null 2>&1 &", script);
    if (system(cmd) != 0) { snprintf(err, ecap, "更新用スクリプトを起動できません"); return false; }
    return true;
#endif
}

static bool ar_apply_installer(const char *pkg, char *err, size_t ecap) {
#ifdef _WIN32
    char cmd[1600];
    snprintf(cmd, sizeof cmd, "\"%s\" /SILENT /CLOSEAPPLICATIONS", pkg);
    if (!ar_spawn_detached(cmd)) { snprintf(err, ecap, "インストーラーを起動できません"); return false; }
    return true;
#else
    (void)pkg;
    snprintf(err, ecap, "インストーラー形式は Windows のみです");
    return false;
#endif
}

/* ダウンロード済みパッケージをチャネルに応じて適用する。
 * true を返したら呼び出し側は速やかに終了すること (置き換えは
 * ヘルパー/インストーラーが本体終了後に行う)。 */
static bool ar_apply_update(const char *pkg, ar_channel_t ch, char *err, size_t ecap) {
    if (ch == AR_CH_INSTALLER) return ar_apply_installer(pkg, err, ecap);
    return ar_apply_portable(pkg, err, ecap);
}

#endif /* AR_UPDATE_H */
