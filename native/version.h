/* version.h — バージョンとアップデート参照先の単一の出所。
 *
 * リリース手順:
 *   1. ここの APP_VERSION を上げる
 *   2. git tag v<APP_VERSION> を打って push すると GitHub Actions が
 *      各 OS の成果物を Release に添付する (タグと APP_VERSION が
 *      一致しないとワークフローが失敗する)
 *
 * UPDATE_REPO は実際に使う GitHub リポジトリ名 ("オーナー名/リポジトリ名")
 * に書き換えること。クライアントのアップデート確認はこの参照を
 * ここ1箇所だけから引く。 */
#ifndef AR_VERSION_H
#define AR_VERSION_H

#define APP_VERSION "1.2.0"
#define APP_NAME "android-remote"

/* TODO: 実リポジトリを作ったら "OWNER/android-remote" を実名に変える */
#define UPDATE_REPO "Kirea413/android-remote"
#define UPDATE_API_URL "https://api.github.com/repos/" UPDATE_REPO "/releases/latest"

#endif /* AR_VERSION_H */
