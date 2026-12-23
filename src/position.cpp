#include "position.h"
#include "movegen.h"
#include "tt.h"

#include <algorithm>
#include <iostream>
#include <sstream>

namespace
{
    Piece charToPiece(char c)
    {
        switch (c)
        {
        case 'P':
            return W_PAWN;
        case 'N':
            return W_KNIGHT;
        case 'B':
            return W_BISHOP;
        case 'R':
            return W_ROOK;
        case 'Q':
            return W_QUEEN;
        case 'K':
            return W_KING;
        case 'p':
            return B_PAWN;
        case 'n':
            return B_KNIGHT;
        case 'b':
            return B_BISHOP;
        case 'r':
            return B_ROOK;
        case 'q':
            return B_QUEEN;
        case 'k':
            return B_KING;
        default:
            return NO_PIECE;
        }
    }

    char pieceToChar(Piece p)
    {
        static constexpr char chars[PIECE_NB] = {' ', 'P', 'N', 'B', 'R', 'Q', 'K', ' ',
                                                 ' ', 'p', 'n', 'b', 'r', 'q', 'k', ' '};
        return (p >= NO_PIECE && p < PIECE_NB) ? chars[p] : ' ';
    }
}

namespace
{
    uint64_t rngState = 0x9E3779B97F4A7C15ULL;

    uint64_t rand64() { return splitMix64(rngState); }

    std::array<std::array<uint64_t, SQUARE_NB>, PIECE_NB> pieceKeys{};
    uint64_t sideKey = 0;
    std::array<uint64_t, 16> castlingKeys{};
    std::array<uint64_t, FILE_NB> enPassantKeys{};
    bool zobristReady = false;

    // Builds the Zobrist keys once from a fixed seed
    void initZobrist()
    {
        if (zobristReady)
            return;
        for (int p = 0; p < PIECE_NB; ++p)
            for (int s = 0; s < SQUARE_NB; ++s)
                pieceKeys[p][s] = rand64();
        sideKey = rand64();
        for (auto &k : castlingKeys)
            k = rand64();
        for (auto &k : enPassantKeys)
            k = rand64();
        zobristReady = true;
    }

    // Only the file of the en passant square enters the key
    uint64_t epKey(Square s) { return s == SQ_NONE ? 0 : enPassantKeys[s & 7]; }

    Bitboard backRankOf(Color c) { return 0xFFULL << (8 * static_cast<int>(c == WHITE ? RANK_1 : RANK_8)); }

    // Returns the square in coordinate notation
    std::string squareName(Square s)
    {
        return {static_cast<char>('a' + fileOf(s)), static_cast<char>('1' + rankOf(s))};
    }
}

Position::Position() { setFen(START_FEN); }

void Position::clear()
{
    byColor.fill(0);
    byType.fill(0);
    byPiece.fill(0);
    board.fill(NO_PIECE);
    sideToMove = WHITE;
    castlingRights = 0;
    enPassantSquare = SQ_NONE;
    halfmoveClock = 0;
    fullmoveNumber = 1;
    zobristKey = 0;
    pawnKey = 0;
    nonPawnKey.fill(0);
    undoCount = 0;
    historyCount = 0;
    historyStart = 0;

    castlingRookSquare[WHITE][KING_SIDE] = SQ_H1;
    castlingRookSquare[WHITE][QUEEN_SIDE] = SQ_A1;
    castlingRookSquare[BLACK][KING_SIDE] = SQ_H8;
    castlingRookSquare[BLACK][QUEEN_SIDE] = SQ_A8;
}

Square Position::kingSquare(Color c) const
{
    const Bitboard k = byColor[c] & byType[KING];
    return k ? lsb(k) : SQ_NONE;
}

std::string Position::castlingString() const
{
    if (castlingRights == 0)
        return "-";

    std::string out;
    const auto append = [&](Color c, CastlingSide s)
    {
        if (!(castlingRights & castlingRight(c, s)))
            return;

        const Square sq = castlingRookSquare[c][s];
        const Square ksq = kingSquare(c);
        const bool queenSide = ksq != SQ_NONE ? sq < ksq : s == QUEEN_SIDE;

        Bitboard others = byColor[c] & byType[ROOK] & backRankOf(c) & ~(1ULL << sq);
        bool outermost = true;
        for (; others; others &= others - 1)
        {
            const Square other = lsb(others);
            if ((fileOf(other) < fileOf(sq)) == queenSide)
            {
                outermost = false;
                break;
            }
        }

        char letter;
        if (!outermost)
            letter = static_cast<char>((c == WHITE ? 'A' : 'a') + fileOf(sq));
        else if (queenSide)
            letter = c == WHITE ? 'Q' : 'q';
        else
            letter = c == WHITE ? 'K' : 'k';

        out += letter;
    };

    append(WHITE, KING_SIDE);
    append(WHITE, QUEEN_SIDE);
    append(BLACK, KING_SIDE);
    append(BLACK, QUEEN_SIDE);

    return out.empty() ? "-" : out;
}

void Position::placeWithoutKeys(Piece piece, Square square)
{
    const Bitboard bit = 1ULL << square;
    board[square] = piece;
    byPiece[piece] |= bit;
    byColor[colorOf(piece)] |= bit;
    byType[typeOf(piece)] |= bit;
}

void Position::liftWithoutKeys(Square square)
{
    const Piece piece = board[square];
    if (piece == NO_PIECE)
        return;
    const Bitboard notBit = ~(1ULL << square);
    board[square] = NO_PIECE;
    byPiece[piece] &= notBit;
    byColor[colorOf(piece)] &= notBit;
    byType[typeOf(piece)] &= notBit;
}

// Places a piece and updates the bitboards and keys
void Position::putPiece(Piece piece, Square square)
{
    placeWithoutKeys(piece, square);
    zobristKey ^= pieceKeys[piece][square];
    if (typeOf(piece) == PAWN)
        pawnKey ^= pieceKeys[piece][square];
    else
        nonPawnKey[colorOf(piece)] ^= pieceKeys[piece][square];
}

void Position::removePiece(Square square)
{
    const Piece piece = board[square];
    if (piece == NO_PIECE)
        return;
    liftWithoutKeys(square);
    zobristKey ^= pieceKeys[piece][square];
    if (typeOf(piece) == PAWN)
        pawnKey ^= pieceKeys[piece][square];
    else
        nonPawnKey[colorOf(piece)] ^= pieceKeys[piece][square];
}

bool Position::doMove(Move move, bool knownLegal)
{
    initZobrist();

    if (!knownLegal && !movegen::isPseudoLegal(*this, move))
        return false;

    const Color us = sideToMove;
    const Color them = static_cast<Color>(us ^ 1);
    const Square from = move.from();
    const Square to = move.to();
    const Piece piece = board[from];
    const PieceType pt = typeOf(piece);
    const bool castling = move.isCastling();

    // Verify castling here because callers may only generate pseudo-legal moves.
    // In Chess960 the king and rook can start on any back-rank file.
    if (castling && !knownLegal && !movegen::canCastle(*this, move))
        return false;

    UndoInfo &undo = undoStack[undoCount];
    undoCount = (undoCount + 1) & (MAX_UNDO - 1);
    undo.prevZobristKey = zobristKey;
    undo.prevPawnKey = pawnKey;
    undo.prevNonPawnKey = nonPawnKey;
    undo.movedPiece = piece;
    undo.capturedPiece = castling ? NO_PIECE : board[to];
    undo.prevCastlingRights = castlingRights;
    undo.prevEnPassantSquare = enPassantSquare;
    undo.prevHalfmoveClock = halfmoveClock;
    undo.prevHistoryCount = historyCount;
    undo.prevHistoryStart = historyStart;

    removePiece(from);

    if (castling)
    {
        removePiece(to);
        putPiece(makePiece(us, KING), castlingKingTo(move));
        putPiece(makePiece(us, ROOK), castlingRookTo(move));
    }
    else
    {
        if (move.isEnPassant())
        {
            const Square capSq = static_cast<Square>(to + (us == WHITE ? -8 : 8));
            undo.capturedPiece = board[capSq];
            removePiece(capSq);
        }
        else if (board[to] != NO_PIECE)
        {
            removePiece(to);
        }

        putPiece(move.isPromotion() ? makePiece(us, move.promoType()) : piece, to);
    }

    if (pt == KING)
    {
        castlingRights =
            static_cast<uint8_t>(castlingRights & ~(castlingRight(us, KING_SIDE) | castlingRight(us, QUEEN_SIDE)));
    }
    else if (pt == ROOK)
    {
        for (int s = 0; s < CASTLING_SIDE_NB; ++s)
        {
            const CastlingSide side = static_cast<CastlingSide>(s);
            if (from == castlingRookSquare[us][side])
                castlingRights = static_cast<uint8_t>(castlingRights & ~castlingRight(us, side));
        }
    }

    if (undo.capturedPiece != NO_PIECE && typeOf(undo.capturedPiece) == ROOK)
    {
        for (int s = 0; s < CASTLING_SIDE_NB; ++s)
        {
            const CastlingSide side = static_cast<CastlingSide>(s);
            if (to == castlingRookSquare[them][side])
                castlingRights = static_cast<uint8_t>(castlingRights & ~castlingRight(them, side));
        }
    }

    enPassantSquare = SQ_NONE;
    if (pt == PAWN && (from ^ to) == 16)
    {
        const Square passed = static_cast<Square>((from + to) / 2);
        if (movegen::pawnAttacksFrom(us, passed) & byColor[them] & byType[PAWN])
            enPassantSquare = passed;
    }

    if (pt == PAWN || undo.capturedPiece != NO_PIECE)
        halfmoveClock = 0;
    else
        ++halfmoveClock;

    if (us == BLACK)
        ++fullmoveNumber;

    sideToMove = them;

    zobristKey ^= sideKey;
    zobristKey ^= castlingKeys[undo.prevCastlingRights] ^ castlingKeys[castlingRights];
    zobristKey ^= epKey(undo.prevEnPassantSquare) ^ epKey(enPassantSquare);

    tt::prefetch(zobristKey);

    // An irreversible move resets the repetition window.
    if (pt == PAWN || undo.capturedPiece != NO_PIECE)
        historyStart = historyCount;
    historyKeys[historyCount & (MAX_HISTORY - 1)] = zobristKey;
    ++historyCount;

    if (knownLegal)
        return true;

    Square ksq = castling ? castlingKingTo(move) : to;
    if (!castling && pt != KING)
    {
        const Bitboard k = byType[KING] & byColor[us];
        if (!k)
        {
            undoMove(move);
            return false;
        }
        ksq = lsb(k);
    }
    if (movegen::squareAttacked(*this, ksq, them))
    {
        undoMove(move);
        return false;
    }

    return true;
}

void Position::undoMove(Move move)
{
    // Recover the side that made the move.
    const Color us = static_cast<Color>(sideToMove ^ 1);
    const Square from = move.from();
    const Square to = move.to();
    undoCount = (undoCount - 1) & (MAX_UNDO - 1);
    UndoInfo &undo = undoStack[undoCount];

    zobristKey = undo.prevZobristKey;
    pawnKey = undo.prevPawnKey;
    nonPawnKey = undo.prevNonPawnKey;
    castlingRights = undo.prevCastlingRights;
    enPassantSquare = undo.prevEnPassantSquare;
    halfmoveClock = undo.prevHalfmoveClock;
    historyCount = undo.prevHistoryCount;
    historyStart = undo.prevHistoryStart;
    if (us == BLACK)
        --fullmoveNumber;
    sideToMove = us;

    if (move.isCastling())
    {
        // Remove the king and rook from their castling squares before restoring
        // them. In Chess960 they may have swapped or the king may not have moved.
        liftWithoutKeys(castlingKingTo(move));
        liftWithoutKeys(castlingRookTo(move));
        placeWithoutKeys(makePiece(us, KING), from);
        placeWithoutKeys(makePiece(us, ROOK), to);
        return;
    }

    liftWithoutKeys(to);
    if (move.isEnPassant())
    {
        if (undo.capturedPiece != NO_PIECE)
            placeWithoutKeys(undo.capturedPiece, static_cast<Square>(to + (us == WHITE ? -8 : 8)));
    }
    else if (undo.capturedPiece != NO_PIECE)
        placeWithoutKeys(undo.capturedPiece, to);

    placeWithoutKeys(undo.movedPiece, from);
}

uint64_t Position::keyAfter(Move move) const
{
    const Square from = move.from();
    const Square to = move.to();
    const Piece piece = board[from];
    uint64_t key = zobristKey ^ sideKey ^ pieceKeys[piece][from] ^ pieceKeys[piece][to] ^ epKey(enPassantSquare);
    if (board[to] != NO_PIECE)
        key ^= pieceKeys[board[to]][to];
    return key;
}

void Position::doNullMove()
{
    initZobrist();

    UndoInfo &undo = undoStack[undoCount];
    undoCount = (undoCount + 1) & (MAX_UNDO - 1);
    undo.prevEnPassantSquare = enPassantSquare;
    undo.prevHalfmoveClock = halfmoveClock;
    undo.prevHistoryCount = historyCount;
    undo.prevHistoryStart = historyStart;

    enPassantSquare = SQ_NONE;
    ++halfmoveClock;
    sideToMove = static_cast<Color>(sideToMove ^ 1);

    zobristKey ^= sideKey ^ epKey(undo.prevEnPassantSquare);
    tt::prefetch(zobristKey);

    historyStart = historyCount;
    historyKeys[historyCount & (MAX_HISTORY - 1)] = zobristKey;
    ++historyCount;
}

void Position::undoNullMove()
{
    undoCount = (undoCount - 1) & (MAX_UNDO - 1);
    UndoInfo &undo = undoStack[undoCount];

    sideToMove = static_cast<Color>(sideToMove ^ 1);
    enPassantSquare = undo.prevEnPassantSquare;
    halfmoveClock = undo.prevHalfmoveClock;
    historyCount = undo.prevHistoryCount;
    historyStart = undo.prevHistoryStart;

    zobristKey ^= sideKey ^ epKey(enPassantSquare);
}

bool Position::isRepetition(int ply) const
{
    const uint64_t key = zobristKey;
    const int rootCount = historyCount - ply;
    const int oldest = historyCount - MAX_HISTORY;
    const int from = oldest > historyStart ? oldest : historyStart;
    int gameMatches = 0;

    // The same side recurs every two plies, so start two entries back.
    for (int i = historyCount - 3; i >= from; i -= 2)
    {
        if (historyKeys[i & (MAX_HISTORY - 1)] != key)
            continue;
        // A second occurrence inside the search is a repetition.
        if (i >= rootCount)
            return true;
        // Two earlier matches make a threefold repetition.
        if (++gameMatches >= 2)
            return true;
    }

    return false;
}

bool Position::parseBoard(const std::string &boardStr)
{
    int rank = RANK_8;
    int file = FILE_A;
    for (char c : boardStr)
    {
        if (c == '/')
        {
            if (file != FILE_NB)
                return false;
            --rank;
            file = FILE_A;
        }
        else if (c >= '1' && c <= '8')
        {
            file += c - '0';
        }
        else
        {
            const Piece p = charToPiece(c);
            if (p == NO_PIECE || file >= FILE_NB || rank < RANK_1)
                return false;
            putPiece(p, makeSquare(static_cast<File>(file), static_cast<Rank>(rank)));
            ++file;
        }
        if (file > FILE_NB)
            return false;
    }
    return rank == RANK_1 && file == FILE_NB;
}

bool Position::parseCastling(const std::string &castlingStr)
{
    if (castlingStr == "-")
        return true;

    for (char c : castlingStr)
    {
        Color color;
        Square rookSq;

        switch (c)
        {
        case 'K':
        case 'Q':
        case 'k':
        case 'q':
        {
            color = (c == 'K' || c == 'Q') ? WHITE : BLACK;
            const bool queenSide = (c == 'Q' || c == 'q');
            const Rank homeRank = color == WHITE ? RANK_1 : RANK_8;
            const Bitboard rooks = byColor[color] & byType[ROOK] & backRankOf(color);
            const Square ksq = kingSquare(color);

            const Square outer = queenSide ? (rooks ? lsb(rooks) : SQ_NONE) : (rooks ? msb(rooks) : SQ_NONE);
            const bool usable = outer != SQ_NONE && (ksq == SQ_NONE || (queenSide ? outer < ksq : outer > ksq));
            rookSq = usable ? outer : makeSquare(queenSide ? FILE_A : FILE_H, homeRank);
            break;
        }
        case 'A':
        case 'B':
        case 'C':
        case 'D':
        case 'E':
        case 'F':
        case 'G':
        case 'H':
            color = WHITE;
            rookSq = makeSquare(static_cast<File>(c - 'A'), RANK_1);
            break;
        case 'a':
        case 'b':
        case 'c':
        case 'd':
        case 'e':
        case 'f':
        case 'g':
        case 'h':
            color = BLACK;
            rookSq = makeSquare(static_cast<File>(c - 'a'), RANK_8);
            break;
        default:
            return false;
        }

        const Square ksq = kingSquare(color);
        // A rook right of the king determines the side, not the letter itself.
        const CastlingSide side = (ksq != SQ_NONE && rookSq < ksq) ? QUEEN_SIDE : KING_SIDE;

        castlingRights |= castlingRight(color, side);
        castlingRookSquare[color][side] = rookSq;
    }
    return true;
}

bool Position::parseEnPassant(const std::string &epStr)
{
    if (epStr == "-")
    {
        enPassantSquare = SQ_NONE;
    }
    else
    {
        if (epStr.size() != 2)
            return false;
        const int f = epStr[0] - 'a';
        const int r = epStr[1] - '1';
        if (f < FILE_A || f >= FILE_NB || r < RANK_1 || r >= RANK_NB)
            return false;
        enPassantSquare = makeSquare(static_cast<File>(f), static_cast<Rank>(r));

        const Color them = static_cast<Color>(sideToMove ^ 1);
        const int victim = static_cast<int>(enPassantSquare) + (sideToMove == WHITE ? -8 : 8);

        const bool capturable =
            r == (sideToMove == WHITE ? RANK_6 : RANK_3)
            && (movegen::pawnAttacksFrom(them, enPassantSquare) & byColor[sideToMove] & byType[PAWN])
            && (byColor[them] & byType[PAWN] & (1ULL << victim));
        if (!capturable)
            enPassantSquare = SQ_NONE;
    }
    return true;
}

bool Position::parseClocks(const std::string &halfmoveStr, const std::string &fullmoveStr)
{
    try
    {
        halfmoveClock = std::stoi(halfmoveStr);
        fullmoveNumber = std::stoi(fullmoveStr);
    }
    catch (...)
    {
        return false;
    }
    if (halfmoveClock < 0 || fullmoveNumber < 1)
        return false;

    halfmoveClock = std::min(halfmoveClock, 1000000);
    fullmoveNumber = std::min(fullmoveNumber, 1000000);
    return true;
}

bool Position::setFen(const std::string &fen)
{
    std::istringstream ss(fen);
    std::string boardStr, sideStr, castlingStr, epStr, halfmoveStr, fullmoveStr;
    if (!(ss >> boardStr >> sideStr >> castlingStr >> epStr))
        return false;

    // The halfmove clock and fullmove number are optional in UCI.
    if (!(ss >> halfmoveStr))
        halfmoveStr = "0";
    if (!(ss >> fullmoveStr))
        fullmoveStr = "1";

    initZobrist();
    clear();

    if (!parseBoard(boardStr))
        return false;

    if (sideStr == "w")
        sideToMove = WHITE;
    else if (sideStr == "b")
        sideToMove = BLACK;
    else
        return false;

    // Accept both classical and Chess960 castling letters. Classical rights
    // name the side, while Shredder-FEN letters name the rook file.
    if (!parseCastling(castlingStr))
        return false;

    if (!parseEnPassant(epStr) || !parseClocks(halfmoveStr, fullmoveStr))
        return false;

    zobristKey ^= sideToMove == BLACK ? sideKey : 0;
    zobristKey ^= castlingKeys[castlingRights];
    zobristKey ^= epKey(enPassantSquare);

    // Repetition history starts with only this position.
    historyCount = 1;
    historyStart = 0;
    historyKeys[0] = zobristKey;

    return true;
}

std::string Position::fen() const
{
    std::string fen;

    for (int r = RANK_8; r >= RANK_1; --r)
    {
        int empty = 0;
        for (int f = FILE_A; f < FILE_NB; ++f)
        {
            const Piece p = board[makeSquare(static_cast<File>(f), static_cast<Rank>(r))];
            if (p == NO_PIECE)
                ++empty;
            else
            {
                if (empty)
                {
                    fen += static_cast<char>('0' + empty);
                    empty = 0;
                }
                fen += pieceToChar(p);
            }
        }
        if (empty)
            fen += static_cast<char>('0' + empty);
        if (r > RANK_1)
            fen += '/';
    }

    fen += sideToMove == WHITE ? " w " : " b ";
    fen += castlingString();

    if (enPassantSquare == SQ_NONE)
        fen += " - ";
    else
    {
        fen += ' ';
        fen += squareName(enPassantSquare);
        fen += ' ';
    }

    fen += std::to_string(halfmoveClock);
    fen += ' ';
    fen += std::to_string(fullmoveNumber);

    return fen;
}

void Position::printBoard() const
{
    std::cout << "\n  +---+---+---+---+---+---+---+---+\n";
    for (int r = RANK_8; r >= RANK_1; --r)
    {
        std::cout << (r + 1) << " |";
        for (int f = FILE_A; f < FILE_NB; ++f)
        {
            const Piece p = board[makeSquare(static_cast<File>(f), static_cast<Rank>(r))];
            std::cout << ' ' << pieceToChar(p) << " |";
        }
        std::cout << '\n';
        std::cout << "  +---+---+---+---+---+---+---+---+\n";
    }
    std::cout << "    a   b   c   d   e   f   g   h\n\n";

    std::cout << "Side to move: " << (sideToMove == WHITE ? "white" : "black") << '\n';
    std::cout << "Castling: " << castlingString() << '\n';

    if (enPassantSquare == SQ_NONE)
        std::cout << "En passant: -\n";
    else
        std::cout << "En passant: " << squareName(enPassantSquare) << '\n';

    std::cout << "Halfmove clock: " << halfmoveClock << '\n';
    std::cout << "Fullmove number: " << fullmoveNumber << '\n';
}
