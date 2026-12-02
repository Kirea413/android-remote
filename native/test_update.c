/* test_update.c — update.h の単体テスト (バージョン比較・リリース応答
 * パース・チャネル判定・アセット選択)。ネットワークは使わない。
 *   gcc -O2 -o /tmp/test_update test_update.c -lcurl && /tmp/test_update
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <sys/stat.h>
#include <sys/types.h>
#include "update.h"

static int fails = 0;
#define CHECK(cond) do { \
    if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fails++; } \
} while (0)

static void test_version_cmp(void) {
    CHECK(ar_version_cmp("1.1.0", "1.2.0") < 0);
    CHECK(ar_version_cmp("1.2.0", "1.1.0") > 0);
    CHECK(ar_version_cmp("v1.2.0", "1.2.0") == 0);
    CHECK(ar_version_cmp("1.10.0", "1.9.0") > 0);
    CHECK(ar_version_cmp("1.1", "1.1.0") == 0);
    CHECK(ar_version_cmp("2.0.0", "1.9.9") > 0);
    CHECK(ar_version_cmp("1.1.0", "1.1.0") == 0);
    CHECK(ar_version_cmp("v2", "1.9.9") > 0);
    CHECK(ar_version_cmp("1.0.1", "1.0.0") > 0);
    CHECK(ar_version_cmp("", "0.0.1") < 0);
}

static const char *SAMPLE_JSON =
    "{\"url\":\"https://api.github.com/repos/OWNER/android-remote/releases/1\","
    "\"tag_name\":\"v1.2.0\",\"name\":\"Release 1.2.0\",\"draft\":false,"
    "\"assets\":["
    "{\"name\":\"android-remote-windows-portable.zip\",\"browser_download_url\":\"https://github.com/OWNER/android-remote/releases/download/v1.2.0/android-remote-windows-portable.zip\"},"
    "{\"name\":\"android-remote-windows-installer.exe\",\"browser_download_url\":\"https://github.com/OWNER/android-remote/releases/download/v1.2.0/android-remote-windows-installer.exe\"},"
    "{\"name\":\"android-remote-macos.zip\",\"browser_download_url\":\"https://github.com/OWNER/android-remote/releases/download/v1.2.0/android-remote-macos.zip\"},"
    "{\"name\":\"android-remote-linux.tar.gz\",\"browser_download_url\":\"https://github.com/OWNER/android-remote/releases/download/v1.2.0/android-remote-linux.tar.gz\"}"
    "]}";

static void test_parse(void) {
    char tag[64], url[600];
    CHECK(ar_parse_release(SAMPLE_JSON, "android-remote-linux.tar.gz",
                           tag, sizeof tag, url, sizeof url));
    CHECK(strcmp(tag, "v1.2.0") == 0);
    CHECK(strstr(url, "android-remote-linux.tar.gz") != NULL);
    CHECK(ar_parse_release(SAMPLE_JSON, "android-remote-windows-installer.exe",
                           tag, sizeof tag, url, sizeof url));
    CHECK(strstr(url, "windows-installer.exe") != NULL);
    CHECK(!ar_parse_release(SAMPLE_JSON, "no-such-asset.zip",
                            tag, sizeof tag, url, sizeof url));
    CHECK(!ar_parse_release("{\"no_tag\":1}", "android-remote-linux.tar.gz",
                            tag, sizeof tag, url, sizeof url));
    /* 新旧判定と組み合わせる */
    CHECK(ar_version_cmp("v1.2.0", APP_VERSION) > 0);
}

static void touch(const char *path) {
    FILE *f = fopen(path, "w");
    if (f) fclose(f);
}

static void test_channel(void) {
    char base[] = "/tmp/ar_ch_test_XXXXXX";
    if (!mkdtemp(base)) { printf("SKIP channel (mkdtemp)\n"); return; }
    char d1[600], d2[600], p[700];
    snprintf(d1, sizeof d1, "%s/app", base);
    snprintf(d2, sizeof d2, "%s/app/Contents/MacOS", base);
    mkdir(d1, 0755);
    char cmd[1400];
    snprintf(cmd, sizeof cmd, "mkdir -p '%s'", d2);
    if (system(cmd) != 0) { printf("SKIP channel (mkdir)\n"); return; }

    /* マーカー無し → ポータブル */
    CHECK(ar_detect_channel_in(d1) == AR_CH_PORTABLE);
    /* 同フォルダの portable.marker */
    snprintf(p, sizeof p, "%s/portable.marker", d1);
    touch(p);
    CHECK(ar_detect_channel_in(d1) == AR_CH_PORTABLE);
    /* installer.marker があればインストーラー優先 */
    snprintf(p, sizeof p, "%s/installer.marker", d1);
    touch(p);
    CHECK(ar_detect_channel_in(d1) == AR_CH_INSTALLER);
    /* .app 型: exe は Contents/MacOS、marker は .app 直下 (祖親) */
    snprintf(p, sizeof p, "%s/installer.marker", d1);
    remove(p);
    snprintf(p, sizeof p, "%s/portable.marker", d1);
    remove(p);
    snprintf(p, sizeof p, "%s/installer.marker", base);
    touch(p);
    CHECK(ar_detect_channel_in(d2) == AR_CH_INSTALLER);
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", base);
    (void)!system(cmd);
}

static void test_asset(void) {
#if defined(_WIN32)
    CHECK(strcmp(ar_asset_name(AR_CH_PORTABLE), "android-remote-windows-portable.zip") == 0);
    CHECK(strcmp(ar_asset_name(AR_CH_INSTALLER), "android-remote-windows-installer.exe") == 0);
#elif defined(__APPLE__)
    CHECK(strcmp(ar_asset_name(AR_CH_PORTABLE), "android-remote-macos.zip") == 0);
#else
    CHECK(strcmp(ar_asset_name(AR_CH_PORTABLE), "android-remote-linux.tar.gz") == 0);
    CHECK(strcmp(ar_asset_name(AR_CH_INSTALLER), "android-remote-linux.tar.gz") == 0);
#endif
}

int main(void) {
    test_version_cmp();
    test_parse();
    test_channel();
    test_asset();
    if (fails == 0) printf("ALL TESTS PASSED\n");
    else printf("%d FAILURES\n", fails);
    return fails ? 1 : 0;
}
