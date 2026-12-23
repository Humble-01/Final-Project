#ifndef CLIENT_CORE_H
#define CLIENT_CORE_H

/*
 * Client 的「協定 + 狀態」層: 不 printf、不讀 stdin、不知道畫面長什麼樣子.
 *
 *   server ──(socket)──▶ core_on_readable() ──▶ 解析每一行、更新狀態 ──▶ 透過 callback 送出 CoreEvent
 *   介面 (文字 / GTK)  ──▶ core_move() / core_send() / core_login() ... ──▶ server
 *
 * 介面層只要:
 *   1. 連線後呼叫 core_init(sockfd, 自己的事件處理函式)
 *   2. socket 可讀時呼叫 core_on_readable()   (文字版放在 select 裡, GTK 版放在 g_unix_fd_add 的 callback 裡)
 *   3. 依照收到的 CoreEvent 更新畫面; 需要資料時讀 core_state() (唯讀)
 *
 * 西洋棋規則一樣由 client 判斷: 自己的棋步送出前會檢查, 對手的棋步收到時會檢查 (不合法就自動 REPORT_ILLEGAL),
 * 輪到自己時會判斷局面 (被將死 / 逼和 / 子力不足 / 三次重複 / 五十步就自動 DECLARE).
 */

#include <stddef.h>
#include "chess_logic.h"
#include "client_clock.h"

enum { M_IDLE = 0, M_PLAYING, M_WATCHING };

#define CORE_NAME_LEN 32
#define CORE_MAX_LOG  1000

/* ---------------- 狀態 (介面層只讀, 不要直接改) ---------------- */
typedef struct {
    int  sockfd;
    char my_name[CORE_NAME_LEN];       /* 登入後的帳號名稱, 未登入為 "" */

    int  in_room;                      /* 1 = 在某個房間裡 (等人加入 / READY 階段 / 對局中 / 觀戰中) */
    int  in_lobby;                     /* 1 = 兩人都在房間內、還沒開始 (READY 階段) */
    int  i_am_ready, opp_ready;        /* READY 階段雙方的狀態 */

    int  mode;                         /* M_IDLE / M_PLAYING / M_WATCHING */
    int  board[8][8];                  /* 目前的棋盤 (對局 / 觀戰) */
    GameStateTracker tracker;
    int  my_color;                     /* 1 白 / -1 黑 (觀戰時為 0) */
    int  turn;                         /* 輪到誰: 1 白 / -1 黑 */
    char white_name[CORE_NAME_LEN], black_name[CORE_NAME_LEN];   /* 對局時自己那一方顯示為 "you" */

    int  pending;                      /* 送出 MOVE 後等 server 回 OK / ERR */
    int  pv[5];                        /* 等待中的那一步: fr fc tr tc promote */

    int  mlog[CORE_MAX_LOG][5];        /* 這盤棋所有棋步 (判斷三次重複 / 五十步用) */
    int  mcount;

    ChessClock clock;                  /* 棋鐘 (見 client_clock.h): cclock_left(&core_state()->clock, 1 / -1) */
    int  tc_base, tc_inc;              /* 目前房間的時間模式: 每人幾秒 + 每步加幾秒 (-1 = 不知道) */

    int  rboard[8][8];                 /* REPLAY 專用的棋盤, 不影響正在下的棋 */
    GameStateTracker rtracker;
    int  rcount;
} ClientState;

const ClientState *core_state(void);

/* ---------------- 事件 (core → 介面) ---------------- */
typedef enum {
    EV_SERVER_LINE,     /* line: 一般的 server 訊息 (文字版原樣印出 "<< ...")
                         *       不包含大量 / 內部用的行: LOG, R, CLOCK, HIST, HIST_END, USER_FOUND, NO_SUCH_USER, REPLAY_END
                         *       這個事件一定比同一行的其他事件先送出 */
    EV_DISCONNECTED,    /* server 關閉連線 (core_on_readable 也會回傳 -1) */

    /* 帳號 */
    EV_USER_CHECK,      /* n[0] = 1 帳號存在 / 0 不存在 (CHECKUSER 的回答) */
    EV_LOGIN_OK,        /* a = 帳號名稱 */
    EV_LOGGED_OUT,
    EV_ERROR,           /* line = "ERR ..." (若有等待中的棋步, 已經取消, 棋盤沒變) */

    /* 房間 */
    EV_ROOM_ITEM,       /* LIST 的一筆: n[0]=房號 n[1]=觀眾數 n[2]=每人秒數 n[3]=每步加秒 (舊 server: -1)
                         *              a=白方  b=黑方 ("-" = 沒人)  c=WAITING/SETUP/PLAYING */
    EV_ROOM_LIST_END,
    EV_ROOM_CREATED,    /* n[0] = 房號 (時間模式在 state->tc_base / tc_inc) */
    EV_LOBBY,           /* 對手入座, 進入 READY 階段: a = 對手名稱, n[0] = 我的顏色 */
    EV_READY_CHANGED,   /* 我或對手的 READY 狀態改變 (看 state->i_am_ready / opp_ready); n[0] = 1 是我, 0 是對手 */
    EV_ROOM_ENDED,      /* LEFT / ROOM_CLOSED (不在房間裡了); line = 原始訊息 */

    /* 對局 */
    EV_GAME_START,      /* START: 棋盤已重設 (state->my_color / white_name / black_name 已更新) */
    EV_RESUMED,         /* 斷線重連完成, 棋盤已還原到目前局面 */
    EV_WATCH_START,     /* 開始觀戰, 棋盤已同步到目前局面 */
    EV_MOVE_DONE,       /* 棋盤上多了一步: n[0..4] = fr fc tr tc promote, n[5] = 走的那一方 (1/-1)
                         *   n[6] = 0 我的棋步被 server 確認 / 1 對手的棋步 / 2 觀戰時看到的棋步 */
    EV_CHECK,           /* n[0] = 被將軍的一方 (1/-1) (每次 EV_MOVE_DONE 之後若有將軍就送出) */
    EV_ILLEGAL_REPORTED,/* 對手送來不合法的棋步, 已自動 REPORT_ILLEGAL; n[0..4] = 那一步 */
    EV_AUTO_DECLARE,    /* 自動向 server 宣告了結果: n[0] = GAME_xxx (chess_logic.h); a = 送出的關鍵字 */
    EV_DRAW_OFFERED,
    EV_CLOCK,           /* 棋鐘和 server 對齊了 (state->clock 已更新) */
    EV_GAME_OVER,       /* a = WHITE_WIN / BLACK_WIN / DRAW,  b = 原因 */

    /* 紀錄 */
    EV_HIST_ITEM,       /* n[0]=gid n[1]=步數  a=時間  b=白方  c=黑方  d=結果  e=原因  f=我的勝負 "WIN"/"LOSS"/"DRAW" */
    EV_HIST_END,        /* n[0] = 這次收到幾筆 */
    EV_STATS,           /* a = 帳號, n[0..3] = 場數 勝 負 和 */
    EV_REPLAY_BEGIN,    /* state->rboard 已重設 */
    EV_REPLAY_MOVE,     /* n[0..4] = 第 n[5] 步 (從 0 開始), state->rboard 已經走完這一步 */
    EV_REPLAY_END       /* state->rboard 是最後的局面 */
} CoreEventType;

typedef struct {
    CoreEventType type;
    const char   *line;                /* 原始的 server 訊息 (只在這個 callback 期間有效) */
    int           n[7];
    char          a[CORE_NAME_LEN], b[CORE_NAME_LEN], c[CORE_NAME_LEN],
                  d[CORE_NAME_LEN], e[CORE_NAME_LEN], f[CORE_NAME_LEN];
} CoreEvent;

typedef void (*CoreEventFn)(const CoreEvent *ev);

/* ---------------- 介面 → core ---------------- */

void core_init(int sockfd, CoreEventFn on_event);

/* socket 可讀時呼叫: 讀進來、切成行、逐行處理. 回傳 0 = 正常, -1 = server 關閉了連線 */
int  core_on_readable(void);

/* 送一行原始指令 (不用加 '\n'). 回傳 0 成功, -1 寫入失敗 */
int  core_send(const char *fmt, ...);

/* 帳號 (名稱 / 密碼裡不能有空白) */
int  core_checkuser(const char *name);
int  core_login(const char *name, const char *pass);
int  core_register(const char *name, const char *pass);

/* 時間模式 (CREATE / QUICK 的參數): 子彈棋 / 快棋 / 慢棋, 或自訂 "CREATE <分鐘> <每步加秒>" */
typedef struct { const char *keyword; const char *name_zh; int base_s, inc_s; } TimeControl;
extern const TimeControl CORE_TIME_CONTROLS[];     /* 以 keyword == NULL 結尾 */
/* 時間模式的中文名稱 ("快棋" / "自訂" ...) */
const char *core_tc_name(int base_s, int inc_s);
/* 例如 "快棋 5+3" (out 至少 32 bytes); base_s < 0 時是 "" */
void core_tc_format(int base_s, int inc_s, char *out, size_t sz);

/* 走棋: 先在本地檢查, 合法才送出. promote 給 0 = 需要升變時預設升皇后 */
typedef enum { MV_SENT = 0, MV_PENDING, MV_NOT_PLAYING, MV_NOT_YOUR_TURN, MV_ILLEGAL, MV_SEND_FAILED } MoveResult;
MoveResult core_move(int fr, int fc, int tr, int tc, int promote);

/* 這一步是不是需要選升變 (GUI 可以先問使用者要升什麼) */
int  core_is_promotion(int fr, int fc, int tr);

/* (r, c) 上棋子的所有合法目的地, 標在 mark 裡 (1 = 可以走). 回傳可走的格數,
 * -1 = 不在對局 / 觀戰中, -2 = 那裡沒有棋子, -3 = 對局中選了對手的棋子 */
int  core_legal_targets(int r, int c, int mark[8][8]);

#endif
