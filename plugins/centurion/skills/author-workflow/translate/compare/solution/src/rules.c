#include "ttt.h"

static const int lines[8][3] = {{0, 1, 2}, {3, 4, 5}, {6, 7, 8}, {0, 3, 6}, {1, 4, 7}, {2, 5, 8}, {0, 4, 8}, {2, 4, 6}};

char ttt_winner(const ttt_board *board) {
    for (int i = 0; i < 8; i++) {
        char a = board->cells[lines[i][0]];
        if ((a == 'X' || a == 'O') && a == board->cells[lines[i][1]] && a == board->cells[lines[i][2]]) {
            return a;
        }
    }
    return TTT_EMPTY;
}

bool ttt_full(const ttt_board *board) {
    for (int i = 0; i < TTT_CELLS; i++) {
        if (board->cells[i] == TTT_EMPTY) {
            return false;
        }
    }
    return true;
}
