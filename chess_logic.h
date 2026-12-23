#ifndef CHESS_LOGIC_H
#define CHESS_LOGIC_H

// chess definitions (Positive: White, Negative: Black, 0: Empty)
typedef enum {
    EMPTY = 0,
    W_PAWN = 1, W_KNIGHT = 2, W_BISHOP = 3, W_ROOK = 4, W_QUEEN = 5, W_KING = 6,
    B_PAWN = -1, B_KNIGHT = -2, B_BISHOP = -3, B_ROOK = -4, B_QUEEN = -5, B_KING = -6
} Piece;

// Game state 
typedef enum {
    GAME_CONTINUE = 0,
    GAME_WHITE_WIN = 1,
    GAME_BLACK_WIN = 2,
    GAME_DRAW_STALEMATE = 3,
    GAME_DRAW_INSUFFICIENT = 4,
    GAME_DRAW_REPETITION = 5,   // same position 3 times (see check_history_draw)
    GAME_DRAW_FIFTY = 6         // 50 moves (100 half-moves) without a pawn move or capture
} GameState;

// Move history structure for En Passant and Castling rights
typedef struct {
    int w_king_moved;
    int w_rook_k_moved; // King-side rook (col 7)
    int w_rook_q_moved; // Queen-side rook (col 0)
    int b_king_moved;
    int b_rook_k_moved;
    int b_rook_q_moved;
    int en_passant_col; // Column of pawn eligible for en passant (-1 if none)
    int en_passant_row; // Target row where opponent pawn jumped over (-1 if none)
} GameStateTracker;

// ---- Basic API ----
void init_game(int board[8][8], GameStateTracker *tracker);
void print_board(int board[8][8]);

int  is_in_check(int board[8][8], int player);

// Only checks whether the piece can move that way (does NOT check own-king safety)
int  is_valid_move(int board[8][8], GameStateTracker *tracker,
                   int from_r, int from_c, int to_r, int to_c, int current_player);

// Full legality: piece rule + own king not left in check.  <-- server should use this one
int  is_legal_move(int board[8][8], GameStateTracker *tracker,
                   int from_r, int from_c, int to_r, int to_c, int current_player);

// 1 if this move is a pawn reaching the last rank (caller must then ask for promote_choice)
int  is_promotion_move(int board[8][8], int from_r, int from_c, int to_r);

void apply_move(int board[8][8], GameStateTracker *tracker,
                int from_r, int from_c, int to_r, int to_c, int promote_choice);

int  has_legal_moves(int board[8][8], GameStateTracker *tracker, int player);
int  evaluate_game_state(int board[8][8], GameStateTracker *tracker, int current_player);
int  is_insufficient_material(int board[8][8]);

// Draws that depend on the whole game, not just the current board.
// moves[i] = {from_r, from_c, to_r, to_c, promote}; the game is replayed from the initial position.
// Returns GAME_DRAW_REPETITION, GAME_DRAW_FIFTY or GAME_CONTINUE for the position after move n-1.
// (Check evaluate_game_state() first: checkmate on the 100th half-move still wins.)
int  check_history_draw(int moves[][5], int n);

#endif
