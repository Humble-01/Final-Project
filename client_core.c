/*
 * Client 的協定 + 狀態層 (見 client_core.h). 這裡沒有任何 printf / stdin, 文字版和 GUI 版共用.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <unistd.h>
#include "client_core.h"

#define LINEBUF 1024

static ClientState S;
static CoreEventFn handler = NULL;

static char sbuf[LINEBUF * 4];      /* 從 server 收到、還沒湊成完整一行的資料 */
static int  slen = 0;
static int  hist_count = 0;         /* 這次 HISTORY 收到幾筆 */

const ClientState *core_state(void) { return &S; }

/* 和 server 的 TC_PRESETS 相同 */
const TimeControl CORE_TIME_CONTROLS[] = {
    { "BULLET", "子彈棋",  60,  1 },
    { "BLITZ",  "快棋",   300,  3 },
    { "SLOW",   "慢棋",   900, 10 },
    { NULL, NULL, 0, 0 }
};

const char *core_tc_name(int base_s, int inc_s)
{
    for (const TimeControl *t = CORE_TIME_CONTROLS; t->keyword; t++)
        if (t->base_s == base_s && t->inc_s == inc_s) return t->name_zh;
    return "自訂";
}

void core_tc_format(int base_s, int inc_s, char *out, size_t sz)
{
    if (base_s < 0) { snprintf(out, sz, "%s", ""); return; }
    if (base_s % 60 == 0) snprintf(out, sz, "%s %d+%d", core_tc_name(base_s, inc_s), base_s / 60, inc_s);
    else                  snprintf(out, sz, "%s %d秒+%d", core_tc_name(base_s, inc_s), base_s, inc_s);
}

/* 訊息最後面的 "<每人秒數> <每步加秒>" (舊版 server 沒有這兩個欄位 → -1) */
static void read_tc(const char *line, int skip_fields, int *base_s, int *inc_s)
{
    const char *p = line;
    for (int i = 0; i < skip_fields && p; i++) {             /* 跳過前面的欄位 */
        p = strchr(p, ' ');
        if (p) while (*p == ' ') p++;
    }
    *base_s = *inc_s = -1;
    if (p) sscanf(p, "%d %d", base_s, inc_s);
    if (*inc_s < 0) *base_s = -1;
}

/* ---------------------------------------------------------------------- */
/* 小工具                                                                  */
/* ---------------------------------------------------------------------- */

static void emit(CoreEvent *ev)
{
    if (handler) handler(ev);
}

/* 只帶 type 和原始那一行的事件 */
static void emit_simple(CoreEventType t, const char *line)
{
    CoreEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = t;
    ev.line = line;
    emit(&ev);
}

static void copy_str(char *dst, const char *src)
{
    snprintf(dst, CORE_NAME_LEN, "%s", src);
}

static int in_range(const int v[5])
{
    for (int i = 0; i < 4; i++)
        if (v[i] < 0 || v[i] > 7) return 0;
    return 1;
}

static int write_all(const char *p, size_t n)
{
    while (n > 0) {
        ssize_t k = write(S.sockfd, p, n);
        if (k < 0) { if (errno == EINTR) continue; return -1; }
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

int core_send(const char *fmt, ...)
{
    char buf[LINEBUF + 2];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return -1;
    if (n > (int)sizeof(buf) - 2) n = sizeof(buf) - 2;
    buf[n++] = '\n';
    return write_all(buf, (size_t)n);
}

int core_checkuser(const char *name)                 { return core_send("CHECKUSER %s", name); }
int core_login(const char *name, const char *pass)    { return core_send("LOGIN %s %s", name, pass); }
int core_register(const char *name, const char *pass) { return core_send("REGISTER %s %s", name, pass); }

/* 離開對局 / 房間: 回到大廳的狀態 */
static void leave_game_state(void)
{
    S.mode = M_IDLE;
    S.pending = 0;
    S.in_room = 0;
    S.in_lobby = 0;
    S.i_am_ready = S.opp_ready = 0;
}

/* 新的一盤 (開始 / 重連 / 觀戰): 清空棋盤和紀錄 */
static void reset_board(int my_color)
{
    init_game(S.board, &S.tracker);
    S.mcount = 0;
    S.my_color = my_color;
    S.turn = 1;
    S.pending = 0;
    S.in_room = 1;
    S.in_lobby = 0;
    S.i_am_ready = S.opp_ready = 0;
    cclock_reset(&S.clock);          /* server 的 CLOCK 會緊接著送來 */
}

static void set_names_for_player(char col, const char *opp)
{
    int me_white = (col == 'W');
    copy_str(S.white_name, me_white ? "you" : opp);
    copy_str(S.black_name, me_white ? opp : "you");
}

/* 在棋盤上走一步並換手, 記進 mlog */
static void apply_and_flip(const int v[5])
{
    apply_move(S.board, &S.tracker, v[0], v[1], v[2], v[3], v[4]);
    S.turn = -S.turn;
    if (S.mcount < CORE_MAX_LOG) {
        for (int i = 0; i < 5; i++) S.mlog[S.mcount][i] = v[i];
        S.mcount++;
    }
}

/* 走完一步後通知介面 (who: 0 我 / 1 對手 / 2 觀戰), 有將軍再補一個 EV_CHECK */
static void emit_move(const char *line, const int v[5], int who, int check_event)
{
    CoreEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = EV_MOVE_DONE;
    ev.line = line;
    for (int i = 0; i < 5; i++) ev.n[i] = v[i];
    ev.n[5] = -S.turn;               /* apply_and_flip 已經換手, 所以走的是「上一個」turn */
    ev.n[6] = who;
    emit(&ev);

    if (check_event && is_in_check(S.board, S.turn)) {
        memset(&ev, 0, sizeof(ev));
        ev.type = EV_CHECK;
        ev.line = line;
        ev.n[0] = S.turn;
        emit(&ev);
    }
}

static void auto_declare(const char *line, int state, const char *what)
{
    core_send("DECLARE %s", what);
    CoreEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = EV_AUTO_DECLARE;
    ev.line = line;
    ev.n[0] = state;
    copy_str(ev.a, what);
    emit(&ev);
}

/* 輪到我了: 判斷局面, 遊戲結束就主動告訴 server (每次對手走完、以及重連後) */
static void judge_my_position(const char *line)
{
    int st = evaluate_game_state(S.board, &S.tracker, S.my_color);
    if (st == GAME_CONTINUE) {
        if (is_in_check(S.board, S.my_color)) {
            CoreEvent ev;
            memset(&ev, 0, sizeof(ev));
            ev.type = EV_CHECK;
            ev.line = line;
            ev.n[0] = S.my_color;
            emit(&ev);
        }
        int h = check_history_draw(S.mlog, S.mcount);
        if      (h == GAME_DRAW_REPETITION) auto_declare(line, h, "REPETITION");
        else if (h == GAME_DRAW_FIFTY)      auto_declare(line, h, "FIFTY");
    }
    else if (st == GAME_DRAW_STALEMATE)    auto_declare(line, st, "STALEMATE");
    else if (st == GAME_DRAW_INSUFFICIENT) auto_declare(line, st, "INSUFFICIENT");
    else                                   auto_declare(line, st, "CHECKMATE");
}

/* ---------------------------------------------------------------------- */
/* server → client: 一行一行處理                                           */
/* ---------------------------------------------------------------------- */

static void handle_server_line(const char *line)
{
    int v[5];
    CoreEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.line = line;

    /* ---- 不轉成 EV_SERVER_LINE 的行 (大量 / 內部用) ---- */

    if (strncmp(line, "CLOCK ", 6) == 0) {
        if (cclock_sync_line(&S.clock, line)) { ev.type = EV_CLOCK; emit(&ev); }
        return;
    }
    if (strncmp(line, "LOG ", 4) == 0) {                     /* 重連 / 觀戰時重播的棋步 */
        if (S.mode != M_IDLE &&
            sscanf(line, "LOG %d %d %d %d %d", &v[0], &v[1], &v[2], &v[3], &v[4]) == 5 && in_range(v))
            apply_and_flip(v);
        return;
    }
    if (strncmp(line, "R ", 2) == 0) {                       /* REPLAY 的棋步 */
        if (sscanf(line, "R %d %d %d %d %d", &v[0], &v[1], &v[2], &v[3], &v[4]) == 5 && in_range(v)) {
            apply_move(S.rboard, &S.rtracker, v[0], v[1], v[2], v[3], v[4]);
            ev.type = EV_REPLAY_MOVE;
            for (int i = 0; i < 5; i++) ev.n[i] = v[i];
            ev.n[5] = S.rcount++;
            emit(&ev);
        }
        return;
    }
    if (strcmp(line, "USER_FOUND") == 0 || strcmp(line, "NO_SUCH_USER") == 0) {
        ev.type = EV_USER_CHECK;
        ev.n[0] = (line[0] == 'U');
        emit(&ev);
        return;
    }
    if (strncmp(line, "HIST ", 5) == 0) {
        char tm[32], w[32], b[32], res[16], reason[32];
        int gid, n;
        if (sscanf(line, "HIST %d %31s %31s %31s %15s %31s %d", &gid, tm, w, b, res, reason, &n) == 7) {
            ev.type = EV_HIST_ITEM;
            ev.n[0] = gid;
            ev.n[1] = n;
            copy_str(ev.a, tm); copy_str(ev.b, w); copy_str(ev.c, b);
            copy_str(ev.d, res); copy_str(ev.e, reason);
            if (strcmp(res, "DRAW") == 0) copy_str(ev.f, "DRAW");
            else if (S.my_name[0] && ((strcmp(res, "WHITE_WIN") == 0 && strcmp(w, S.my_name) == 0) ||
                                      (strcmp(res, "BLACK_WIN") == 0 && strcmp(b, S.my_name) == 0)))
                copy_str(ev.f, "WIN");
            else if (S.my_name[0]) copy_str(ev.f, "LOSS");
            hist_count++;
            emit(&ev);
        }
        return;
    }
    if (strcmp(line, "HIST_END") == 0) {
        ev.type = EV_HIST_END;
        ev.n[0] = hist_count;
        hist_count = 0;
        emit(&ev);
        return;
    }
    if (strcmp(line, "REPLAY_END") == 0) {
        ev.type = EV_REPLAY_END;
        emit(&ev);
        return;
    }

    /* ---- 其餘每一行: 先送 EV_SERVER_LINE, 再依內容更新狀態、送出對應的事件 ---- */
    emit_simple(EV_SERVER_LINE, line);

    if (strncmp(line, "LOGIN_OK ", 9) == 0) {
        sscanf(line, "LOGIN_OK %31s", S.my_name);
        ev.type = EV_LOGIN_OK;
        copy_str(ev.a, S.my_name);
        emit(&ev);
    } else if (strcmp(line, "LOGGED_OUT") == 0) {
        S.my_name[0] = '\0';
        leave_game_state();
        cclock_reset(&S.clock);
        ev.type = EV_LOGGED_OUT;
        emit(&ev);
    } else if (strncmp(line, "ROOM_CREATED ", 13) == 0) {
        S.in_room = 1;
        read_tc(line, 2, &S.tc_base, &S.tc_inc);
        ev.type = EV_ROOM_CREATED;
        if (sscanf(line, "ROOM_CREATED %d", &ev.n[0]) == 1) emit(&ev);
    } else if (strncmp(line, "ROOM ", 5) == 0) {             /* LIST 的一筆 */
        ev.type = EV_ROOM_ITEM;
        read_tc(line, 6, &ev.n[2], &ev.n[3]);
        if (sscanf(line, "ROOM %d %31s %31s %31s %d", &ev.n[0], ev.c, ev.a, ev.b, &ev.n[1]) == 5) emit(&ev);
    } else if (strcmp(line, "LIST_END") == 0) {
        ev.type = EV_ROOM_LIST_END;
        emit(&ev);
    } else if (strncmp(line, "LOBBY", 5) == 0) {
        char col = 'W', opp[32] = "?";
        sscanf(line, "LOBBY %c %31s", &col, opp);
        read_tc(line, 3, &S.tc_base, &S.tc_inc);
        S.in_room = 1;
        S.in_lobby = 1;
        S.i_am_ready = S.opp_ready = 0;
        S.my_color = (col == 'W') ? 1 : -1;
        ev.type = EV_LOBBY;
        copy_str(ev.a, opp);
        ev.n[0] = S.my_color;
        emit(&ev);
    } else if (strcmp(line, "READY_OK") == 0 || strcmp(line, "UNREADY_OK") == 0) {
        S.i_am_ready = (line[0] == 'R');
        ev.type = EV_READY_CHANGED;
        ev.n[0] = 1;
        emit(&ev);
    } else if (strcmp(line, "OPP_READY") == 0 || strcmp(line, "OPP_UNREADY") == 0) {
        S.opp_ready = (line[4] == 'R');
        ev.type = EV_READY_CHANGED;
        ev.n[0] = 0;
        emit(&ev);
    } else if (strncmp(line, "NOTICE opponent left", 20) == 0) {
        S.in_lobby = 0;                                      /* 對手在 READY 階段離開: 回到等人加入 */
        S.i_am_ready = S.opp_ready = 0;
    } else if (strncmp(line, "START", 5) == 0) {
        char col = 'W', opp[32] = "?";
        sscanf(line, "START %c %31s", &col, opp);
        reset_board((col == 'W') ? 1 : -1);
        read_tc(line, 3, &S.tc_base, &S.tc_inc);
        set_names_for_player(col, opp);
        S.mode = M_PLAYING;
        ev.type = EV_GAME_START;
        emit(&ev);
    } else if (strcmp(line, "OK") == 0) {                    /* 我的棋步被 server 接受了 */
        if (S.pending && S.mode == M_PLAYING) {
            int mv[5];
            memcpy(mv, S.pv, sizeof(mv));
            S.pending = 0;
            apply_and_flip(mv);
            emit_move(line, mv, 0, 1);
        }
        S.pending = 0;
    } else if (strncmp(line, "OPP_MOVE", 8) == 0) {
        if (S.mode == M_PLAYING &&
            sscanf(line, "OPP_MOVE %d %d %d %d %d", &v[0], &v[1], &v[2], &v[3], &v[4]) == 5) {
            /* server 不懂規則: 對手的棋步由我自己檢查 */
            if (!in_range(v) || !is_legal_move(S.board, &S.tracker, v[0], v[1], v[2], v[3], -S.my_color)) {
                core_send("REPORT_ILLEGAL");
                ev.type = EV_ILLEGAL_REPORTED;
                for (int i = 0; i < 5; i++) ev.n[i] = v[i];
                emit(&ev);
            } else {
                apply_and_flip(v);
                emit_move(line, v, 1, 0);
                judge_my_position(line);                     /* 輪到我: 判斷局面 (含將軍提示) */
            }
        }
    } else if (strncmp(line, "WATCH_OK", 8) == 0) {
        reset_board(0);
        sscanf(line, "WATCH_OK %*d %31s %31s", S.white_name, S.black_name);
        read_tc(line, 4, &S.tc_base, &S.tc_inc);
        S.mode = M_WATCHING;
    } else if (strcmp(line, "WATCH_SYNC_END") == 0) {
        ev.type = EV_WATCH_START;
        emit(&ev);
    } else if (strncmp(line, "SPEC_INFO", 9) == 0) {
        sscanf(line, "SPEC_INFO %31s %31s", S.white_name, S.black_name);
    } else if (strncmp(line, "SPEC_MOVE", 9) == 0) {
        if (S.mode == M_WATCHING &&
            sscanf(line, "SPEC_MOVE %d %d %d %d %d", &v[0], &v[1], &v[2], &v[3], &v[4]) == 5 && in_range(v)) {
            apply_and_flip(v);
            emit_move(line, v, 2, 1);
        }
    } else if (strncmp(line, "REPLAY_BEGIN", 12) == 0) {
        init_game(S.rboard, &S.rtracker);
        S.rcount = 0;
        ev.type = EV_REPLAY_BEGIN;
        emit(&ev);
    } else if (strncmp(line, "STATS ", 6) == 0) {
        ev.type = EV_STATS;
        if (sscanf(line, "STATS %31s %d %d %d %d", ev.a, &ev.n[0], &ev.n[1], &ev.n[2], &ev.n[3]) == 5) emit(&ev);
    } else if (strncmp(line, "RESUME ", 7) == 0) {
        char col = 'W', opp[32] = "?";
        sscanf(line, "RESUME %c %31s", &col, opp);
        reset_board((col == 'W') ? 1 : -1);
        read_tc(line, 3, &S.tc_base, &S.tc_inc);
        set_names_for_player(col, opp);
        S.mode = M_PLAYING;                                  /* 接下來的 LOG 行會把棋局重播回來 */
    } else if (strcmp(line, "RESUME_END") == 0) {
        ev.type = EV_RESUMED;
        emit(&ev);
        if (S.mode == M_PLAYING && S.turn == S.my_color) judge_my_position(line);   /* 例如離線時已被將死 */
    } else if (strcmp(line, "DRAW_OFFERED") == 0) {
        ev.type = EV_DRAW_OFFERED;
        emit(&ev);
    } else if (strncmp(line, "ERR", 3) == 0) {
        S.pending = 0;                                       /* 我的棋步被拒絕: 棋盤不變 */
        ev.type = EV_ERROR;
        emit(&ev);
    } else if (strncmp(line, "GAME_OVER", 9) == 0) {
        leave_game_state();
        cclock_stop(&S.clock);                               /* 保留最後的時間 (通常 "CLOCK ... -" 已經送來) */
        ev.type = EV_GAME_OVER;
        sscanf(line, "GAME_OVER %31s %31s", ev.a, ev.b);
        emit(&ev);
    } else if (strncmp(line, "LEFT", 4) == 0 || strncmp(line, "ROOM_CLOSED", 11) == 0) {
        leave_game_state();
        cclock_reset(&S.clock);
        ev.type = EV_ROOM_ENDED;
        emit(&ev);
    }
    /* WELCOME / NOTICE / KICKED / DRAW_SENT / ...: 只有 EV_SERVER_LINE */
}

/* ---------------------------------------------------------------------- */
/* 初始化 / 讀 socket / 送指令                                              */
/* ---------------------------------------------------------------------- */

void core_init(int sockfd, CoreEventFn on_event)
{
    memset(&S, 0, sizeof(S));
    S.sockfd = sockfd;
    S.turn = 1;
    S.tc_base = S.tc_inc = -1;
    copy_str(S.white_name, "?");
    copy_str(S.black_name, "?");
    init_game(S.board, &S.tracker);
    init_game(S.rboard, &S.rtracker);
    handler = on_event;
    slen = 0;
    hist_count = 0;
}

int core_on_readable(void)
{
    ssize_t n = read(S.sockfd, sbuf + slen, sizeof(sbuf) - slen);
    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
    if (n <= 0) {
        emit_simple(EV_DISCONNECTED, NULL);
        return -1;
    }
    slen += (int)n;

    char *nl;
    while ((nl = memchr(sbuf, '\n', slen)) != NULL) {        /* 切出完整的行 */
        int len = (int)(nl - sbuf);
        char line[LINEBUF];
        if (len >= LINEBUF) len = LINEBUF - 1;
        memcpy(line, sbuf, len);
        line[len] = '\0';
        if (len > 0 && line[len - 1] == '\r') line[len - 1] = '\0';

        slen -= (int)(nl - sbuf) + 1;
        memmove(sbuf, nl + 1, slen);

        handle_server_line(line);
    }
    if (slen >= (int)sizeof(sbuf)) slen = 0;                 /* 一行長到塞不下: 丟掉 */
    return 0;
}

int core_is_promotion(int fr, int fc, int tr)
{
    if (fr < 0 || fr > 7 || fc < 0 || fc > 7 || tr < 0 || tr > 7) return 0;
    return is_promotion_move(S.board, fr, fc, tr);
}

MoveResult core_move(int fr, int fc, int tr, int tc, int promote)
{
    if (S.pending)              return MV_PENDING;
    if (S.mode != M_PLAYING)    return MV_NOT_PLAYING;
    if (S.turn != S.my_color)   return MV_NOT_YOUR_TURN;
    if (fr < 0 || fr > 7 || fc < 0 || fc > 7 || tr < 0 || tr > 7 || tc < 0 || tc > 7 ||
        !is_legal_move(S.board, &S.tracker, fr, fc, tr, tc, S.my_color))
        return MV_ILLEGAL;

    if (is_promotion_move(S.board, fr, fc, tr))
        promote = (promote >= 2 && promote <= 5) ? promote : 5;   /* 預設升皇后 */
    else
        promote = 0;

    S.pv[0] = fr; S.pv[1] = fc; S.pv[2] = tr; S.pv[3] = tc; S.pv[4] = promote;
    S.pending = 1;                                           /* 等 server 回 OK 才真的走到棋盤上 */
    if (core_send("MOVE %d %d %d %d %d", fr, fc, tr, tc, promote) < 0) {
        S.pending = 0;
        return MV_SEND_FAILED;
    }
    return MV_SENT;
}

int core_legal_targets(int r, int c, int mark[8][8])
{
    if (S.mode == M_IDLE) return -1;
    if (r < 0 || r > 7 || c < 0 || c > 7 || S.board[r][c] == EMPTY) return -2;
    int side = (S.board[r][c] > 0) ? 1 : -1;
    if (S.mode == M_PLAYING && side != S.my_color) return -3;

    int cnt = 0;
    for (int tr = 0; tr < 8; tr++)
        for (int tc = 0; tc < 8; tc++) {
            int ok = is_legal_move(S.board, &S.tracker, r, c, tr, tc, side);
            if (mark) mark[tr][tc] = ok;
            cnt += ok;
        }
    return cnt;
}
