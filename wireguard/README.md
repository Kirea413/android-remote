# WireGuard 設定

実設定ファイル (`vps-wg0.conf` / `home-wg0.conf`) は秘密鍵を含むため
`.gitignore` で除外している。ここには書式とテンプレートだけを残す。

テンプレートは `vps-wg0.conf.example` / `home-wg0.conf.example`。
コピーして `.example` を外し、鍵とアドレスを自分の値に置き換えて使う
(家の PC 側は `home/install.sh` が鍵生成と雛形の配置をやってくれる)。

以下、トンネル内アドレスは**例示** (10.10.0.0/24) で書く。自分の環境では
好きなプライベートアドレス帯に置き換えてよい。その場合は relay の
`-target` と bridge の待ち受けアドレス (`BRIDGE_LISTEN_HOST`) も合わせること。

- VPS 側: `[Interface] PrivateKey = <VPSの秘密鍵>`, `Address = 10.10.0.1/24`,
  `ListenPort = 51820`。`[Peer]` に家の PC の公開鍵と `AllowedIPs = 10.10.0.2/32`。
- 家の PC 側: `[Interface] PrivateKey = <家のPCの秘密鍵>`, `Address = 10.10.0.2/24`。
  `[Peer]` に VPS の公開鍵、`Endpoint = <VPSの公開IPまたはホスト名>:51820`、
  `AllowedIPs = 10.10.0.1/32`、`PersistentKeepalive = 25`。

鍵は `wg genkey` / `wg pubkey` で各自生成すること。
構築手順の全体像は `docs/self-hosting.md` を参照。
