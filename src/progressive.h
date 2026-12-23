#pragma once

#include "movegen.h"
#include "types.h"

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>

namespace progressive
{
    constexpr int QUIET_SERIES_LIMIT = 10;
    constexpr int MAX_SERIES = 1000;

    struct State
    {
        std::array<Bitboard, COLOR_NB> byColor{};
        std::array<Bitboard, 6> byType{};
        uint64_t key = 0;
        uint16_t series = 1;
        uint16_t played = 0;
        uint8_t castlingRights = 0;
        uint8_t enPassantFiles = 0;
        uint8_t quietSeries = 0;
        bool progress = false;
        Color side = WHITE;

        Bitboard occupied() const { return byColor[WHITE] | byColor[BLACK]; }
        Bitboard pieces(Color c, PieceType pt) const { return byColor[c] & byType[pt]; }
        Square king(Color c) const { return lsb(pieces(c, KING)); }
        int remaining() const { return series - played; }
        PieceType typeOn(Square s) const;
        uint64_t fullKey() const;
        uint64_t positionKey() const;
    };

    enum class Filter
    {
        LEGAL,
        CHECKS
    };

    enum class Result
    {
        ONGOING,
        MATE,
        DRAW
    };

    enum class Claim
    {
        NONE,
        REPETITION,
        QUIET
    };

    class History
    {
    public:
        void clear();
        void record(const State &state);
        bool repeated(const State &state) const;
        bool repeatable() const { return hasRepeats; }

    private:
        struct Entry
        {
            int series = 0;
            int count = 0;
        };

        std::unordered_map<uint64_t, Entry> entries;
        bool hasRepeats = false;
    };

    void init();

    void setEnabled(bool value);
    bool enabled();

    bool setFen(State &state, const std::string &fen);
    std::string fen(const State &state);
    void printBoard(const State &state, const History &history);

    void generate(const State &state, MoveList &list, Filter filter = Filter::LEGAL);
    bool hasMove(const State &state);
    bool inCheck(const State &state, Color side);
    Bitboard attackedBy(const State &state, Color side, Bitboard occupied, PieceType below = NO_PIECE_TYPE);
    void doMove(State &state, Move move);
    bool deadPosition(const State &state);
    Result result(const State &state);
    Claim claim(const State &state, const History &history);

    Move parseMove(const State &state, const std::string &text);

    uint64_t perft(const State &state, int depth);
    void divide(const State &state, int depth);
    bool suite();
}
