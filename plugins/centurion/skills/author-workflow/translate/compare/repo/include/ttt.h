/* Tic-tac-toe: the board and the rules. README.md is the specification. */
#ifndef TTT_H
#define TTT_H

#include <stdbool.h>
#include <stddef.h>

#define TTT_CELLS 9
#define TTT_EMPTY ' '
/* The rendered board: five lines of twelve characters, and the NUL. */
#define TTT_RENDER_SIZE 61

typedef struct {
    char cells[TTT_CELLS]; /* position 1 is cells[0]; 'X', 'O' or TTT_EMPTY */
} ttt_board;

typedef enum {
    TTT_OK = 0,
    TTT_OUT_OF_RANGE,
    TTT_TAKEN,
    TTT_BAD_MARK,
    TTT_GAME_OVER
} ttt_result;

void ttt_init(ttt_board *board);
ttt_result ttt_move(ttt_board *board, int position, char mark);
char ttt_winner(const ttt_board *board);
bool ttt_full(const ttt_board *board);
size_t ttt_render(const ttt_board *board, char *out, size_t size);
int ttt_computer_move(const ttt_board *board, char mark);

#endif
