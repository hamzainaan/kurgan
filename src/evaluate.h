#pragma once

class Position;

namespace evaluate
{
    // Evaluates the position in centipawns from the side to move, using the
    // endgame knowledge where it applies and the network otherwise.
    int evaluate(const Position &pos);
}
