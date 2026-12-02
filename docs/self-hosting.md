# セルフホスト構築ガイド

android-remote 一式を**自分の環境**に構築する手順。
公開窓口 (relay) を自分の VPS に立て、家の PC の bridge と WireGuard でつなぎ、
自分のアカウントでクライアントから接続できるようにするまでを扱う。

値について: この文書に出てくるアドレスや名前はすべて**例示・プレースホルダ**
(`<...>` や `10.10.0.0/24`)。自分の環境の値に置き換えること。
実値 (秘密鍵、パスワード、users.json、実アドレス入りの設定) はリポジトリに
コミットしないこと (`.gitignore` で主要なものは除外してある)。

## 前提

| 役割 | 必要なもの |
|---|---|
| VPS (relay) | Linux、パブリック IP (またはドメイン)、root/sudo、Go のビルド環境 (または別マシンでビルドしたバイナリ) |
| 家の PC (bridge) | Linux (systemd)、Python 3、adb (Android platform-tools)、USB ポート |
| Android 端末 | 開発者向けオプション有効化 + USB デバッグ許可 |
| クライアント PC | Windows / Mac / Linux (ネイティブ版)、またはモダンブラウザ (Web 版) |

## 近道: セットアップスクリプト

relay と bridge には対話式のセットアップスクリプトがあり、ビルド・
値の入力・常駐化・アカウント発行 (relay) までを一通り行う。
手作業で進める場合はこのガイドの以降の節が同じ内容になる。

| 対象 | Linux / macOS | Windows |
|---|---|---|
| relay | `bash relay/setup.sh` | `powershell -ExecutionPolicy Bypass -File relay\setup.ps1` |
| bridge | `bash home/setup.sh` | `powershell -ExecutionPolicy Bypass -File home\setup.ps1` |

- bridge のセットアップは接続形態 (relay 経由 / 直接モード / 両方) を
  選べる。直接モードだけなら WireGuard も relay も不要 (後述)。
- 値はすべて対話入力か環境変数で渡す。スクリプト内に実値は書かれない。
- WireGuard の鍵とトンネル設定だけはスクリプトの対象外
  (手順 1 と手順 4、または `home/install.sh` で行う)。

## 全体構成と決める値

```
[クライアント] ── TCP 8443 (データ) / HTTPS 8444 (ログイン・Web) ──▶ [VPS: relay]
                                                                        │ WireGuard (UDP 51820)
                                                                        ▼
[Android 端末] ◀── USB (adb / scrcpy-server) ── [家の PC: bridge (WG 内 :5555 で待ち受け)]
```

構築前に決める値 (例示はこの文書の既定):

| 項目 | 例示 | 備考 |
|---|---|---|
| WireGuard ネットワーク | `10.10.0.0/24` | 好きなプライベート帯でよい |
| VPS の WG アドレス | `10.10.0.1` | relay から見た bridge の向き先になる |
| 家の PC の WG アドレス | `10.10.0.2` | bridge の待ち受けアドレス |
| WireGuard ポート | UDP `51820` | VPS 側で開放が必要 |
| relay の公開ポート | TCP `8443` / `8444` | VPS 側で開放が必要 |
| 管理者ユーザー名 | `admin` | relay の環境変数 `AR_ADMIN_USER` で変更可 |
| VPS の公開エンドポイント | `<VPSの公開IPまたはドメイン>` | クライアントの接続先 (host) になる |

## 1. WireGuard: VPS 側

```bash
sudo apt-get install -y wireguard-tools
wg genkey | sudo tee /etc/wireguard/vps.key >/dev/null   # VPS の秘密鍵 (ファイル外に出さない)
```

`wireguard/vps-wg0.conf.example` を `/etc/wireguard/wg0.conf` にコピーし、
秘密鍵を埋める。`[Peer]` の家の PC の公開鍵は手順 4 で分かるので後で埋める。

```bash
sudo systemctl enable --now wg-quick@wg0
sudo wg show   # インターフェースが上がっていること
```

ファイアウォール: VPS 側で **UDP 51820、TCP 8443、TCP 8444** を許可する。
クラウドのセキュリティリスト / ネットワークセキュリティグループ側の設定も
忘れずに (Oracle Cloud なら VCN のセキュリティリスト、他社なら相当のもの)。
OS 側 (ufw 等) を使っている場合はそちらも。

## 2. relay: ビルドと配置 (VPS)

近道: `bash relay/setup.sh` (Windows は `relay\setup.ps1`) が
ビルド・証明書・systemd 登録・管理者発行までを行う。以下は手作業の手順。

```bash
cd relay
go build -o relay .
sudo install -m 0755 relay /usr/local/bin/relay
```

Web クライアントの配置 (relay が `-web` の場所を配信する):

```bash
cd ../webapp && npm ci && npm run build
sudo mkdir -p /usr/local/share/android-remote/web
sudo cp -r dist/* /usr/local/share/android-remote/web/
```

(簡易版でよければ `web/` の中身をそのままコピーしても動く。正本は `webapp/`。)

TLS 証明書を `/etc/relay/` に置く。ドメインがある場合は Let's Encrypt 等の
正規証明書を使う。IP 直結で試す場合は自己署名でも動く (ブラウザ警告と、
ネイティブ版の証明書検証に注意。恒常運用は正規証明書推奨):

```bash
sudo mkdir -p /etc/relay
sudo openssl req -x509 -newkey rsa:2048 -nodes \
  -keyout /etc/relay/key.pem -out /etc/relay/cert.pem -days 365 \
  -subj "/CN=<VPSの公開IPまたはドメイン>"
```

systemd ユニット: `relay/relay.service` を `/etc/systemd/system/relay.service`
にコピーし、**`-target` を自分の家の PC の WG アドレスに書き換える**
(例示の `10.10.0.2` のままなら書き換え不要)。管理者名を `admin` 以外にする
場合は `Environment=AR_ADMIN_USER=<管理者名>` を追加する。

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now relay
journalctl -u relay -f   # 起動ログ (https: :8444 (TLS) / relay serve: tcp :8443 -> ...)
```

## 3. アカウント発行 (VPS)

```bash
sudo RELAY_USERS=/etc/relay/users.json /usr/local/bin/relay adduser <ユーザー名>
# パスワードを対話入力 (8文字以上)。管理者にする名前は AR_ADMIN_USER と一致させること
```

- パスワードは PBKDF2 ハッシュで `/etc/relay/users.json` に保存される。
- **注意**: relay が稼働中に別プロセスで `adduser` を実行すると、稼働中サーバーの
  保存で上書きされることがある。稼働後のユーザー管理は Web 版 / ネイティブ版の
  管理画面 (管理 API) から行うこと。CLI を使うのは初回発行時だけにする。

## 4. 家の PC: bridge のセットアップ

近道: `bash home/setup.sh` (Windows は `home\setup.ps1`) が
scrcpy-server の取得・値の入力・常駐化までを行う (WireGuard の
設定だけは対象外)。以下は手作業の手順。

```bash
git clone <このリポジトリ> ~/android-remote
```

scrcpy-server を用意する: scrcpy 公式リリースから **`home/bridge.py` の
`SCRCPY_VERSION` と一致する版** (現在 3.3.1) の server バイナリを取得し、
`home/scrcpy-server` として置く。

Android 端末を USB 接続し、端末側で USB デバッグの許可ダイアログを承認して
`adb devices` で `device` と出ることを確認する。

常駐化 (鍵生成・wg0.conf 雛形・systemd 登録をまとめて行う):

```bash
cd ~/android-remote
sudo WG_HOME_ADDR=10.10.0.2 WG_VPS_ADDR=10.10.0.1 \
     VPS_ENDPOINT=<VPSの公開IPまたはドメイン> \
     bash home/install.sh
```

- 表示される「このマシンの WireGuard 公開鍵」を、手順 1 の VPS 側
  `/etc/wireguard/wg0.conf` の `[Peer]` に登録し、VPS で
  `sudo systemctl restart wg-quick@wg0` する。
- 家側 `/etc/wireguard/wg0.conf` の `PublicKey = <VPS_PUBLIC_KEY>` を VPS の
  公開鍵に置き換え、`sudo systemctl restart wg-quick@wg0` する。
- 疎通確認: 家の PC から `ping 10.10.0.1` (自分の VPS WG アドレス)、
  `sudo wg show` で latest handshake があること。

bridge 単体の確認: `systemctl status android-remote-bridge`、
待ち受けは WG アドレスの 5555 番だけ (`ss -ltnp | grep 5555`)。

## 5. クライアントから接続

ネイティブ版 (Releases から自分の OS の配布物、または `native/build-*.sh` でビルド):

- ログイン画面で host に `<VPSの公開IPまたはドメイン>`、手順 3 で作った
  ユーザー名とパスワードを入れる。
- `remote-client.ini` (実行ファイルと同じフォルダ) に
  `host=<VPSの公開IPまたはドメイン>` と `user=<ユーザー名>` を書いておくと
  入力済みの状態で起動する (パスワードは保存されない)。
- ポートは既定で HTTPS 8444 / TCP 8443。変えた場合はクライアント側の
  環境変数 `AR_HTTPS_PORT` / `AR_TCP_PORT` で合わせる。

Web 版: ブラウザで `https://<VPSの公開IPまたはドメイン>:8444/` を開いてログイン。

## 5.5 直接接続モード (relay を介さない LAN 内接続)

同じ LAN 内にいるときなど、relay と WireGuard を経由せずに
クライアント (ネイティブ版) が bridge へ直接つなぐモード。

```
[クライアント (同一LAN)] ── TCP (直接、平文) ──▶ [家の PC: bridge (直接リスナー)]
                                                        │ USB
                                                        ▼
                                                  [Android 端末]
```

### bridge 側の有効化 (既定は OFF)

環境変数を2つ設定して bridge を起動するだけ:

| 環境変数 | 意味 | 既定 |
|---|---|---|
| `BRIDGE_DIRECT_PORT` | 直接リスナーのポート。これを設定したときだけ有効 | (未設定=無効) |
| `BRIDGE_DIRECT_TOKEN` | 共有トークン (必須)。空だと有効にならない | (なし) |
| `BRIDGE_DIRECT_HOST` | 待ち受けアドレス | `0.0.0.0` |

- systemd なら `home/bridge.service` のコメント例を外すか、
  `home/setup.sh` / `home\setup.ps1` で「直接モード (または両方)」を選ぶ。
- トークンは長いランダム文字列にすること (セットアップスクリプトは
  自動生成する)。認証は接続の最初の行 `AUTH <token>` で行い、
  一致しない接続は即座に切断される。
- 認証が済んだ接続は、relay から来る接続とまったく同じ
  先頭行プロトコル (LIST / DEVICE / SNAP / ROTATE / ADB) になる。
  relay のアカウント・端末権限・排他ロックは介在しないので、
  **トークンを知っている人は端末をフル操作できる**前提で扱うこと。
  家の adb サーバーへの転送 (ADB) もトークンで開く点に注意。

### クライアント側 (ネイティブ版)

- ログイン画面で「直接接続」ピル (または Ctrl+M) を選び、
  bridge のホスト・ポート・トークンを入力する。
- CLI: `remote-client --direct <ホスト>[:<ポート>] --token <トークン>`
  (トークンは環境変数 `AR_DIRECT_TOKEN` でも渡せる)
- ini: `mode=direct` / `direct_host` / `direct_port` / `direct_token`
- 映像・操作・音声・回転・プレビュー・adb 転送は relay 経由と同等に
  動く。管理画面と管理コマンドは relay 専用なので直接モードでは
  使えない。

### 注意と対象外

- **通信は平文** (暗号化は WireGuard / TLS が担う通常経路と違い、
  直接モードには無い)。信頼できる LAN の中だけで使うこと。
  ルーターでこのポートを外部に開放してはいけない。
- ブラウザから直接つなぐ場合は、次の Web ゲートウェイを使う
  (ブラウザは生 TCP を開けないため)。

### Web ゲートウェイ (ブラウザから bridge へ直接)

bridge に HTTP/WebSocket の受け口を持たせ、Web クライアントから
relay を介さずに直接つなぐ仕組み。有効化は環境変数:

| 環境変数 | 意味 | 既定 |
|---|---|---|
| `BRIDGE_WEB_PORT` | Web ゲートウェイのポート。これとトークンの両方が設定されたときだけ有効 | (未設定=無効) |
| `BRIDGE_DIRECT_TOKEN` | 認証トークン (直接モードと共通)。空だと開かない | (なし) |
| `BRIDGE_WEB_HOST` | 待ち受けアドレス | `0.0.0.0` |
| `BRIDGE_WEB_DIR` | 配信する Web クライアントの場所 | リポジトリの `webclient/dist` |

- `home/setup.sh` / `home\setup.ps1` で直接モードを選ぶと、Web
  ゲートウェイのポート (既定 8088、0 で無効) も一緒に聞かれる。
  systemd は `home/bridge.service` のコメント例も参照。
- ゲートウェイは Web クライアントのページも配信する。LAN 内では
  ブラウザで `http://<bridgeのLANアドレス>:<ポート>/` を開き、
  「bridge 直接」モードでアドレス空欄 + トークンを入れれば使える
  (同一オリジンなので平文でもブロックされない)。
- 公開 Web クライアント (https://kirea413.github.io/android-remote/)
  から LAN の平文ゲートウェイへは、ブラウザの mixed content 制限で
  接続できない。公開ページから直接モードを使いたい場合は次の
  トンネル経由にする。
- 認証はトークンのみで、relay のアカウント・端末権限・排他ロックは
  介在しない。**トークンを知っている人は端末をフル操作できる**
  (adb 転送も含む) 前提で扱うこと。

### トンネルで外から使う (cloudflared / ngrok)

トンネルサービスを間に噛ませると、ゲートウェイを https 化して
公開 Web クライアントからでも直接モードでつなげる。ポート開放は
不要 (トンネルは外向き接続だけを使う)。

cloudflared のクイックトンネル (アカウント不要・無料・一時 URL):

```bash
cloudflared tunnel --url http://localhost:8088
# → https://xxxx.trycloudflare.com のような URL が表示される
```

ngrok の場合:

```bash
ngrok http 8088
# → https://xxxx.ngrok-free.app のような URL が表示される
```

表示された https URL を、公開 Web クライアントの「bridge 直接」
モードのアドレス欄に入力し、トークンを入れれば接続できる。
`home/setup.sh` / `home\setup.ps1` には、セットアップの最後に
cloudflared をそのまま起動する「トンネルで公開する」選択肢もある。

セキュリティ注意:

- トンネル URL は**実質公開**される。到達を防ぐのはトークンだけ
  なので、URL とトークンは両方とも秘密として扱うこと。
- 使い終わったらトンネルを閉じること。クイックトンネルの URL は
  起動のたびに変わる (固定 URL が要る場合は Cloudflare の
  アカウントとドメインが要る)。
- 通信はトンネル事業者を経由する。事業者の区間は TLS で保護
  されるが、経由自体が気になる場合は使わないこと。
- bridge 側のポートをルーターで直接公開する代替はしないこと
  (平文 + トークンのみでインターネットに晒すのは危険)。

## 5.6 公開 Web クライアントから relay を使う

公開 Web クライアント (https://kirea413.github.io/android-remote/)
は、誰かが立てた relay に接続するための汎用フロントエンド。
relay 運用者は次を用意すると、利用者がブラウザだけで使える:

1. **relay v1.2.1 以降**に更新する (別オリジンからの fetch を
   許可する CORS 対応が必要。それ未満だと公開ページからの
   ログインがブラウザにブロックされる)。
2. **ドメイン + 有効な証明書**を relay に設定する。公開ページは
   HTTPS 配信のため、自己署名証明書の relay (IP 直打ち等) へは
   ブラウザが接続をブロックする。
   - ドメインの DNS を VPS に向け、Let's Encrypt 等で証明書を
     取得する (例: `sudo certbot certonly --standalone -d relay.example.com`)。
   - relay の起動に `-cert <証明書> -key <鍵>` を渡す。setup
     スクリプトなら `RELAY_CERT_MODE=path` で `RELAY_CERT` /
     `RELAY_KEY` に取得した証明書のパスを指定する。
   - HTTPS ポート (既定 8444) への到達性 (ファイアウォール /
     セキュリティグループ) も確認する。
3. 利用者には「サーバー欄に `relay.example.com:8444` (または
   `https://relay.example.com:8444`)、ユーザー名とパスワードは
   発行したアカウント」と案内する。

自己署名のままでも、relay 自身が配信する Web 画面 (同一オリジン)
とネイティブ版は従来どおり使える。公開クライアントで接続に失敗
した場合は、ページ上に原因と対処の案内 (日本語) が表示される。

## 6. 動作確認チェックリスト

- [ ] `wg show` の両側に latest handshake がある
- [ ] relay のログにエラーが出ていない (`journalctl -u relay`)
- [ ] クライアントでログインでき、デバイス一覧に端末が出る
- [ ] 端末プレビューが更新される
- [ ] 映像が流れ、タッチ・キーが効く
- [ ] 家のルーターにインバウンドのポート開放を**していない**こと
      (到達経路は WireGuard トンネルだけ、がこの構成の前提)
- [ ] (直接モードを使う場合) bridge のログに「直接接続モード ... で待受中」
      が出ていて、クライアントからトークンで接続できること。
      間違ったトークンが拒否されることも確認する

## 7. 残る手作業・運用メモ

- **クラウド側ファイアウォール**: UDP 51820 / TCP 8443 / TCP 8444 の許可は
  VPS のプロバイダ側コンソールでも必要 (手順 1)。OS 側だけでは開かないことがある。
- **DNS**: ドメインを使う場合は VPS を指す A レコードを用意する。証明書の
  更新 (Let's Encrypt は certbot の renew と relay の再起動) も運用側の作業。
- **Android 側の許可**: USB デバッグの RSA 許可は端末の画面で承認が要る。
  端末を替えたら再承認。
- **scrcpy-server の版**: bridge.py の `SCRCPY_VERSION` と server バイナリの版を
  必ず一致させる。片方だけ上げると接続できない。
- **管理者の付け替え**: `AR_ADMIN_USER` を変えると管理者権限を持つユーザーが
  変わる。既存環境の再起動時は運用中の管理者名に合わせること。
