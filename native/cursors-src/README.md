# カーソルの出典 (本物使用)

`../cursors.h` に埋め込んである grab / grabbing カーソルは、Chromium
公式ソースに入っている Chrome の本物のアセットそのものである。

- 取得元: https://chromium.googlesource.com/chromium/src
  （GitHub ミラー github.com/chromium/chromium と同一ツリー）
- パス: `ui/resources/cursors/hand_grab.cur` / `ui/resources/cursors/hand_grabbing.cur`
- 取得日: 2026-11-30（refs/heads/main）
- 原本の md5:
  - hand_grab.cur: `3f37213b8c0a7374308b2ae99d4eefa2`
  - hand_grabbing.cur: `8605cf2c21985f59d2480da72aebe3aa`

本家アセットは Windows の .cur 形式（32x32、ホットスポットは
ヘッダ定義で (13,13)）。SDL / stb_image は .cur を読めないため、
内蔵の 24bpp 画像を取り出し、ピクセル無変換で PNG 化したもの
（`grab.png` / `grabbing.png`）を埋め込んでいる。描画・加工は
一切していない。

以前ここにあった自作の描画カーソル（make_cursors.py と生成 PNG 群）は
2026-11-30 にユーザーの指示（「書くな。本物使え。」）で破棄した。
