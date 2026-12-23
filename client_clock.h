#ifndef CLIENT_CLOCK_H
#define CLIENT_CLOCK_H

#include <stddef.h>

/*
 * Client 端的棋鐘 (不負責顯示, 文字介面和之後的 GUI 都可以直接用).
 *
 * server 是唯一的標準: 每走一步、對局開始、重連、開始觀戰時, server 都會送
 *
 *     CLOCK <白方剩餘ms> <黑方剩餘ms> <W|B|->
 *
 * client 收到後記下「這兩個數字」和「收到的那一刻」, 之後兩邊的剩餘時間都由
 * client 自己算: 正在走的那一方 = 收到的值 - (現在 - 收到的時刻), 另一方不動.
 * 下一個 CLOCK 進來就整個覆蓋掉 (對齊), 所以本地誤差不會累積超過一步.
 *
 * 超時判定只由 server 做 (server 會送 GAME_OVER ... TIMEOUT); client 算到 0 只是顯示 0.
 */

typedef struct {
    int       valid;        /* 0 = 目前沒有棋鐘 (不在對局中 / 還沒收到 CLOCK) */
    long long white_ms;     /* 對齊當下白方剩餘的毫秒數 */
    long long black_ms;     /* 對齊當下黑方剩餘的毫秒數 */
    int       running;      /* 1 = 白方的鐘在走, -1 = 黑方, 0 = 停止 (對局結束) */
    long long synced_at;    /* 對齊時的本地 monotonic 時間 (ms) */
} ChessClock;

/* 本地 monotonic 時間 (毫秒), 不受系統改時間影響 */
long long cclock_now_ms(void);

/* 清空 (新對局 / 重連 / 開始觀戰前呼叫) */
void cclock_reset(ChessClock *k);

/* 若 line 是 "CLOCK ..." 就用它對齊並回傳 1, 否則回傳 0 (格式不對也回傳 0, 不改動 k) */
int cclock_sync_line(ChessClock *k, const char *line);

/* side (1 白 / -1 黑) 此刻的剩餘毫秒數 (本地推算, 最小為 0). 沒有棋鐘時回傳 -1 */
long long cclock_left(const ChessClock *k, int side);

/* 停錶: 把正在走的一方凍結在本地推算的時間 (例如收到 GAME_OVER 時) */
void cclock_stop(ChessClock *k);

/* 距離下一次「顯示的秒數會變」還有幾毫秒, 給 GUI / select() 決定多久重畫一次.
 * 棋鐘沒在走時回傳 -1 (不需要重畫) */
long long cclock_ms_until_tick(const ChessClock *k);

/* 把毫秒轉成文字: 10 秒以上 "m:ss" (或 "h:mm:ss"), 10 秒以下 "s.t" (顯示十分之一秒) */
void cclock_format(long long ms, char *buf, size_t sz);

#endif
