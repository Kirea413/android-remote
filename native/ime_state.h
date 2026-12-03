/* ime_state.h — 半角/全角 (IME サブタイプ) の状態判定の純粋ロジック。
 *
 * bridge が端末情報に載せる ime_hash (端末の
 * selected_input_method_subtype のハッシュ) から、現在の入力状態を
 * 判定する。ハッシュは端末・サブタイプごとに決まる値なので、既知の
 * 実測値だけを判定し、未知のハッシュは IME_UNKNOWN を返す
 * (決め打ちで嘘を付かない)。
 *
 * 実測値:
 *   Pixel 6a 日本語 (ja_JP QWERTY)  : -1318396357
 *   Pixel 6a Alphabet (en-Latn-US)  : -1097284911
 *   Pixel 3a 日本語                 :  1891618174
 */
#ifndef AR_IME_STATE_H
#define AR_IME_STATE_H

typedef enum {
    IME_UNKNOWN = 0, /* 不明 (ハッシュ未知・未取得・推定なし) */
    IME_JP,          /* 日本語入力 */
    IME_EN           /* 半角英数 */
} ImeState;

/* ハッシュ → 状態。既知のハッシュ以外は IME_UNKNOWN */
static inline ImeState ime_state_from_hash(int hash) {
    switch (hash) {
        case -1318396357: /* Pixel 6a 日本語 */
        case 1891618174:  /* Pixel 3a 日本語 */
            return IME_JP;
        case -1097284911: /* Pixel 6a Alphabet */
            return IME_EN;
        default:
            return IME_UNKNOWN;
    }
}

/* 半角/全角トグル後の状態。JP <-> EN を反転し、不明は不明のまま
   (どちらへ倒れたか分からないときに嘘を付かない) */
static inline ImeState ime_state_toggled(ImeState s) {
    if (s == IME_JP) return IME_EN;
    if (s == IME_EN) return IME_JP;
    return IME_UNKNOWN;
}

/* 短い表示 (ボタンラベル用): "日本語" / "半角" / "？" */
static inline const char *ime_state_short(ImeState s) {
    if (s == IME_JP) return "日本語";
    if (s == IME_EN) return "半角";
    return "？";
}

/* 正式な表示 (ステータス文用): "日本語入力" / "半角英数" / "不明" */
static inline const char *ime_state_long(ImeState s) {
    if (s == IME_JP) return "日本語入力";
    if (s == IME_EN) return "半角英数";
    return "不明";
}

#endif /* AR_IME_STATE_H */
