#include <stdio.h>
#include <string.h>
#include <time.h>
#include "client_clock.h"

long long cclock_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void cclock_reset(ChessClock *k)
{
    memset(k, 0, sizeof(*k));
}

int cclock_sync_line(ChessClock *k, const char *line)
{
    long long w, b;
    char who;
    if (sscanf(line, "CLOCK %lld %lld %c", &w, &b, &who) != 3) return 0;
    if (w < 0 || b < 0 || (who != 'W' && who != 'B' && who != '-')) return 0;

    k->white_ms  = w;
    k->black_ms  = b;
    k->running   = (who == 'W') ? 1 : (who == 'B') ? -1 : 0;
    k->synced_at = cclock_now_ms();
    k->valid     = 1;
    return 1;
}

long long cclock_left(const ChessClock *k, int side)
{
    if (!k->valid) return -1;
    long long ms = (side == 1) ? k->white_ms : k->black_ms;
    if (k->running == side) ms -= cclock_now_ms() - k->synced_at;   /* 只有在走的那一方會減少 */
    return ms > 0 ? ms : 0;
}

void cclock_stop(ChessClock *k)
{
    if (!k->valid || k->running == 0) return;
    long long left = cclock_left(k, k->running);
    if (k->running == 1) k->white_ms = left; else k->black_ms = left;
    k->running = 0;
    k->synced_at = cclock_now_ms();
}

long long cclock_ms_until_tick(const ChessClock *k)
{
    if (!k->valid || k->running == 0) return -1;
    long long left = cclock_left(k, k->running);
    if (left <= 0) return -1;
    long long unit = (left < 10000) ? 100 : 1000;    /* 10 秒以下每 0.1 秒變一次 */
    long long r = left % unit;
    return r ? r : unit;
}

void cclock_format(long long ms, char *buf, size_t sz)
{
    if (ms < 0) { snprintf(buf, sz, "--:--"); return; }
    if (ms < 10000) {                                /* 最後 10 秒: 4.7 */
        snprintf(buf, sz, "%lld.%lld", ms / 1000, (ms % 1000) / 100);
        return;
    }
    long long s = ms / 1000;                         /* 秒數無條件捨去, 跟一般棋鐘一樣 */
    if (s >= 3600) snprintf(buf, sz, "%lld:%02lld:%02lld", s / 3600, (s / 60) % 60, s % 60);
    else           snprintf(buf, sz, "%lld:%02lld", s / 60, s % 60);
}
