/*
 * Chess client - 文字介面 (text UI).
 *
 * 協定、狀態、西洋棋判斷都在 client_core.c (GUI 版也會共用); 這個檔案只負責:
 *   - 讀鍵盤輸入, 把指令翻譯成 core_xxx() 呼叫
 *   - 把 core 送來的事件 (CoreEvent) 印成文字
 *   - 分步驟的 LOGIN / REGISTER ("account:" 然後 "password:", 密碼不回顯)
 *   - select() 主迴圈 (同時等 stdin 和 socket)
 *
 * 編譯: gcc client.c client_core.c client_clock.c chess_logic.c (+ unp 函式庫)
 */
#include "unp.h"
#include <ctype.h>
#include <termios.h>
#include "client_core.h"

#define LINEBUF 1024

/* step-by-step LOGIN / REGISTER:  "login" -> account: -> (server checks it) -> password: */
enum { P_NONE = 0, P_ACCOUNT, P_WAIT_CHECK, P_PASSWORD };
static int  prompt = P_NONE;
static int  prompt_register = 0;          /* 0 = LOGIN, 1 = REGISTER */
static char prompt_name[64];

/* bytes typed / pasted but not yet forming a full line */
static char ibuf[LINEBUF * 4];
static int  ilen = 0;

/* ---------- display helpers ---------- */

static char piece_char(int p)
{
    static const char *names = ".PNBRQK";
    char ch = names[abs(p)];
    if (p < 0 && ch != '.') ch = ch + 'a' - 'A';   /* black = lowercase */
    return ch;
}

static void sq_name(int r, int c, char *out)
{
    out[0] = 'a' + c;
    out[1] = '0' + (8 - r);
    out[2] = '\0';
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
        case 'q': return 5;
        case 'r': return 4;
        case 'b': return 3;
        case 'n': return 2;
    }
    return 0;
}

static int to_int(const char *s, int *v)
{
    char *end;
    long x = strtol(s, &end, 10);
    if (*s == '\0' || *end != '\0') return 0;
    *v = (int)x;
    return 1;
}

/* password entry: turn terminal echo off (only when stdin is a terminal) */
static struct termios saved_tio;
static int echo_is_off = 0;

static void set_echo(int on)
{
    if (!isatty(STDIN_FILENO)) return;
    if (!on && !echo_is_off) {
        struct termios t;
        if (tcgetattr(STDIN_FILENO, &saved_tio) != 0) return;
        t = saved_tio;
        t.c_lflag &= ~ECHO;
        if (tcsetattr(STDIN_FILENO, TCSANOW, &t) == 0) echo_is_off = 1;
    } else if (on && echo_is_off) {
        tcsetattr(STDIN_FILENO, TCSANOW, &saved_tio);
        echo_is_off = 0;
    }
}

static void restore_echo(void) { set_echo(1); }

static void on_sigint(int sig)
{
    (void)sig;
    set_echo(1);                          /* never leave the user's terminal without echo */
    _exit(130);
}

/* mark may be NULL; marked squares get a '*' next to them */
static void draw_board(const int b[8][8], int mark[8][8])
{
    printf("\n      a b c d e f g h\n");
    printf("      0 1 2 3 4 5 6 7   (col)\n");
    printf("    ------------------\n");
    for (int r = 0; r < 8; r++) {
        printf(" %d %d| ", 8 - r, r);
        for (int c = 0; c < 8; c++) {
            printf("%c", piece_char(b[r][c]));
            printf("%c", (mark && mark[r][c]) ? '*' : ' ');
        }
        printf("\n");
    }
    printf("(rank, row)   UPPERCASE = white, lowercase = black\n");
}

static void show_board(void)
{
    const ClientState *s = core_state();
    draw_board(s->board, NULL);
    if (s->mode == M_PLAYING)
        printf("You are %s. %s\n", s->my_color == 1 ? "WHITE" : "BLACK",
               s->turn == s->my_color ? ">>> Your move" : "... Opponent's move");
    else if (s->mode == M_WATCHING)
        printf("Watching %s (white) vs %s (black). %s to move.\n",
               s->white_name, s->black_name, s->turn == 1 ? "White" : "Black");
    printf("\n");
}

static void print_help(void)
{
    printf(
"Account : REGISTER | LOGIN | LOGOUT | QUIT    (typed alone, LOGIN asks for account, then password)\n"
"          (one-line form also works: LOGIN <name> <pass>)\n"
"Rooms   : CREATE [mode] | LIST | JOIN <id> | QUICK [mode] (auto match) | WATCH <id> | LEAVE\n"
"          mode = BULLET (1 min +1 s/move) | BLITZ (5+3) | SLOW (15+10) | <minutes> <increment>\n"
"          READY | UNREADY   (both players must be READY before the game starts)\n"
"Playing : MOVE e2 e4 [q|r|b|n]    (or numeric: MOVE 6 4 4 4 [2-5])\n"
"          SHOW e2   -> show legal moves of that piece (local)\n"
"          BOARD     -> redraw the board (local)\n"
"          RESIGN | DRAW (offer) | ACCEPT | DECLINE\n"
"          TIME      -> both clocks (local estimate; CLOCK asks the server to re-sync)\n"
"History : HISTORY [1-20]  (your games; with a number: only the most recent ones)\n"
"          REPLAY <game id> | STATS [name]\n");
}

/* ---------- core -> screen: 把事件印成文字 ---------- */

static void on_event(const CoreEvent *ev)
{
    const ClientState *s = core_state();

    switch (ev->type) {
    case EV_SERVER_LINE:
        printf("<< %s\n", ev->line);
        break;

    case EV_DISCONNECTED:
        printf("[server closed the connection]\n");
        break;

    /* answer to CHECKUSER during a step-by-step LOGIN / REGISTER: drive the prompt */
    case EV_USER_CHECK:
        if (prompt == P_WAIT_CHECK) {
            int found = ev->n[0];
            if (!prompt_register && !found) {
                printf("(no such account - use REGISTER first)\n");
                prompt = P_NONE;
            } else if (prompt_register && found) {
                printf("(that account name is already taken)\n");
                prompt = P_NONE;
            } else {
                prompt = P_PASSWORD;
                printf("password: ");
                set_echo(0);
            }
        }
        break;

    case EV_ERROR:
        if (prompt == P_WAIT_CHECK) prompt = P_NONE;
        break;

    case EV_LOBBY:
        printf("   %s has joined the room (you are %s). Type READY when you are ready to start.\n",
               ev->a, ev->n[0] == 1 ? "WHITE" : "BLACK");
        if (s->tc_base >= 0)
            printf("   Time control: %d:%02d per player, +%d s per move\n", s->tc_base / 60, s->tc_base % 60, s->tc_inc);
        break;

    case EV_READY_CHANGED:
        if (ev->n[0]) {                                  /* me */
            if (s->i_am_ready) printf("   You are ready. Waiting for your opponent... (UNREADY to cancel)\n");
            else               printf("   You are no longer ready.\n");
        } else {                                         /* opponent */
            if (!s->opp_ready)      printf("   Your opponent is no longer ready.\n");
            else if (s->i_am_ready) printf("   Your opponent is ready too - starting...\n");
            else                    printf("   Your opponent is ready. Type READY to start.\n");
        }
        break;

    case EV_GAME_START:
    case EV_WATCH_START:
        show_board();
        break;

    case EV_RESUMED:
        printf("(reconnected - game restored)\n");
        show_board();
        break;

    case EV_MOVE_DONE:
        show_board();
        break;

    case EV_CHECK:
        if (s->mode == M_WATCHING)         printf("*** CHECK ***\n");
        else if (ev->n[0] == s->my_color)  printf("*** CHECK! ***\n");
        else                               printf("*** Opponent is in CHECK ***\n");
        break;

    case EV_ILLEGAL_REPORTED:
        printf("!! opponent sent an ILLEGAL move - reporting it to the server\n");
        break;

    case EV_AUTO_DECLARE:
        switch (ev->n[0]) {
        case GAME_DRAW_REPETITION:   printf("Same position for the third time - declaring a draw.\n"); break;
        case GAME_DRAW_FIFTY:        printf("Fifty moves without a capture or pawn move - declaring a draw.\n"); break;
        case GAME_DRAW_STALEMATE:    printf("Stalemate - declaring a draw.\n"); break;
        case GAME_DRAW_INSUFFICIENT: printf("Insufficient material - declaring a draw.\n"); break;
        default:                     printf("Checkmate - you have lost. Declaring it to the server.\n"); break;
        }
        break;

    case EV_DRAW_OFFERED:
        printf("(your opponent offers a draw: type ACCEPT or DECLINE, or just keep playing)\n");
        break;

    case EV_GAME_OVER:
        printf("(game finished - CREATE / JOIN / WATCH for another)\n");
        break;

    case EV_HIST_ITEM:
        printf("  #%-4d %s  %-4s  %s (W) vs %s (B)   %s, %d moves\n",
               ev->n[0], ev->a, ev->f, ev->b, ev->c, ev->e, ev->n[1]);
        break;

    case EV_HIST_END:
        printf(ev->n[0] ? "  -- %d game(s); REPLAY <id> to watch one --\n"
                        : "  (no finished games yet)\n", ev->n[0]);
        break;

    case EV_STATS:
        printf("   %s: %d game(s) - %d win, %d loss, %d draw%s\n", ev->a, ev->n[0], ev->n[1], ev->n[2],
               ev->n[3], ev->n[0] ? "" : "  (no finished games yet)");
        break;

    case EV_REPLAY_BEGIN:
        printf("Moves:");
        break;

    case EV_REPLAY_MOVE: {
        char a[3], b[3];
        sq_name(ev->n[0], ev->n[1], a);
        sq_name(ev->n[2], ev->n[3], b);
        if (ev->n[5] % 2 == 0) printf("\n%3d. %s%s", ev->n[5] / 2 + 1, a, b);
        else                   printf("   %s%s", a, b);
        break;
    }

    case EV_REPLAY_END:
        printf("\n");
        draw_board(s->rboard, NULL);
        printf("(final position)\n\n");
        break;

    default:            /* LOGIN_OK / ROOM_ITEM / CLOCK / ...: the "<< line" above is enough here */
        break;
    }
    fflush(stdout);
}

/* ---------- keyboard -> core ---------- */

static void print_clocks(void)
{
    const ChessClock *k = &core_state()->clock;
    if (!k->valid) { printf("(no clock running)\n"); return; }
    char w[16], b[16];
    cclock_format(cclock_left(k, 1), w, sizeof(w));
    cclock_format(cclock_left(k, -1), b, sizeof(b));
    printf("   White %s%s   Black %s%s\n", w, k->running == 1 ? " (running)" : "",
           b, k->running == -1 ? " (running)" : "");
}

static void cmd_show(int nt, char t[][16])
{
    int r, c;
    if (core_state()->mode == M_IDLE) { printf("(no game on screen)\n"); return; }
    if (!(nt >= 1 && parse_square(t[0], &r, &c)) &&
        !(nt >= 2 && to_int(t[0], &r) && to_int(t[1], &c))) {
        printf("usage: SHOW e2\n");
        return;
    }
    int mark[8][8] = {{0}};
    int cnt = core_legal_targets(r, c, mark);
    if (cnt == -2) { printf("(no piece there)\n"); return; }
    if (cnt == -3) { printf("(that is not your piece)\n"); return; }
    if (cnt < 0)   { printf("(no game on screen)\n"); return; }
    draw_board(core_state()->board, mark);
    printf("%d legal move(s) marked with *\n\n", cnt);
}

static void cmd_move(int nt, char t[][16])
{
    int fr, fc, tr, tc, promo = 0;

    if (core_state()->pending) { printf("(still waiting for the server's answer to your last move)\n"); return; }

    if (nt >= 2 && parse_square(t[0], &fr, &fc) && parse_square(t[1], &tr, &tc)) {
        if (nt >= 3) promo = parse_promo(t[2]);
    } else if (nt >= 4 && to_int(t[0], &fr) && to_int(t[1], &fc) &&
               to_int(t[2], &tr) && to_int(t[3], &tc)) {
        if (nt >= 5) to_int(t[4], &promo);
    } else {
        printf("usage: MOVE e2 e4   (or MOVE fr fc tr tc)\n");
        return;
    }

    switch (core_move(fr, fc, tr, tc, promo)) {
    case MV_SENT:          break;
    case MV_PENDING:       printf("(still waiting for the server's answer to your last move)\n"); break;
    case MV_NOT_PLAYING:   printf("(you are not playing a game)\n"); break;
    case MV_NOT_YOUR_TURN: printf("(not your turn)\n"); break;
    case MV_ILLEGAL:       printf("(illegal move - try SHOW <square>)\n"); break;
    case MV_SEND_FAILED:   printf("(could not send the move)\n"); break;
    }
}

/* one line typed by the user */
static void handle_user_line(const char *in)
{
    /* the line is the answer to an "account:" / "password:" prompt */
    if (prompt == P_ACCOUNT) {
        char name[64];
        if (sscanf(in, "%63s", name) != 1) { printf("(cancelled)\n"); prompt = P_NONE; return; }
        snprintf(prompt_name, sizeof(prompt_name), "%s", name);
        prompt = P_WAIT_CHECK;                              /* ask the server whether it exists */
        core_checkuser(name);
        return;
    }
    if (prompt == P_PASSWORD) {
        char pw[64];
        set_echo(1);
        printf("\n");                                       /* the terminal did not echo the Enter */
        prompt = P_NONE;
        if (sscanf(in, "%63s", pw) != 1) { printf("(cancelled)\n"); return; }
        if (prompt_register) core_register(prompt_name, pw);
        else                 core_login(prompt_name, pw);
        return;
    }

    char cmd[32], t[5][16] = {{0}};
    int nt = sscanf(in, "%31s %15s %15s %15s %15s %15s", cmd, t[0], t[1], t[2], t[3], t[4]);
    if (nt < 1) return;
    nt--;                                                  /* number of arguments */
    for (char *p = cmd; *p; p++) *p = toupper((unsigned char)*p);

    /* ---- local-only commands ---- */
    if (strcmp(cmd, "HELP") == 0) { print_help(); return; }

    /* LOGIN / REGISTER typed alone: ask for the account, then the password, one line each */
    if ((strcmp(cmd, "LOGIN") == 0 || strcmp(cmd, "REGISTER") == 0) && nt == 0) {
        prompt_register = (cmd[0] == 'R');
        prompt = P_ACCOUNT;
        printf("account: ");
        fflush(stdout);
        return;
    }
    if (strcmp(cmd, "TIME") == 0)  { print_clocks(); return; }
    if (strcmp(cmd, "BOARD") == 0) {
        if (core_state()->mode == M_IDLE) printf("(no game on screen)\n"); else show_board();
        return;
    }
    if (strcmp(cmd, "SHOW") == 0)  { cmd_show(nt, t); return; }
    if (strcmp(cmd, "MOVE") == 0)  { cmd_move(nt, t); return; }

    /* ---- everything else goes to the server unchanged ---- */
    if (core_state()->pending) { printf("(still waiting for the server's answer to your last move)\n"); return; }
    char out[LINEBUF];
    snprintf(out, sizeof(out), "%s", in);
    size_t n = strlen(out);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = '\0';
    core_send("%s", out);
}

/* Cut complete lines out of ibuf and handle them. Pauses while we wait for the server's answer to
 * CHECKUSER, so that a pasted "login / account / password" is not run ahead of that answer. */
static void process_stdin_lines(void)
{
    char *nl;
    while (prompt != P_WAIT_CHECK && (nl = memchr(ibuf, '\n', ilen)) != NULL) {
        int len = nl - ibuf;
        char buf[LINEBUF];
        if (len >= LINEBUF) len = LINEBUF - 1;
        memcpy(buf, ibuf, len);
        buf[len] = '\0';
        ilen -= (nl - ibuf) + 1;
        memmove(ibuf, nl + 1, ilen);

        handle_user_line(buf);
    }
    if (ilen >= (int)sizeof(ibuf)) ilen = 0;       /* a line that never ends: discard it */
}

int main(int argc, char **argv)
{
    const char *host = (argc > 1) ? argv[1] : "127.0.0.1";
    int port = (argc > 2) ? atoi(argv[2]) : 9527;

    setvbuf(stdout, NULL, _IOLBF, 0);
    atexit(restore_echo);
    Signal(SIGINT, on_sigint);

    int sockfd = Socket(AF_INET, SOCK_STREAM, 0);

    struct sockaddr_in servaddr;
    memset(&servaddr, 0, sizeof(servaddr));
    servaddr.sin_family = AF_INET;
    servaddr.sin_port   = htons(port);
    Inet_pton(AF_INET, host, &servaddr.sin_addr);
    Connect(sockfd, (SA *)&servaddr, sizeof(servaddr));

    core_init(sockfd, on_event);
    printf("Type HELP for commands. Start with REGISTER / LOGIN.\n");

    int stdin_open = 1;
    for (;;) {
        fd_set rset;
        FD_ZERO(&rset);
        FD_SET(sockfd, &rset);
        if (stdin_open) FD_SET(fileno(stdin), &rset);
        int maxfd = (sockfd > fileno(stdin) ? sockfd : fileno(stdin)) + 1;

        Select(maxfd, &rset, NULL, NULL, NULL);

        if (FD_ISSET(sockfd, &rset) && core_on_readable() < 0) break;   /* server closed the connection */

        process_stdin_lines();                              /* continue lines held back during CHECKUSER */

        if (stdin_open && FD_ISSET(fileno(stdin), &rset)) {
            /* read() + our own line buffer: fgets() would pull several pasted lines into
             * stdio's private buffer, and select() would then see nothing left to read. */
            ssize_t n = read(fileno(stdin), ibuf + ilen, sizeof(ibuf) - ilen);
            if (n <= 0) {
                stdin_open = 0;
                shutdown(sockfd, SHUT_WR);
                continue;
            }
            ilen += n;

            process_stdin_lines();
        }
    }
    Close(sockfd);
    return 0;
}
