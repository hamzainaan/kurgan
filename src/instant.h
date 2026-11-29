#pragma once

#include "movegen.h"
#include "position.h"

namespace instant
{
    enum class Kind
    {
        NONE,
        FORCED,
        RECAPTURE,
        EVASION,
        WINNING,
        MATE
    };

    void setEnabled(bool enabled);
    bool enabled();

    void classify(const Position &root, Move previousMove, PieceType previousVictim, bool restricted);
    Kind kindOf(Move m);
    const char *name(Kind kind);
}
