#include "ttt.h"

/* The lowest position where `mark` wins at once, or 0. */
static int winning_move(const ttt_board *board, char mark) {
    for (int i = 0; i < TTT_CELLS; i++) {
        if (board->cells[i] == TTT_EMPTY) {
            ttt_board next = *board;
            next.cells[i] = mark;
            if (ttt_winner(&next) == mark) {
                return i + 1;
            }
        }
    }
    return 0;
}

int ttt_computer_move(const ttt_board *board, char mark) {
    if ((mark != 'X' && mark != 'O') || ttt_winner(board) != TTT_EMPTY || ttt_full(board)) {
        return 0;
    }
    int position = winning_move(board, mark);
    if (position == 0) {
        position = winning_move(board, mark == 'X' ? 'O' : 'X');
    }
    if (position != 0) {
        return position;
    }
    static const int order[] = {5, 1, 3, 7, 9, 2, 4, 6, 8};
    for (int i = 0; i < TTT_CELLS; i++) {
        if (board->cells[order[i] - 1] == TTT_EMPTY) {
            return order[i];
        }
    }
    return 0;
}
