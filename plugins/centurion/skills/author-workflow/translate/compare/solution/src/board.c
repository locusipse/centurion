#include "ttt.h"

void ttt_init(ttt_board *board) {
    for (int i = 0; i < TTT_CELLS; i++) {
        board->cells[i] = TTT_EMPTY;
    }
}

ttt_result ttt_move(ttt_board *board, int position, char mark) {
    if (mark != 'X' && mark != 'O') {
        return TTT_BAD_MARK;
    }
    if (position < 1 || position > TTT_CELLS) {
        return TTT_OUT_OF_RANGE;
    }
    if (ttt_winner(board) != TTT_EMPTY) {
        return TTT_GAME_OVER;
    }
    if (board->cells[position - 1] != TTT_EMPTY) {
        return TTT_TAKEN;
    }
    board->cells[position - 1] = mark;
    return TTT_OK;
}
