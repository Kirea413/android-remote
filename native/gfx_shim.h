/* SDL2_gfxPrimitives の最小代替 (Windows クロスビルド用)。
 * main.c が使う4関数だけを SDL レンダラー標準機能で実装する。
 *
 * 角丸・円は SDF (符号付き距離) による被覆率アンチエイリアスで描く。
 * 以前の実装は行ごとに整数ピクセルの食い込み量で塗っていたため、
 * 形が 1px 格子の階段で確定し、後段のスーパーサンプリングでも
 * 階段が細かくならず面取り状に見えた。ここではピクセルごとに
 * 図形の境界までの距離から被覆率 (0..1) を求め、端のピクセルを
 * その割合のアルファで描く。境界に対して縦横両方向に効くので、
 * 小さいトグル (半径9px) でも縁が滑らかになる。 */
#pragma once
#include <SDL.h>
#include <math.h>

static int shim_set_color(SDL_Renderer *dst, Uint8 r, Uint8 g, Uint8 b, Uint8 a) {
    SDL_SetRenderDrawBlendMode(dst, SDL_BLENDMODE_BLEND);
    return SDL_SetRenderDrawColor(dst, r, g, b, a);
}

static int boxRGBA(SDL_Renderer *dst, Sint16 x1, Sint16 y1, Sint16 x2, Sint16 y2,
                   Uint8 r, Uint8 g, Uint8 b, Uint8 a) {
    SDL_Rect rc = {x1, y1, x2 - x1 + 1, y2 - y1 + 1};
    shim_set_color(dst, r, g, b, a);
    return SDL_RenderFillRect(dst, &rc);
}

static double shim_clamp01(double v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

/* 1ピクセルを被覆率 cov で描く */
static void shim_px(SDL_Renderer *dst, int px, int py, double cov,
                    Uint8 r, Uint8 g, Uint8 b, Uint8 a) {
    if (cov <= 0.02) return;
    if (cov > 1) cov = 1;
    shim_set_color(dst, r, g, b, (Uint8)(a * cov));
    SDL_Rect rc = {px, py, 1, 1};
    SDL_RenderFillRect(dst, &rc);
}

/* 横1行について、被覆率が cov_at(px) で与えられるピクセル列を描く。
   完全に覆われるピクセルが連続する区間は1つの矩形にまとめる。
   cov_at は px の範囲 [from, to] に対して呼ばれる。 */
typedef double (*shim_cov_fn)(void *ctx, int px);
static void shim_row_sdf(SDL_Renderer *dst, int py, int from, int to,
                         shim_cov_fn cov_at, void *ctx,
                         Uint8 r, Uint8 g, Uint8 b, Uint8 a) {
    int run_from = -1;
    for (int px = from; px <= to; px++) {
        double cov = cov_at(ctx, px);
        if (cov >= 0.98) {
            if (run_from < 0) run_from = px;
            continue;
        }
        if (run_from >= 0) {
            shim_set_color(dst, r, g, b, a);
            SDL_Rect rc = {run_from, py, px - run_from, 1};
            SDL_RenderFillRect(dst, &rc);
            run_from = -1;
        }
        shim_px(dst, px, py, cov, r, g, b, a);
    }
    if (run_from >= 0) {
        shim_set_color(dst, r, g, b, a);
        SDL_Rect rc = {run_from, py, to - run_from + 1, 1};
        SDL_RenderFillRect(dst, &rc);
    }
}

/* ---- 円 (filledCircleRGBA) ---- */
typedef struct { double cx, cy, rr; int py; } ShimCircle;
static double shim_circle_cov(void *v, int px) {
    ShimCircle *c = (ShimCircle *)v;
    double dx = (px + 0.5) - c->cx;
    double dy = (c->py + 0.5) - c->cy;
    double d = sqrt(dx * dx + dy * dy) - c->rr;
    return shim_clamp01(0.5 - d);
}

static int filledCircleRGBA(SDL_Renderer *dst, Sint16 x, Sint16 y, Sint16 rad,
                            Uint8 r, Uint8 g, Uint8 b, Uint8 a) {
    if (rad < 0) return 0;
    /* 連続円: 中心はピクセル中心、半径は従来の描画範囲
       (直径 2*rad+1 ピクセル) に合わせる */
    ShimCircle c = {x + 0.5, y + 0.5, rad + 0.5, 0};
    for (int py = y - rad - 1; py <= y + rad + 1; py++) {
        c.py = py;
        shim_row_sdf(dst, py, x - rad - 1, x + rad + 1,
                     shim_circle_cov, &c, r, g, b, a);
    }
    shim_set_color(dst, r, g, b, a);
    return 0;
}

/* ---- 角丸矩形の塗り (roundedBoxRGBA) ---- */
typedef struct {
    double cx, cy, hx, hy, rad;   /* 中心・半サイズ・角半径 (連続座標) */
    int py;
} ShimRBox;
static double shim_rbox_cov(void *v, int px) {
    ShimRBox *s = (ShimRBox *)v;
    double dx = fabs((px + 0.5) - s->cx) - (s->hx - s->rad);
    double dy = fabs((s->py + 0.5) - s->cy) - (s->hy - s->rad);
    double ox = dx > 0 ? dx : 0, oy = dy > 0 ? dy : 0;
    double outside = sqrt(ox * ox + oy * oy);
    double inside = (dx > dy ? dx : dy);
    if (inside > 0) inside = 0;
    double d = outside + inside - s->rad;
    return shim_clamp01(0.5 - d);
}

static int roundedBoxRGBA(SDL_Renderer *dst, Sint16 x1, Sint16 y1, Sint16 x2, Sint16 y2,
                          Sint16 rad, Uint8 r, Uint8 g, Uint8 b, Uint8 a) {
    if (rad < 0) rad = 0;
    int w = x2 - x1, h = y2 - y1;
    if (rad > w / 2) rad = w / 2;
    if (rad > h / 2) rad = h / 2;
    /* 連続座標での外形は [x1, x2+1) x [y1, y2+1) */
    ShimRBox s;
    s.cx = (x1 + x2 + 1) / 2.0;
    s.cy = (y1 + y2 + 1) / 2.0;
    s.hx = (x2 + 1 - x1) / 2.0;
    s.hy = (y2 + 1 - y1) / 2.0;
    s.rad = rad;
    for (int py = y1 - 1; py <= y2 + 1; py++) {
        s.py = py;
        shim_row_sdf(dst, py, x1 - 1, x2 + 1, shim_rbox_cov, &s, r, g, b, a);
    }
    shim_set_color(dst, r, g, b, a);
    return 0;
}

/* ---- 角丸矩形の枠線 (roundedRectangleRGBA) ---- */
typedef struct {
    double cx, cy, hx, hy, rad;
    int py;
} ShimRStroke;
static double shim_rstroke_cov(void *v, int px) {
    ShimRStroke *s = (ShimRStroke *)v;
    double dx = fabs((px + 0.5) - s->cx) - (s->hx - s->rad);
    double dy = fabs((s->py + 0.5) - s->cy) - (s->hy - s->rad);
    double ox = dx > 0 ? dx : 0, oy = dy > 0 ? dy : 0;
    double outside = sqrt(ox * ox + oy * oy);
    double inside = (dx > dy ? dx : dy);
    if (inside > 0) inside = 0;
    double d = outside + inside - s->rad;   /* 枠線 (幅1) までの距離 */
    return shim_clamp01(1.0 - fabs(d));
}

static int roundedRectangleRGBA(SDL_Renderer *dst, Sint16 x1, Sint16 y1, Sint16 x2, Sint16 y2,
                                Sint16 rad, Uint8 r, Uint8 g, Uint8 b, Uint8 a) {
    if (rad < 0) rad = 0;
    int w = x2 - x1, h = y2 - y1;
    if (rad > w / 2) rad = w / 2;
    if (rad > h / 2) rad = h / 2;
    /* 直線部分は従来通り (座標が整数なのでAA不要) */
    shim_set_color(dst, r, g, b, a);
    SDL_Rect top = {x1 + rad, y1, x2 - x1 - 2 * rad + 1, 1};
    SDL_Rect bot = {x1 + rad, y2, x2 - x1 - 2 * rad + 1, 1};
    SDL_Rect lft = {x1, y1 + rad, 1, y2 - y1 - 2 * rad + 1};
    SDL_Rect rgt = {x2, y1 + rad, 1, y2 - y1 - 2 * rad + 1};
    SDL_RenderFillRect(dst, &top);
    SDL_RenderFillRect(dst, &bot);
    SDL_RenderFillRect(dst, &lft);
    SDL_RenderFillRect(dst, &rgt);
    if (rad == 0) return 0;
    /* 四隅の弧は SDF で描く (直線と重なる帯域は除く) */
    ShimRStroke s;
    s.cx = (x1 + x2 + 1) / 2.0;
    s.cy = (y1 + y2 + 1) / 2.0;
    s.hx = (x2 + 1 - x1) / 2.0 - 0.5;
    s.hy = (y2 + 1 - y1) / 2.0 - 0.5;
    s.rad = rad;
    const int qx[4][2] = {{x1 - 1, x1 + rad}, {x2 - rad, x2 + 1}, {x2 - rad, x2 + 1}, {x1 - 1, x1 + rad}};
    const int qy[4][2] = {{y1 - 1, y1 + rad}, {y1 - 1, y1 + rad}, {y2 - rad, y2 + 1}, {y2 - rad, y2 + 1}};
    for (int q = 0; q < 4; q++) {
        for (int py = qy[q][0]; py <= qy[q][1]; py++) {
            s.py = py;
            shim_row_sdf(dst, py, qx[q][0], qx[q][1],
                         shim_rstroke_cov, &s, r, g, b, a);
        }
    }
    shim_set_color(dst, r, g, b, a);
    return 0;
}
