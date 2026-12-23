#include "unp.h"
#include <stdarg.h>
#include <ctype.h>
#include <fcntl.h>
#include "chess_logic.h"
#include "pwhash.h"
#include <sys/stat.h>
#include <sys/wait.h>

#define CHESS_PORT    9527
#define MAX_CLIENTS   64
#define MAX_ROOMS     32
#define MAX_AUDIENCE  16
#define MAX_MOVES     1000
#define NAME_LEN      16
#define PASS_LEN      32
#define LINEBUF       1024
#define OUTBUF_MAX    (256 * 1024)  
#define HISTLINE      16384
#define USERS_FILE    "users.txt"
#define HISTORY_FILE  "history.txt"
#define MAX_LOGIN_FAILURES 5        /* 最多可嘗試的登入次數(目前為5) */
#define MAX_HASH_JOBS      8        /* 最多可同時處理的hash數目(可同時登入或註冊的最大裝置數目) */
#define HIST_MAX_RECENT    20       /* HISTORY <n>: n: 1 ~ 20 */

enum { JOB_LOGIN = 1, JOB_REGISTER };

/* 棋鐘 (chess clock): 每位玩家整盤棋的總時間, 以及每走一步加回的秒數 (Fischer increment) */
static int clock_seconds      = 600;   /* CREATE 沒指定模式時: 每位玩家 10 分鐘 (clock=<秒>)  */
static int increment_seconds  = 0;     /* CREATE 沒指定模式時: 每步加幾秒 (inc=<秒>)          */

/* 時間模式 (CREATE / QUICK 的參數). 也可以自訂: CREATE <分鐘> <每步加秒> */
static const struct { const char *name; int base_s, inc_s; } TC_PRESETS[] = {
    { "BULLET",  60,  1 },     /* 子彈棋:  1 分 + 每步 1 秒  */
    { "BLITZ",  300,  3 },     /* 快棋:    5 分 + 每步 3 秒  */
    { "SLOW",   900, 10 },     /* 慢棋:   15 分 + 每步 10 秒 */
};
#define TC_MAX_MINUTES   180
#define TC_MAX_INCREMENT  60

/* 各種timeout */
static int grace_period       = 60;    /* 斷線重連時間(60秒內)                              */
static int login_timeout      = 300;   /* 登入畫面持續時間(300秒內, 連線進入後開始計時)         */
static int idle_timeout       = 900;   /* 掛機畫面持續時間(900秒內, 偵測登入之後 沒有傳送任何訊息)*/
static int wait_room_timeout  = 60;    /* 房間持續時間 (60秒,超過後退回 idle)                 */
static int ready_timeout      = 60;    /* 房間創立後, 若時間到(60秒)仍unready,則退出          */

typedef struct Room Room;

enum { ROLE_NONE = 0, ROLE_PLAYER, ROLE_WATCHER };
enum { ROOM_FREE = 0, ROOM_WAITING, ROOM_SETUP, ROOM_PLAYING };
/* WAITING = ONE Player 
 * SETUP   = TWO Player, but at least one are not READY
 * PLAYING = Game start */

typedef struct {
    int    fd;
    char   inbuf[LINEBUF];     /* bytes received but not yet forming a full line */
    int    inlen;
    char   outbuf[OUTBUF_MAX]; /* bytes we could not write yet (socket is non-blocking) */
    int    outlen;
    int    kill;               /* set when the connection must be dropped (checked in main loop) */
    time_t connected_at;
    time_t last_input;
    char   name[NAME_LEN];     /* valid when logged_in */
    int    logged_in;
    int    login_failures;     /* wrong passwords on this connection */
    int    job_fd;             /* read end of the pipe from a running hash child, -1 if none */
    pid_t  job_pid;
    int    job_mode;           /* JOB_LOGIN / JOB_REGISTER */
    int    job_exists;         /* JOB_LOGIN: does the account exist? (the child hashes anyway) */
    char   job_name[NAME_LEN];
    char   job_buf[256];       /* what the child has written so far */
    int    job_len;
    Room  *room;               /* NULL when not in any room */
    int    role;               /* ROLE_PLAYER / ROLE_WATCHER (valid when room != NULL) */
    int    color;              /* 1: White, -1: Black */
} Client;

typedef struct { signed char fr, fc, tr, tc, promote; } Move;

struct Room {
    int    state;             /* ROOM_FREE / ROOM_WAITING / ROOM_SETUP / ROOM_PLAYING */
    int    id;                /* unique, never reused */
    Client *white, *black;    /* NULL while a player is disconnected (seat kept, see grace) */
    char   white_name[NAME_LEN], black_name[NAME_LEN];
    Client *aud[MAX_AUDIENCE];
    int    naud;
    int    turn;              /* 1: White, -1: Black */
    int    draw_offer;        /* 0 none, 1: from white, -1: from black */
    time_t created_at;
    int    white_ready, black_ready;   /* SETUP: who has typed READY */
    time_t setup_started;      /* SETUP: when the second player sat down */
    /* 棋鐘 (單位: 毫秒). white_ms / black_ms 是「上一次換手時」的剩餘時間;
     * 正在思考那一方的真正剩餘時間 = 自己的 _ms - (現在 - turn_started_ms) */
    long long white_ms, black_ms;
    long long turn_started_ms;  /* monotonic 時間: 輪到目前這一方的那一刻 */
    int    base_s, inc_s;       /* 這個房間的時間模式: 每人幾秒 + 每走一步加幾秒 */
    time_t white_deadline, black_deadline;   /* reconnect deadlines (valid while that player is absent) */
    Move   log[MAX_MOVES];
    int    nmoves;
};

static Client clients[MAX_CLIENTS];
static Room   rooms[MAX_ROOMS];
static int    next_room_id = 1;
static int    next_game_id = 1;

/* ====================================================================== */
/* 棋鐘相關                                                                */
/* ====================================================================== */

/* 毫秒級的 monotonic 時間: 不受系統改時間 (NTP / 手動) 影響, 適合拿來量經過多久 */
static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ====================================================================== */
/* sending 相關 (non-blocking, buffered)                                   */
/* ====================================================================== */

/* 把 outbuf 裡累積的資料盡量寫到 socket */
static void flush_client(Client *c)
{
    while (c->fd != -1 && c->outlen > 0 && !c->kill) {
        ssize_t n = write(c->fd, c->outbuf, c->outlen);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;   /* 現在寫不下 目前寫不進去 先放著 (nonblocking) */
            c->kill = 1;                                           /* 其他錯誤: 連線斷掉 */
            return;
        }
        if (n == 0) return;
        c->outlen -= n; /* 已送出長度為n的字串 */
        memmove(c->outbuf, c->outbuf + n, c->outlen); /* 向前平移 */
    }
}

/* 把訊息放進 outbuf（組字串、加換行、檢查上限) */
static void send_line(Client *c, const char *fmt, ...)
{
    if (c == NULL || c->fd == -1 || c->kill) return;
    char buf[LINEBUF];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap); // 這邊跟snprintf概念差不多
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(buf) - 2) n = sizeof(buf) - 2;
    buf[n++] = '\n';

    if (c->outlen + n > OUTBUF_MAX) { c->kill = 1; return; } // output的buffer爆了 可能是因為斷線導致資料送不出去
    memcpy(c->outbuf + c->outlen, buf, n); //先放進 outbuf
    c->outlen += n;
    flush_client(c); // try write
}

/* 給所有的audience傳訊息 */
static void send_audience(Room *r, const char *fmt, ...)
{
    char buf[LINEBUF];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap); //這邊跟snprintf概念差不多 
    va_end(ap);
    for (int i = 0; i < r->naud; i++) send_line(r->aud[i], "%s", buf); // 給所有的audience傳訊息
}

/* ====================================================================== */
/* accounts 相關                                                          */
/* ====================================================================== */

/* Passwords are never stored: users.txt holds  name pbkdf2$<iterations>$<salt>$<hash>
 * (see pwhash.h). Old plaintext lines still work and are upgraded after the next good login. */

static int  active_jobs = 0;           /* 看目前有幾個正在hash的children在跑 */
static char dummy_hash[PW_HASH_MAX];   /* AI寫的細節 是一個假的hash 讓他帳號的名稱不存在時 需要讀取的時間和密碼錯誤的時間是一樣的 */

// 判斷帳號的名稱是否合理(只能是英文字母、數字或底線) 否則hash會壞掉
static int valid_name(const char *s)
{
    size_t n = strlen(s);
    if (n == 0 || n >= NAME_LEN) return 0;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)s[i]) && s[i] != '_') return 0;
    return 1;
}

// 查看目前有沒有user的帳號 並把hash回傳(value-result argument)
static int lookup_user(const char *name, char *hash_out, size_t sz)
{
    FILE *fp = fopen(USERS_FILE, "r");
    if (!fp) return 0;
    char n[64], h[128];
    int found = 0;
    while (fscanf(fp, "%63s %127s", n, h) == 2) {
        if (strcmp(n, name) == 0) {
            snprintf(hash_out, sz, "%s", h);
            found = 1;
            break;
        }
    }
    fclose(fp);
    return found;
}

// 更新hash 如果用的是舊的hash會判斷出來後 更改為新的hash
static int rewrite_user_hash(const char *name, const char *newhash)
{
    FILE *in = fopen(USERS_FILE, "r");
    if (!in) return -1;
    FILE *out = fopen(USERS_FILE ".tmp", "w");
    if (!out) { fclose(in); return -1; }
    char n[64], h[128];
    while (fscanf(in, "%63s %127s", n, h) == 2)
        fprintf(out, "%s %s\n", n, strcmp(n, name) == 0 ? newhash : h); // 判斷目前登入的帳號是用新的hash還是舊的 
    fclose(in);
    if (fclose(out) != 0) { remove(USERS_FILE ".tmp"); return -1; } // 如果有問題 .tmp檔案就不覆蓋
    return rename(USERS_FILE ".tmp", USERS_FILE);
}

// 判斷該帳號是否在線上(搶登的時候會用到)
static Client *find_online(const char *name)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd != -1 && clients[i].logged_in && strcmp(clients[i].name, name) == 0)
            return &clients[i];
    return NULL;
}

/* ====================================================================== */
/* history file 相關                                                       */
/*   gid time white black result reason nmoves  fr fc tr tc p  fr fc ...   */
/* ====================================================================== */

// n 是步數 used 的作用是知道前面的 history 字串長度(除了實際對局的細節之外) 才知道 log 從哪裡開始
typedef struct {
    int  gid, n, used;
    char time[32], w[NAME_LEN], b[NAME_LEN], res[16], reason[32];
} HistHead;

// 對局資訊放入 line 中
static int parse_hist_head(const char *line, HistHead *h)
{
    h->used = 0;
    int k = sscanf(line, "%d %31s %15s %15s %15s %31s %d%n", // %d%n 可以知道前面的長度
                   &h->gid, h->time, h->w, h->b, h->res, h->reason, &h->n, &h->used);
    return k == 7;
}

// 掃過整個 history.txt，找出最大的 gid，next_game_id 設為它加 1
static void load_next_game_id(void)
{
    static char line[HISTLINE];
    FILE *fp = fopen(HISTORY_FILE, "r");
    if (!fp) return;
    int gid;
    while (fgets(line, sizeof(line), fp))
        if (sscanf(line, "%d", &gid) == 1 && gid >= next_game_id) next_game_id = gid + 1;
    fclose(fp);
}

// 儲存對局的結果
static void save_history(Room *r, const char *res, const char *reason)
{
    FILE *fp = fopen(HISTORY_FILE, "a");
    if (!fp) { perror("history fopen"); return; }
    char ts[32];
    time_t now = time(NULL);
    strftime(ts, sizeof(ts), "%Y-%m-%d_%H:%M", localtime(&now));
    fprintf(fp, "%d %s %s %s %s %s %d", next_game_id++, ts,
            r->white_name, r->black_name, res, reason, r->nmoves);
    for (int i = 0; i < r->nmoves; i++)
        fprintf(fp, " %d %d %d %d %d", r->log[i].fr, r->log[i].fc,
                r->log[i].tr, r->log[i].tc, r->log[i].promote);
    fputc('\n', fp);
    fclose(fp);
}

/* ====================================================================== */
/* rooms 相關                                                              */
/* ====================================================================== */

// 顧名思義
static Room *find_room(int id)
{
    for (int i = 0; i < MAX_ROOMS; i++)
        if (rooms[i].state != ROOM_FREE && rooms[i].id == id) return &rooms[i];
    return NULL;
}

/* 如果這個client是White 那對手就是black 反之同理
    但可能會是null (當對手掉線時: send_line(NULL) ) */
static Client *opponent_of(Client *c)
{
    return (c->room->white == c) ? c->room->black : c->room->white; 
}

// 重製當前 client 狀態 (基本上就是退出 Room 後變回 idle 狀態)
static void detach(Client *c)
{
    c->last_input = time(NULL); // 重新開始計算 idle time
    c->room = NULL;
    c->role = ROLE_NONE;
    c->color = 0;
}

/* 重製此房間 */
static void end_room(Room *r)
{
    if (r->white) detach(r->white);
    if (r->black) detach(r->black);
    for (int i = 0; i < r->naud; i++) detach(r->aud[i]);
    r->naud = 0;
    r->white = r->black = NULL;
    r->state = ROOM_FREE;
}

/* 把結果放入 history.txt 然後送出結果給兩個 client 及觀眾 */
static void clock_line(const Room *r, char *buf, size_t sz, int stopped);

static void finish_game(Room *r, int winner, const char *reason)
{
    const char *res = (winner == 1) ? "WHITE_WIN" : (winner == -1) ? "BLACK_WIN" : "DRAW";

    /* 停錶: 送出最後的時間 (CLOCK ... -), 讓 client 把鐘停在 server 的數字上 */
    char clk[64];
    clock_line(r, clk, sizeof(clk), 1);
    send_line(r->white, "%s", clk);
    send_line(r->black, "%s", clk);
    send_audience(r, "%s", clk);

    send_line(r->white, "GAME_OVER %s %s", res, reason);
    send_line(r->black, "GAME_OVER %s %s", res, reason);
    send_audience(r, "GAME_OVER %s %s", res, reason);
    save_history(r, res, reason);
    printf("[room %d] %s vs %s: %s %s after %d moves\n",
           r->id, r->white_name, r->black_name, res, reason, r->nmoves);
    end_room(r);
}

/* ---- 棋鐘 ---- */

/* 某一方「此刻」的剩餘時間 (毫秒, 可能 <= 0 表示已經超時) */
static long long clock_left(const Room *r, int side, long long now)
{
    long long base = (side == 1) ? r->white_ms : r->black_ms;
    if (r->turn == side) base -= now - r->turn_started_ms;   /* 只有輪到的那一方在扣時間 */
    return base;
}

/* 組出 CLOCK 行:  CLOCK <白方剩餘ms> <黑方剩餘ms> <W|B|->
 *   W / B : 這一方的鐘正在走 (client 收到後自己往下扣)
 *   -     : 棋鐘已停 (對局結束), 兩個數字就是最後的時間 */
static void clock_line(const Room *r, char *buf, size_t sz, int stopped)
{
    long long now = now_ms();
    long long w = clock_left(r, 1, now), b = clock_left(r, -1, now);
    snprintf(buf, sz, "CLOCK %lld %lld %c", w > 0 ? w : 0, b > 0 ? b : 0,
             stopped ? '-' : (r->turn == 1 ? 'W' : 'B'));
}

/* 對齊時間: 把 server 的棋鐘送給兩位玩家和所有觀眾 */
static void send_clock(Room *r)
{
    char buf[64];
    clock_line(r, buf, sizeof(buf), 0);
    send_line(r->white, "%s", buf);
    send_line(r->black, "%s", buf);
    send_audience(r, "%s", buf);
}

static void rebuild_position(const Room *r, int n, int board[8][8], GameStateTracker *tr);

/* side 是不是只剩國王 */
static int only_king(int board[8][8], int side)
{
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++)
            if (board[i][j] * side > 0 && abs(board[i][j]) != W_KING) return 0;
    return 1;
}

/* 正在走的一方時間用完了嗎? 用完就結束這盤棋, 回傳 1.
 *   一般情況: 超時的一方輸 (TIMEOUT)
 *   但若對手只剩國王 (怎麼走都不可能將死): 和棋 (TIMEOUT_VS_INSUFFICIENT, FIDE 規則 6.9) */
static int flag_fell(Room *r)
{
    if (r->state != ROOM_PLAYING) return 0;
    if (clock_left(r, r->turn, now_ms()) > 0) return 0;
    if (r->turn == 1) r->white_ms = 0; else r->black_ms = 0;
    printf("[room %d] %s ran out of time\n", r->id, r->turn == 1 ? r->white_name : r->black_name);

    int board[8][8];
    GameStateTracker tr;
    rebuild_position(r, r->nmoves, board, &tr);
    if (only_king(board, -r->turn)) finish_game(r, 0, "TIMEOUT_VS_INSUFFICIENT");
    else                            finish_game(r, -r->turn, "TIMEOUT");
    return 1;
}

/* 解析 CREATE / QUICK 後面的時間模式.
 *   回傳 1 = 有指定 (寫進 *base_s / *inc_s), 0 = 沒有參數, -1 = 格式錯誤 */
static int parse_time_control(const char *line, int *base_s, int *inc_s)
{
    char word[32];
    int minutes, inc;
    if (sscanf(line, "%*s %31s", word) != 1) return 0;
    for (char *p = word; *p; p++) *p = toupper((unsigned char)*p);
    for (size_t i = 0; i < sizeof(TC_PRESETS) / sizeof(TC_PRESETS[0]); i++)
        if (strcmp(word, TC_PRESETS[i].name) == 0) {
            *base_s = TC_PRESETS[i].base_s;
            *inc_s  = TC_PRESETS[i].inc_s;
            return 1;
        }
    if (sscanf(line, "%*s %d %d", &minutes, &inc) == 2 &&
        minutes >= 1 && minutes <= TC_MAX_MINUTES && inc >= 0 && inc <= TC_MAX_INCREMENT) {
        *base_s = minutes * 60;
        *inc_s  = inc;
        return 1;
    }
    return -1;
}

#define TC_USAGE "BULLET|BLITZ|SLOW|<minutes 1-180> <increment 0-60>"

/* 時間模式的名稱 (給 server 自己的 log 用) */
static const char *tc_name(int base_s, int inc_s)
{
    for (size_t i = 0; i < sizeof(TC_PRESETS) / sizeof(TC_PRESETS[0]); i++)
        if (TC_PRESETS[i].base_s == base_s && TC_PRESETS[i].inc_s == inc_s) return TC_PRESETS[i].name;
    return "CUSTOM";
}

/* select() 最多該睡多久 (毫秒): 平常 1 秒, 但若有人的棋鐘快走完, 就在那一刻醒來 */
static long long ms_until_next_flag(void)
{
    long long wait = 1000, now = now_ms();
    for (int i = 0; i < MAX_ROOMS; i++) {
        if (rooms[i].state != ROOM_PLAYING) continue;
        long long left = clock_left(&rooms[i], rooms[i].turn, now);
        if (left < wait) wait = (left < 0) ? 0 : left;
    }
    return wait;
}

// 把某個觀眾從 Room 中移除
static void remove_audience(Room *r, Client *c)
{
    for (int i = 0; i < r->naud; i++) {
        if (r->aud[i] == c) {
            r->aud[i] = r->aud[--r->naud];
            return;
        }
    }
}

// SETUP 階段（兩人都坐下、等 READY，棋還沒開始）但有一個client(gone)烙跑 
static void unseat_player(Room *r, Client *gone)
{
    Client *stay = (r->white == gone) ? r->black : r->white;
    detach(gone);
    if (!stay) { send_audience(r, "ROOM_CLOSED"); end_room(r); return; }
    // 如果 stay 是 NULL（沒有人留下），就通知觀眾 ROOM_CLOSED 並關閉房間。 

    // 剩下的那個人晉升為房主(White)
    r->white = stay;
    snprintf(r->white_name, sizeof(r->white_name), "%s", stay->name);
    stay->color = 1;
    r->black = NULL;
    r->black_name[0] = '\0';
    r->white_ready = r->black_ready = 0;
    r->state = ROOM_WAITING;
    r->created_at = time(NULL); // 房間的計時器重啟
    send_line(stay, "NOTICE opponent left - waiting for a new opponent");
    send_audience(r, "SPEC_INFO %s -", r->white_name);
}

/* Used by LEAVE, LOGOUT, QUIT and deliberate exits.
 *   watcher/audience  -> just removed from the audience
 *   creator, waiting  -> room is closed
 *   player, setup     -> leaves the room; the other player waits for a new opponent
 *   player, playing   -> 投降: opponent wins with the given reason 
 */
static void leave_room(Client *c, const char *reason)
{
    Room *r = c->room;
    if (!r) return;

    if (c->role == ROLE_WATCHER) {
        remove_audience(r, c);
        detach(c);
    } else if (r->state == ROOM_WAITING) {
        send_audience(r, "ROOM_CLOSED");
        end_room(r);
    } else if (r->state == ROOM_SETUP) {
        unseat_player(r, c);
    } else {
        finish_game(r, -c->color, reason);
    }
}

/* 某個client掉線 等待重新連回的機制 */
static void connection_lost(Client *c)
{
    Room *r = c->room;
    if (r && c->role == ROLE_PLAYER && r->state == ROOM_PLAYING && grace_period > 0) {
        time_t deadline = time(NULL) + grace_period;
        Client *opp = opponent_of(c);
        if (c->color == 1) { r->white = NULL; r->white_deadline = deadline; }
        else               { r->black = NULL; r->black_deadline = deadline; }
        send_line(opp, "NOTICE opponent disconnected - seat held for %d s", grace_period);
        send_audience(r, "NOTICE %s disconnected", c->name);
        printf("[room %d] %s lost connection, seat held for %d s\n", r->id, c->name, grace_period);
        detach(c);
    } else {
        leave_room(c, "DISCONNECT");
    }
}

// deal with zombie process (main) or some child process(drop_client)
static void reap_job(Client *c, int kill_it)
{
    if (c->job_fd == -1) return;
    close(c->job_fd);
    if (kill_it) kill(c->job_pid, SIGKILL);
    waitpid(c->job_pid, NULL, 0);
    c->job_fd = -1;
    c->job_len = 0;
    active_jobs--;
}

// 斷開和server的連線 
static void drop_client(Client *c, int lost)
{
    reap_job(c, 1);                       /* client left while its password was being checked */
    if (lost) connection_lost(c);
    else      leave_room(c, "QUIT");
    flush_client(c);                      /* best effort: deliver a last BYE / error line */
    Close(c->fd);
    c->fd = -1;
    c->inlen = c->outlen = 0;
    c->kill = 0;
    c->logged_in = 0;
    c->name[0] = '\0';
    detach(c);
}

/* 斷線重啟尋找哪個房間及處理 */
static void try_resume(Client *c)
{
    for (int i = 0; i < MAX_ROOMS; i++) {
        Room *r = &rooms[i];
        if (r->state != ROOM_PLAYING) continue;

        // 確認斷線前資訊
        int color = 0;
        if (r->white == NULL && strcmp(r->white_name, c->name) == 0)      color = 1;
        else if (r->black == NULL && strcmp(r->black_name, c->name) == 0) color = -1;
        if (!color) continue;

        if (color == 1) r->white = c; else r->black = c;
        c->room = r;
        c->role = ROLE_PLAYER;
        c->color = color;
        /* 棋鐘在斷線期間照樣在走, 這裡「不」重設 turn_started_ms (斷線不能拿來偷時間) */
        send_line(c, "RESUME %c %s %d %d", color == 1 ? 'W' : 'B',
                  color == 1 ? r->black_name : r->white_name, r->base_s, r->inc_s);

        // 送出棋局的 log
        for (int m = 0; m < r->nmoves; m++)
            send_line(c, "LOG %d %d %d %d %d", r->log[m].fr, r->log[m].fc,
                      r->log[m].tr, r->log[m].tc, r->log[m].promote);
        char clk[64];
        clock_line(r, clk, sizeof(clk), 0);
        send_line(c, "%s", clk);                    // 重連後先對齊一次棋鐘
        send_line(c, "RESUME_END");

        // 看看斷線過程中有沒有求和要求
        if (r->draw_offer == -color) send_line(c, "DRAW_OFFERED");

        send_line(opponent_of(c), "NOTICE opponent reconnected");
        send_audience(r, "NOTICE %s reconnected", c->name);
        printf("[room %d] %s resumed\n", r->id, c->name);
        return;
    }
}

/* ====================================================================== */
/* command handlers  相關                                                  */
/* ====================================================================== */

// 顧名思義
static int need_login(Client *c)
{
    if (!c->logged_in) { send_line(c, "ERR login required"); return 0; }
    return 1;
}

// 看看某個 client 是否開啟遊戲
static Room *playing_room(Client *c)
{
    Room *r = c->room;
    if (r && c->role == ROLE_PLAYER && r->state == ROOM_SETUP) {
        send_line(c, "ERR game has not started - both players must type READY");
        return NULL;
    }
    if (!r || c->role != ROLE_PLAYER || r->state != ROOM_PLAYING) {
        send_line(c, "ERR not in a game");
        return NULL;
    }
    if (flag_fell(r)) return NULL;      /* 時間已經用完: 這盤已經以 TIMEOUT 結束 (GAME_OVER 已送出) */
    return r;
}

static void process_input(Client *c);

/* hash */
static void hash_child(int wfd, int mode, const char *plain, const char *stored)
{
    char out[PW_HASH_MAX + 16];
    if (mode == JOB_LOGIN) {
        int ok = pw_verify(plain, stored);
        char nh[PW_HASH_MAX] = "-";
        if (ok && pw_needs_upgrade(stored) && pw_hash(plain, nh, sizeof(nh)) != 0)
            snprintf(nh, sizeof(nh), "-");
        snprintf(out, sizeof(out), "%d %s\n", ok, nh);          /* "1 -" / "1 <new hash>" / "0 -" */
    } else {
        char h[PW_HASH_MAX];
        if (pw_hash(plain, h, sizeof(h)) == 0) snprintf(out, sizeof(out), "1 %s\n", h);
        else                                   snprintf(out, sizeof(out), "0 -\n");
    }
    size_t len = strlen(out), done = 0;
    while (done < len) {
        ssize_t n = write(wfd, out + done, len - done);
        if (n <= 0) break;
        done += n;
    }
    _exit(0);                              /* _exit, not exit: do not flush the copied stdio buffers */
}

/* hash. */
static int start_hash_job(Client *c, int mode, const char *name, int exists,
                          const char *plain, const char *stored)
{
    if (active_jobs >= MAX_HASH_JOBS) { send_line(c, "ERR server busy, try again in a moment"); return -1; }

    int p[2];
    if (pipe(p) < 0) { send_line(c, "ERR server error"); return -1; }
    fflush(stdout);                        /* do not copy pending log output into the child */

    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); send_line(c, "ERR server error"); return -1; }

    if (pid == 0) {                                          /* ---- child ---- */
        for (int fd = 3; fd < FD_SETSIZE; fd++)             /* let go of every client socket and the listen socket */
            if (fd != p[1]) close(fd);
        hash_child(p[1], mode, plain, stored);
    }

    close(p[1]);                                             /* ---- parent ---- */
    int fl = fcntl(p[0], F_GETFL, 0);
    fcntl(p[0], F_SETFL, fl | O_NONBLOCK);                   /* a stale select() bit must never make us block */
    c->job_fd = p[0];
    c->job_pid = pid;
    c->job_mode = mode;
    c->job_exists = exists;
    c->job_len = 0;
    snprintf(c->job_name, sizeof(c->job_name), "%s", name);
    active_jobs++;
    return 0;
}

// register後的狀態 (看看可不可行)
static void finish_register(Client *c, const char *name, int ok, const char *hashed)
{
    if (!ok) { send_line(c, "ERR server cannot hash the password"); return; }

    /* Another connection may have registered the same name while we were hashing. */
    char tmp[128];
    if (lookup_user(name, tmp, sizeof(tmp))) { send_line(c, "ERR name already taken"); return; }

    FILE *fp = fopen(USERS_FILE, "a");
    if (!fp) { send_line(c, "ERR server cannot save account"); return; }
    fprintf(fp, "%s %s\n", name, hashed);
    fclose(fp);
    send_line(c, "REGISTERED");
}

// login 處理
static void finish_login(Client *c, const char *name, int ok, const char *newhash)
{
    if (!ok) {
        send_line(c, "ERR wrong name or password");
        if (++c->login_failures >= MAX_LOGIN_FAILURES) {
            printf("fd %d: too many failed logins\n", c->fd);
            send_line(c, "ERR too many failed attempts");
            drop_client(c, 0);
        }
        return;
    }
    c->login_failures = 0;

    /* 更新 hash */
    if (strcmp(newhash, "-") != 0 && rewrite_user_hash(name, newhash) == 0)
        printf("account %s: password hash upgraded\n", name);

    /* 處理搶登問題(把原本的踢掉 讓新的進來) */
    Client *old = find_online(name);
    if (old && old != c) {
        send_line(old, "KICKED logged in from another connection");
        drop_client(old, 1);
    }

    snprintf(c->name, sizeof(c->name), "%s", name);
    c->logged_in = 1;
    send_line(c, "LOGIN_OK %s", c->name);
    try_resume(c);
}

/* The child closed its pipe: read its answer, collect it, and finish the request in the parent.
    去處理下面那一些可能產生的工作 JOB
*/
static void complete_job(Client *c)
{
    int mode = c->job_mode, exists = c->job_exists, ok = 0;
    char name[NAME_LEN], hash[PW_HASH_MAX] = "-";
    snprintf(name, sizeof(name), "%s", c->job_name);

    c->job_buf[c->job_len] = '\0';
    int parsed = (sscanf(c->job_buf, "%d %127s", &ok, hash) == 2);
    reap_job(c, 0);

    if (!parsed) send_line(c, "ERR server error (hash worker failed)");
    else if (mode == JOB_REGISTER) finish_register(c, name, ok, hash);
    else                           finish_login(c, name, exists && ok, hash);

    if (c->fd != -1 && !c->kill) process_input(c);     /* commands that arrived while we were busy */
}

// 處理 register
static void handle_register(Client *c, const char *line)
{
    char name[64], pass[64];
    if (c->logged_in) { send_line(c, "ERR already logged in"); return; }
    if (sscanf(line, "%*s %63s %63s", name, pass) != 2) {
        send_line(c, "ERR usage: REGISTER <name> <pass>");
        return;
    }
    if (!valid_name(name)) { send_line(c, "ERR bad name (1-15 chars: letters, digits, _)"); return; }
    if (strlen(pass) >= PASS_LEN) { send_line(c, "ERR password too long"); return; }

    char tmp[128];
    if (lookup_user(name, tmp, sizeof(tmp))) { send_line(c, "ERR name already taken"); return; }

    start_hash_job(c, JOB_REGISTER, name, 0, pass, "");        /* answer comes from complete_job() */
}

// 處理 login 
static void handle_login(Client *c, const char *line)
{
    char name[64], pass[64];
    if (c->logged_in) { send_line(c, "ERR already logged in"); return; }
    if (sscanf(line, "%*s %63s %63s", name, pass) != 2) {
        send_line(c, "ERR usage: LOGIN <name> <pass>");
        return;
    }
    char stored[128];
    int exists = valid_name(name) && lookup_user(name, stored, sizeof(stored));
    /* Always do one full hash computation, even for an unknown name, so the reply
     * time does not reveal which account names exist. */
    start_hash_job(c, JOB_LOGIN, name, exists, pass, exists ? stored : dummy_hash);
}

// 檢查帳號是否存在
static void handle_checkuser(Client *c, const char *line)
{
    char name[64], tmp[128];
    if (c->logged_in) { send_line(c, "ERR already logged in"); return; }
    if (sscanf(line, "%*s %63s", name) != 1) { send_line(c, "ERR usage: CHECKUSER <name>"); return; }
    if (valid_name(name) && lookup_user(name, tmp, sizeof(tmp))) send_line(c, "USER_FOUND");
    else                                                         send_line(c, "NO_SUCH_USER");
}

// 處理 logout 
static void handle_logout(Client *c)
{
    if (!need_login(c)) return;
    leave_room(c, "LOGOUT");            /* forfeits if mid-game */
    c->logged_in = 0;
    c->name[0] = '\0';
    send_line(c, "LOGGED_OUT");
}

// 開一個新房間 (時間模式: 每人 base_s 秒, 每步加 inc_s 秒)
static void create_room(Client *c, int base_s, int inc_s)
{
    Room *r = NULL;
    for (int i = 0; i < MAX_ROOMS; i++)
        if (rooms[i].state == ROOM_FREE) { r = &rooms[i]; break; }
    if (!r) { send_line(c, "ERR no free room"); return; }

    memset(r, 0, sizeof(*r));
    r->state = ROOM_WAITING;
    r->id = next_room_id++;
    r->created_at = time(NULL);
    r->white = c;
    snprintf(r->white_name, sizeof(r->white_name), "%s", c->name);
    r->base_s = base_s;
    r->inc_s = inc_s;
    c->room = r;
    c->role = ROLE_PLAYER;
    c->color = 1;
    send_line(c, "ROOM_CREATED %d %d %d", r->id, base_s, inc_s);
    printf("[room %d] created by %s (%s %d+%d)\n", r->id, c->name, tc_name(base_s, inc_s), base_s, inc_s);
}

// 處理 create room:  CREATE [BULLET|BLITZ|SLOW|<分鐘> <每步加秒>]  (沒指定就用 server 的 clock= / inc=)
static void handle_create(Client *c, const char *line)
{
    if (!need_login(c)) return;
    if (c->room) { send_line(c, "ERR already in a room"); return; }
    int base_s = clock_seconds, inc_s = increment_seconds;
    if (parse_time_control(line, &base_s, &inc_s) < 0) { send_line(c, "ERR usage: CREATE [" TC_USAGE "]"); return; }
    create_room(c, base_s, inc_s);
}

// 處理 list (看看現在有哪一些已經建立的room)
static void handle_list(Client *c)
{
    if (!need_login(c)) return;
    for (int i = 0; i < MAX_ROOMS; i++) {
        Room *r = &rooms[i];
        if (r->state == ROOM_FREE) continue;
        send_line(c, "ROOM %d %s %s %s %d %d %d", r->id,
                  r->state == ROOM_WAITING ? "WAITING" : r->state == ROOM_SETUP ? "SETUP" : "PLAYING",
                  r->white_name,
                  r->state == ROOM_WAITING ? "-" : r->black_name,
                  r->naud, r->base_s, r->inc_s);
    }
    send_line(c, "LIST_END");
}

// 顧名思義
static void start_game(Room *r)
{
    r->state = ROOM_PLAYING;
    r->turn = 1;
    r->nmoves = 0;
    r->draw_offer = 0;
    r->white_ms = r->black_ms = (long long)r->base_s * 1000;     /* 這個房間的時間模式 */
    r->turn_started_ms = now_ms();       /* 白方的鐘從這一刻開始走 */

    send_line(r->white, "START W %s %d %d", r->black_name, r->base_s, r->inc_s);
    send_line(r->black, "START B %s %d %d", r->white_name, r->base_s, r->inc_s);
    send_audience(r, "SPEC_INFO %s %s", r->white_name, r->black_name);
    send_clock(r);                       /* START 會讓 client 重設棋鐘, 所以 CLOCK 緊跟在後 */
    printf("[room %d] %s vs %s: both ready, game started\n", r->id, r->white_name, r->black_name);
}

// 其中一個client加入一個已經存在的房間 然後處理房間資訊 並將兩個client設定為UNREADY 
static void join_room(Client *c, Room *r)
{
    r->black = c;
    snprintf(r->black_name, sizeof(r->black_name), "%s", c->name);
    c->room = r;
    c->role = ROLE_PLAYER;
    c->color = -1;
    r->state = ROOM_SETUP;
    r->white_ready = r->black_ready = 0;
    r->setup_started = time(NULL);

    send_line(r->white, "LOBBY W %s %d %d", r->black_name, r->base_s, r->inc_s);
    send_line(r->black, "LOBBY B %s %d %d", r->white_name, r->base_s, r->inc_s);
    send_audience(r, "SPEC_INFO %s %s", r->white_name, r->black_name);
}

// Room 狀態
static Room *setup_room(Client *c)
{
    Room *r = c->room;
    if (!r || c->role != ROLE_PLAYER)  { send_line(c, "ERR not in a room"); return NULL; }
    if (r->state == ROOM_WAITING)      { send_line(c, "ERR no opponent yet"); return NULL; }
    if (r->state == ROOM_PLAYING)      { send_line(c, "ERR the game has already started"); return NULL; }
    return r;
}

// Ready
static void handle_ready(Client *c)
{
    if (!need_login(c)) return;
    Room *r = setup_room(c);
    if (!r) return;

    int *mine = (c->color == 1) ? &r->white_ready : &r->black_ready;
    if (*mine) { send_line(c, "ERR you are already ready"); return; }
    *mine = 1;
    send_line(c, "READY_OK");
    send_line(opponent_of(c), "OPP_READY");

    if (r->white_ready && r->black_ready) start_game(r);
}

// UNREADY
static void handle_unready(Client *c)
{
    if (!need_login(c)) return;
    Room *r = setup_room(c);
    if (!r) return;

    int *mine = (c->color == 1) ? &r->white_ready : &r->black_ready;
    if (!*mine) { send_line(c, "ERR you are not ready"); return; }
    *mine = 0;
    r->setup_started = time(NULL);               /* fresh time to think it over */
    send_line(c, "UNREADY_OK");
    send_line(opponent_of(c), "OPP_UNREADY");
}

// 處理 join
static void handle_join(Client *c, const char *line)
{
    int id;
    if (!need_login(c)) return;
    if (sscanf(line, "%*s %d", &id) != 1) { send_line(c, "ERR usage: JOIN <id>"); return; }
    if (c->room) { send_line(c, "ERR already in a room"); return; }

    Room *r = find_room(id);
    if (!r)                       { send_line(c, "ERR no such room"); return; }
    if (r->state != ROOM_WAITING) { send_line(c, "ERR room is full (use WATCH)"); return; }
    join_room(c, r);
}

// Quick 快速配對:  QUICK [BULLET|BLITZ|SLOW|<分鐘> <每步加秒>]
//   有指定模式: 只加入同一個模式、房號最小的等待中房間; 沒有就用這個模式自己開一間
//   沒指定:     加入任何模式的等待中房間; 沒有就用預設模式開一間
static void handle_quick(Client *c, const char *line)
{
    if (!need_login(c)) return;
    if (c->room) { send_line(c, "ERR already in a room"); return; }
    int base_s = clock_seconds, inc_s = increment_seconds;
    int want = parse_time_control(line, &base_s, &inc_s);
    if (want < 0) { send_line(c, "ERR usage: QUICK [" TC_USAGE "]"); return; }

    Room *best = NULL;
    for (int i = 0; i < MAX_ROOMS; i++) {
        Room *r = &rooms[i];
        if (r->state != ROOM_WAITING) continue;
        if (want && (r->base_s != base_s || r->inc_s != inc_s)) continue;
        if (!best || r->id < best->id) best = r;
    }

    if (best) join_room(c, best);
    else      create_room(c, base_s, inc_s);    /* replies ROOM_CREATED <id> ...; wait for an opponent */
}

// 處理 watch (audience)
static void handle_watch(Client *c, const char *line)
{
    int id;
    if (!need_login(c)) return;
    if (sscanf(line, "%*s %d", &id) != 1) { send_line(c, "ERR usage: WATCH <id>"); return; }
    if (c->room) { send_line(c, "ERR already in a room"); return; }

    Room *r = find_room(id);
    if (!r) { send_line(c, "ERR no such room"); return; }
    if (r->naud >= MAX_AUDIENCE) { send_line(c, "ERR audience full"); return; }

    r->aud[r->naud++] = c;
    c->room = r;
    c->role = ROLE_WATCHER;

    // 如果是晚加入的audience 會先給你對局的 log
    send_line(c, "WATCH_OK %d %s %s %d %d", r->id, r->white_name,
              r->state == ROOM_WAITING ? "-" : r->black_name, r->base_s, r->inc_s);
    for (int i = 0; i < r->nmoves; i++)
        send_line(c, "LOG %d %d %d %d %d", r->log[i].fr, r->log[i].fc,
                  r->log[i].tr, r->log[i].tc, r->log[i].promote);
    if (r->state == ROOM_PLAYING) {      /* 對局中才有棋鐘 */
        char clk[64];
        clock_line(r, clk, sizeof(clk), 0);
        send_line(c, "%s", clk);
    }
    send_line(c, "WATCH_SYNC_END");
}

// 處理 leave
static void handle_leave(Client *c)
{
    if (!need_login(c)) return;
    if (!c->room) { send_line(c, "ERR not in a room"); return; }
    if (c->role == ROLE_PLAYER && c->room->state == ROOM_PLAYING) {
        send_line(c, "ERR game in progress (use RESIGN)");
        return;
    }
    leave_room(c, "LEAVE");
    send_line(c, "LEFT");
}

// 處理下棋的行為
static void handle_move(Client *c, const char *line)
{
    int v[5] = {0, 0, 0, 0, 0};
    int n = sscanf(line, "%*s %d %d %d %d %d", &v[0], &v[1], &v[2], &v[3], &v[4]);
    if (n < 4) { send_line(c, "ERR usage: MOVE fr fc tr tc [promote]"); return; }

    Room *r = playing_room(c);
    if (!r) return;
    if (r->turn != c->color) { send_line(c, "ERR not your turn"); return; }

    // 這裡的 server 只會簡單判定有沒有乖乖地下在棋盤內而已 不會檢查是否可以這樣下
    for (int i = 0; i < 4; i++)
        if (v[i] < 0 || v[i] > 7) { send_line(c, "ERR bad coordinates"); return; }
    if (v[0] == v[2] && v[1] == v[3]) { send_line(c, "ERR bad coordinates"); return; }

    int promote = (n == 5 && v[4] >= 2 && v[4] <= 5) ? v[4] : 0;

    /* 棋鐘: 扣掉這一步想了多久, 加上這個房間的每步加秒, 換對方的鐘開始走.
     * 加秒只給「時間還沒用完時」走出的棋步: 已經超時就判超時, 不能靠加秒救回來 */
    long long now = now_ms();
    long long left = clock_left(r, c->color, now);
    if (left <= 0) { flag_fell(r); return; }
    left += (long long)r->inc_s * 1000;
    if (c->color == 1) r->white_ms = left; else r->black_ms = left;
    r->turn = -r->turn;
    r->turn_started_ms = now;

    r->log[r->nmoves].fr = v[0];  r->log[r->nmoves].fc = v[1];
    r->log[r->nmoves].tr = v[2];  r->log[r->nmoves].tc = v[3];
    r->log[r->nmoves].promote = promote;
    r->nmoves++;

    Client *opp = opponent_of(c);

    /* a pending draw offer ends as soon as somebody moves */
    if (r->draw_offer == -c->color) send_line(opp, "DRAW_DECLINED");
    else if (r->draw_offer == c->color) send_line(opp, "DRAW_WITHDRAWN");
    r->draw_offer = 0;

    send_line(c,   "OK");
    send_line(opp, "OPP_MOVE %d %d %d %d %d", v[0], v[1], v[2], v[3], promote);
    send_audience(r, "SPEC_MOVE %d %d %d %d %d", v[0], v[1], v[2], v[3], promote);
    send_clock(r);                       /* 每一步之後: 兩位玩家和觀眾都跟 server 對齊一次時間 */

    if (r->nmoves >= MAX_MOVES) finish_game(r, 0, "MOVE_LIMIT");
}

// 處理認輸 / 投降
static void handle_resign(Client *c)
{
    if (!need_login(c)) return;
    Room *r = playing_room(c);
    if (r) finish_game(r, -c->color, "RESIGN");
}

/* ---- draws 處理 ---- */

static void handle_draw(Client *c)
{
    Room *r = playing_room(c);
    if (!r) return;
    if (r->draw_offer == -c->color) { finish_game(r, 0, "AGREED"); return; }   /* both want it */
    if (r->draw_offer ==  c->color) { send_line(c, "ERR you already offered a draw"); return; }
    r->draw_offer = c->color;
    send_line(c, "DRAW_SENT");
    send_line(opponent_of(c), "DRAW_OFFERED");
}

static void handle_accept(Client *c)
{
    Room *r = playing_room(c);
    if (!r) return;
    if (r->draw_offer != -c->color) { send_line(c, "ERR no draw offer to accept"); return; }
    finish_game(r, 0, "AGREED");
}

static void handle_decline(Client *c)
{
    Room *r = playing_room(c);
    if (!r) return;
    if (r->draw_offer != -c->color) { send_line(c, "ERR no draw offer to decline"); return; }
    r->draw_offer = 0;
    send_line(c, "DRAW_DECLINED");
    send_line(opponent_of(c), "DRAW_DECLINED");
}

// 重新呈現棋盤(不會檢查是合法 那些步驟已經由 report_illegal 檢查過了)
static void rebuild_position(const Room *r, int n, int board[8][8], GameStateTracker *tr)
{
    init_game(board, tr);
    for (int i = 0; i < n; i++)
        apply_move(board, tr, r->log[i].fr, r->log[i].fc, r->log[i].tr, r->log[i].tc, r->log[i].promote);
}

// client 向 server 宣告遊戲結果，但最後判定是否成立 還是會由server來判斷 
static void handle_declare(Client *c, const char *line)
{
    char what[32];
    if (sscanf(line, "%*s %31s", what) != 1) { send_line(c, "ERR usage: DECLARE CHECKMATE|STALEMATE|INSUFFICIENT|REPETITION|FIFTY"); return; }
    for (char *p = what; *p; p++) *p = toupper((unsigned char)*p);

    Room *r = playing_room(c);
    if (!r) return;
    if (r->turn != c->color || r->nmoves == 0) { send_line(c, "ERR not allowed now"); return; }

    int want;                                   /* what evaluate_game_state */
    const char *reason;
    int winner;
    if      (strcmp(what, "CHECKMATE") == 0)    { want = (c->color == 1) ? GAME_BLACK_WIN : GAME_WHITE_WIN;
                                                  reason = "CHECKMATE"; winner = -c->color; }
    else if (strcmp(what, "STALEMATE") == 0)    { want = GAME_DRAW_STALEMATE;    reason = "STALEMATE"; winner = 0; }
    else if (strcmp(what, "INSUFFICIENT") == 0) { want = GAME_DRAW_INSUFFICIENT; reason = "INSUFFICIENT_MATERIAL"; winner = 0; }
    else if (strcmp(what, "REPETITION") == 0)   { want = GAME_DRAW_REPETITION;   reason = "REPETITION"; winner = 0; }
    else if (strcmp(what, "FIFTY") == 0)        { want = GAME_DRAW_FIFTY;        reason = "FIFTY_MOVE"; winner = 0; }
    else { send_line(c, "ERR usage: DECLARE CHECKMATE|STALEMATE|INSUFFICIENT|REPETITION|FIFTY"); return; }

    /* 檢查 client 的 declare 是否正確 */
    int board[8][8];
    GameStateTracker tr;
    rebuild_position(r, r->nmoves, board, &tr);
    int state = evaluate_game_state(board, &tr, c->color);
    if (want == GAME_DRAW_REPETITION || want == GAME_DRAW_FIFTY) {
        /* 檢查落子過程 是否符合「這兩種和棋規則」 */
        static int mv[MAX_MOVES][5];
        for (int i = 0; i < r->nmoves; i++) {
            mv[i][0] = r->log[i].fr; mv[i][1] = r->log[i].fc; mv[i][2] = r->log[i].tr;
            mv[i][3] = r->log[i].tc; mv[i][4] = r->log[i].promote;
        }
        if (state != GAME_CONTINUE || check_history_draw(mv, r->nmoves) != want) state = -1;
        else state = want;
    }
    if (state != want) {
        printf("[room %d] %s claimed %s - rejected\n", r->id, c->name, what);
        send_line(c, "ERR claim rejected");
        return;
    }
    finish_game(r, winner, reason);
}

/* 當其中一個client認為對手走了一步不合理的棋步時，可以向server提出檢舉，server會重新驗證
    若屬實，判定直接落敗*/
static void handle_report_illegal(Client *c)
{
    Room *r = playing_room(c);
    if (!r) return;
    if (r->turn != c->color || r->nmoves == 0) { send_line(c, "ERR not allowed now"); return; }
    Move *m = &r->log[r->nmoves - 1];
    printf("[room %d] REPORT_ILLEGAL by %s against move #%d: %d %d -> %d %d (promote %d)\n",
           r->id, c->name, r->nmoves, m->fr, m->fc, m->tr, m->tc, m->promote);

    // 檢查走法的合理性
    int board[8][8];
    GameStateTracker tr;
    rebuild_position(r, r->nmoves - 1, board, &tr);
    if (is_legal_move(board, &tr, m->fr, m->fc, m->tr, m->tc, -c->color)) {
        send_line(c, "ERR claim rejected");
        return;
    }
    finish_game(r, c->color, "ILLEGAL_MOVE");
}

/* CLOCK: client 隨時可以主動要求對齊一次 (例如 GUI 剛開啟); 玩家和觀眾都可以用 */
static void handle_clock(Client *c)
{
    Room *r = c->room;
    if (!r || r->state != ROOM_PLAYING) { send_line(c, "ERR not in a game"); return; }
    if (flag_fell(r)) return;            /* 剛好超時: GAME_OVER (含最後的 CLOCK) 已經送出 */
    char clk[64];
    clock_line(r, clk, sizeof(clk), 0);
    send_line(c, "%s", clk);
}

/* ---- history 相關 ---- */

/* HISTORY        -> every game of the user, oldest first
 * HISTORY <n>    -> only the n most recent ones (1..20), still oldest first */
static void handle_history(Client *c, const char *cmdline)
{
    static char line[HISTLINE];
    static char recent[HIST_MAX_RECENT][192];       /* ring buffer of the last n matching lines */
    if (!need_login(c)) return;

    int limit = 0;                                  /* 0 = no limit */
    char arg[32];
    if (sscanf(cmdline, "%*s %31s", arg) == 1) {
        char *end;
        long v = strtol(arg, &end, 10);
        if (*end != '\0' || v < 1 || v > HIST_MAX_RECENT) {
            send_line(c, "ERR usage: HISTORY [1-%d]", HIST_MAX_RECENT);
            return;
        }
        limit = (int)v;
    }

    int total = 0;
    FILE *fp = fopen(HISTORY_FILE, "r");
    if (fp) {
        HistHead h;
        while (fgets(line, sizeof(line), fp)) {
            if (!parse_hist_head(line, &h)) continue;
            if (strcmp(h.w, c->name) != 0 && strcmp(h.b, c->name) != 0) continue;
            if (limit == 0) {
                send_line(c, "HIST %d %s %s %s %s %s %d",
                          h.gid, h.time, h.w, h.b, h.res, h.reason, h.n);
            } else {                                 /* newer games overwrite the oldest slot */
                snprintf(recent[total % limit], sizeof(recent[0]), "HIST %d %s %s %s %s %s %d",
                         h.gid, h.time, h.w, h.b, h.res, h.reason, h.n);
            }
            total++;
        }
        fclose(fp);
    }

    if (limit > 0) {
        int count = total < limit ? total : limit;
        int first = total > limit ? total % limit : 0;        /* slot holding the oldest kept game */
        for (int i = 0; i < count; i++)
            send_line(c, "%s", recent[(first + i) % limit]);
    }
    send_line(c, "HIST_END");
}

/* Win / loss / draw totals, 把數據累積、整理起來  */
static void handle_stats(Client *c, const char *line)
{
    static char hl[HISTLINE];
    char who[64];
    if (!need_login(c)) return;

    if (sscanf(line, "%*s %63s", who) != 1) snprintf(who, sizeof(who), "%s", c->name);
    if (!valid_name(who)) { send_line(c, "ERR bad name"); return; }

    int games = 0, wins = 0, losses = 0, draws = 0;
    FILE *fp = fopen(HISTORY_FILE, "r");
    if (fp) {
        HistHead h;
        while (fgets(hl, sizeof(hl), fp)) {
            if (!parse_hist_head(hl, &h)) continue;
            int is_w = (strcmp(h.w, who) == 0), is_b = (strcmp(h.b, who) == 0);
            if (!is_w && !is_b) continue;
            games++;
            if      (strcmp(h.res, "DRAW") == 0)                         draws++;
            else if ((is_w && strcmp(h.res, "WHITE_WIN") == 0) ||
                     (is_b && strcmp(h.res, "BLACK_WIN") == 0))          wins++;
            else                                                         losses++;
        }
        fclose(fp);
    }
    send_line(c, "STATS %s %d %d %d %d", who, games, wins, losses, draws);
}

// 讓已登入的 client 根據遊戲 ID，從歷史紀錄檔中讀取某一場棋局，並將整場棋局的紀錄依序傳送給 client 
static void handle_replay(Client *c, const char *cmdline)
{
    static char line[HISTLINE];
    int gid;
    if (!need_login(c)) return;
    if (sscanf(cmdline, "%*s %d", &gid) != 1) { send_line(c, "ERR usage: REPLAY <gid>"); return; }

    FILE *fp = fopen(HISTORY_FILE, "r");
    if (!fp) { send_line(c, "ERR no such game"); return; }

    HistHead h;
    int found = 0;
    while (fgets(line, sizeof(line), fp)) {
        if (!parse_hist_head(line, &h) || h.gid != gid) continue;
        found = 1;
        send_line(c, "REPLAY_BEGIN %d %s %s %s", h.gid, h.w, h.b, h.res);
        const char *p = line + h.used;
        for (int i = 0; i < h.n; i++) {
            int v[5], used = 0;
            if (sscanf(p, " %d %d %d %d %d%n", &v[0], &v[1], &v[2], &v[3], &v[4], &used) != 5) break;
            p += used;
            send_line(c, "R %d %d %d %d %d", v[0], v[1], v[2], v[3], v[4]);
        }
        send_line(c, "REPLAY_END");
        break;
    }
    fclose(fp);
    if (!found) send_line(c, "ERR no such game");
}


// 處理 command
static void handle_line(Client *c, const char *line)
{
    char cmd[32];
    if (sscanf(line, "%31s", cmd) != 1) return;                 /* empty line: ignore */
    for (char *p = cmd; *p; p++) *p = toupper((unsigned char)*p);   /* case-insensitive */

    if      (strcmp(cmd, "REGISTER") == 0) handle_register(c, line);
    else if (strcmp(cmd, "LOGIN")    == 0) handle_login(c, line);
    else if (strcmp(cmd, "CHECKUSER") == 0) handle_checkuser(c, line);
    else if (strcmp(cmd, "LOGOUT")   == 0) handle_logout(c);
    else if (strcmp(cmd, "CREATE")   == 0) handle_create(c, line);
    else if (strcmp(cmd, "LIST")     == 0) handle_list(c);
    else if (strcmp(cmd, "JOIN")     == 0) handle_join(c, line);
    else if (strcmp(cmd, "QUICK")    == 0) handle_quick(c, line);
    else if (strcmp(cmd, "READY")    == 0) handle_ready(c);
    else if (strcmp(cmd, "UNREADY")  == 0) handle_unready(c);
    else if (strcmp(cmd, "WATCH")    == 0) handle_watch(c, line);
    else if (strcmp(cmd, "LEAVE")    == 0) handle_leave(c);
    else if (strcmp(cmd, "MOVE")     == 0) { if (need_login(c)) handle_move(c, line); }
    else if (strcmp(cmd, "RESIGN")   == 0) handle_resign(c);
    else if (strcmp(cmd, "DRAW")     == 0) { if (need_login(c)) handle_draw(c); }
    else if (strcmp(cmd, "ACCEPT")   == 0) { if (need_login(c)) handle_accept(c); }
    else if (strcmp(cmd, "DECLINE")  == 0) { if (need_login(c)) handle_decline(c); }
    else if (strcmp(cmd, "DECLARE")  == 0) { if (need_login(c)) handle_declare(c, line); }
    else if (strcmp(cmd, "REPORT_ILLEGAL") == 0) { if (need_login(c)) handle_report_illegal(c); }
    else if (strcmp(cmd, "CLOCK")    == 0) { if (need_login(c)) handle_clock(c); }
    else if (strcmp(cmd, "HISTORY")  == 0) handle_history(c, line);
    else if (strcmp(cmd, "STATS")    == 0) handle_stats(c, line);
    else if (strcmp(cmd, "REPLAY")   == 0) handle_replay(c, line);
    else if (strcmp(cmd, "QUIT")     == 0) { send_line(c, "BYE"); drop_client(c, 0); }
    else send_line(c, "ERR unknown command");
}

/* Pull complete lines out of c->inbuf. TCP is a byte stream: one read() may
 * contain half a line or several lines, so we must cut on '\n' ourselves. */
static void process_input(Client *c)
{
    char *nl;
    while (c->fd != -1 && !c->kill && c->job_fd == -1 &&      /* paused while a hash child runs */
           (nl = memchr(c->inbuf, '\n', c->inlen)) != NULL) {
        int linelen = nl - c->inbuf;
        char line[LINEBUF];
        memcpy(line, c->inbuf, linelen);
        line[linelen] = '\0';
        if (linelen > 0 && line[linelen - 1] == '\r') line[linelen - 1] = '\0';

        c->inlen -= linelen + 1;
        memmove(c->inbuf, nl + 1, c->inlen);

        handle_line(c, line);
    }
}

/* ====================================================================== */
/* timeouts (called about once per second)                                */
/* ====================================================================== */

// 顧名思義 by now / connected_at / last_input / created_at(room) / setup_started
static void check_timeouts(void)
{
    time_t now = time(NULL);

    for (int i = 0; i < MAX_CLIENTS; i++) {
        Client *c = &clients[i];
        if (c->fd == -1) continue;
        if (!c->logged_in && now - c->connected_at > login_timeout) {
            printf("fd %d: login timeout\n", c->fd);
            send_line(c, "ERR login timeout");
            drop_client(c, 0);
        } else if (c->logged_in && !c->room && now - c->last_input > idle_timeout) {
            printf("%s: idle timeout\n", c->name);
            send_line(c, "ERR idle timeout");
            drop_client(c, 0);
        }
    }

    for (int i = 0; i < MAX_ROOMS; i++) {
        Room *r = &rooms[i];

        if (r->state == ROOM_WAITING && now - r->created_at > wait_room_timeout) {
            Client *owner = r->white;
            printf("[room %d] closed: nobody joined\n", r->id);
            send_audience(r, "ROOM_CLOSED");
            end_room(r);
            send_line(owner, "ROOM_CLOSED nobody joined in time");
            continue;
        }

        if (r->state == ROOM_SETUP && now - r->setup_started > ready_timeout) {
            Client *w = r->white, *b = r->black;
            if (!r->white_ready && !r->black_ready) {          /* nobody is ready: close the room */
                printf("[room %d] closed: nobody ready\n", r->id);
                send_audience(r, "ROOM_CLOSED");
                end_room(r);
                send_line(w, "ROOM_CLOSED nobody was ready in time");
                send_line(b, "ROOM_CLOSED nobody was ready in time");
            } else {                                           /* only the unready one is sent out */
                Client *gone = r->white_ready ? b : w;
                printf("[room %d] %s was not ready in time\n", r->id, gone->name);
                unseat_player(r, gone);
                send_line(gone, "LEFT not ready in time");
            }
            continue;
        }

        if (r->state != ROOM_PLAYING) continue;

        /* a player who did not come back in time forfeits (both gone -> abandoned) */
        if (r->white == NULL && now > r->white_deadline) {
            finish_game(r, r->black ? -1 : 0, r->black ? "DISCONNECT" : "ABANDONED");
            continue;
        }
        if (r->black == NULL && now > r->black_deadline) {
            finish_game(r, r->white ? 1 : 0, r->white ? "DISCONNECT" : "ABANDONED");
            continue;
        }

        /* 正在走的一方的棋鐘歸零 -> 判負 (不管他在不在線上: 斷線時鐘照樣在走) */
        flag_fell(r);
    }
}

/* ====================================================================== */
/* main                                                                   */
/* ====================================================================== */

int main(int argc, char **argv)
{
    int port = CHESS_PORT;
    for (int i = 1; i < argc; i++) {
        int v;
        if      (sscanf(argv[i], "clock=%d", &v) == 1 && v > 0)  clock_seconds     = v;
        else if (sscanf(argv[i], "inc=%d",   &v) == 1 && v >= 0) increment_seconds = v;
        else if (sscanf(argv[i], "grace=%d", &v) == 1) grace_period      = v;
        else if (sscanf(argv[i], "login=%d", &v) == 1) login_timeout     = v;
        else if (sscanf(argv[i], "idle=%d",  &v) == 1) idle_timeout      = v;
        else if (sscanf(argv[i], "wait=%d",  &v) == 1) wait_room_timeout = v;
        else if (sscanf(argv[i], "ready=%d", &v) == 1) ready_timeout     = v;
        else if (atoi(argv[i]) > 0)                    port              = atoi(argv[i]);
    }

    setvbuf(stdout, NULL, _IOLBF, 0);
    umask(077);                         /* users.txt / history.txt readable by the server's owner only */
    if (!pw_selftest()) { fprintf(stderr, "pwhash self test FAILED - refusing to start\n"); return 1; }
    if (pw_hash("not-a-real-password", dummy_hash, sizeof(dummy_hash)) < 0) {
        fprintf(stderr, "cannot create password hashes (no /dev/urandom?)\n");
        return 1;
    }

    /* 假設：
        Client 和 Server 建立 TCP 連線。
        Client 突然關閉連線。
        Server 不知道 Client 已經關閉，仍然呼叫 write() 或 send() 傳送資料。
        這時候，Server 可能收到一個 SIGPIPE 訊號。(預設情況下可能會終止)
        避免發生 所以利用signal ignore去忽略掉
    */
    Signal(SIGPIPE, SIG_IGN);       
    
    
    for (int i = 0; i < MAX_CLIENTS; i++) { clients[i].fd = -1; clients[i].job_fd = -1; }
    load_next_game_id();

    int listenfd = Socket(AF_INET, SOCK_STREAM, 0);
    int on = 1;
    Setsockopt(listenfd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

    struct sockaddr_in servaddr;
    memset(&servaddr, 0, sizeof(servaddr));
    servaddr.sin_family      = AF_INET;
    servaddr.sin_addr.s_addr = htonl(INADDR_ANY);   /* accept connections from other machines */
    servaddr.sin_port        = htons(port);
    Bind(listenfd, (SA *)&servaddr, sizeof(servaddr));
    Listen(listenfd, LISTENQ);
    printf("chess server listening on port %d (next game id %d)\n", port, next_game_id);
    printf("clock=%ds inc=%ds grace=%ds login=%ds idle=%ds wait=%ds ready=%ds\n",
           clock_seconds, increment_seconds, grace_period, login_timeout, idle_timeout, wait_room_timeout, ready_timeout);

    // 利用 select 以及內建的 timeout 作為計時器
    for (;;) {
        fd_set rset, wset;
        FD_ZERO(&rset);
        FD_ZERO(&wset);
        FD_SET(listenfd, &rset);
        int maxfd = listenfd;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd != -1 && clients[i].job_fd != -1) {          /* a hash child is running */
                FD_SET(clients[i].job_fd, &rset);
                if (clients[i].job_fd > maxfd) maxfd = clients[i].job_fd;
            }
            if (clients[i].fd != -1) {
                FD_SET(clients[i].fd, &rset);
                if (clients[i].outlen > 0) FD_SET(clients[i].fd, &wset);   /* only while we have backlog */
                if (clients[i].fd > maxfd) maxfd = clients[i].fd;
            }
        }

        /* 平常每秒醒來一次檢查各種 timeout; 若有棋鐘快歸零, 就提早在那一刻醒來,
         * 這樣超時會在幾毫秒內被判定, 而不是最多晚 1 秒 */
        long long wait_ms = ms_until_next_flag() + 1;
        struct timeval tv = { (time_t)(wait_ms / 1000), (suseconds_t)(wait_ms % 1000) * 1000 };
        Select(maxfd + 1, &rset, &wset, NULL, &tv);

        if (FD_ISSET(listenfd, &rset)) {
            struct sockaddr_in cliaddr;
            socklen_t len = sizeof(cliaddr);
            int connfd = Accept(listenfd, (SA *)&cliaddr, &len);

            Client *slot = NULL;
            for (int i = 0; i < MAX_CLIENTS; i++)
                if (clients[i].fd == -1) { slot = &clients[i]; break; }

            if (!slot) {
                const char *msg = "ERR server full\n";
                if (write(connfd, msg, strlen(msg)) < 0) { /* ignore */ }
                Close(connfd);
            } else {
                int fl = fcntl(connfd, F_GETFL, 0);
                fcntl(connfd, F_SETFL, fl | O_NONBLOCK);

                memset(slot, 0, sizeof(*slot));
                slot->fd = connfd;
                slot->job_fd = -1;
                slot->connected_at = slot->last_input = time(NULL);
                char ip[INET_ADDRSTRLEN];
                inet_ntop(AF_INET, &cliaddr.sin_addr, ip, sizeof(ip));
                printf("client connected: %s (fd %d)\n", ip, connfd);
                send_line(slot, "WELCOME");
            }
        }

        for (int i = 0; i < MAX_CLIENTS; i++) {
            Client *c = &clients[i];
            if (c->fd == -1) continue;

            if (!c->kill && FD_ISSET(c->fd, &wset)) flush_client(c);

            if (c->job_fd != -1 && FD_ISSET(c->job_fd, &rset)) {        /* the hash child has something to say */
                ssize_t n = read(c->job_fd, c->job_buf + c->job_len, sizeof(c->job_buf) - 1 - c->job_len);
                if (n > 0) c->job_len += n;
                else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) { /*ignore*/ }
                else complete_job(c);                                   /* EOF: the child is done */
            }
            if (c->fd == -1) continue;

            if (!c->kill && c->fd != -1 && FD_ISSET(c->fd, &rset)) {
                ssize_t n = read(c->fd, c->inbuf + c->inlen, LINEBUF - c->inlen);
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                    /* spurious wake-up: nothing to read */
                } else if (n <= 0) {                        // EOF or error 
                    printf("client disconnected (fd %d)\n", c->fd);
                    drop_client(c, 1);
                    continue;
                } else {
                    c->inlen += n;
                    c->last_input = time(NULL);
                    process_input(c);

                    if (c->fd != -1 && !c->kill && c->inlen >= LINEBUF) {   /* a line that never ends: abuse */
                        send_line(c, "ERR line too long");
                        drop_client(c, 0);
                        continue;
                    }
                }
            }

            if (c->fd != -1 && c->kill) {                   /* too slow, or the socket broke */
                printf("dropping client fd %d (unresponsive or broken)\n", c->fd);
                drop_client(c, 1);
            }
        }
        // check timeout every second
        check_timeouts();
    }
}
