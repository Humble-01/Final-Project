#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "chess_logic.h"

void init_game(int board[8][8], GameStateTracker *tr) {
    board[0][0] = B_ROOK;   board[0][1] = B_KNIGHT; board[0][2] = B_BISHOP; board[0][3] = B_QUEEN;
    board[0][4] = B_KING;   board[0][5] = B_BISHOP; board[0][6] = B_KNIGHT; board[0][7] = B_ROOK;

    board[7][0] = W_ROOK;   board[7][1] = W_KNIGHT; board[7][2] = W_BISHOP; board[7][3] = W_QUEEN;
    board[7][4] = W_KING;   board[7][5] = W_BISHOP; board[7][6] = W_KNIGHT; board[7][7] = W_ROOK;

    for (int i = 0; i < 8; i++) {
        board[1][i] = B_PAWN;
        board[6][i] = W_PAWN;
    }

    for (int i = 2; i < 6; i++) {
        for (int j = 0; j < 8; j++) {
            board[i][j] = EMPTY;
        }
    }

    tr->w_king_moved = 0;
    tr->w_rook_k_moved = 0;
    tr->w_rook_q_moved = 0;
    tr->b_king_moved = 0;
    tr->b_rook_k_moved = 0;
    tr->b_rook_q_moved = 0;
    tr->en_passant_col = -1;
    tr->en_passant_row = -1;
}

static void find_king(int board[8][8], int player, int *king_r, int *king_c) {
    int target_king = (player == 1) ? W_KING : B_KING;
    for (int r = 0; r < 8; r++) {
        for (int c = 0; c < 8; c++) {
            if (board[r][c] == target_king) {
                *king_r = r;
                *king_c = c;
                return;
            }
        }
    }
}

static int is_square_attacked(int board[8][8], int r, int c, int attacker_player) {
    for (int fr = 0; fr < 8; fr++) {
        for (int fc = 0; fc < 8; fc++) {
            if (board[fr][fc] * attacker_player > 0) {
                int piece = board[fr][fc];
                int dr = r - fr;
                int dc = c - fc;
                int abs_r = abs(dr);
                int abs_c = abs(dc);

                switch (abs(piece)) {
                    case 1: // Pawn attack
                        if (abs_c == 1 && dr == ((attacker_player == 1) ? -1 : 1)) return 1;
                        break;
                    case 2: // Knight
                        if ((abs_r == 2 && abs_c == 1) || (abs_r == 1 && abs_c == 2)) return 1;
                        break;
                    case 3: // Bishop
                    case 4: // Rook
                    case 5: // Queen
                        if ((abs(piece) == 4 || abs(piece) == 5) && (dr == 0 || dc == 0)) {
                            int step_r = (dr == 0) ? 0 : (dr > 0 ? 1 : -1);
                            int step_c = (dc == 0) ? 0 : (dc > 0 ? 1 : -1);
                            int cr = fr + step_r, cc = fc + step_c;
                            int blocked = 0;
                            while (cr != r || cc != c) {
                                if (board[cr][cc] != EMPTY) { blocked = 1; break; }
                                cr += step_r; cc += step_c;
                            }
                            if (!blocked) return 1;
                        }
                        if ((abs(piece) == 3 || abs(piece) == 5) && (abs_r == abs_c)) {
                            int step_r = (dr > 0) ? 1 : -1;
                            int step_c = (dc > 0) ? 1 : -1;
                            int cr = fr + step_r, cc = fc + step_c;
                            int blocked = 0;
                            while (cr != r || cc != c) {
                                if (board[cr][cc] != EMPTY) { blocked = 1; break; }
                                cr += step_r; cc += step_c;
                            }
                            if (!blocked) return 1;
                        }
                        break;
                    case 6: // King
                        if (abs_r <= 1 && abs_c <= 1) return 1;
                        break;
                }
            }
        }
    }
    return 0;
}

int is_in_check(int board[8][8], int player) {
    int king_r = -1, king_c = -1;
    find_king(board, player, &king_r, &king_c);
    if (king_r == -1) return 0;
    return is_square_attacked(board, king_r, king_c, -player);
}

int is_valid_move(int board[8][8], GameStateTracker *tr, int from_r, int from_c, int to_r, int to_c, int current_player) {
    if (from_r < 0 || from_r > 7 || from_c < 0 || from_c > 7 ||
        to_r < 0 || to_r > 7 || to_c < 0 || to_c > 7) return 0;
    if (from_r == to_r && from_c == to_c) return 0;

    int piece = board[from_r][from_c];
    int target = board[to_r][to_c];

    if (piece == EMPTY) return 0;
    if (piece * current_player < 0) return 0;
    if (target != EMPTY && (piece * target > 0)) return 0;

    int dr = to_r - from_r;
    int dc = to_c - from_c;
    int abs_r = abs(dr);
    int abs_c = abs(dc);
    int dir = (piece > 0) ? -1 : 1;
    int start_row = (piece > 0) ? 6 : 1;

    switch (abs(piece)) {
        case 1: // Pawn
        
            if (dc == 0 && dr == dir && target == EMPTY) return 1;
            // Double forward jump
            if (dc == 0 && dr == 2 * dir && from_r == start_row) {
                if (board[from_r + dir][from_c] == EMPTY && target == EMPTY) return 1;
            }
            // Normal capture
            if (abs_c == 1 && dr == dir && target != EMPTY) return 1;
            // En Passant capture
            if (abs_c == 1 && dr == dir && target == EMPTY) {
                if (to_r == tr->en_passant_row && to_c == tr->en_passant_col) return 1;
            }
            return 0;

        case 2: // Knight
            return (abs_r == 2 && abs_c == 1) || (abs_r == 1 && abs_c == 2);

        case 3: // Bishop
            if (abs_r != abs_c) return 0;
            {
                int step_r = (dr > 0) ? 1 : -1;
                int step_c = (dc > 0) ? 1 : -1;
                int cr = from_r + step_r, cc = from_c + step_c;
                while (cr != to_r || cc != to_c) {
                    if (board[cr][cc] != EMPTY) return 0;
                    cr += step_r; cc += step_c;
                }
            }
            return 1;

        case 4: // Rook
            if (dr != 0 && dc != 0) return 0;
            {
                int step_r = (dr == 0) ? 0 : (dr > 0 ? 1 : -1);
                int step_c = (dc == 0) ? 0 : (dc > 0 ? 1 : -1);
                int cr = from_r + step_r, cc = from_c + step_c;
                while (cr != to_r || cc != to_c) {
                    if (board[cr][cc] != EMPTY) return 0;
                    cr += step_r; cc += step_c;
                }
            }
            return 1;

        case 5: // Queen
            if (dr != 0 && dc != 0 && abs_r != abs_c) return 0;
            {
                int step_r = (dr == 0) ? 0 : (dr > 0 ? 1 : -1);
                int step_c = (dc == 0) ? 0 : (dc > 0 ? 1 : -1);
                int cr = from_r + step_r, cc = from_c + step_c;
                while (cr != to_r || cc != to_c) {
                    if (board[cr][cc] != EMPTY) return 0;
                    cr += step_r; cc += step_c;
                }
            }
            return 1;

        case 6: // King
            // Standard king move
            if (abs_r <= 1 && abs_c <= 1) return 1;

            // Castling
            if (dr == 0 && abs_c == 2) {
                if (is_in_check(board, current_player)) return 0; // Cannot castle out of check

                if (current_player == 1 && from_r == 7 && from_c == 4) { // White
                    if (tr->w_king_moved) return 0;
                    if (to_c == 6) { // King-side
                        if (tr->w_rook_k_moved || board[7][5] != EMPTY || board[7][6] != EMPTY) return 0;
                        if (is_square_attacked(board, 7, 5, -1) || is_square_attacked(board, 7, 6, -1)) return 0;
                        return 1;
                    }
                    if (to_c == 2) { // Queen-side
                        if (tr->w_rook_q_moved || board[7][1] != EMPTY || board[7][2] != EMPTY || board[7][3] != EMPTY) return 0;
                        if (is_square_attacked(board, 7, 2, -1) || is_square_attacked(board, 7, 3, -1)) return 0;
                        return 1;
                    }
                } else if (current_player == -1 && from_r == 0 && from_c == 4) { // Black
                    if (tr->b_king_moved) return 0;
                    if (to_c == 6) { // King-side
                        if (tr->b_rook_k_moved || board[0][5] != EMPTY || board[0][6] != EMPTY) return 0;
                        if (is_square_attacked(board, 0, 5, 1) || is_square_attacked(board, 0, 6, 1)) return 0;
                        return 1;
                    }
                    if (to_c == 2) { // Queen-side
                        if (tr->b_rook_q_moved || board[0][1] != EMPTY || board[0][2] != EMPTY || board[0][3] != EMPTY) return 0;
                        if (is_square_attacked(board, 0, 2, 1) || is_square_attacked(board, 0, 3, 1)) return 0;
                        return 1;
                    }
                }
            }
            return 0;

        default:
            return 0;
    }
}

void apply_move(int board[8][8], GameStateTracker *tr, int from_r, int from_c, int to_r, int to_c, int promote_choice) {
    int piece = board[from_r][from_c];
    int dir = (piece > 0) ? -1 : 1;

    // Handle En Passant Capture
    if (abs(piece) == 1 && abs(to_c - from_c) == 1 && board[to_r][to_c] == EMPTY) {
        if (to_r == tr->en_passant_row && to_c == tr->en_passant_col) {
            board[to_r - dir][to_c] = EMPTY; // Remove captured pawn
        }
    }

    // Reset En Passant Target
    tr->en_passant_col = -1;
    tr->en_passant_row = -1;

    // Set En Passant Target if Pawn moves double
    if (abs(piece) == 1 && abs(to_r - from_r) == 2) {
        tr->en_passant_col = from_c;
        tr->en_passant_row = from_r + dir;
    }

    // Handle Castling Rook Movement
    if (abs(piece) == 6 && abs(to_c - from_c) == 2) {
        if (to_c == 6) { // King-side
            board[from_r][5] = board[from_r][7];
            board[from_r][7] = EMPTY;
        } else if (to_c == 2) { // Queen-side
            board[from_r][3] = board[from_r][0];
            board[from_r][0] = EMPTY;
        }
    }

    // Update Castling Flags (rook moved OR rook captured on its home square)
    if (piece == W_KING) tr->w_king_moved = 1;
    if (piece == B_KING) tr->b_king_moved = 1;
    if ((from_r == 7 && from_c == 7) || (to_r == 7 && to_c == 7)) tr->w_rook_k_moved = 1;
    if ((from_r == 7 && from_c == 0) || (to_r == 7 && to_c == 0)) tr->w_rook_q_moved = 1;
    if ((from_r == 0 && from_c == 7) || (to_r == 0 && to_c == 7)) tr->b_rook_k_moved = 1;
    if ((from_r == 0 && from_c == 0) || (to_r == 0 && to_c == 0)) tr->b_rook_q_moved = 1;

    // Move Piece
    board[to_r][to_c] = board[from_r][from_c];
    board[from_r][from_c] = EMPTY;

    // Pawn Promotion Choice
    if (board[to_r][to_c] == W_PAWN && to_r == 0) {
        board[to_r][to_c] = (promote_choice != 0) ? promote_choice : W_QUEEN;
    } else if (board[to_r][to_c] == B_PAWN && to_r == 7) {
        board[to_r][to_c] = (promote_choice != 0) ? -promote_choice : B_QUEEN;
    }
}

int is_legal_move(int board[8][8], GameStateTracker *tr, int from_r, int from_c, int to_r, int to_c, int current_player) {
    if (!is_valid_move(board, tr, from_r, from_c, to_r, to_c, current_player)) return 0;

    // Simulate on copies so the real board is untouched
    int temp_board[8][8];
    GameStateTracker temp_tr = *tr;
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 8; c++)
            temp_board[r][c] = board[r][c];

    apply_move(temp_board, &temp_tr, from_r, from_c, to_r, to_c, W_QUEEN); // promotion type doesn't affect king safety
    return !is_in_check(temp_board, current_player);
}

int is_promotion_move(int board[8][8], int from_r, int from_c, int to_r) {
    int piece = board[from_r][from_c];
    return (piece == W_PAWN && to_r == 0) || (piece == B_PAWN && to_r == 7);
}

int has_legal_moves(int board[8][8], GameStateTracker *tr, int player) {
    for (int fr = 0; fr < 8; fr++)
        for (int fc = 0; fc < 8; fc++)
            if (board[fr][fc] * player > 0)
                for (int tr_row = 0; tr_row < 8; tr_row++)
                    for (int tc = 0; tc < 8; tc++)
                        if (is_legal_move(board, tr, fr, fc, tr_row, tc, player)) return 1;
    return 0;
}

int is_insufficient_material(int board[8][8]) {
    int minors = 0, knights = 0, bishops_on[2] = {0, 0};
    for (int r = 0; r < 8; r++) {
        for (int c = 0; c < 8; c++) {
            int p = abs(board[r][c]);
            if (p == 0 || p == 6) continue;
            if (p == 1 || p == 4 || p == 5) return 0;
            minors++;
            if (p == 2) knights++;
            else        bishops_on[(r + c) % 2]++;
        }
    }
    if (minors <= 1) return 1;   
    if (knights == 0 && (bishops_on[0] == 0 || bishops_on[1] == 0)) return 1;
    return 0;
}


int evaluate_game_state(int board[8][8], GameStateTracker *tr, int current_player) {
    if (is_insufficient_material(board)) return GAME_DRAW_INSUFFICIENT; 
    int in_check = is_in_check(board, current_player);
    int can_move = has_legal_moves(board, tr, current_player);

    if (!can_move) {
        if (in_check) {
            return (current_player == 1) ? GAME_BLACK_WIN : GAME_WHITE_WIN;
        } else {
            return GAME_DRAW_STALEMATE;
        }
    }
    return GAME_CONTINUE;
}

void print_board(int board[8][8]) {
    printf("\n     0  1  2  3  4  5  6  7 (col)\n");
    printf("  -------------------------\n");
    for (int i = 0; i < 8; i++) {
        printf("%d |", i);
        for (int j = 0; j < 8; j++) {
            printf("%3d", board[i][j]);
        }
        printf("\n");
    }
    printf("(row)\n\n");
}

/* ---- draws that depend on history: threefold repetition, fifty-move rule ---- */

/* Two positions are "the same" when pieces, side to move, castling rights and
 * en-passant possibility are equal. Everything is an int, so memcmp() is safe. */
typedef struct {
    int cell[64];
    int side;
    int castle[6];
    int ep;               /* 0, or column+1 when a pawn of the side to move can really capture en passant */
} PosKey;

static void make_key(PosKey *k, int board[8][8], GameStateTracker *tr, int side)
{
    memset(k, 0, sizeof(*k));
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 8; c++)
            k->cell[r * 8 + c] = board[r][c];
    k->side = side;
    k->castle[0] = tr->w_king_moved;   k->castle[1] = tr->w_rook_k_moved; k->castle[2] = tr->w_rook_q_moved;
    k->castle[3] = tr->b_king_moved;   k->castle[4] = tr->b_rook_k_moved; k->castle[5] = tr->b_rook_q_moved;

    if (tr->en_passant_col >= 0) {
        int dir = (side == 1) ? -1 : 1;                 /* direction the side to move's pawns travel */
        int er = tr->en_passant_row, ec = tr->en_passant_col;
        for (int dc = -1; dc <= 1; dc += 2) {
            int fr = er - dir, fc = ec + dc;
            if (fr < 0 || fr > 7 || fc < 0 || fc > 7) continue;
            if (board[fr][fc] == side * W_PAWN && is_legal_move(board, tr, fr, fc, er, ec, side)) {
                k->ep = ec + 1;
                break;
            }
        }
    }
}

int check_history_draw(int moves[][5], int n)
{
    static PosKey keys[1100];
    if (n > 1000) n = 1000;

    int board[8][8];
    GameStateTracker tr;
    init_game(board, &tr);

    int side = 1, half = 0;
    make_key(&keys[0], board, &tr, side);
    for (int i = 0; i < n; i++) {
        int piece  = board[moves[i][0]][moves[i][1]];
        int target = board[moves[i][2]][moves[i][3]];
        if (abs(piece) == W_PAWN || target != EMPTY) half = 0;   /* irreversible move */
        else                                         half++;
        apply_move(board, &tr, moves[i][0], moves[i][1], moves[i][2], moves[i][3], moves[i][4]);
        side = -side;
        make_key(&keys[i + 1], board, &tr, side);
    }

    int seen = 0;
    for (int j = 0; j <= n; j++)
        if (memcmp(&keys[j], &keys[n], sizeof(PosKey)) == 0) seen++;

    if (seen >= 3)   return GAME_DRAW_REPETITION;
    if (half >= 100) return GAME_DRAW_FIFTY;
    return GAME_CONTINUE;
}
