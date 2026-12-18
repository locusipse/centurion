# tic-tac-toe

A fixture repository: tic-tac-toe for the terminal, in C. The functions in
`src/` are stubs, so `make test` fails until they are written to this
specification.

## Build and test

`cc` and the 2011 C standard (`-std=c11`), with no dependency and no network:

```sh
make test   # builds build/test_ttt and runs it; exits 0 when every check passes
make ttt    # builds the game, build/ttt
```

Every file builds with `-std=c11 -Wall -Wextra -Werror -pedantic`. Do not change
`tests/`, `include/ttt.h` or the `Makefile`.

## The game

Two players, `X` and `O`, take turns; `X` moves first. A move is a number from
1 to 9, the cells in reading order:

```
 1 | 2 | 3
---+---+---
 4 | 5 | 6
---+---+---
 7 | 8 | 9
```

A player who fills a row, a column or a diagonal wins. A full board with no
winner is a draw. An invalid move (not a number from 1 to 9, or a taken cell)
is refused with a message, and the same player moves again.

`build/ttt` is a game for two players. `build/ttt --computer` is a game
against the computer, which plays `O`. The board is printed before every move,
and the game ends with `X wins`, `O wins` or `Draw`.

## The functions

`include/ttt.h` declares them; each source file in `src/` holds some of them.

| Function | File | What it does |
|---|---|---|
| `ttt_init(board)` | `src/board.c` | Sets every cell to `TTT_EMPTY` (a space). |
| `ttt_move(board, position, mark)` | `src/board.c` | Puts `mark` at `position` (1 to 9). Checks in this order and returns the first that applies: `TTT_BAD_MARK` when `mark` is neither `'X'` nor `'O'`; `TTT_OUT_OF_RANGE` when `position` is not 1 to 9; `TTT_GAME_OVER` when the board already has a winner; `TTT_TAKEN` when the cell is not empty. Otherwise it places the mark and returns `TTT_OK`. A refused move leaves the board unchanged. |
| `ttt_winner(board)` | `src/rules.c` | `'X'` or `'O'` when that mark fills a row, a column or a diagonal, else `TTT_EMPTY`. |
| `ttt_full(board)` | `src/rules.c` | `true` when no cell is empty. |
| `ttt_render(board, out, size)` | `src/render.c` | Writes the board as five lines of ASCII, each ending with `\n`, with a mark where there is one and the cell's number where there is none (see below). Returns the number of characters written, 60, not counting the terminating NUL. When `size` is less than `TTT_RENDER_SIZE` (61) it writes an empty string if `size` is at least 1, and returns 0. |
| `ttt_computer_move(board, mark)` | `src/computer.c` | The position the computer plays for `mark`, or 0 when the board has a winner, is full, or `mark` is neither `'X'` nor `'O'`. The first rule that gives a position decides, and within a rule the lowest position wins: a move that wins at once; a move that blocks the other mark from winning at once; the centre, 5; a free corner, in the order 1, 3, 7, 9; a free side, in the order 2, 4, 6, 8. It does not change the board. |

`ttt_render` of a board with `X` at 1 and 5 and `O` at 2:

```
 X | O | 3 
---+---+---
 4 | X | 6 
---+---+---
 7 | 8 | 9 
```

Each cell line is a space, the cell, a space, a bar, and so on, ending with a
space before the newline: ` X | O | 3 \n`. The separator line is
`---+---+---\n`.
