#include "evaluate.h"

#include "endgame.h"
#include "nnue.h"
#include "position.h"
#include "stats.h"

int evaluate::evaluate(const Position &pos)
{
    ++stats::current().evalCalls;

    int value = 0;
    if (endgame::evaluate(pos, value))
        return value;

    value = nnue::evaluate(pos);
    const Color strong = value >= 0 ? pos.sideToMove : static_cast<Color>(pos.sideToMove ^ 1);
    const int factor = endgame::scale(pos, strong);
    return factor == endgame::SCALE_NORMAL ? value : value * factor / endgame::SCALE_NORMAL;
}
