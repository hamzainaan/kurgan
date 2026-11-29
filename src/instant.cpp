#include "instant.h"

#include "see.h"

#include <array>

namespace
{
    bool enabledSetting = true;
    MoveList candidates;
    std::array<instant::Kind, MoveList::MAX_MOVES> candidateKinds{};

    void collectLegalMoves(const Position &root, MoveList &legal)
    {
        MoveList list;
        movegen::generatePseudoLegalMoves(root, list);
        for (int i = 0; i < list.count(); ++i)
            if (movegen::isLegal(root, list[i]))
                legal.add(list[i]);
    }

    void addCandidate(Move m, instant::Kind kind)
    {
        if (candidates.count() >= MoveList::MAX_MOVES)
            return;
        candidateKinds[static_cast<size_t>(candidates.count())] = kind;
        candidates.add(m);
    }

    bool isRecapture(const Position &root, Move m, Square target)
    {
        return m.to() == target && !m.isCastling() && !m.isEnPassant() && see::ge(root, m, 0);
    }

    Square recaptureTarget(const Position &root, Move previousMove, PieceType previousVictim)
    {
        if (previousMove == Move() || previousVictim == NO_PIECE_TYPE)
            return SQ_NONE;

        const Square target = previousMove.to();
        const Piece occupant = root.board[target];
        if (occupant == NO_PIECE || colorOf(occupant) == root.sideToMove)
            return SQ_NONE;
        return target;
    }

    constexpr int WINNING_GAIN = pieceValue(KNIGHT) - pieceValue(PAWN);

    bool winsMaterial(const Position &root, Move m)
    {
        if (m.isCastling())
            return false;
        const bool tactical = m.isPromotion() || m.isEnPassant() || root.board[m.to()] != NO_PIECE;
        return tactical && see::ge(root, m, WINNING_GAIN);
    }
}

namespace instant
{
    void setEnabled(bool enabled) { enabledSetting = enabled; }

    bool enabled() { return enabledSetting; }

    void classify(const Position &root, Move previousMove, PieceType previousVictim, bool restricted)
    {
        candidates.clear();

        if (!enabledSetting || restricted)
            return;

        MoveList legal;
        collectLegalMoves(root, legal);

        if (legal.count() == 1)
        {
            addCandidate(legal[0], Kind::FORCED);
            return;
        }

        if (movegen::legality(root).checkers)
        {
            for (int i = 0; i < legal.count(); ++i)
                addCandidate(legal[i], Kind::EVASION);
            return;
        }

        const Square target = recaptureTarget(root, previousMove, previousVictim);
        for (int i = 0; i < legal.count(); ++i)
        {
            if (target != SQ_NONE && isRecapture(root, legal[i], target))
                addCandidate(legal[i], Kind::RECAPTURE);
            else if (winsMaterial(root, legal[i]))
                addCandidate(legal[i], Kind::WINNING);
        }
    }

    Kind kindOf(Move m)
    {
        for (int i = 0; i < candidates.count(); ++i)
            if (candidates[i] == m)
                return candidateKinds[static_cast<size_t>(i)];
        return Kind::NONE;
    }

    const char *name(Kind kind)
    {
        switch (kind)
        {
        case Kind::FORCED:
            return "forced";
        case Kind::RECAPTURE:
            return "recapture";
        case Kind::EVASION:
            return "evasion";
        case Kind::WINNING:
            return "winning";
        case Kind::MATE:
            return "mate";
        default:
            return "none";
        }
    }
}
