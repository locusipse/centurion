#include "ttt.h"

size_t ttt_render(const ttt_board *board, char *out, size_t size) {
    if (size < TTT_RENDER_SIZE) {
        if (size > 0) {
            out[0] = '\0';
        }
        return 0;
    }
    size_t n = 0;
    for (int row = 0; row < 3; row++) {
        if (row > 0) {
            for (const char *s = "---+---+---\n"; *s; s++) {
                out[n++] = *s;
            }
        }
        for (int col = 0; col < 3; col++) {
            char cell = board->cells[row * 3 + col];
            out[n++] = ' ';
            out[n++] = cell == TTT_EMPTY ? (char)('1' + row * 3 + col) : cell;
            out[n++] = ' ';
            out[n++] = col < 2 ? '|' : '\n';
        }
    }
    out[n] = '\0';
    return n;
}
