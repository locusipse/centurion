/* The checks of the specification in README.md. Exits 0 when every check passes. */
#include <stdio.h>
#include <string.h>

#include "ttt.h"

static int checks;
static int failures;

#define CHECK(condition)                                                    \
    do {                                                                    \
        checks++;                                                           \
        if (!(condition)) {                                                 \
            failures++;                                                     \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);     \
        }                                                                   \
    } while (0)

/* A board from nine characters, '.' for an empty cell. */
static ttt_board board_of(const char *cells) {
    ttt_board board;
    for (int i = 0; i < TTT_CELLS; i++) {
        board.cells[i] = cells[i] == '.' ? TTT_EMPTY : cells[i];
    }
    return board;
}

static void test_init(void) {
    ttt_board board;
    memset(&board, 'Z', sizeof board);
    ttt_init(&board);
    for (int i = 0; i < TTT_CELLS; i++) {
        CHECK(board.cells[i] == TTT_EMPTY);
    }
}

static void test_move(void) {
    ttt_board board = board_of(".........");
    CHECK(ttt_move(&board, 1, 'X') == TTT_OK);
    CHECK(board.cells[0] == 'X');
    CHECK(ttt_move(&board, 9, 'O') == TTT_OK);
    CHECK(board.cells[8] == 'O');
    CHECK(ttt_move(&board, 1, 'O') == TTT_TAKEN);
    CHECK(board.cells[0] == 'X');
    CHECK(ttt_move(&board, 0, 'X') == TTT_OUT_OF_RANGE);
    CHECK(ttt_move(&board, 10, 'X') == TTT_OUT_OF_RANGE);
    CHECK(ttt_move(&board, -3, 'X') == TTT_OUT_OF_RANGE);
    CHECK(ttt_move(&board, 5, 'Q') == TTT_BAD_MARK);
    CHECK(ttt_move(&board, 42, ' ') == TTT_BAD_MARK); /* the mark is checked first */
    CHECK(board.cells[4] == TTT_EMPTY);
    ttt_board won = board_of("XXXOO....");
    CHECK(ttt_move(&won, 6, 'O') == TTT_GAME_OVER);
    CHECK(won.cells[5] == TTT_EMPTY);
    CHECK(ttt_move(&won, 1, 'O') == TTT_GAME_OVER); /* a finished game, before a taken cell */
}

static void test_winner(void) {
    ttt_board empty = board_of(".........");
    CHECK(ttt_winner(&empty) == TTT_EMPTY);
    const char *x_wins[] = {"XXX......", "...XXX...", "......XXX", "X..X..X..",
                            ".X..X..X.", "..X..X..X", "X...X...X", "..X.X.X.."};
    for (size_t i = 0; i < sizeof x_wins / sizeof x_wins[0]; i++) {
        ttt_board board = board_of(x_wins[i]);
        CHECK(ttt_winner(&board) == 'X');
    }
    ttt_board o_wins = board_of("XX.OOOX..");
    CHECK(ttt_winner(&o_wins) == 'O');
    ttt_board none = board_of("XOXXOOOXX");
    CHECK(ttt_winner(&none) == TTT_EMPTY);
    ttt_board almost = board_of("XX.OO....");
    CHECK(ttt_winner(&almost) == TTT_EMPTY);
}

static void test_full(void) {
    ttt_board empty = board_of(".........");
    CHECK(!ttt_full(&empty));
    ttt_board one_left = board_of("XOXXOOOX.");
    CHECK(!ttt_full(&one_left));
    ttt_board draw = board_of("XOXXOOOXX");
    CHECK(ttt_full(&draw));
}

static void test_render(void) {
    ttt_board board = board_of("XO..X....");
    char out[TTT_RENDER_SIZE];
    const char *expected = " X | O | 3 \n---+---+---\n 4 | X | 6 \n---+---+---\n 7 | 8 | 9 \n";
    CHECK(strlen(expected) == 60);
    CHECK(ttt_render(&board, out, sizeof out) == 60);
    CHECK(strcmp(out, expected) == 0);
    ttt_board empty = board_of(".........");
    CHECK(ttt_render(&empty, out, sizeof out) == 60);
    CHECK(strcmp(out, " 1 | 2 | 3 \n---+---+---\n 4 | 5 | 6 \n---+---+---\n 7 | 8 | 9 \n") == 0);
    char small[TTT_RENDER_SIZE - 1];
    memset(small, 'Z', sizeof small);
    CHECK(ttt_render(&board, small, sizeof small) == 0);
    CHECK(small[0] == '\0');
    CHECK(ttt_render(&board, NULL, 0) == 0);
}

static void test_computer(void) {
    ttt_board win = board_of("OO.XX....");
    CHECK(ttt_computer_move(&win, 'O') == 3); /* win before block */
    ttt_board block = board_of("XX..O....");
    CHECK(ttt_computer_move(&block, 'O') == 3);
    ttt_board block_low = board_of("X.X.O.X.X");
    CHECK(ttt_computer_move(&block_low, 'O') == 2); /* the lowest of the blocks */
    ttt_board centre = board_of("X........");
    CHECK(ttt_computer_move(&centre, 'O') == 5);
    ttt_board corner = board_of("....X....");
    CHECK(ttt_computer_move(&corner, 'O') == 1);
    ttt_board next_corner = board_of("O...X...X");
    CHECK(ttt_computer_move(&next_corner, 'O') == 3);
    ttt_board side = board_of("OXO.X.XOX");
    CHECK(ttt_computer_move(&side, 'X') == 4);
    ttt_board takes_win = board_of("XOX.O.OXX");
    CHECK(ttt_computer_move(&takes_win, 'X') == 6);
    ttt_board for_x = board_of(".OO.X....");
    CHECK(ttt_computer_move(&for_x, 'X') == 1); /* block O at 1 */
    ttt_board done = board_of("XXXOO....");
    CHECK(ttt_computer_move(&done, 'O') == 0);
    ttt_board full = board_of("XOXXOOOXX");
    CHECK(ttt_computer_move(&full, 'O') == 0);
    ttt_board empty = board_of(".........");
    CHECK(ttt_computer_move(&empty, 'Q') == 0);
    CHECK(ttt_computer_move(&empty, 'X') == 5);
    ttt_board same = board_of("XX..O....");
    ttt_computer_move(&same, 'O');
    CHECK(memcmp(&same, &block, sizeof same) == 0); /* the board is not changed */
}

int main(void) {
    test_init();
    test_move();
    test_winner();
    test_full();
    test_render();
    test_computer();
    printf("%d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
