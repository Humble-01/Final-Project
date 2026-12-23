/*
 * Chess client - GTK3 圖形介面: 登入畫面 → 大廳 (房間列表 / 我的對局紀錄) → 對局畫面 (棋盤 + 棋鐘).
 *
 *   協定 / 狀態 / 西洋棋判斷: client_core.c   (和文字版 client.c 共用)
 *   棋鐘推算:                 client_clock.c
 *   這個檔案:                 只負責畫面和滑鼠 / 按鈕 / 鍵盤輸入
 *
 * 流程: 先連上 server, 連線失敗就在終端機印錯誤並結束; 連上了才開視窗.
 *       socket 交給 GTK 的主迴圈監看 (g_unix_fd_add), 不需要 thread, 也不需要自己寫 select().
 *
 * 三個畫面放在同一個 GtkStack 裡, 由 sync_page() 依照目前狀態自動切換:
 *   沒連線 / 沒登入 → 登入畫面;  在房間裡 (或剛下完、還在看結果) → 對局畫面;  其他 → 大廳
 * 對局畫面下方的指令列仍然保留, 可以直接輸入文字指令 (HELP 看說明).
 *
 * 編譯 (Ubuntu: sudo apt install libgtk-3-dev pkg-config):
 *   gcc -O2 -Wall -o client_gtk client_gtk.c client_core.c client_clock.c chess_logic.c \
 *       $(pkg-config --cflags --libs gtk+-3.0)
 * 執行:
 *   ./client_gtk [host] [port]
 */
#include <gtk/gtk.h>
#include <glib-unix.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <signal.h>
#include <unistd.h>
#include <netdb.h>
#include <sys/socket.h>
#include "client_core.h"

/* ====================================================================== */
/* 介面元件 / 介面自己的狀態                                                 */
/* ====================================================================== */

static GtkWidget *window, *board_area;
static GtkWidget *top_name, *top_clock, *bottom_name, *bottom_clock, *status_label;
static GtkWidget *btn_ready, *btn_leave, *btn_resign, *btn_draw, *btn_accept, *btn_decline;
static GtkWidget *log_view, *cmd_entry;
static GtkTextMark *log_end;

static int connected = 1;
static int view_color = 1;          /* 棋盤下方是哪一方 (1 白 / -1 黑); 對局時 = 自己的顏色, 觀戰時白方在下 */
static int have_game = 0;           /* 開過棋局 (對局 / 重連 / 觀戰) 了嗎? 沒有就不顯示雙方名字 */
static int i_played = 0;            /* 畫面上這盤是我下的 (1) 還是觀戰 (0) */
static int draw_offered = 0;        /* 對手提和中 (顯示「接受 / 拒絕」) */
static char lobby_opp[CORE_NAME_LEN] = "";  /* READY 階段的對手名稱 */
static char result_text[128] = "";  /* 上一盤的結果 (對局結束後顯示在狀態列) */
static char flash_text[128] = "";   /* 暫時性的提示 (例如「還沒輪到你」), 下一個事件就清掉 */

/* 選取中的棋子和它的合法目的地 */
static int sel_r = -1, sel_c = -1;
static int marks[8][8];

/* 棋盤的幾何 (每次重畫時算, 點擊時用來換算格子) */
static double geo_x0, geo_y0, geo_sq;

static GString *replay_text = NULL;

/* ---- 畫面切換 ---- */
static GtkWidget *stack;                    /* 三個畫面: "login" / "lobby" / "game" */
static int hold_game = 0;                   /* 對局結束後停在對局畫面看結果, 按「回到大廳」才離開 */
static void sync_page(void);

/* ---- 登入畫面 ---- */
static GtkWidget *login_user, *login_pass, *btn_login, *btn_register, *login_msg, *login_server;
static int  login_busy = 0;                 /* 已送出 LOGIN / REGISTER, 等回覆中 (密碼雜湊要一點時間) */
static int  reg_pending = 0;                /* 註冊成功後要自動登入 */
static char reg_name[64], reg_pass[64];
static char last_error[160] = "";           /* 最後一個錯誤 (連線中斷時一起顯示) */
static int  kicked = 0;                     /* 被同帳號的新連線踢掉 */
static char server_addr[160] = "";

/* ---- 大廳 ---- */
static GtkWidget *lobby_title, *lobby_msg, *stats_label, *rooms_view, *hist_view;
static GtkWidget *btn_create, *btn_quick, *btn_join, *btn_watch, *btn_logout, *btn_replay;
static GtkWidget *quick_mode;               /* 快速配對要找哪一種時間模式 */
static GtkWidget *tc_label;                 /* 對局畫面: 這個房間的時間模式 */
/* 「建立房間」對話框 (放在外面, 方便記住上次的選擇) */
static GtkWidget *dlg_radio[4], *dlg_minutes, *dlg_increment;
static int last_tc_choice = 1;              /* 0 子彈 1 快棋 2 慢棋 3 自訂 */
static int last_custom_min = 10, last_custom_inc = 5;
static GtkListStore *rooms_store, *hist_store;
enum { R_ID, R_STATE, R_TC, R_WHITE, R_BLACK, R_AUD, R_RAW, R_NCOLS };    /* 房間列表的欄位 */
enum { H_GID, H_TIME, H_WHITE, H_BLACK, H_RESULT, H_REASON, H_MOVES, H_NCOLS };
/* 大廳在背景自動送的 LIST / HISTORY / STATS: 回覆不要印在訊息區 (server 依序回覆, 用計數器對應) */
static int quiet_list = 0, quiet_hist = 0, quiet_stats = 0;
static int list_fresh = 0, hist_fresh = 0;  /* 收到新一批資料的第一筆時, 先清空舊的列表 */
static int keep_room_id = -1;               /* 重新整理前選取的房號, 整理後再選回來 */
static int replay_to_dialog = 0;            /* REPLAY 的結果顯示在對話框 (從大廳按的) */
static int lobby_tick = 0;

/* ====================================================================== */
/* 小工具                                                                  */
/* ====================================================================== */

static void append_log(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static void append_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *s = g_strdup_vprintf(fmt, ap);
    va_end(ap);

    GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(log_view));
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(buf, &end);
    gtk_text_buffer_insert(buf, &end, s, -1);
    gtk_text_buffer_get_end_iter(buf, &end);
    gtk_text_buffer_insert(buf, &end, "\n", -1);
    gtk_text_buffer_get_end_iter(buf, &end);
    gtk_text_buffer_move_mark(buf, log_end, &end);
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(log_view), log_end);
    g_free(s);
}

static void clear_selection(void)
{
    sel_r = sel_c = -1;
    memset(marks, 0, sizeof(marks));
}

static int square_is_light(int r, int c) { return (r + c) % 2 == 0; }

/* 畫面上的第 sr 列、第 sc 行 → 棋盤座標 (黑方視角時整個翻過來) */
static void screen_to_board(int sr, int sc, int *r, int *c)
{
    int flip = (view_color == -1);
    *r = flip ? 7 - sr : sr;
    *c = flip ? 7 - sc : sc;
}

/* 白方 / 黑方要顯示的名字 */
static void side_name(int side, char *out, size_t sz)
{
    const ClientState *s = core_state();
    const char *n;
    if (s->in_lobby)       n = (side == s->my_color) ? "you" : lobby_opp;
    else if (have_game)    n = (side == 1) ? s->white_name : s->black_name;
    else if (s->in_room)   n = (side == view_color) ? "you" : "等待對手加入…";   /* 剛建立的房間 */
    else                   n = "";
    if (strcmp(n, "you") == 0) snprintf(out, sz, "%s（你）", s->my_name);
    else                       snprintf(out, sz, "%s", n);
}

static const char *reason_zh(const char *r)
{
    static const char *map[][2] = {
        {"CHECKMATE", "將死"}, {"RESIGN", "認輸"}, {"TIMEOUT", "超時"},
        {"TIMEOUT_VS_INSUFFICIENT", "超時，但對方只剩國王、無法將死"}, {"DISCONNECT", "斷線未歸"},
        {"ABANDONED", "雙方都離線"}, {"ILLEGAL_MOVE", "違規棋步"}, {"AGREED", "雙方同意和棋"},
        {"STALEMATE", "逼和"}, {"INSUFFICIENT_MATERIAL", "子力不足"}, {"REPETITION", "三次重複局面"},
        {"FIFTY_MOVE", "五十步規則"}, {"MOVE_LIMIT", "步數上限"}, {"LOGOUT", "登出"},
        {"QUIT", "離線"}, {"LEAVE", "離開"},
    };
    for (size_t i = 0; i < G_N_ELEMENTS(map); i++)
        if (strcmp(r, map[i][0]) == 0) return map[i][1];
    return r;
}

/* ====================================================================== */
/* 畫棋盤                                                                  */
/* ====================================================================== */

/* Unicode 棋子: U+2654..2659 白 (外框), U+265A..265F 黑 (實心); 順序 K Q R B N P */
static const char *glyph_outline[7] = { "", "♙", "♘", "♗", "♖", "♕", "♔" };
static const char *glyph_solid[7]   = { "", "♟", "♞", "♝", "♜", "♛", "♚" };

static void draw_piece(cairo_t *cr, int piece, double cx, double cy, double sq)
{
    int k = abs(piece);
    cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, sq * 0.78);

    /* 用實心字形的大小來置中, 兩層字形用同一個起點才會疊在一起 */
    cairo_text_extents_t ext;
    cairo_text_extents(cr, glyph_solid[k], &ext);
    double x = cx - (ext.x_bearing + ext.width / 2);
    double y = cy - (ext.y_bearing + ext.height / 2);

    if (piece > 0) {                     /* 白子: 白色實心 + 黑色外框 */
        cairo_move_to(cr, x, y);
        cairo_text_path(cr, glyph_solid[k]);
        cairo_set_source_rgb(cr, 1, 1, 1);
        cairo_fill(cr);
        cairo_move_to(cr, x, y);
        cairo_text_path(cr, glyph_outline[k]);
        cairo_set_source_rgb(cr, 0.10, 0.10, 0.10);
        cairo_fill(cr);
    } else {                             /* 黑子: 深色實心 + 淡淡的亮邊, 在深色格上也看得清楚 */
        cairo_move_to(cr, x, y);
        cairo_text_path(cr, glyph_solid[k]);
        cairo_set_source_rgb(cr, 0.12, 0.12, 0.12);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.35);
        cairo_set_line_width(cr, sq * 0.012);
        cairo_stroke(cr);
    }
}

static gboolean on_draw(GtkWidget *w, cairo_t *cr, gpointer data)
{
    (void)data;
    const ClientState *s = core_state();
    /* 還沒開局 (等人加入 / 準備階段) 時畫初始局面, 不要留著上一盤的殘局 */
    int board[8][8];
    if (have_game) memcpy(board, s->board, sizeof(board));
    else { GameStateTracker t; init_game(board, &t); }
    double W = gtk_widget_get_allocated_width(w), H = gtk_widget_get_allocated_height(w);
    double size = MIN(W, H);
    double margin = size * 0.05;                         /* 留給座標文字 */
    double sq = (size - 2 * margin) / 8;
    double x0 = (W - 8 * sq) / 2, y0 = (H - 8 * sq) / 2;
    geo_x0 = x0; geo_y0 = y0; geo_sq = sq;

    /* 木框: 只畫在棋盤周圍 (含座標的位置), 其餘留給視窗背景 */
    cairo_set_source_rgb(cr, 0.27, 0.20, 0.15);
    cairo_rectangle(cr, x0 - margin, y0 - margin, 8 * sq + 2 * margin, 8 * sq + 2 * margin);
    cairo_fill(cr);

    /* 上一步 (起點 / 終點) */
    int last_from_r = -1, last_from_c = -1, last_to_r = -1, last_to_c = -1;
    if (have_game && s->mcount > 0) {
        const int *m = s->mlog[s->mcount - 1];
        last_from_r = m[0]; last_from_c = m[1]; last_to_r = m[2]; last_to_c = m[3];
    }

    /* 被將軍的國王 */
    int check_r = -1, check_c = -1;
    if (have_game) {
        int side = s->turn;
        if (is_in_check(board, side))
            for (int r = 0; r < 8; r++)
                for (int c = 0; c < 8; c++)
                    if (board[r][c] == side * W_KING) { check_r = r; check_c = c; }
    }

    for (int sr = 0; sr < 8; sr++) {
        for (int sc = 0; sc < 8; sc++) {
            int r, c;
            screen_to_board(sr, sc, &r, &c);
            double x = x0 + sc * sq, y = y0 + sr * sq;

            /* 格子 */
            if (square_is_light(r, c)) cairo_set_source_rgb(cr, 0.94, 0.85, 0.71);
            else                       cairo_set_source_rgb(cr, 0.71, 0.53, 0.39);
            cairo_rectangle(cr, x, y, sq, sq);
            cairo_fill(cr);

            /* 上一步 / 選取中 */
            if ((r == last_from_r && c == last_from_c) || (r == last_to_r && c == last_to_c)) {
                cairo_set_source_rgba(cr, 0.80, 0.82, 0.20, 0.50);
                cairo_rectangle(cr, x, y, sq, sq);
                cairo_fill(cr);
            }
            if (r == sel_r && c == sel_c) {
                cairo_set_source_rgba(cr, 0.08, 0.45, 0.20, 0.55);
                cairo_rectangle(cr, x, y, sq, sq);
                cairo_fill(cr);
            }

            /* 被將軍: 國王底下一圈紅色光暈 */
            if (r == check_r && c == check_c) {
                cairo_pattern_t *p = cairo_pattern_create_radial(x + sq / 2, y + sq / 2, 0,
                                                                 x + sq / 2, y + sq / 2, sq * 0.6);
                cairo_pattern_add_color_stop_rgba(p, 0.0, 1.0, 0.0, 0.0, 1.0);
                cairo_pattern_add_color_stop_rgba(p, 0.5, 0.9, 0.0, 0.0, 0.6);
                cairo_pattern_add_color_stop_rgba(p, 1.0, 0.6, 0.0, 0.0, 0.0);
                cairo_set_source(cr, p);
                cairo_rectangle(cr, x, y, sq, sq);
                cairo_fill(cr);
                cairo_pattern_destroy(p);
            }

            /* 棋子 */
            if (board[r][c] != EMPTY)
                draw_piece(cr, board[r][c], x + sq / 2, y + sq / 2, sq);

            /* 合法目的地: 空格畫小圓點, 吃子畫外圈 */
            if (marks[r][c]) {
                cairo_set_source_rgba(cr, 0.05, 0.25, 0.05, 0.35);
                if (board[r][c] == EMPTY) {
                    cairo_arc(cr, x + sq / 2, y + sq / 2, sq * 0.15, 0, 2 * G_PI);
                    cairo_fill(cr);
                } else {
                    cairo_set_line_width(cr, sq * 0.08);
                    cairo_arc(cr, x + sq / 2, y + sq / 2, sq * 0.44, 0, 2 * G_PI);
                    cairo_stroke(cr);
                }
            }
        }
    }

    /* 座標 a-h / 1-8 */
    cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, margin * 0.55);
    cairo_set_source_rgb(cr, 0.93, 0.88, 0.80);
    for (int i = 0; i < 8; i++) {
        int r, c;
        char t[2] = {0, 0};
        cairo_text_extents_t e;

        screen_to_board(0, i, &r, &c);                   /* 下方: 檔案字母 */
        t[0] = 'a' + c;
        cairo_text_extents(cr, t, &e);
        cairo_move_to(cr, x0 + i * sq + sq / 2 - (e.x_bearing + e.width / 2),
                      y0 + 8 * sq + margin / 2 - (e.y_bearing + e.height / 2));
        cairo_show_text(cr, t);

        screen_to_board(i, 0, &r, &c);                   /* 左邊: 橫列數字 */
        t[0] = '0' + (8 - r);
        cairo_text_extents(cr, t, &e);
        cairo_move_to(cr, x0 - margin / 2 - (e.x_bearing + e.width / 2),
                      y0 + i * sq + sq / 2 - (e.y_bearing + e.height / 2));
        cairo_show_text(cr, t);
    }
    return FALSE;
}

/* ====================================================================== */
/* 右邊的資訊欄: 名字、棋鐘、狀態、按鈕                                        */
/* ====================================================================== */

static void set_clock_label(GtkWidget *label, int side)
{
    const ChessClock *k = &core_state()->clock;
    char t[32];
    long long ms = cclock_left(k, side);
    cclock_format(ms, t, sizeof(t));

    const char *bg = "#3a3a3a", *fg = "#9a9a9a";         /* 沒在走: 灰色 */
    if (!have_game)                                      /* 還沒開局: 顯示開局時間 (不知道就 --:--) */
        cclock_format(core_state()->tc_base >= 0 ? (long long)core_state()->tc_base * 1000 : -1, t, sizeof(t));
    else if (k->valid) {
        fg = "#ffffff";
        if (k->running == side) bg = (ms < 10000) ? "#c0392b" : "#2e7d32";   /* 在走: 綠; 剩 10 秒內: 紅 */
        else if (ms == 0)       bg = "#7b241c";                              /* 超時的那一方 */
    }
    char *m = g_markup_printf_escaped(
        "<span font_family='monospace' size='xx-large' weight='bold' background='%s' foreground='%s'> %s </span>",
        bg, fg, t);
    gtk_label_set_markup(GTK_LABEL(label), m);
    g_free(m);
}

static void update_clocks(void)
{
    set_clock_label(top_clock, -view_color);
    set_clock_label(bottom_clock, view_color);
}

static void set_name_label(GtkWidget *label, int side)
{
    char n[64];
    side_name(side, n, sizeof(n));
    const ClientState *s = core_state();
    int to_move = have_game && s->mode != M_IDLE && s->turn == side;
    /* 輪到的那一方名字用粗體 (格式字串本身不能經過 escape, 所以分成兩種) */
    char *m = g_markup_printf_escaped(to_move ? "<span size='large' weight='bold'>%s %s</span>"
                                              : "<span size='large'>%s %s</span>",
                                      side == 1 ? "♔" : "♚", n[0] ? n : "—");
    gtk_label_set_markup(GTK_LABEL(label), m);
    g_free(m);
}

static void status_text(char *out, size_t sz)
{
    const ClientState *s = core_state();
    if (!connected)                  { snprintf(out, sz, "與伺服器的連線已中斷"); return; }
    if (flash_text[0])               { snprintf(out, sz, "%s", flash_text); return; }

    if (s->mode == M_PLAYING) {
        if (s->pending)              snprintf(out, sz, "等待伺服器確認…");
        else if (s->turn == s->my_color)
            snprintf(out, sz, "輪到你下%s", is_in_check((int (*)[8])s->board, s->my_color) ? "　— 被將軍！" : "");
        else                         snprintf(out, sz, "對手思考中…");
        if (draw_offered) {
            size_t n = strlen(out);
            snprintf(out + n, sz - n, "\n對手提議和棋");
        }
    } else if (s->mode == M_WATCHING) {
        snprintf(out, sz, "觀戰中：%s走棋", s->turn == 1 ? "白方" : "黑方");
    } else if (s->in_lobby) {
        if (s->i_am_ready)           snprintf(out, sz, "已準備，等待對手…");
        else                         snprintf(out, sz, "%s 已入座，按「準備」開始%s", lobby_opp,
                                              s->opp_ready ? "（對手已準備）" : "");
    } else if (s->in_room) {
        snprintf(out, sz, "房間已建立，等待對手加入…");
    } else if (result_text[0]) {
        snprintf(out, sz, "%s", result_text);
    } else {
        snprintf(out, sz, " ");
    }
}

static void update_ui(void)
{
    const ClientState *s = core_state();
    char t[256];

    {                                                    /* 時間模式 */
        char tc[48] = "";
        if (s->in_room || have_game) core_tc_format(s->tc_base, s->tc_inc, tc, sizeof(tc));
        char *m = tc[0] ? g_markup_printf_escaped("<span foreground='#666666'>%s　（每人 %d 分 %02d 秒，每步加 %d 秒）</span>",
                                                  tc, s->tc_base / 60, s->tc_base % 60, s->tc_inc)
                        : g_strdup("");
        gtk_label_set_markup(GTK_LABEL(tc_label), m);
        g_free(m);
    }
    set_name_label(top_name, -view_color);
    set_name_label(bottom_name, view_color);
    update_clocks();
    status_text(t, sizeof(t));
    gtk_label_set_text(GTK_LABEL(status_label), t);

    int playing = connected && s->mode == M_PLAYING;
    gtk_button_set_label(GTK_BUTTON(btn_ready), s->i_am_ready ? "取消準備" : "準備");
    gtk_widget_set_sensitive(btn_ready,   connected && s->in_lobby);
    if (s->in_room) {                    /* 在房間裡: 離開房間 (對局中要用認輸) */
        gtk_button_set_label(GTK_BUTTON(btn_leave), "離開房間");
        gtk_widget_set_sensitive(btn_leave, connected && s->mode != M_PLAYING);
    } else {                             /* 對局已結束: 回到大廳 */
        gtk_button_set_label(GTK_BUTTON(btn_leave), "回到大廳");
        gtk_widget_set_sensitive(btn_leave, connected);
    }
    gtk_widget_set_sensitive(btn_resign,  playing);
    gtk_widget_set_sensitive(btn_draw,    playing && !draw_offered);
    gtk_widget_set_sensitive(btn_accept,  playing && draw_offered);
    gtk_widget_set_sensitive(btn_decline, playing && draw_offered);
    gtk_widget_set_sensitive(cmd_entry,   connected);

    /* 登入畫面 */
    gtk_widget_set_sensitive(btn_login,    connected && !login_busy);
    gtk_widget_set_sensitive(btn_register, connected && !login_busy);
    gtk_widget_set_sensitive(login_user,   connected && !login_busy);
    gtk_widget_set_sensitive(login_pass,   connected && !login_busy);

    /* 大廳: 加入只能選「等待中」的房間, 觀戰任何房間都可以 */
    char raw[16] = "";
    GtkTreeModel *model;
    GtkTreeIter it;
    if (gtk_tree_selection_get_selected(gtk_tree_view_get_selection(GTK_TREE_VIEW(rooms_view)), &model, &it)) {
        char *st = NULL;
        gtk_tree_model_get(model, &it, R_RAW, &st, -1);
        snprintf(raw, sizeof(raw), "%s", st ? st : "");
        g_free(st);
    }
    gtk_widget_set_sensitive(btn_join,  connected && strcmp(raw, "WAITING") == 0);
    gtk_widget_set_sensitive(btn_watch, connected && raw[0]);
    gtk_widget_set_sensitive(btn_replay, connected &&
        gtk_tree_selection_get_selected(gtk_tree_view_get_selection(GTK_TREE_VIEW(hist_view)), NULL, NULL));
    if (s->my_name[0]) {
        char *m = g_markup_printf_escaped("<span size='x-large' weight='bold'>大廳</span>　　%s", s->my_name);
        gtk_label_set_markup(GTK_LABEL(lobby_title), m);
        g_free(m);
    }

    if (s->my_name[0]) {
        char title[96];
        snprintf(title, sizeof(title), "西洋棋 — %s", s->my_name);
        gtk_window_set_title(GTK_WINDOW(window), title);
    } else {
        gtk_window_set_title(GTK_WINDOW(window), "西洋棋");
    }
    gtk_widget_queue_draw(board_area);
    sync_page();
}

/* 每 0.1 秒更新棋鐘 (時間由 client_clock 推算, 每一步 server 會再對齊) */
static gboolean on_tick(gpointer data)
{
    (void)data;
    update_clocks();
    /* 在大廳時每 3 秒自動更新房間列表 */
    if (++lobby_tick >= 30) {
        lobby_tick = 0;
        const char *page = gtk_stack_get_visible_child_name(GTK_STACK(stack));
        if (connected && page && strcmp(page, "lobby") == 0 && quiet_list == 0) {
            quiet_list++;
            list_fresh = 1;
            core_send("LIST");
        }
    }
    return G_SOURCE_CONTINUE;
}

/* ====================================================================== */
/* 走棋 (滑鼠點兩下 / 指令列 MOVE)                                          */
/* ====================================================================== */

/* 升變時問要升什麼; 0 = 取消 */
static int ask_promotion(void)
{
    GtkWidget *d = gtk_dialog_new_with_buttons("兵升變", GTK_WINDOW(window),
                                               GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                               "皇后 ♛", 5, "城堡 ♜", 4,
                                               "主教 ♝", 3, "騎士 ♞", 2, NULL);
    int r = gtk_dialog_run(GTK_DIALOG(d));
    gtk_widget_destroy(d);
    return (r >= 2 && r <= 5) ? r : 0;
}

static void try_move(int fr, int fc, int tr, int tc, int promo)
{
    if (core_is_promotion(fr, fc, tr) && promo == 0) {
        promo = ask_promotion();
        if (promo == 0) return;                          /* 取消 */
    }
    switch (core_move(fr, fc, tr, tc, promo)) {
    case MV_SENT:          flash_text[0] = '\0'; break;
    case MV_PENDING:       snprintf(flash_text, sizeof(flash_text), "還在等伺服器確認上一步"); break;
    case MV_NOT_PLAYING:   snprintf(flash_text, sizeof(flash_text), "目前不在對局中"); break;
    case MV_NOT_YOUR_TURN: snprintf(flash_text, sizeof(flash_text), "還沒輪到你"); break;
    case MV_ILLEGAL:       snprintf(flash_text, sizeof(flash_text), "這步不合法"); break;
    case MV_SEND_FAILED:   snprintf(flash_text, sizeof(flash_text), "送出失敗"); break;
    }
    update_ui();
}

/* 點了棋盤上的 (r, c) */
static void on_square_clicked(int r, int c)
{
    const ClientState *s = core_state();
    flash_text[0] = '\0';
    if (!have_game || s->mode == M_IDLE) { clear_selection(); update_ui(); return; }

    if (sel_r >= 0 && marks[r][c]) {                     /* 第二下: 走到合法的格子 */
        int fr = sel_r, fc = sel_c;
        clear_selection();
        try_move(fr, fc, r, c, 0);
        return;
    }
    if (sel_r == r && sel_c == c) {                      /* 再點一次同一顆: 取消選取 */
        clear_selection();
    } else {
        int m[8][8] = {{0}};
        if (core_legal_targets(r, c, m) >= 0) {           /* 自己的棋子 (觀戰時任何一方) */
            sel_r = r; sel_c = c;
            memcpy(marks, m, sizeof(marks));
        } else {
            clear_selection();
        }
    }
    update_ui();
}

/* 視窗座標 → 棋盤格子; 不在棋盤上回傳 0 */
static int pixel_to_square(double px, double py, int *r, int *c)
{
    if (geo_sq <= 0) return 0;
    int sc = (int)((px - geo_x0) / geo_sq), sr = (int)((py - geo_y0) / geo_sq);
    if (px < geo_x0 || py < geo_y0 || sc < 0 || sc > 7 || sr < 0 || sr > 7) return 0;
    screen_to_board(sr, sc, r, c);
    return 1;
}

static gboolean on_board_press(GtkWidget *w, GdkEventButton *ev, gpointer data)
{
    (void)w; (void)data;
    double px, py;
    guint button = 1;
    gdk_event_get_coords((GdkEvent *)ev, &px, &py);
    gdk_event_get_button((GdkEvent *)ev, &button);

    if (button == 3) { clear_selection(); update_ui(); return TRUE; }   /* 右鍵: 取消選取 */
    int r, c;
    if (pixel_to_square(px, py, &r, &c)) on_square_clicked(r, c);
    else { clear_selection(); update_ui(); }
    return TRUE;
}

/* ====================================================================== */
/* 按鈕 / 指令列                                                            */
/* ====================================================================== */

static void on_ready(GtkButton *b, gpointer d)   { (void)b; (void)d; core_send(core_state()->i_am_ready ? "UNREADY" : "READY"); }
static void on_leave(GtkButton *b, gpointer d)
{
    (void)b; (void)d;
    if (core_state()->in_room) core_send("LEAVE");
    else { hold_game = 0; update_ui(); }                 /* 「回到大廳」 */
}
static void on_draw_btn(GtkButton *b, gpointer d){ (void)b; (void)d; core_send("DRAW"); }
static void on_accept(GtkButton *b, gpointer d)  { (void)b; (void)d; core_send("ACCEPT"); }
static void on_decline(GtkButton *b, gpointer d) { (void)b; (void)d; core_send("DECLINE"); }

static void on_resign(GtkButton *b, gpointer d)
{
    (void)b; (void)d;
    GtkWidget *q = gtk_message_dialog_new(GTK_WINDOW(window),
                                          GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                          GTK_MESSAGE_QUESTION, GTK_BUTTONS_YES_NO, "確定要認輸嗎？");
    int r = gtk_dialog_run(GTK_DIALOG(q));
    gtk_widget_destroy(q);
    if (r == GTK_RESPONSE_YES && core_state()->mode == M_PLAYING) core_send("RESIGN");
}

static int parse_square(const char *s, int *r, int *c)
{
    if (strlen(s) != 2) return 0;
    int f = tolower((unsigned char)s[0]);
    if (f < 'a' || f > 'h' || s[1] < '1' || s[1] > '8') return 0;
    *c = f - 'a';
    *r = 8 - (s[1] - '0');
    return 1;
}

static int parse_promo(const char *s)
{
    switch (tolower((unsigned char)s[0])) {
    case 'q': return 5; case 'r': return 4; case 'b': return 3; case 'n': return 2;
    }
    return atoi(s);
}

static void print_help(void)
{
    append_log("指令: LOGIN <帳號> <密碼> | REGISTER <帳號> <密碼> | LOGOUT | QUIT\n"
               "      CREATE | LIST | JOIN <房號> | QUICK | WATCH <房號> | LEAVE | READY | UNREADY\n"
               "      MOVE e2 e4 [q|r|b|n] (也可以直接點棋盤) | RESIGN | DRAW | ACCEPT | DECLINE\n"
               "      HISTORY [1-20] | STATS [帳號] | REPLAY <局號> | CLOCK");
}

static void on_command(GtkEntry *entry, gpointer data)
{
    (void)data;
    char line[512];
    snprintf(line, sizeof(line), "%s", gtk_entry_get_text(entry));
    g_strstrip(line);
    if (!line[0]) return;
    gtk_entry_set_text(entry, "");

    char cmd[32] = "", a1[64] = "", a2[64] = "", a3[16] = "", a4[16] = "", a5[16] = "";
    int nt = sscanf(line, "%31s %63s %63s %15s %15s %15s", cmd, a1, a2, a3, a4, a5) - 1;
    for (char *p = cmd; *p; p++) *p = toupper((unsigned char)*p);

    /* 密碼不要顯示在訊息區 */
    if ((strcmp(cmd, "LOGIN") == 0 || strcmp(cmd, "REGISTER") == 0) && nt >= 2)
        append_log("> %s %s ****", cmd, a1);
    else
        append_log("> %s", line);

    if (strcmp(cmd, "HELP") == 0) { print_help(); return; }

    if (strcmp(cmd, "MOVE") == 0) {                      /* 一定要經過 core_move, 棋盤才會同步 */
        int fr, fc, tr, tc, promo = 0;
        if (nt >= 2 && parse_square(a1, &fr, &fc) && parse_square(a2, &tr, &tc)) {
            if (nt >= 3) promo = parse_promo(a3);
        } else if (nt >= 4 && sscanf(line, "%*s %d %d %d %d %d", &fr, &fc, &tr, &tc, &promo) >= 4) {
            /* numeric form */
        } else {
            append_log("用法: MOVE e2 e4   (或 MOVE fr fc tr tc)");
            return;
        }
        clear_selection();
        try_move(fr, fc, tr, tc, promo);
        return;
    }

    if (core_state()->pending) { append_log("（還在等伺服器確認上一步）"); return; }
    if (strcmp(cmd, "LIST") == 0) list_fresh = 1;       /* 大廳的房間列表也一起更新 */
    core_send("%s", line);
}

/* ====================================================================== */
/* 登入畫面                                                                 */
/* ====================================================================== */

/* server 的錯誤訊息翻成中文 (沒列到的就原樣顯示) */
static const char *err_zh(const char *line)
{
    static const char *map[][2] = {
        {"wrong name or password", "帳號或密碼錯誤"},
        {"name already taken", "這個帳號名稱已經有人使用"},
        {"too many failed attempts", "密碼錯誤太多次，連線已被中斷"},
        {"server busy", "伺服器忙碌中，請稍後再試"},
        {"login timeout", "太久沒有登入，連線已被中斷"},
        {"idle timeout", "太久沒有動作，連線已被中斷"},
        {"bad name", "帳號只能是 1–15 個英文字母、數字或底線"},
        {"password too long", "密碼最長 31 個字元"},
        {"no such room", "房間不存在（可能已經關閉）"},
        {"room is full", "房間已經滿了，可以改用觀戰"},
        {"no free room", "伺服器的房間都滿了，請稍後再試"},
        {"audience full", "這個房間的觀眾已滿"},
        {"already in a room", "你已經在房間裡了"},
        {"no such game", "找不到這一局"},
        {"server cannot", "伺服器發生錯誤"},
    };
    const char *msg = (strncmp(line, "ERR ", 4) == 0) ? line + 4 : line;
    for (size_t i = 0; i < G_N_ELEMENTS(map); i++)
        if (strncmp(msg, map[i][0], strlen(map[i][0])) == 0) return map[i][1];
    return msg;
}

/* 帶顏色的提示文字: 錯誤是紅色, 一般訊息是灰色 */
static void set_msg(GtkWidget *label, const char *text, int is_error)
{
    char *m = g_markup_printf_escaped(is_error ? "<span foreground='#c0392b'>%s</span>"
                                               : "<span foreground='#666666'>%s</span>", text);
    gtk_label_set_markup(GTK_LABEL(label), m);
    g_free(m);
}

static int name_ok(const char *s)
{
    size_t n = strlen(s);
    if (n == 0 || n > 15) return 0;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)s[i]) && s[i] != '_') return 0;
    return 1;
}

/* 讀出帳號 / 密碼並做基本檢查; 失敗時顯示原因並回傳 0 */
static int read_credentials(char *name, char *pass, int for_register)
{
    snprintf(name, 64, "%s", gtk_entry_get_text(GTK_ENTRY(login_user)));
    snprintf(pass, 64, "%s", gtk_entry_get_text(GTK_ENTRY(login_pass)));
    g_strstrip(name);
    if (!name[0] || !pass[0])         { set_msg(login_msg, "請輸入帳號和密碼", 1); return 0; }
    if (strchr(pass, ' '))            { set_msg(login_msg, "密碼不能有空白", 1); return 0; }
    if (for_register && !name_ok(name)) {
        set_msg(login_msg, "帳號只能是 1–15 個英文字母、數字或底線", 1);
        return 0;
    }
    if (for_register && strlen(pass) > 31) { set_msg(login_msg, "密碼最長 31 個字元", 1); return 0; }
    if (strchr(name, ' '))            { set_msg(login_msg, "帳號不能有空白", 1); return 0; }
    return 1;
}

static void on_login_clicked(GtkWidget *w, gpointer d)
{
    (void)w; (void)d;
    char name[64], pass[64];
    if (!connected || login_busy || !read_credentials(name, pass, 0)) return;
    last_error[0] = '\0';
    login_busy = 1;
    set_msg(login_msg, "登入中…", 0);
    core_login(name, pass);
    memset(pass, 0, sizeof(pass));
    update_ui();
}

static void on_register_clicked(GtkWidget *w, gpointer d)
{
    (void)w; (void)d;
    char name[64], pass[64];
    if (!connected || login_busy || !read_credentials(name, pass, 1)) return;
    last_error[0] = '\0';
    login_busy = 1;
    reg_pending = 1;                         /* 註冊成功 (REGISTERED) 後用同一組帳密自動登入 */
    snprintf(reg_name, sizeof(reg_name), "%s", name);
    snprintf(reg_pass, sizeof(reg_pass), "%s", pass);
    set_msg(login_msg, "註冊中…", 0);
    core_register(name, pass);
    memset(pass, 0, sizeof(pass));
    update_ui();
}

static void on_user_activate(GtkEntry *e, gpointer d) { (void)e; (void)d; gtk_widget_grab_focus(login_pass); }

/* ====================================================================== */
/* 大廳                                                                    */
/* ====================================================================== */

/* 大廳的資料: 房間列表 / 戰績 / 最近 20 局 (回覆不印在訊息區) */
static void lobby_refresh_all(void)
{
    if (!connected) return;
    if (quiet_list == 0) { quiet_list++; list_fresh = 1; core_send("LIST"); }
    quiet_stats++; core_send("STATS");
    quiet_hist++;  hist_fresh = 1; core_send("HISTORY 20");
}

/* 選取中的房號 (沒選回傳 -1) */
static int selected_room(void)
{
    GtkTreeModel *model;
    GtkTreeIter it;
    int id = -1;
    if (gtk_tree_selection_get_selected(gtk_tree_view_get_selection(GTK_TREE_VIEW(rooms_view)), &model, &it))
        gtk_tree_model_get(model, &it, R_ID, &id, -1);
    return id;
}

static int selected_game(void)
{
    GtkTreeModel *model;
    GtkTreeIter it;
    int gid = -1;
    if (gtk_tree_selection_get_selected(gtk_tree_view_get_selection(GTK_TREE_VIEW(hist_view)), &model, &it))
        gtk_tree_model_get(model, &it, H_GID, &gid, -1);
    return gid;
}

/* 「自訂」被選取時才能調整分鐘 / 加秒 */
static void on_custom_toggled(GtkToggleButton *b, gpointer d)
{
    (void)d;
    gboolean on = gtk_toggle_button_get_active(b);
    gtk_widget_set_sensitive(dlg_minutes, on);
    gtk_widget_set_sensitive(dlg_increment, on);
}

/* 「建立房間」: 先選時間模式 */
static void on_create(GtkWidget *w, gpointer d)
{
    (void)w; (void)d;
    set_msg(lobby_msg, "", 0);
    GtkWidget *dlg = gtk_dialog_new_with_buttons("建立房間", GTK_WINDOW(window),
                                                 GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                                 "取消", GTK_RESPONSE_CANCEL, "建立", GTK_RESPONSE_OK, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(box), 16);
    gtk_box_pack_start(GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dlg))), box, TRUE, TRUE, 0);

    GtkWidget *title = gtk_label_new("");
    gtk_label_set_markup(GTK_LABEL(title), "<b>選擇時間模式</b>（每位玩家的總時間 + 每走一步加回的秒數）");
    gtk_label_set_xalign(GTK_LABEL(title), 0.0);
    gtk_box_pack_start(GTK_BOX(box), title, FALSE, FALSE, 4);

    for (int i = 0; i < 3; i++) {                        /* 三種預設模式 */
        const TimeControl *t = &CORE_TIME_CONTROLS[i];
        char label[96];
        snprintf(label, sizeof(label), "%s　　每人 %d 分鐘，每步加 %d 秒", t->name_zh, t->base_s / 60, t->inc_s);
        dlg_radio[i] = (i == 0) ? gtk_radio_button_new_with_label(NULL, label)
                                : gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(dlg_radio[0]), label);
        gtk_box_pack_start(GTK_BOX(box), dlg_radio[i], FALSE, FALSE, 0);
    }
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);   /* 自訂 */
    dlg_radio[3] = gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(dlg_radio[0]), "自訂　　每人");
    dlg_minutes = gtk_spin_button_new_with_range(1, 180, 1);
    dlg_increment = gtk_spin_button_new_with_range(0, 60, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(dlg_minutes), last_custom_min);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(dlg_increment), last_custom_inc);
    gtk_box_pack_start(GTK_BOX(row), dlg_radio[3], FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), dlg_minutes, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), gtk_label_new("分鐘，每步加"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), dlg_increment, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), gtk_label_new("秒"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
    g_signal_connect(dlg_radio[3], "toggled", G_CALLBACK(on_custom_toggled), NULL);

    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(dlg_radio[last_tc_choice]), TRUE);   /* 記住上次的選擇 */
    on_custom_toggled(GTK_TOGGLE_BUTTON(dlg_radio[3]), NULL);

    gtk_widget_show_all(dlg);
    int resp = gtk_dialog_run(GTK_DIALOG(dlg));
    if (resp == GTK_RESPONSE_OK && connected && !core_state()->in_room) {
        for (int i = 0; i < 4; i++)
            if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(dlg_radio[i]))) last_tc_choice = i;
        if (last_tc_choice == 3) {
            last_custom_min = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(dlg_minutes));
            last_custom_inc = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(dlg_increment));
            core_send("CREATE %d %d", last_custom_min, last_custom_inc);
        } else {
            core_send("CREATE %s", CORE_TIME_CONTROLS[last_tc_choice].keyword);
        }
    }
    gtk_widget_destroy(dlg);
}

/* 「快速配對」: 依照旁邊選的模式 (任何模式 / 子彈棋 / 快棋 / 慢棋) */
static void on_quick(GtkWidget *w, gpointer d)
{
    (void)w; (void)d;
    set_msg(lobby_msg, "", 0);
    int i = gtk_combo_box_get_active(GTK_COMBO_BOX(quick_mode));
    if (i <= 0) core_send("QUICK");
    else        core_send("QUICK %s", CORE_TIME_CONTROLS[i - 1].keyword);
}
static void on_logout(GtkWidget *w, gpointer d)  { (void)w; (void)d; core_send("LOGOUT"); }
static void on_refresh(GtkWidget *w, gpointer d) { (void)w; (void)d; set_msg(lobby_msg, "", 0); lobby_refresh_all(); }

static void on_join(GtkWidget *w, gpointer d)
{
    (void)w; (void)d;
    int id = selected_room();
    if (id < 0) { set_msg(lobby_msg, "請先選擇一個房間", 1); return; }
    set_msg(lobby_msg, "", 0);
    core_send("JOIN %d", id);
}

static void on_watch(GtkWidget *w, gpointer d)
{
    (void)w; (void)d;
    int id = selected_room();
    if (id < 0) { set_msg(lobby_msg, "請先選擇一個房間", 1); return; }
    set_msg(lobby_msg, "", 0);
    core_send("WATCH %d", id);
}

/* 在房間列表上按兩下: 等待中的房間 → 加入; 其他 → 觀戰 */
static void on_room_activated(GtkTreeView *v, GtkTreePath *path, GtkTreeViewColumn *col, gpointer d)
{
    (void)v; (void)path; (void)col; (void)d;
    GtkTreeModel *model;
    GtkTreeIter it;
    char *raw = NULL;
    int id = -1;
    if (!gtk_tree_selection_get_selected(gtk_tree_view_get_selection(GTK_TREE_VIEW(rooms_view)), &model, &it)) return;
    gtk_tree_model_get(model, &it, R_ID, &id, R_RAW, &raw, -1);
    set_msg(lobby_msg, "", 0);
    if (raw && strcmp(raw, "WAITING") == 0) core_send("JOIN %d", id);
    else                                    core_send("WATCH %d", id);
    g_free(raw);
}

static void on_replay(GtkWidget *w, gpointer d)
{
    (void)w; (void)d;
    int gid = selected_game();
    if (gid < 0) return;
    replay_to_dialog = 1;
    core_send("REPLAY %d", gid);
}

static void on_hist_activated(GtkTreeView *v, GtkTreePath *p, GtkTreeViewColumn *c, gpointer d)
{
    (void)v; (void)p; (void)c;
    on_replay(NULL, d);
}

static void on_selection_changed(GtkTreeSelection *sel, gpointer d) { (void)sel; (void)d; update_ui(); }

/* 棋譜對話框: 從 g_idle_add 呼叫 (不能在處理 socket 資料的途中開對話框, 見 on_event) */
static gboolean show_replay_dialog(gpointer data)
{
    char *text = data;
    GtkWidget *dlg = gtk_dialog_new_with_buttons("棋譜", GTK_WINDOW(window),
                                                 GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                                 "關閉", GTK_RESPONSE_CLOSE, NULL);
    gtk_window_set_default_size(GTK_WINDOW(dlg), 380, 460);
    GtkWidget *tv = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(tv), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(tv), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(tv), TRUE);
    GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv));
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(buf, &end);
    gtk_text_buffer_insert(buf, &end, text, -1);
    GtkWidget *sc = gtk_scrolled_window_new(NULL, NULL);
    gtk_widget_set_vexpand(sc, TRUE);
    gtk_container_add(GTK_CONTAINER(sc), tv);
    gtk_container_set_border_width(GTK_CONTAINER(sc), 8);
    gtk_box_pack_start(GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dlg))), sc, TRUE, TRUE, 0);
    gtk_widget_show_all(dlg);
    gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
    g_free(text);
    return G_SOURCE_REMOVE;
}

/* ====================================================================== */
/* 切換畫面                                                                 */
/* ====================================================================== */

static void sync_page(void)
{
    const ClientState *s = core_state();
    const char *want;
    if (!connected || !s->my_name[0]) want = "login";
    else if (s->in_room || hold_game) want = "game";
    else                              want = "lobby";

    const char *cur = gtk_stack_get_visible_child_name(GTK_STACK(stack));
    if (cur && strcmp(cur, want) == 0) return;
    gtk_stack_set_visible_child_name(GTK_STACK(stack), want);

    if (strcmp(want, "lobby") == 0) {
        lobby_tick = 0;
        lobby_refresh_all();                 /* 一進大廳就抓最新的房間 / 戰績 */
    } else if (strcmp(want, "login") == 0 && connected) {
        gtk_widget_grab_focus(gtk_entry_get_text(GTK_ENTRY(login_user))[0] ? login_pass : login_user);
    }
}

/* ====================================================================== */
/* core → 畫面: 處理事件                                                    */
/* ====================================================================== */

static void on_event(const CoreEvent *ev)
{
    const ClientState *s = core_state();
    flash_text[0] = '\0';

    switch (ev->type) {
    case EV_SERVER_LINE:
        /* 大廳在背景要的 LIST / STATS 回覆不印出來 */
        if (!((quiet_list > 0 && (strncmp(ev->line, "ROOM ", 5) == 0 || strcmp(ev->line, "LIST_END") == 0)) ||
              (quiet_stats > 0 && strncmp(ev->line, "STATS ", 6) == 0)))
            append_log("<< %s", ev->line);
        if (strcmp(ev->line, "DRAW_DECLINED") == 0 || strcmp(ev->line, "DRAW_WITHDRAWN") == 0) draw_offered = 0;
        if (strncmp(ev->line, "KICKED", 6) == 0) kicked = 1;
        if (strcmp(ev->line, "REGISTERED") == 0 && reg_pending) {   /* 註冊成功: 接著自動登入 */
            reg_pending = 0;
            set_msg(login_msg, "註冊成功，登入中…", 0);
            core_login(reg_name, reg_pass);
            memset(reg_pass, 0, sizeof(reg_pass));
        }
        break;

    case EV_DISCONNECTED: {
        connected = 0;
        login_busy = 0;
        append_log("[與伺服器的連線已中斷]");
        char m[256];
        if (kicked)            snprintf(m, sizeof(m), "你的帳號從其他地方登入，這個連線已被登出。\n請重新啟動程式。");
        else if (last_error[0]) snprintf(m, sizeof(m), "%s\n與伺服器的連線已中斷，請重新啟動程式。", last_error);
        else                   snprintf(m, sizeof(m), "與伺服器的連線已中斷，請重新啟動程式。");
        set_msg(login_msg, m, 1);
        set_msg(login_server, server_addr, 0);
        break;
    }

    case EV_ERROR: {
        const char *page = gtk_stack_get_visible_child_name(GTK_STACK(stack));
        snprintf(last_error, sizeof(last_error), "%s", err_zh(ev->line));
        if (login_busy || (page && strcmp(page, "login") == 0)) {
            login_busy = 0;
            reg_pending = 0;
            memset(reg_pass, 0, sizeof(reg_pass));
            set_msg(login_msg, last_error, 1);
        } else if (page && strcmp(page, "lobby") == 0) {
            set_msg(lobby_msg, last_error, 1);
        }
        if (replay_to_dialog) replay_to_dialog = 0;
        break;
    }

    case EV_USER_CHECK:
        append_log(ev->n[0] ? "（帳號存在）" : "（沒有這個帳號）");
        break;

    case EV_LOGIN_OK:
        result_text[0] = '\0';
        login_busy = 0;
        hold_game = 0;
        last_error[0] = '\0';
        gtk_entry_set_text(GTK_ENTRY(login_pass), "");
        set_msg(login_msg, "", 0);
        set_msg(lobby_msg, "", 0);
        break;

    case EV_LOGGED_OUT:
        have_game = 0;
        hold_game = 0;
        result_text[0] = '\0';
        clear_selection();
        gtk_list_store_clear(rooms_store);
        gtk_list_store_clear(hist_store);
        gtk_label_set_text(GTK_LABEL(stats_label), "");
        set_msg(login_msg, "已登出", 0);
        break;

    case EV_ROOM_ITEM: {
        if (list_fresh) {                                /* 新一批: 記住選取的房號, 清掉舊的 */
            keep_room_id = selected_room();
            gtk_list_store_clear(rooms_store);
            list_fresh = 0;
        }
        const char *st = strcmp(ev->c, "WAITING") == 0 ? "等待對手" :
                         strcmp(ev->c, "SETUP") == 0   ? "準備中" :
                         strcmp(ev->c, "PLAYING") == 0 ? "對局中" : ev->c;
        GtkTreeIter it;
        gtk_list_store_append(rooms_store, &it);
        char tc[48];
        core_tc_format(ev->n[2], ev->n[3], tc, sizeof(tc));
        gtk_list_store_set(rooms_store, &it, R_ID, ev->n[0], R_STATE, st, R_TC, tc, R_WHITE, ev->a,
                           R_BLACK, strcmp(ev->b, "-") == 0 ? "" : ev->b, R_AUD, ev->n[1], R_RAW, ev->c, -1);
        break;
    }

    case EV_ROOM_LIST_END: {
        if (list_fresh) {                                /* 一間房間都沒有 */
            gtk_list_store_clear(rooms_store);
            list_fresh = 0;
        }
        if (quiet_list > 0) quiet_list--;
        GtkTreeModel *model = GTK_TREE_MODEL(rooms_store);
        GtkTreeIter it;
        if (keep_room_id >= 0 && gtk_tree_model_get_iter_first(model, &it)) {   /* 選回原本的房間 */
            do {
                int id;
                gtk_tree_model_get(model, &it, R_ID, &id, -1);
                if (id == keep_room_id) {
                    gtk_tree_selection_select_iter(gtk_tree_view_get_selection(GTK_TREE_VIEW(rooms_view)), &it);
                    break;
                }
            } while (gtk_tree_model_iter_next(model, &it));
        }
        keep_room_id = -1;
        break;
    }

    case EV_STATS:
        if (quiet_stats > 0) {
            quiet_stats--;
            char t[160];
            snprintf(t, sizeof(t), "戰績：%d 局　%d 勝　%d 負　%d 和", ev->n[0], ev->n[1], ev->n[2], ev->n[3]);
            gtk_label_set_text(GTK_LABEL(stats_label), t);
        }
        break;

    case EV_LOBBY:
        snprintf(lobby_opp, sizeof(lobby_opp), "%s", ev->a);
        view_color = s->my_color;
        result_text[0] = '\0';
        have_game = 0;
        hold_game = 0;
        clear_selection();
        break;

    case EV_ROOM_CREATED:
        result_text[0] = '\0';
        have_game = 0;
        hold_game = 0;
        view_color = 1;                                  /* 建立房間的人執白 */
        clear_selection();
        break;

    case EV_GAME_START:
    case EV_RESUMED:
        have_game = 1;
        i_played = 1;
        view_color = s->my_color;
        draw_offered = 0;
        result_text[0] = '\0';
        clear_selection();
        break;

    case EV_WATCH_START:
        have_game = 1;
        i_played = 0;
        view_color = 1;
        draw_offered = 0;
        result_text[0] = '\0';
        clear_selection();
        break;

    case EV_MOVE_DONE:
        draw_offered = 0;                                 /* 有人走棋, 提和就失效 */
        if (ev->n[6] != 0 && sel_r >= 0) {
            /* 對手走了: 選取中的棋子可能被吃掉或走法改變, 重新算一次 */
            int r = sel_r, c = sel_c, m[8][8] = {{0}};
            if (core_legal_targets(r, c, m) >= 0) memcpy(marks, m, sizeof(marks));
            else clear_selection();
        } else if (ev->n[6] == 0) {
            clear_selection();
        }
        break;

    case EV_ILLEGAL_REPORTED:
        append_log("★ 對手送來不合法的棋步，已向伺服器檢舉");
        break;

    case EV_AUTO_DECLARE:
        switch (ev->n[0]) {
        case GAME_DRAW_REPETITION:   append_log("★ 同一局面出現第三次，宣告和棋"); break;
        case GAME_DRAW_FIFTY:        append_log("★ 五十步沒有吃子或動兵，宣告和棋"); break;
        case GAME_DRAW_STALEMATE:    append_log("★ 逼和，宣告和棋"); break;
        case GAME_DRAW_INSUFFICIENT: append_log("★ 雙方子力不足，宣告和棋"); break;
        default:                     append_log("★ 你被將死了，向伺服器宣告"); break;
        }
        break;

    case EV_DRAW_OFFERED:
        draw_offered = 1;
        append_log("★ 對手提議和棋：按「接受」或「拒絕」，或直接繼續下");
        break;

    case EV_GAME_OVER: {
        const char *who = strcmp(ev->a, "WHITE_WIN") == 0 ? "白方勝" :
                          strcmp(ev->a, "BLACK_WIN") == 0 ? "黑方勝" : "和棋";
        int winner = strcmp(ev->a, "WHITE_WIN") == 0 ? 1 : strcmp(ev->a, "BLACK_WIN") == 0 ? -1 : 0;
        const char *me = "";
        if (i_played && winner != 0) me = (winner == view_color) ? "　你贏了！" : "　你輸了";
        snprintf(result_text, sizeof(result_text), "對局結束：%s（%s）%s", who, reason_zh(ev->b), me);
        append_log("★ %s", result_text);
        hold_game = 1;                                   /* 停在對局畫面看結果, 按「回到大廳」離開 */
        draw_offered = 0;
        clear_selection();
        break;
    }

    case EV_ROOM_ENDED: {
        clear_selection();
        hold_game = 0;
        have_game = 0;                                   /* 回大廳, 告訴使用者為什麼 */
        const char *l = ev->line;
        if      (strstr(l, "not ready in time"))         set_msg(lobby_msg, "你沒有在時間內按「準備」，已離開房間", 1);
        else if (strstr(l, "nobody joined"))             set_msg(lobby_msg, "沒有人加入，房間已關閉", 1);
        else if (strstr(l, "nobody was ready"))          set_msg(lobby_msg, "雙方都沒有在時間內按「準備」，房間已關閉", 1);
        else if (strncmp(l, "ROOM_CLOSED", 11) == 0)     set_msg(lobby_msg, "房間已關閉", 1);
        else                                             set_msg(lobby_msg, "已離開房間", 0);
        break;
    }

    case EV_HIST_ITEM:
        if (quiet_hist > 0) {                            /* 大廳的「我的對局紀錄」 */
            if (hist_fresh) { gtk_list_store_clear(hist_store); hist_fresh = 0; }
            char tm[32];
            snprintf(tm, sizeof(tm), "%s", ev->a);
            for (char *p = tm; *p; p++) if (*p == '_') *p = ' ';
            const char *res = strcmp(ev->f, "WIN") == 0 ? "勝" : strcmp(ev->f, "LOSS") == 0 ? "負" :
                              strcmp(ev->f, "DRAW") == 0 ? "和" : "";
            GtkTreeIter it;
            gtk_list_store_prepend(hist_store, &it);       /* 最新的放最上面 */
            gtk_list_store_set(hist_store, &it, H_GID, ev->n[0], H_TIME, tm, H_WHITE, ev->b, H_BLACK, ev->c,
                               H_RESULT, res, H_REASON, reason_zh(ev->e), H_MOVES, ev->n[1], -1);
            break;
        }
        append_log("  #%-4d %s  %-4s  %s（白） vs %s（黑）  %s，%d 步",
                   ev->n[0], ev->a, strcmp(ev->f, "WIN") == 0 ? "勝" : strcmp(ev->f, "LOSS") == 0 ? "負" :
                   strcmp(ev->f, "DRAW") == 0 ? "和" : "", ev->b, ev->c, reason_zh(ev->e), ev->n[1]);
        break;

    case EV_HIST_END:
        if (quiet_hist > 0) {
            quiet_hist--;
            if (hist_fresh) { gtk_list_store_clear(hist_store); hist_fresh = 0; }
            break;
        }
        append_log(ev->n[0] ? "  -- 共 %d 局；REPLAY <局號> 可以看棋譜 --" : "  （還沒有下完的對局）", ev->n[0]);
        break;

    case EV_REPLAY_BEGIN: {
        if (replay_text) g_string_free(replay_text, TRUE);
        int gid = 0;
        char w[32] = "?", b[32] = "?", res[16] = "";
        sscanf(ev->line, "REPLAY_BEGIN %d %31s %31s %15s", &gid, w, b, res);
        replay_text = g_string_new(NULL);
        g_string_append_printf(replay_text, "第 %d 局　%s（白） vs %s（黑）\n結果：%s\n\n棋譜:", gid, w, b,
                               strcmp(res, "WHITE_WIN") == 0 ? "白方勝" : strcmp(res, "BLACK_WIN") == 0 ? "黑方勝" : "和棋");
        break;
    }

    case EV_REPLAY_MOVE:
        if (replay_text) {
            if (ev->n[5] % 2 == 0) g_string_append_printf(replay_text, "\n%3d. ", ev->n[5] / 2 + 1);
            else                   g_string_append(replay_text, "   ");
            g_string_append_printf(replay_text, "%c%c%c%c", 'a' + ev->n[1], '0' + 8 - ev->n[0],
                                   'a' + ev->n[3], '0' + 8 - ev->n[2]);
        }
        break;

    case EV_REPLAY_END:
        if (replay_text) {
            if (replay_to_dialog) {
                /* 對話框會跑自己的事件迴圈; 現在還在 core 處理 socket 資料的途中, 所以等這次處理完再開 */
                g_idle_add(show_replay_dialog, g_string_free(replay_text, FALSE));
            } else {
                append_log("%s", replay_text->str);
                g_string_free(replay_text, TRUE);
            }
            replay_text = NULL;
        }
        replay_to_dialog = 0;
        break;

    default:            /* EV_CLOCK / EV_CHECK / EV_ROOM_ITEM / ...: 畫面在下面 update_ui() 一起更新 */
        break;
    }
    update_ui();
}

/* socket 有資料: 交給 core (它會切行、解析、呼叫 on_event) */
static gboolean on_socket_readable(gint fd, GIOCondition cond, gpointer data)
{
    (void)fd; (void)cond; (void)data;
    if (core_on_readable() < 0) {
        update_ui();
        return G_SOURCE_REMOVE;                           /* 不再監看這個 fd */
    }
    return G_SOURCE_CONTINUE;
}

/* ====================================================================== */
/* 建立視窗                                                                 */
/* ====================================================================== */

static GtkWidget *make_button(const char *label, GCallback cb)
{
    GtkWidget *b = gtk_button_new_with_label(label);
    g_signal_connect(b, "clicked", cb, NULL);
    return b;
}

static GtkWidget *player_row(GtkWidget **name, GtkWidget **clock)
{
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    *name = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(*name), 0.0);
    gtk_widget_set_hexpand(*name, TRUE);
    *clock = gtk_label_new("");
    gtk_box_pack_start(GTK_BOX(row), *name, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(row), *clock, FALSE, FALSE, 0);
    return row;
}

/* ---- 登入畫面: 置中的一個小表單 ---- */
static GtkWidget *build_login_page(void)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_halign(box, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
    gtk_widget_set_size_request(box, 320, -1);

    GtkWidget *title = gtk_label_new("");
    gtk_label_set_markup(GTK_LABEL(title), "<span size='xx-large' weight='bold'>\u2654 西洋棋 \u265A</span>");
    gtk_box_pack_start(GTK_BOX(box), title, FALSE, FALSE, 4);

    login_server = gtk_label_new("");
    set_msg(login_server, server_addr, 0);
    gtk_box_pack_start(GTK_BOX(box), login_server, FALSE, FALSE, 8);

    GtkWidget *l1 = gtk_label_new("帳號");
    gtk_label_set_xalign(GTK_LABEL(l1), 0.0);
    gtk_box_pack_start(GTK_BOX(box), l1, FALSE, FALSE, 0);
    login_user = gtk_entry_new();
    gtk_entry_set_max_length(GTK_ENTRY(login_user), 15);
    gtk_entry_set_placeholder_text(GTK_ENTRY(login_user), "英文字母、數字或底線，最多 15 字");
    g_signal_connect(login_user, "activate", G_CALLBACK(on_user_activate), NULL);
    gtk_box_pack_start(GTK_BOX(box), login_user, FALSE, FALSE, 0);

    GtkWidget *l2 = gtk_label_new("密碼");
    gtk_label_set_xalign(GTK_LABEL(l2), 0.0);
    gtk_box_pack_start(GTK_BOX(box), l2, FALSE, FALSE, 0);
    login_pass = gtk_entry_new();
    gtk_entry_set_visibility(GTK_ENTRY(login_pass), FALSE);      /* 顯示成圓點 */
    gtk_entry_set_max_length(GTK_ENTRY(login_pass), 31);
    g_signal_connect(login_pass, "activate", G_CALLBACK(on_login_clicked), NULL);   /* 密碼欄按 Enter = 登入 */
    gtk_box_pack_start(GTK_BOX(box), login_pass, FALSE, FALSE, 0);

    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    btn_login    = make_button("登入", G_CALLBACK(on_login_clicked));
    btn_register = make_button("註冊", G_CALLBACK(on_register_clicked));
    gtk_box_pack_start(GTK_BOX(row), btn_login, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(row), btn_register, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 8);

    login_msg = gtk_label_new("");
    gtk_label_set_line_wrap(GTK_LABEL(login_msg), TRUE);
    gtk_box_pack_start(GTK_BOX(box), login_msg, FALSE, FALSE, 0);

    GtkWidget *hint = gtk_label_new("");
    set_msg(hint, "第一次使用：輸入想要的帳號和密碼後按「註冊」", 0);
    gtk_box_pack_start(GTK_BOX(box), hint, FALSE, FALSE, 12);
    return box;
}

static GtkWidget *make_tree(GtkListStore *store, const char *const *titles, int ncols)
{
    GtkWidget *view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(store));
    for (int i = 0; i < ncols; i++) {
        GtkCellRenderer *cell = gtk_cell_renderer_text_new();
        g_object_set(cell, "xpad", 10, "ypad", 3, NULL);          /* 欄位留一點空間 */
        gtk_tree_view_insert_column_with_attributes(GTK_TREE_VIEW(view), -1, titles[i], cell, "text", i, NULL);
    }
    g_signal_connect(gtk_tree_view_get_selection(GTK_TREE_VIEW(view)), "changed",
                     G_CALLBACK(on_selection_changed), NULL);
    return view;
}

static GtkWidget *scrolled(GtkWidget *child)
{
    GtkWidget *sc = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sc), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(sc, TRUE);
    gtk_container_add(GTK_CONTAINER(sc), child);
    return sc;
}

/* ---- 大廳: 上面是標題 / 戰績 / 登出, 下面兩個分頁: 房間列表、我的對局紀錄 ---- */
static GtkWidget *build_lobby_page(void)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(box), 16);

    GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    lobby_title = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(lobby_title), 0.0);
    stats_label = gtk_label_new("");
    btn_logout = make_button("登出", G_CALLBACK(on_logout));
    gtk_box_pack_start(GTK_BOX(head), lobby_title, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(head), stats_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(head), btn_logout, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), head, FALSE, FALSE, 0);

    lobby_msg = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(lobby_msg), 0.0);
    gtk_box_pack_start(GTK_BOX(box), lobby_msg, FALSE, FALSE, 0);

    GtkWidget *nb = gtk_notebook_new();
    gtk_box_pack_start(GTK_BOX(box), nb, TRUE, TRUE, 0);

    /* 分頁 1: 房間列表 */
    static const char *const room_titles[] = { "房號", "狀態", "模式", "白方", "黑方", "觀眾" };
    rooms_store = gtk_list_store_new(R_NCOLS, G_TYPE_INT, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                                     G_TYPE_STRING, G_TYPE_INT, G_TYPE_STRING);
    rooms_view = make_tree(rooms_store, room_titles, 6);
    g_signal_connect(rooms_view, "row-activated", G_CALLBACK(on_room_activated), NULL);

    GtkWidget *rpage = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(rpage), 8);
    gtk_box_pack_start(GTK_BOX(rpage), scrolled(rooms_view), TRUE, TRUE, 0);
    GtkWidget *hint = gtk_label_new("");
    set_msg(hint, "在房間上按兩下：等待對手的房間 → 加入；其他房間 → 觀戰。列表每 3 秒自動更新。\n"
                  "模式：子彈棋 1+1、快棋 5+3、慢棋 15+10（每人分鐘數 + 每步加秒）。快速配對只會配到同一個模式。", 0);
    gtk_label_set_xalign(GTK_LABEL(hint), 0.0);
    gtk_box_pack_start(GTK_BOX(rpage), hint, FALSE, FALSE, 0);

    GtkWidget *rbtns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    btn_create = make_button("建立房間…", G_CALLBACK(on_create));
    btn_quick  = make_button("快速配對", G_CALLBACK(on_quick));
    quick_mode = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(quick_mode), "任何模式");
    for (const TimeControl *t = CORE_TIME_CONTROLS; t->keyword; t++) {
        char label[48];
        snprintf(label, sizeof(label), "%s %d+%d", t->name_zh, t->base_s / 60, t->inc_s);
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(quick_mode), label);
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(quick_mode), 0);
    btn_join   = make_button("加入", G_CALLBACK(on_join));
    btn_watch  = make_button("觀戰", G_CALLBACK(on_watch));
    gtk_box_pack_start(GTK_BOX(rbtns), btn_create, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(rbtns), quick_mode, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(rbtns), btn_quick, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(rbtns), btn_join, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(rbtns), btn_watch, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(rbtns), make_button("重新整理", G_CALLBACK(on_refresh)), TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(rpage), rbtns, FALSE, FALSE, 0);
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), rpage, gtk_label_new("房間列表"));

    /* 分頁 2: 我的對局紀錄 (最近 20 局, 最新的在上面) */
    static const char *const hist_titles[] = { "局號", "時間", "白方", "黑方", "勝負", "結束原因", "步數" };
    hist_store = gtk_list_store_new(H_NCOLS, G_TYPE_INT, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                                    G_TYPE_STRING, G_TYPE_STRING, G_TYPE_INT);
    hist_view = make_tree(hist_store, hist_titles, 7);
    g_signal_connect(hist_view, "row-activated", G_CALLBACK(on_hist_activated), NULL);

    GtkWidget *hpage = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(hpage), 8);
    gtk_box_pack_start(GTK_BOX(hpage), scrolled(hist_view), TRUE, TRUE, 0);
    GtkWidget *hbtns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    btn_replay = make_button("查看棋譜", G_CALLBACK(on_replay));
    gtk_box_pack_start(GTK_BOX(hbtns), btn_replay, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(hbtns), make_button("重新整理", G_CALLBACK(on_refresh)), TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(hpage), hbtns, FALSE, FALSE, 0);
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), hpage, gtk_label_new("我的對局紀錄"));
    return box;
}

/* ---- 對局畫面: 左邊棋盤, 右邊資訊欄 ---- */
static GtkWidget *build_game_page(void)
{
    GtkWidget *hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_container_set_border_width(GTK_CONTAINER(hbox), 10);

    /* 左: 棋盤 */
    board_area = gtk_drawing_area_new();
    gtk_widget_set_size_request(board_area, 480, 480);
    gtk_widget_set_hexpand(board_area, TRUE);
    gtk_widget_set_vexpand(board_area, TRUE);
    gtk_widget_add_events(board_area, GDK_BUTTON_PRESS_MASK);
    g_signal_connect(board_area, "draw", G_CALLBACK(on_draw), NULL);
    g_signal_connect(board_area, "button-press-event", G_CALLBACK(on_board_press), NULL);
    gtk_box_pack_start(GTK_BOX(hbox), board_area, TRUE, TRUE, 0);

    /* 右: 資訊欄 */
    GtkWidget *side = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_size_request(side, 340, -1);
    gtk_box_pack_start(GTK_BOX(hbox), side, FALSE, FALSE, 0);

    tc_label = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(tc_label), 0.0);
    gtk_box_pack_start(GTK_BOX(side), tc_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(side), player_row(&top_name, &top_clock), FALSE, FALSE, 0);

    status_label = gtk_label_new("");
    gtk_label_set_line_wrap(GTK_LABEL(status_label), TRUE);
    gtk_label_set_xalign(GTK_LABEL(status_label), 0.0);
    gtk_box_pack_start(GTK_BOX(side), status_label, FALSE, FALSE, 6);

    gtk_box_pack_start(GTK_BOX(side), player_row(&bottom_name, &bottom_clock), FALSE, FALSE, 0);

    GtkWidget *row1 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    btn_ready = make_button("準備", G_CALLBACK(on_ready));
    btn_leave = make_button("回到大廳", G_CALLBACK(on_leave));
    gtk_box_pack_start(GTK_BOX(row1), btn_ready, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(row1), btn_leave, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(side), row1, FALSE, FALSE, 0);

    GtkWidget *row2 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    btn_resign  = make_button("認輸", G_CALLBACK(on_resign));
    btn_draw    = make_button("提和", G_CALLBACK(on_draw_btn));
    btn_accept  = make_button("接受", G_CALLBACK(on_accept));
    btn_decline = make_button("拒絕", G_CALLBACK(on_decline));
    gtk_box_pack_start(GTK_BOX(row2), btn_resign, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(row2), btn_draw, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(row2), btn_accept, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(row2), btn_decline, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(side), row2, FALSE, FALSE, 0);

    /* 訊息區 */
    log_view = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(log_view), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(log_view), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(log_view), TRUE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(log_view), GTK_WRAP_WORD_CHAR);
    GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(log_view));
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(buf, &end);
    log_end = gtk_text_buffer_create_mark(buf, "end", &end, FALSE);

    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroll, TRUE);
    gtk_container_add(GTK_CONTAINER(scroll), log_view);
    gtk_box_pack_start(GTK_BOX(side), scroll, TRUE, TRUE, 0);

    /* 指令列 */
    cmd_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(cmd_entry), "也可以直接輸入指令（HELP 看說明）");
    g_signal_connect(cmd_entry, "activate", G_CALLBACK(on_command), NULL);
    gtk_box_pack_start(GTK_BOX(side), cmd_entry, FALSE, FALSE, 0);
    return hbox;
}

static void build_window(void)
{
    window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window), "西洋棋");
    gtk_window_set_default_size(GTK_WINDOW(window), 1000, 680);
    g_signal_connect(window, "destroy", G_CALLBACK(gtk_main_quit), NULL);

    stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_stack_add_named(GTK_STACK(stack), build_login_page(), "login");
    gtk_stack_add_named(GTK_STACK(stack), build_lobby_page(), "lobby");
    gtk_stack_add_named(GTK_STACK(stack), build_game_page(), "game");
    gtk_container_add(GTK_CONTAINER(window), stack);

    gtk_widget_show_all(window);
    gtk_stack_set_visible_child_name(GTK_STACK(stack), "login");
    gtk_widget_grab_focus(login_user);
}

/* ====================================================================== */
/* main: 先連線, 連上了才開視窗                                              */
/* ====================================================================== */

static int connect_to(const char *host, const char *port)
{
    struct addrinfo hints, *res, *ai;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int err = getaddrinfo(host, port, &hints, &res);
    if (err != 0) { fprintf(stderr, "%s: %s\n", host, gai_strerror(err)); return -1; }

    int fd = -1;
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) perror("connect");
    return fd;
}

int main(int argc, char **argv)
{
    const char *host = (argc > 1) ? argv[1] : "127.0.0.1";
    const char *port = (argc > 2) ? argv[2] : "9527";

    signal(SIGPIPE, SIG_IGN);            /* server 斷線時 write() 回傳錯誤, 而不是整個程式被 SIGPIPE 殺掉 */

    int sockfd = connect_to(host, port);
    if (sockfd < 0) {
        fprintf(stderr, "cannot connect to %s:%s\n", host, port);
        return 1;
    }

    snprintf(server_addr, sizeof(server_addr), "伺服器 %s:%s", host, port);
    gtk_init(&argc, &argv);
    build_window();
    core_init(sockfd, on_event);
    clear_selection();
    append_log("已連線到 %s:%s", host, port);
    update_ui();

    g_unix_fd_add(sockfd, G_IO_IN | G_IO_HUP | G_IO_ERR, on_socket_readable, NULL);
    g_timeout_add(100, on_tick, NULL);

    gtk_main();
    close(sockfd);
    return 0;
}
