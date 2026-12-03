#include "logic/list_wrap.h"

int32_t wrap_index(int32_t i, int32_t n)
{
    int32_t r = i % n;   // C's % keeps the sign of i, so -1 % 5 == -1: add n once to make it 4
    return r < 0 ? r + n : r;
}

int32_t wrap_column_y(int32_t pos, int32_t n, int32_t page)
{
    return page + wrap_index(pos, n * page);   // skip the copy at the top (column page 0)
}

int32_t wrap_twin_y(int32_t y, int32_t n, int32_t page)
{
    if (y < page) {
        return y + n * page;   // in the copy of page n-1 at the top: same view n pages down
    }
    if (y > n * page) {
        return y - n * page;   // in the copy of page 0 at the bottom: same view n pages up
    }
    return y;
}

int32_t wrap_pos_of(int32_t y, int32_t n, int32_t page)
{
    return wrap_index(y - page, n * page);
}

int32_t wrap_row_at(int32_t y, int32_t n, int32_t page)
{
    return wrap_index((wrap_pos_of(y, n, page) + page / 2) / page, n);   // + half a page: round to the nearest
}
