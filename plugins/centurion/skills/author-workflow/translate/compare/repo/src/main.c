/* The terminal game: two players, or one against the computer with --computer. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ttt.h"

static void show(const ttt_board *board) {
    char text[TTT_RENDER_SIZE];
    if (ttt_render(board, text, sizeof text) > 0) {
        fputs(text, stdout);
    }
}

/* Reads a move from stdin: 1 to 9, 0 for a line that is not a number, -1 at the end of input. */
static int read_move(char mark) {
    char line[64];
    printf("%c to move (1-9): ", mark);
    fflush(stdout);
    if (fgets(line, sizeof line, stdin) == NULL) {
        return -1;
    }
    char *end = NULL;
    long value = strtol(line, &end, 10);
    if (end == line || (*end != '\n' && *end != '\0')) {
        return 0;
    }
    return value >= 1 && value <= 9 ? (int)value : 0;
}

int main(int argc, char **argv) {
    int computer = argc > 1 && strcmp(argv[1], "--computer") == 0;
    ttt_board board;
    ttt_init(&board);
    char mark = 'X';
    for (;;) {
        show(&board);
        char winner = ttt_winner(&board);
        if (winner == 'X' || winner == 'O') {
            printf("%c wins\n", winner);
            return 0;
        }
        if (ttt_full(&board)) {
            puts("Draw");
            return 0;
        }
        int position;
        if (computer && mark == 'O') {
            position = ttt_computer_move(&board, mark);
            printf("O plays %d\n", position);
        } else {
            position = read_move(mark);
            if (position < 0) {
                return 1;
            }
        }
        ttt_result result = ttt_move(&board, position, mark);
        if (result == TTT_OUT_OF_RANGE) {
            puts("Invalid move: choose a number from 1 to 9");
            continue;
        }
        if (result == TTT_TAKEN) {
            puts("Invalid move: that cell is taken");
            continue;
        }
        if (result != TTT_OK) {
            puts("Invalid move");
            return 1;
        }
        mark = mark == 'X' ? 'O' : 'X';
    }
}
