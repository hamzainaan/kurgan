#include "progressive.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <iostream>
#include <sstream>
#include <string_view>

namespace
{
    using progressive::Claim;
    using progressive::Filter;
    using progressive::History;
    using progressive::Result;
    using progressive::State;

    constexpr std::string_view PIECE_LETTERS = "PNBRQK";
    constexpr Bitboard FILE_A_BB = 0x0101010101010101ULL;
    constexpr Bitboard RANK_1_BB = 0xFFULL;
    constexpr Bitboard DARK_SQUARES = 0xAA55AA55AA55AA55ULL;
    constexpr int QUIET_SERIES_MAX = 250;

    bool variantEnabled = false;
    bool tablesReady = false;

    std::array<std::array<std::array<uint64_t, SQUARE_NB>, 6>, COLOR_NB> pieceKeys;
    std::array<uint64_t, 16> castlingKeys;
    std::array<uint64_t, 256> enPassantKeys;
    std::array<uint8_t, SQUARE_NB> castlingMask;
    std::array<std::array<Bitboard, SQUARE_NB>, SQUARE_NB> betweenSquares;
    std::array<std::array<Bitboard, SQUARE_NB>, SQUARE_NB> lineSquares;

    constexpr Bitboard bit(Square s) { return 1ULL << s; }

    constexpr Color opposite(Color c) { return static_cast<Color>(c ^ 1); }

    constexpr Bitboard rankMask(int rank) { return RANK_1_BB << (8 * rank); }

    constexpr Rank relativeRank(Color c, int rank) { return static_cast<Rank>(c == WHITE ? rank : 7 - rank); }

    Bitboard attackersTo(const State &s, Square sq, Color by, Bitboard occ)
    {
        const Bitboard queens = s.byType[QUEEN];
        return s.byColor[by] & occ
               & ((movegen::pawnAttacksFrom(opposite(by), sq) & s.byType[PAWN])
                  | (movegen::attacks(KNIGHT, sq, occ) & s.byType[KNIGHT])
                  | (movegen::attacks(KING, sq, occ) & s.byType[KING])
                  | (movegen::attacks(BISHOP, sq, occ) & (s.byType[BISHOP] | queens))
                  | (movegen::attacks(ROOK, sq, occ) & (s.byType[ROOK] | queens)));
    }

    Bitboard blockersFor(const State &s, Square sq, Color attacker, Color owner, Bitboard occ)
    {
        const Bitboard queens = s.byType[QUEEN];
        Bitboard snipers = s.byColor[attacker]
                           & ((movegen::attacks(BISHOP, sq, 0) & (s.byType[BISHOP] | queens))
                              | (movegen::attacks(ROOK, sq, 0) & (s.byType[ROOK] | queens)));
        Bitboard blockers = 0;
        while (snipers)
        {
            const Bitboard between = betweenSquares[sq][popLsb(snipers)] & occ;
            if (between && !(between & (between - 1)))
                blockers |= between & s.byColor[owner];
        }
        return blockers;
    }

    void movePieceKey(State &s, Color c, PieceType pt, Square sq) { s.key ^= pieceKeys[c][pt][sq]; }

    void setEnPassant(State &s, uint8_t files)
    {
        s.key ^= enPassantKeys[s.enPassantFiles] ^ enPassantKeys[files];
        s.enPassantFiles = files;
    }

    void removePiece(State &s, Color c, PieceType pt, Square sq)
    {
        s.byColor[c] &= ~bit(sq);
        s.byType[pt] &= ~bit(sq);
        movePieceKey(s, c, pt, sq);
    }

    void placePiece(State &s, Color c, PieceType pt, Square sq)
    {
        s.byColor[c] |= bit(sq);
        s.byType[pt] |= bit(sq);
        movePieceKey(s, c, pt, sq);
    }

    void applyBoard(State &s, Move m)
    {
        const Color us = s.side;
        const Color them = opposite(us);
        const Square from = m.from();
        const Square to = m.to();

        if (m.isCastling())
        {
            removePiece(s, us, KING, from);
            removePiece(s, us, ROOK, to);
            placePiece(s, us, KING, castlingKingTo(m));
            placePiece(s, us, ROOK, castlingRookTo(m));
        }
        else
        {
            const PieceType pt = s.typeOn(from);
            if (s.byColor[them] & bit(to))
            {
                removePiece(s, them, s.typeOn(to), to);
                s.progress = true;
            }
            else if (m.isEnPassant())
            {
                removePiece(s, them, PAWN, static_cast<Square>(to + (us == WHITE ? -8 : 8)));
            }
            removePiece(s, us, pt, from);
            placePiece(s, us, m.isPromotion() ? m.promoType() : pt, to);
            if (pt == PAWN)
                s.progress = true;
        }

        const uint8_t rights = static_cast<uint8_t>(s.castlingRights & castlingMask[from] & castlingMask[to]);
        s.key ^= castlingKeys[s.castlingRights] ^ castlingKeys[rights];
        s.castlingRights = rights;
    }

    bool kingSafeAfter(const State &s, Move m)
    {
        State next = s;
        applyBoard(next, m);
        return !attackersTo(next, next.king(s.side), opposite(s.side), next.occupied());
    }

    bool givesCheckAfter(const State &s, Move m)
    {
        State next = s;
        applyBoard(next, m);
        return attackersTo(next, next.king(opposite(s.side)), s.side, next.occupied()) != 0;
    }

    template <typename Sink> bool visitMoves(const State &s, Filter filter, Sink &&sink)
    {
        const Color us = s.side;
        const Color them = opposite(us);
        const Bitboard occ = s.occupied();
        const Bitboard own = s.byColor[us];
        const Bitboard theirs = s.byColor[them];
        const Square ksq = s.king(us);
        const Square target = s.king(them);
        const bool last = s.remaining() == 1;
        const bool checksOnly = filter == Filter::CHECKS;

        const Bitboard discoverers = blockersFor(s, target, us, us, occ);
        const auto select = [&](Bitboard moves, Bitboard direct, Square from)
        {
            if (last && !checksOnly)
                return moves;
            const Bitboard checks = direct | (discoverers & bit(from) ? ~lineSquares[target][from] : 0);
            return checksOnly ? moves & checks : moves & ~checks;
        };
        const auto wanted = [&](Move m)
        {
            if (last && !checksOnly)
                return true;
            return givesCheckAfter(s, m) == checksOnly;
        };

        Bitboard kingMoves = select(movegen::attacks(KING, ksq, occ) & ~own, 0, ksq);
        while (kingMoves)
        {
            const Square to = popLsb(kingMoves);
            if (!attackersTo(s, to, them, (occ ^ bit(ksq)) & ~bit(to)) && sink(Move(ksq, to)))
                return true;
        }

        const Bitboard checkers = attackersTo(s, ksq, them, occ);
        if (checkers & (checkers - 1))
            return false;

        const Bitboard allowed = checkers ? betweenSquares[ksq][lsb(checkers)] | checkers : ~0ULL;
        const Bitboard pinned = blockersFor(s, ksq, them, us, occ);
        const auto legalTargets = [&](Square from)
        { return pinned & bit(from) ? allowed & lineSquares[ksq][from] : allowed; };

        const Bitboard bishopChecks = movegen::attacks(BISHOP, target, occ);
        const Bitboard rookChecks = movegen::attacks(ROOK, target, occ);
        const std::array<Bitboard, 5> checkSquares = {movegen::pawnAttacksFrom(them, target),
                                                      movegen::attacks(KNIGHT, target, occ), bishopChecks, rookChecks,
                                                      bishopChecks | rookChecks};

        for (int p = QUEEN; p >= KNIGHT; --p)
        {
            const PieceType pt = static_cast<PieceType>(p);
            Bitboard pieces = s.pieces(us, pt);
            while (pieces)
            {
                const Square from = popLsb(pieces);
                Bitboard moves =
                    select(movegen::attacks(pt, from, occ) & ~own & legalTargets(from), checkSquares[pt], from);
                while (moves)
                    if (sink(Move(from, popLsb(moves))))
                        return true;
            }
        }

        const int up = us == WHITE ? 8 : -8;
        const Bitboard promotionRank = rankMask(relativeRank(us, RANK_8));
        const Bitboard startRank = rankMask(relativeRank(us, RANK_2));
        Bitboard pawns = s.pieces(us, PAWN);
        while (pawns)
        {
            const Square from = popLsb(pawns);
            Bitboard moves = movegen::pawnAttacksFrom(us, from) & theirs;
            const Bitboard single = bit(static_cast<Square>(from + up)) & ~occ;
            moves |= single;
            if (single && (startRank & bit(from)))
                moves |= bit(static_cast<Square>(from + 2 * up)) & ~occ;
            moves &= legalTargets(from);

            Bitboard promotions = moves & promotionRank;
            moves = select(moves & ~promotionRank, checkSquares[PAWN], from);
            while (moves)
                if (sink(Move(from, popLsb(moves))))
                    return true;
            while (promotions)
            {
                const Square to = popLsb(promotions);
                for (uint16_t promo : {QUEEN_PROMO, KNIGHT_PROMO, ROOK_PROMO, BISHOP_PROMO})
                {
                    const Move m(from, to, static_cast<uint16_t>(PROMOTION | promo));
                    if (wanted(m) && sink(m))
                        return true;
                }
            }
        }

        if (s.played == 0)
        {
            for (unsigned files = s.enPassantFiles; files; files &= files - 1)
            {
                const Square to = makeSquare(static_cast<File>(std::countr_zero(files)), relativeRank(us, RANK_6));
                Bitboard capturers = movegen::pawnAttacksFrom(them, to) & s.pieces(us, PAWN);
                while (capturers)
                {
                    const Move m(popLsb(capturers), to, EN_PASSANT);
                    if (kingSafeAfter(s, m) && wanted(m) && sink(m))
                        return true;
                }
            }
        }

        if (!checkers && s.castlingRights)
        {
            const Rank home = relativeRank(us, RANK_1);
            for (CastlingSide side : {KING_SIDE, QUEEN_SIDE})
            {
                if (!(s.castlingRights & castlingRight(us, side)))
                    continue;
                const Square rook = makeSquare(side == KING_SIDE ? FILE_H : FILE_A, home);
                const Move m(ksq, rook, CASTLING);
                if (betweenSquares[ksq][rook] & occ)
                    continue;
                if (attackersTo(s, castlingRookTo(m), them, occ) || attackersTo(s, castlingKingTo(m), them, occ))
                    continue;
                if (wanted(m) && sink(m))
                    return true;
            }
        }
        return false;
    }

    std::string squareName(Square s)
    {
        return {static_cast<char>('a' + fileOf(s)), static_cast<char>('1' + rankOf(s))};
    }

    char pieceLetter(const State &s, Square sq)
    {
        if (!(s.occupied() & bit(sq)))
            return ' ';
        const char letter = PIECE_LETTERS[s.typeOn(sq)];
        return s.byColor[WHITE] & bit(sq) ? letter : static_cast<char>(letter + ('a' - 'A'));
    }

    uint8_t capturableFiles(const State &s, uint8_t files)
    {
        const Color us = s.side;
        const Color them = opposite(us);
        uint8_t kept = 0;
        for (unsigned rest = files; rest; rest &= rest - 1)
        {
            const File file = static_cast<File>(std::countr_zero(rest));
            const Square passed = makeSquare(file, relativeRank(us, RANK_6));
            const Square pawn = makeSquare(file, relativeRank(us, RANK_5));
            if ((s.pieces(them, PAWN) & bit(pawn)) && !(s.occupied() & bit(passed))
                && (movegen::pawnAttacksFrom(them, passed) & s.pieces(us, PAWN)))
                kept = static_cast<uint8_t>(kept | (1u << file));
        }
        return kept;
    }

    bool parseBoard(State &s, const std::string &text)
    {
        int rank = RANK_8;
        int file = FILE_A;
        for (char c : text)
        {
            if (c == '/')
            {
                if (file != FILE_NB || --rank < RANK_1)
                    return false;
                file = FILE_A;
            }
            else if (c >= '1' && c <= '8')
            {
                file += c - '0';
            }
            else
            {
                const bool black = c >= 'a';
                const size_t index = PIECE_LETTERS.find(black ? static_cast<char>(c - ('a' - 'A')) : c);
                if (index == std::string_view::npos || file >= FILE_NB)
                    return false;
                const Square sq = makeSquare(static_cast<File>(file), static_cast<Rank>(rank));
                placePiece(s, black ? BLACK : WHITE, static_cast<PieceType>(index), sq);
                ++file;
            }
            if (file > FILE_NB)
                return false;
        }
        return rank == RANK_1 && file == FILE_NB && popCount(s.pieces(WHITE, KING)) == 1
               && popCount(s.pieces(BLACK, KING)) == 1 && !(s.byType[PAWN] & (rankMask(RANK_1) | rankMask(RANK_8)));
    }

    bool parseCastling(State &s, const std::string &text)
    {
        if (text == "-")
            return true;
        for (char c : text)
        {
            const size_t index = std::string_view("KQkq").find(c);
            if (index == std::string_view::npos)
                return false;
            const Color color = index < 2 ? WHITE : BLACK;
            const CastlingSide side = index % 2 == 0 ? KING_SIDE : QUEEN_SIDE;
            const Rank home = relativeRank(color, RANK_1);
            const Square rook = makeSquare(side == KING_SIDE ? FILE_H : FILE_A, home);
            if (s.king(color) == makeSquare(FILE_E, home) && (s.pieces(color, ROOK) & bit(rook)))
                s.castlingRights |= castlingRight(color, side);
        }
        return true;
    }

    bool parseEnPassant(State &s, const std::string &text)
    {
        if (text == "-")
            return true;
        if (text.size() % 2 != 0)
            return false;
        const Color mover = s.played > 0 ? s.side : opposite(s.side);
        const Rank passedRank = relativeRank(mover, RANK_3);
        uint8_t files = 0;
        for (size_t i = 0; i < text.size(); i += 2)
        {
            const int file = text[i] - 'a';
            if (file < FILE_A || file > FILE_H || text[i + 1] - '1' != passedRank)
                return false;
            const Square pawn = makeSquare(static_cast<File>(file), relativeRank(mover, RANK_4));
            if (s.pieces(mover, PAWN) & bit(pawn))
                files = static_cast<uint8_t>(files | (1u << file));
        }
        s.enPassantFiles = s.played > 0 ? files : capturableFiles(s, files);
        return true;
    }

    struct TestCase
    {
        const char *fen;
        int maxDepth;
        uint64_t expected[6];
    };

    constexpr TestCase SUITE[] = {
        {"rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1", 5, {1, 20, 400, 8902, 196812, 4838776}},
        {"4k3/8/8/3pPp2/8/8/8/4K3 w - d6f6 0 3", 4, {1, 8, 55, 405, 2953, 0}},
        {"4k3/8/8/8/1PpPp3/8/8/4K3 b - b3d3 0 2", 4, {1, 10, 77, 644, 5614, 0}},
        {"1n2k3/3p1p2/8/4P3/8/8/8/4K3 b - - 0 2", 4, {1, 9, 96, 1106, 13621, 0}},
        {"4k3/8/8/3pP3/8/8/P7/4K3 w - d6 0 3", 4, {1, 9, 78, 704, 6338, 0}},
        {"4k3/P6P/8/8/8/8/p6p/4K3 w - - 0 2", 4, {1, 9, 96, 1471, 13188, 0}},
        {"r3k2r/8/8/8/8/8/8/R3K2R w KQkq - 0 2", 4, {1, 24, 605, 17856, 323698, 0}},
        {"r2k3r/8/8/8/8/8/8/R3K2R w KQ - 0 2", 4, {1, 22, 546, 16246, 269774, 0}},
        {"k7/8/8/8/1n6/8/q6R/K7 w - - 0 2", 4, {1, 0, 0, 0, 0, 0}},
        {"k7/8/8/8/1n6/8/q6R/K7 w - - 0 1", 4, {1, 1, 4, 29, 269, 0}},
        {"4k3/8/8/8/8/4N3/8/4RK2 w - - 0 2", 4, {1, 9, 161, 3750, 15995, 0}},
        {"7k/8/8/8/7p/1q6/7P/K7 w - - 0 3", 4, {1, 1, 0, 0, 0, 0}},
        {"r1bqkbnr/pppp1ppp/2n5/4p3/2B1P3/8/PPPP1PPP/RNBQK1NR w KQkq - 0 2", 4, {1, 32, 1035, 35340, 1039943, 0}},
        {"8/8/8/KPp4r/8/8/8/4k3 w - c6 0 2", 4, {1, 4, 19, 115, 1830, 0}},
        {"6K1/8/8/3pP3/8/8/b7/7k w - d6 0 2", 4, {1, 6, 40, 282, 1876, 0}},
        {"4k3/8/8/8/3pPp2/8/8/4K3 w - e3 0 2 1", 4, {1, 6, 40, 308, 2298, 0}},
        {"r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R b KQkq - 0 1", 4, {1, 43, 1853, 86594, 4084652, 0}},
    };

    struct RuleCase
    {
        const char *fen;
        Result result;
        Claim claim;
    };

    constexpr RuleCase RULES[] = {
        {"8/8/5K2/8/3k4/2b1B3/8/8 b - - 0 3", Result::MATE, Claim::NONE},
        {"8/8/5K2/8/3k4/2b5/7B/8 w - - 0 3", Result::ONGOING, Claim::NONE},
        {"8/8/5K2/8/3k4/2b5/7B/8 w - - 9 3", Result::ONGOING, Claim::NONE},
        {"8/8/5K2/8/3k4/2b5/7B/8 w - - 10 3", Result::ONGOING, Claim::QUIET},
        {"6k1/8/8/8/8/2B5/3B4/K7 w - - 0 3", Result::DRAW, Claim::NONE},
        {"7k/8/8/8/8/8/3N4/K7 w - - 0 3", Result::DRAW, Claim::NONE},
        {"7k/5K2/6Q1/8/8/8/8/8 b - - 0 3", Result::DRAW, Claim::NONE},
        {"7k/8/8/8/7p/1q6/7P/K7 w - - 0 3 1", Result::ONGOING, Claim::NONE},
    };

    constexpr const char *REPEAT_FEN = "k7/3P4/PP6/8/8/pp6/3p4/K7 w - - 0 1";
    constexpr const char *REPEAT_MOVES[] = {"a1b1", "a8b8", "b8a8", "b1a1", "a1b1",
                                            "b1a1", "a8b8", "b8a8", "a8b8", "b8a8"};

    bool checkRules()
    {
        bool ok = true;
        int index = 0;
        const auto report = [&](bool pass)
        {
            ok = ok && pass;
            std::cout << "progressive rule " << ++index << (pass ? " ok" : " FAIL") << std::endl;
        };
        for (const RuleCase &test : RULES)
        {
            State state;
            History history;
            const bool valid = progressive::setFen(state, test.fen);
            history.record(state);
            report(valid && progressive::result(state) == test.result
                   && progressive::claim(state, history) == test.claim);
        }

        State state;
        History history;
        bool pass = progressive::setFen(state, REPEAT_FEN);
        history.record(state);
        for (const char *text : REPEAT_MOVES)
        {
            pass = pass && progressive::claim(state, history) == Claim::NONE;
            progressive::doMove(state, progressive::parseMove(state, text));
            history.record(state);
        }
        report(pass && progressive::claim(state, history) == Claim::REPETITION);
        return ok;
    }
}

PieceType progressive::State::typeOn(Square s) const
{
    for (int pt = PAWN; pt < KING; ++pt)
        if (byType[pt] & bit(s))
            return static_cast<PieceType>(pt);
    return KING;
}

uint64_t progressive::State::fullKey() const
{
    uint64_t salt = (static_cast<uint64_t>(series) << 32) ^ (static_cast<uint64_t>(played) << 16) ^ quietSeries
                    ^ (progress ? 1ULL << 8 : 0);
    return key ^ splitMix64(salt);
}

uint64_t progressive::State::positionKey() const { return side == WHITE ? key : ~key; }

void progressive::init()
{
    if (tablesReady)
        return;
    tablesReady = true;

    uint64_t seed = 0x50524F4752455353ULL;
    for (auto &color : pieceKeys)
        for (auto &piece : color)
            for (uint64_t &key : piece)
                key = splitMix64(seed);
    for (uint64_t &key : castlingKeys)
        key = splitMix64(seed);
    for (uint64_t &key : enPassantKeys)
        key = splitMix64(seed);

    castlingMask.fill(0xF);
    castlingMask[SQ_E1] = static_cast<uint8_t>(~(WHITE_OO | WHITE_OOO));
    castlingMask[SQ_H1] = static_cast<uint8_t>(~WHITE_OO);
    castlingMask[SQ_A1] = static_cast<uint8_t>(~WHITE_OOO);
    castlingMask[SQ_E8] = static_cast<uint8_t>(~(BLACK_OO | BLACK_OOO));
    castlingMask[SQ_H8] = static_cast<uint8_t>(~BLACK_OO);
    castlingMask[SQ_A8] = static_cast<uint8_t>(~BLACK_OOO);

    for (int a = 0; a < SQUARE_NB; ++a)
        for (int b = 0; b < SQUARE_NB; ++b)
        {
            const Square from = static_cast<Square>(a);
            const Square to = static_cast<Square>(b);
            betweenSquares[a][b] = 0;
            lineSquares[a][b] = 0;
            for (PieceType pt : {BISHOP, ROOK})
                if (a != b && (movegen::attacks(pt, from, 0) & bit(to)))
                {
                    betweenSquares[a][b] = movegen::attacks(pt, from, bit(to)) & movegen::attacks(pt, to, bit(from));
                    lineSquares[a][b] =
                        (movegen::attacks(pt, from, 0) & movegen::attacks(pt, to, 0)) | bit(from) | bit(to);
                }
        }
}

void progressive::setEnabled(bool value) { variantEnabled = value; }

bool progressive::enabled() { return variantEnabled; }

bool progressive::setFen(State &state, const std::string &fen)
{
    std::istringstream ss(fen);
    std::string board, side, castling, enPassant;
    if (!(ss >> board >> side >> castling >> enPassant))
        return false;

    int quiet = 0;
    int fullmove = 1;
    int played = 0;
    if (ss >> quiet && ss >> fullmove)
        ss >> played;

    State parsed;
    if (!parseBoard(parsed, board) || (side != "w" && side != "b"))
        return false;
    if (quiet < 0 || fullmove < 1 || fullmove > MAX_SERIES / 2)
        return false;

    parsed.side = side == "w" ? WHITE : BLACK;
    parsed.series = static_cast<uint16_t>(2 * fullmove - (parsed.side == WHITE ? 1 : 0));
    if (played < 0 || played >= parsed.series)
        return false;
    parsed.played = static_cast<uint16_t>(played);
    parsed.quietSeries = static_cast<uint8_t>(std::min(quiet, QUIET_SERIES_MAX));

    if (!parseCastling(parsed, castling) || !parseEnPassant(parsed, enPassant))
        return false;
    if (inCheck(parsed, opposite(parsed.side)) || (played > 0 && inCheck(parsed, parsed.side)))
        return false;

    parsed.key ^= castlingKeys[parsed.castlingRights] ^ enPassantKeys[parsed.enPassantFiles];
    state = parsed;
    return true;
}

std::string progressive::fen(const State &state)
{
    std::string out;
    for (int r = RANK_8; r >= RANK_1; --r)
    {
        int empty = 0;
        for (int f = FILE_A; f < FILE_NB; ++f)
        {
            const char letter = pieceLetter(state, makeSquare(static_cast<File>(f), static_cast<Rank>(r)));
            if (letter == ' ')
            {
                ++empty;
                continue;
            }
            if (empty)
                out += static_cast<char>('0' + empty);
            empty = 0;
            out += letter;
        }
        if (empty)
            out += static_cast<char>('0' + empty);
        if (r > RANK_1)
            out += '/';
    }

    out += state.side == WHITE ? " w " : " b ";
    for (int i = 0; i < 4; ++i)
        if (state.castlingRights & (1 << i))
            out += "KQkq"[i];
    if (!state.castlingRights)
        out += '-';

    out += ' ';
    const Color mover = state.played > 0 ? state.side : opposite(state.side);
    for (unsigned files = state.enPassantFiles; files; files &= files - 1)
        out += squareName(makeSquare(static_cast<File>(std::countr_zero(files)), relativeRank(mover, RANK_3)));
    if (!state.enPassantFiles)
        out += '-';

    out += ' ' + std::to_string(state.quietSeries) + ' ' + std::to_string((state.series + 1) / 2);
    if (state.played > 0)
        out += ' ' + std::to_string(state.played);
    return out;
}

void progressive::printBoard(const State &state, const History &history)
{
    std::cout << "\n  +---+---+---+---+---+---+---+---+\n";
    for (int r = RANK_8; r >= RANK_1; --r)
    {
        std::cout << (r + 1) << " |";
        for (int f = FILE_A; f < FILE_NB; ++f)
            std::cout << ' ' << pieceLetter(state, makeSquare(static_cast<File>(f), static_cast<Rank>(r))) << " |";
        std::cout << "\n  +---+---+---+---+---+---+---+---+\n";
    }
    std::cout << "    a   b   c   d   e   f   g   h\n\n";
    std::cout << "Side to move: " << (state.side == WHITE ? "white" : "black") << '\n';
    std::cout << "Series: " << state.series << '\n';
    std::cout << "Played: " << state.played << '\n';
    std::cout << "Quiet series: " << static_cast<int>(state.quietSeries) << '\n';
    static constexpr const char *CLAIMS[] = {"none", "repetition", "quiet"};
    std::cout << "Draw claim: " << CLAIMS[static_cast<int>(claim(state, history))] << '\n';
    std::cout << "Fen: " << fen(state) << std::endl;
}

void progressive::generate(const State &state, MoveList &list, Filter filter)
{
    list.clear();
    visitMoves(state, filter,
               [&](Move m)
               {
                   list.add(m);
                   return false;
               });
}

bool progressive::hasMove(const State &state)
{
    return visitMoves(state, Filter::LEGAL, [](Move) { return true; });
}

bool progressive::inCheck(const State &state, Color side)
{
    return attackersTo(state, state.king(side), opposite(side), state.occupied()) != 0;
}

Bitboard progressive::attackedBy(const State &state, Color side, Bitboard occupied, PieceType below)
{
    const Bitboard pawns = state.pieces(side, PAWN);
    Bitboard attacked = side == WHITE ? ((pawns & ~FILE_A_BB) << 7) | ((pawns & ~(FILE_A_BB << 7)) << 9)
                                      : ((pawns & ~FILE_A_BB) >> 9) | ((pawns & ~(FILE_A_BB << 7)) >> 7);
    for (int pt = KNIGHT; pt < below; ++pt)
    {
        Bitboard pieces = state.pieces(side, static_cast<PieceType>(pt));
        while (pieces)
            attacked |= movegen::attacks(static_cast<PieceType>(pt), popLsb(pieces), occupied);
    }
    return attacked;
}

void progressive::doMove(State &state, Move move)
{
    const Color us = state.side;
    const Square from = move.from();
    const Square to = move.to();
    const bool pawn = !move.isCastling() && (state.byType[PAWN] & bit(from));

    applyBoard(state, move);

    unsigned files = state.played > 0 ? state.enPassantFiles : 0;
    if (pawn && (from ^ to) == 16)
        files |= 1u << fileOf(to);
    else if (pawn && rankOf(from) == relativeRank(us, RANK_4))
        files &= ~(1u << fileOf(from));

    ++state.played;
    if (state.played == state.series)
    {
        state.side = opposite(us);
        ++state.series;
        state.played = 0;
        state.quietSeries =
            state.progress ? 0 : static_cast<uint8_t>(std::min(state.quietSeries + 1, QUIET_SERIES_MAX));
        state.progress = false;
        files = capturableFiles(state, static_cast<uint8_t>(files));
    }
    setEnPassant(state, static_cast<uint8_t>(files));
}

bool progressive::deadPosition(const State &state)
{
    if (state.byType[PAWN] | state.byType[ROOK] | state.byType[QUEEN])
        return false;
    if (popCount(state.occupied()) <= 3)
        return true;
    const bool bareKing = popCount(state.byColor[WHITE]) == 1 || popCount(state.byColor[BLACK]) == 1;
    const Bitboard bishops = state.byType[BISHOP];
    return bareKing && !state.byType[KNIGHT] && (!(bishops & DARK_SQUARES) || !(bishops & ~DARK_SQUARES));
}

progressive::Result progressive::result(const State &state)
{
    if (!hasMove(state))
        return inCheck(state, state.side) ? Result::MATE : Result::DRAW;
    return deadPosition(state) ? Result::DRAW : Result::ONGOING;
}

progressive::Claim progressive::claim(const State &state, const History &history)
{
    if (history.repeated(state))
        return Claim::REPETITION;
    return state.quietSeries >= QUIET_SERIES_LIMIT ? Claim::QUIET : Claim::NONE;
}

void progressive::History::clear()
{
    entries.clear();
    hasRepeats = false;
}

void progressive::History::record(const State &state)
{
    Entry &entry = entries[state.positionKey()];
    if (entry.count > 0 && entry.series == state.series)
        return;
    entry.series = state.series;
    ++entry.count;
    hasRepeats = hasRepeats || entry.count >= 2;
}

bool progressive::History::repeated(const State &state) const
{
    if (!hasRepeats)
        return false;
    const auto it = entries.find(state.positionKey());
    return it != entries.end() && it->second.count - (it->second.series == state.series ? 1 : 0) >= 2;
}

Move progressive::parseMove(const State &state, const std::string &text)
{
    MoveList list;
    generate(state, list);
    for (int i = 0; i < list.size; ++i)
    {
        const Move m = list[i];
        if (moveToUci(m) == text || (m.isCastling() && squareName(m.from()) + squareName(m.to()) == text))
            return m;
    }
    return Move(0);
}

uint64_t progressive::perft(const State &state, int depth)
{
    if (depth <= 0)
        return 1;
    MoveList list;
    generate(state, list);
    if (depth == 1)
        return static_cast<uint64_t>(list.size);
    uint64_t total = 0;
    for (int i = 0; i < list.size; ++i)
    {
        State next = state;
        doMove(next, list[i]);
        total += perft(next, depth - 1);
    }
    return total;
}

void progressive::divide(const State &state, int depth)
{
    MoveList list;
    if (depth > 0)
        generate(state, list);
    uint64_t total = 0;
    for (int i = 0; i < list.size; ++i)
    {
        State next = state;
        doMove(next, list[i]);
        const uint64_t count = perft(next, depth - 1);
        total += count;
        std::cout << moveToUci(list[i]) << ": " << count << std::endl;
    }
    std::cout << "Total: " << total << std::endl;
}

bool progressive::suite()
{
    const auto start = std::chrono::steady_clock::now();
    bool ok = checkRules();
    uint64_t total = 0;
    int index = 0;
    for (const TestCase &test : SUITE)
    {
        ++index;
        State state;
        if (!setFen(state, test.fen))
        {
            std::cout << "progressive perft " << index << " invalid fen FAIL" << std::endl;
            ok = false;
            continue;
        }
        for (int depth = 1; depth <= test.maxDepth; ++depth)
        {
            const uint64_t got = perft(state, depth);
            const bool pass = got == test.expected[depth];
            total += got;
            ok = ok && pass;
            std::cout << "progressive perft " << index << " depth " << depth << " nodes " << got << " expected "
                      << test.expected[depth] << (pass ? " ok" : " FAIL") << std::endl;
        }
    }
    const long long ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    std::cout << "progressive suite " << (ok ? "passed" : "failed") << " nodes " << total << " time " << ms << " ms"
              << std::endl;
    return ok;
}
