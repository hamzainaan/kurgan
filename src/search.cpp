#include "search.h"

#include "endgame.h"
#include "evaluate.h"
#include "instant.h"
#include "see.h"
#include "stats.h"
#include "timeman.h"
#include "tt.h"
#include "tuned_params.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <iostream>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

namespace
{
    // Score bound and search size limits
    constexpr int INF = 32000;
    constexpr int MAX_PLY = 256;
    constexpr int MAX_DEPTH = 128;
    // Root depths up to this search without forward pruning
    constexpr int FULL_WIDTH_DEPTH = 3;

    // Search parameters exposed as UCI spin options.
    struct TuningParam
    {
        const char *name;
        int *value;
        int minValue;
        int maxValue;
    };

    const TuningParam tuningParams[] = {
        {"RFP Depth", &tuned::RFP_DEPTH, 0, 16},
        {"RFP Margin", &tuned::RFP_MARGIN, 0, 400},
        {"Razor Depth", &tuned::RAZOR_DEPTH, 0, 8},
        {"Razor Margin", &tuned::RAZOR_MARGIN, 0, 800},
        {"NMP Min Depth", &tuned::NMP_MIN_DEPTH, 2, 12},
        {"NMP Base", &tuned::NMP_BASE, 1, 12},
        {"NMP Depth Div", &tuned::NMP_DEPTH_DIV, 1, 16},
        {"NMP Eval Div", &tuned::NMP_EVAL_DIV, 50, 1000},
        {"NMP Verify Depth", &tuned::NMP_VERIFY_DEPTH, 2, 32},
        {"ProbCut Depth", &tuned::PROBCUT_DEPTH, 3, 12},
        {"ProbCut Margin", &tuned::PROBCUT_MARGIN, 0, 400},
        {"IIR Depth", &tuned::IIR_DEPTH, 2, 12},
        {"LMP Depth", &tuned::LMP_DEPTH, 0, 16},
        {"LMP Base", &tuned::LMP_BASE, 0, 16},
        {"History Prune Depth", &tuned::HIST_PRUNE_DEPTH, 0, 12},
        {"History Prune Margin", &tuned::HIST_PRUNE_MARGIN, 0, 16384},
        {"Futility Depth", &tuned::FUTILITY_DEPTH, 0, 16},
        {"Futility Base", &tuned::FUTILITY_BASE, 0, 500},
        {"Futility Margin", &tuned::FUTILITY_MARGIN, 0, 500},
        {"SEE Quiet Margin", &tuned::SEE_QUIET_MARGIN, 0, 200},
        {"SEE Capture Margin", &tuned::SEE_CAPTURE_MARGIN, 0, 400},
        {"Capture Futility Depth", &tuned::CAPTURE_FUTILITY_DEPTH, 0, 16},
        {"Capture Futility Base", &tuned::CAPTURE_FUTILITY_BASE, 0, 800},
        {"Capture Futility Margin", &tuned::CAPTURE_FUTILITY_MARGIN, 0, 800},
        {"SEE Order Div", &tuned::SEE_ORDER_DIV, 8, 1024},
        {"QS Futility Margin", &tuned::QS_FUTILITY_MARGIN, 0, 800},
        {"SE Depth", &tuned::SE_DEPTH, 4, 16},
        {"SE Margin", &tuned::SE_MARGIN, 0, 64},
        {"SE Double Margin", &tuned::SE_DOUBLE_MARGIN, 0, 200},
        {"LMR Base", &tuned::LMR_BASE, 0, 300},
        {"LMR Divisor", &tuned::LMR_DIVISOR, 100, 600},
        {"LMR History Div", &tuned::LMR_HIST_DIV, 1000, 32768},
        {"LMR Capture Base", &tuned::LMR_CAPTURE_BASE, 0, 6},
        {"LMR Capture History Div", &tuned::LMR_CAPHIST_DIV, 1000, 32768},
        {"History Bonus Mul", &tuned::HIST_BONUS_MUL, 1, 128},
        {"History Bonus Max", &tuned::HIST_BONUS_MAX, 256, 16384},
    };

    // UCI option names are case insensitive.
    bool sameOptionName(const std::string &a, const std::string &b)
    {
        if (a.size() != b.size())
            return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
                return false;
        return true;
    }

    constexpr int MATE = tt::MATE;
    constexpr int MATE_THRESHOLD = tt::MATE_THRESHOLD;
    // Internal pawn value used to convert scores to UCI centipawns
    constexpr int INTERNAL_PAWN = tuned::MATERIAL[PAWN];
    constexpr int UCI_PAWN = 100;

    // Draw scores are jittered by this much and reported as zero
    constexpr int DRAW_JITTER = 1;

    int toCentipawns(int score)
    {
        if (score >= -DRAW_JITTER && score <= DRAW_JITTER)
            return 0;

        const int scaled = score * UCI_PAWN;
        return scaled >= 0 ? (scaled + INTERNAL_PAWN / 2) / INTERNAL_PAWN
                           : -((-scaled + INTERNAL_PAWN / 2) / INTERNAL_PAWN);
    }

    // Known wins are reported as this fixed centipawn score
    constexpr int KNOWN_WIN_CP = 2000;
    constexpr int BOUND_NONE = tt::BOUND_NONE;
    constexpr int BOUND_EXACT = tt::BOUND_EXACT;
    constexpr int BOUND_LOWER = tt::BOUND_LOWER;
    constexpr int BOUND_UPPER = tt::BOUND_UPPER;
    constexpr int NO_EVAL = tt::NO_EVAL;

    // Keep frequently written atomics on separate cache lines. False sharing
    // would invalidate the line holding stopFlag and reduce throughput.
    alignas(64) std::atomic<bool> stopFlag{false};
    alignas(64) std::atomic<bool> stopRequested{false};
    alignas(64) std::atomic<bool> searching{false};
    alignas(64) std::atomic<uint64_t> searchedNodes{0};
    alignas(64) std::atomic<uint64_t> globalNodes{0};
    alignas(64) std::atomic<bool> ponderFlag{false};
    alignas(64) std::atomic<bool> ponderHitFlag{false};

    int maxDepth = MAX_DEPTH;
    int hashSizeMb = 16;
    int threadCountSetting = 1;
    int multiPVSetting = 1;
    bool sharpEyeSetting = false;
    int contemptSetting = 0;
    bool analyseMode = false;
    bool showRefutations = false;
    int64_t nodesLimit = 0;
    int mateGoal = 0;
    Color activeUs = WHITE;
    search::SearchLimits activeLimits;
    std::clock_t searchCpuStart = 0;

    std::mutex outputMutex;
    std::mutex bestMutex;
    bool silentOutput = false;
    int completedDepth = 0;
    int finalScore = 0;
    Move finalBestMove;
    Move finalPonderMove;

    // Per-thread search state.
    thread_local uint64_t nodes = 0;
    thread_local int seldepth = 0;
    thread_local int workerId = 0;
    thread_local int currentMultiPV = 1;
    thread_local bool inNullVerification = false;
    thread_local bool refutationSent = false;
    thread_local std::vector<Move> excludedRootMoves;
    thread_local Move killers[2][MAX_PLY];
    thread_local int history[COLOR_NB][SQUARE_NB][SQUARE_NB];
    thread_local int captureHistory[PIECE_NB][SQUARE_NB][PIECE_TYPE_NB];

    // Continuation history follows the moves one two four and six plies back
    constexpr int CONT_PLIES = 4;
    constexpr int CONT_DISTANCE[CONT_PLIES] = {1, 2, 4, 6};
    constexpr int CONT_WEIGHT[CONT_PLIES] = {2, 2, 1, 1};
    constexpr int CONT_WEIGHT_SUM = 6;
    constexpr int PIECE_TO_NB = static_cast<int>(PIECE_NB) * static_cast<int>(SQUARE_NB);
    constexpr int PAWN_HISTORY_NB = 4096;
    constexpr int CONT_SCALE = 100;
    constexpr int PAWN_SCALE = 100;
    constexpr size_t CONT_ENTRIES = static_cast<size_t>(CONT_PLIES) * PIECE_TO_NB * PIECE_TO_NB;
    constexpr size_t PAWN_ENTRIES = static_cast<size_t>(PAWN_HISTORY_NB) * PIECE_TO_NB;
    constexpr size_t COUNTER_ENTRIES = static_cast<size_t>(COLOR_NB) * SQUARE_NB * SQUARE_NB;
    // Static evaluation correction tables keyed by pawn and non pawn structure
    constexpr int CORR_NB = 16384;
    constexpr int CORR_LIMIT = 1024;
    constexpr int CORR_DIV = 14;
    constexpr size_t PAWN_CORR_ENTRIES = static_cast<size_t>(COLOR_NB) * CORR_NB;
    constexpr size_t NON_PAWN_CORR_ENTRIES = static_cast<size_t>(COLOR_NB) * COLOR_NB * CORR_NB;
    std::mutex historyMutex;
    std::vector<std::vector<int16_t>> contSlices;
    std::vector<std::vector<int16_t>> pawnSlices;
    std::vector<std::vector<Move>> counterSlices;
    std::vector<std::vector<int16_t>> pawnCorrSlices;
    std::vector<std::vector<int16_t>> nonPawnCorrSlices;
    thread_local int16_t *contHistory = nullptr;
    thread_local int16_t *pawnHistory = nullptr;
    thread_local Move *counterMoves = nullptr;
    thread_local int16_t *pawnCorr = nullptr;
    thread_local int16_t *nonPawnCorr = nullptr;
    thread_local int16_t *contRows[CONT_PLIES][MAX_PLY + 2];
    thread_local Piece movedPieceStack[MAX_PLY + 2];

    thread_local Move moveStack[MAX_PLY + 2];
    thread_local int staticEvalStack[MAX_PLY + 2];
    thread_local Move pvTable[MAX_PLY][MAX_PLY];
    thread_local int pvLength[MAX_PLY];
    thread_local Move excludedStack[MAX_PLY + 2];
    thread_local int doubleExtensions[MAX_PLY + 2];
    thread_local int rootDepth = 0;
    thread_local Move partialPv[MAX_PLY];
    thread_local int partialPvLength = 0;
    thread_local int partialScore = 0;
    thread_local bool partialLowerBound = false;
    thread_local int rootBestScore = 0;
    // Shadow MultiPV searches PV #2 and PV #3 at reduced depth when MultiPV == 1.
    constexpr int SHADOW_PV_COUNT = 2;
    constexpr int SHADOW_MIN_DEPTH = 7;
    constexpr int SHADOW_CALM_REDUCTION = 5;
    constexpr int SHADOW_MOD_REDUCTION = 4;
    constexpr int SHADOW_HIGH_REDUCTION = 3;
    constexpr double SHADOW_MOD_VOLATILITY = 0.45;
    constexpr double SHADOW_HIGH_VOLATILITY = 0.75;
    constexpr int SHADOW_SWING_REF = INTERNAL_PAWN * 3 / 4;
    constexpr int SHADOW_OSCILLATION_MIN = INTERNAL_PAWN / 6;
    constexpr int SHADOW_FLOOR_CALM = INTERNAL_PAWN * 3 / 2;
    constexpr int SHADOW_FLOOR_VOLATILE = INTERNAL_PAWN * 2;
    constexpr int SHADOW_VERIFY_MARGIN = INTERNAL_PAWN / 12;

    thread_local double rootVolatility = 0.0;
    thread_local Move shadowCandidates[SHADOW_PV_COUNT]{};
    thread_local int aspirationFails = 0;
    thread_local int aspirationFailLows = 0;
    thread_local bool inShadowSearch = false;

    // Nodes searched below each root move during the current search
    thread_local uint64_t rootMoveNodes[SQUARE_NB][SQUARE_NB];
    thread_local uint64_t rootNodesTotal = 0;
    int lmrTable[MAX_DEPTH][64]; // Late move reductions by depth and move number

    // Helper threads skip depths in staggered patterns to diversify the search.
    constexpr int SKIP_PATTERNS = 20;
    constexpr int SKIP_SIZE[SKIP_PATTERNS] = {1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 4, 4};
    constexpr int SKIP_PHASE[SKIP_PATTERNS] = {0, 1, 0, 1, 2, 3, 0, 1, 2, 3, 4, 5, 0, 1, 2, 3, 4, 5, 6, 7};

    void initReductions()
    {
        for (int d = 1; d < MAX_DEPTH; ++d)
            for (int m = 1; m < 64; ++m)
                lmrTable[d][m] =
                    static_cast<int>(tuned::LMR_BASE / 100.0 + std::log(d) * std::log(m) * 100.0 / tuned::LMR_DIVISOR);
    }

    int hardwareThreads()
    {
        const unsigned n = std::thread::hardware_concurrency();
        return n < 1 ? 1 : static_cast<int>(n);
    }

    bool isInsufficientMaterial(const Position &pos)
    {
        if (pos.byType[PAWN] || pos.byType[ROOK] || pos.byType[QUEEN])
            return false;

        const Bitboard lightSquares = 0x55AA55AA55AA55AAULL;
        const Bitboard minors = pos.byType[KNIGHT] | pos.byType[BISHOP];
        const int knights = popCount(pos.byType[KNIGHT]);
        const int bishops = popCount(pos.byType[BISHOP]);

        // Lone kings or a single minor piece cannot mate.
        if (knights + bishops <= 1)
            return true;

        // Two knights cannot force mate against a lone king.
        if (knights == 2 && bishops == 0
            && (popCount(minors & pos.byColor[WHITE]) == 2 || popCount(minors & pos.byColor[BLACK]) == 2))
            return true;

        // Bishops confined to one color complex cannot mate.
        if (knights == 0 && bishops >= 2)
        {
            const Bitboard b = pos.byType[BISHOP];
            if (!(b & lightSquares) || !(b & ~lightSquares))
                return true;
        }

        return false;
    }

    // Returns the contempt adjusted draw score for the side to move
    int drawScore(const Position &pos)
    {
        const int contempt = analyseMode ? 0 : contemptSetting;
        return pos.sideToMove == activeUs ? -contempt : contempt;
    }

    void checkTime()
    {
        // The caller flushed a 2048-node batch, so shared counter writes stay rare.
        searchedNodes.fetch_add(2048, std::memory_order_relaxed);

        if (stopFlag.load(std::memory_order_relaxed))
            return;

        if (nodesLimit > 0 && searchedNodes.load(std::memory_order_relaxed) >= static_cast<uint64_t>(nodesLimit))
        {
            stopFlag.store(true, std::memory_order_relaxed);
            return;
        }

        if (workerId != 0 || std::chrono::steady_clock::now() < manager::deadline())
            return;

        if (ponderFlag.load(std::memory_order_relaxed) && !ponderHitFlag.load(std::memory_order_relaxed))
        {
            // A ponder search must not answer before ponderhit or stop.
            return;
        }

        if (manager::extend())
            return;

        stopFlag.store(true, std::memory_order_relaxed);
    }

    // Returns the captured piece, treating en passant as a pawn capture.
    Piece victimOf(const Position &pos, Move m)
    {
        return m.isEnPassant() ? makePiece(static_cast<Color>(pos.sideToMove ^ 1), PAWN) : pos.board[m.to()];
    }

    // Checks whether a move gives direct or discovered check
    bool givesCheck(const Position &pos, Move m)
    {
        const Color us = pos.sideToMove;
        const Square ksq = pos.kingSquare(static_cast<Color>(us ^ 1));
        if (ksq == SQ_NONE)
            return false;

        const Square from = m.from();
        Square to = m.to();
        PieceType pt = m.isPromotion() ? m.promoType() : typeOf(pos.board[from]);
        Bitboard occ = (pos.byColor[WHITE] | pos.byColor[BLACK]) ^ (1ULL << from);
        if (m.isCastling())
        {
            occ = (occ & ~(1ULL << to)) | (1ULL << castlingKingTo(m)) | (1ULL << castlingRookTo(m));
            to = castlingRookTo(m);
            pt = ROOK;
        }
        else
        {
            occ |= 1ULL << to;
            if (m.isEnPassant())
                occ ^= 1ULL << (to + (us == WHITE ? -8 : 8));
        }

        const Bitboard kbb = 1ULL << ksq;
        if (pt == PAWN ? (movegen::pawnAttacksFrom(us, to) & kbb) != 0
                       : pt != KING && (movegen::attacks(pt, to, occ) & kbb) != 0)
            return true;

        const Bitboard ours = pos.byColor[us] & occ & ~(1ULL << m.to());
        return (movegen::attacks(BISHOP, ksq, occ) & ours & (pos.byType[BISHOP] | pos.byType[QUEEN])) != 0
               || (movegen::attacks(ROOK, ksq, occ) & ours & (pos.byType[ROOK] | pos.byType[QUEEN])) != 0;
    }

    // Checking squares and discovered check candidates cached per node
    struct CheckInfo
    {
        bool ready = false;
        Bitboard squares[PIECE_TYPE_NB]{};
        Bitboard discoverers = 0;
    };

    void computeCheckInfo(const Position &pos, CheckInfo &ci)
    {
        ci.ready = true;
        const Color us = pos.sideToMove;
        const Color them = static_cast<Color>(us ^ 1);
        const Square ksq = pos.kingSquare(them);
        if (ksq == SQ_NONE)
            return;

        const Bitboard occ = pos.byColor[WHITE] | pos.byColor[BLACK];
        ci.squares[PAWN] = movegen::pawnAttacksFrom(them, ksq);
        ci.squares[KNIGHT] = movegen::attacks(KNIGHT, ksq, occ);
        ci.squares[BISHOP] = movegen::attacks(BISHOP, ksq, occ);
        ci.squares[ROOK] = movegen::attacks(ROOK, ksq, occ);
        ci.squares[QUEEN] = ci.squares[BISHOP] | ci.squares[ROOK];

        const Bitboard ours = pos.byColor[us];
        const Bitboard kingBit = 1ULL << ksq;
        for (int i = 0; i < 2; ++i)
        {
            const PieceType slider = i == 0 ? BISHOP : ROOK;
            Bitboard snipers = movegen::attacks(slider, ksq, 0) & ours & (pos.byType[slider] | pos.byType[QUEEN]);
            while (snipers)
            {
                const Square s = popLsb(snipers);
                const Bitboard between =
                    movegen::attacks(slider, ksq, 1ULL << s) & movegen::attacks(slider, s, kingBit) & occ;
                if (between && !(between & (between - 1)) && (between & ours))
                    ci.discoverers |= between;
            }
        }
    }

    bool givesCheck(const Position &pos, Move m, CheckInfo &ci)
    {
        if (!ci.ready)
            computeCheckInfo(pos, ci);
        if (m.type() != NORMAL || (ci.discoverers & (1ULL << m.from())))
            return givesCheck(pos, m);
        return (ci.squares[typeOf(pos.board[m.from()])] & (1ULL << m.to())) != 0;
    }

    int &captureHistoryEntry(const Position &pos, Move m)
    {
        return captureHistory[pos.board[m.from()]][m.to()][typeOf(victimOf(pos, m))];
    }
    // Orders captures by victim value and capture history
    int captureScore(const Position &pos, Move m)
    {
        int score = pieceValue(typeOf(victimOf(pos, m))) * 32 + captureHistoryEntry(pos, m) / 16;
        if (m.isPromotion())
            score += pieceValue(m.promoType()) * 32;
        return score;
    }

    // History values stay within plus or minus HISTORY_MAX.
    constexpr int HISTORY_MAX = 16384;

    // Gravity update that keeps history values bounded
    void updateHistory(int &h, int bonus)
    {
        bonus = std::clamp(bonus, -HISTORY_MAX, HISTORY_MAX);
        const int magnitude = bonus < 0 ? -bonus : bonus;
        h += bonus - h * magnitude / HISTORY_MAX;
    }

    void updateHistory(int16_t &h, int bonus)
    {
        int value = h;
        updateHistory(value, bonus);
        h = static_cast<int16_t>(value);
    }

    constexpr int pieceToIndex(Piece piece, Square to)
    {
        return static_cast<int>(piece) * static_cast<int>(SQUARE_NB) + static_cast<int>(to);
    }

    // Attaches this worker to its history slice, allocating it on first use.
    void acquireHistorySlices()
    {
        if (contHistory != nullptr)
            return;

        std::lock_guard<std::mutex> lock(historyMutex);
        const size_t slot = static_cast<size_t>(workerId);
        if (contSlices.size() <= slot)
        {
            contSlices.resize(slot + 1);
            pawnSlices.resize(slot + 1);
            counterSlices.resize(slot + 1);
            pawnCorrSlices.resize(slot + 1);
            nonPawnCorrSlices.resize(slot + 1);
        }
        if (contSlices[slot].empty())
        {
            contSlices[slot].assign(CONT_ENTRIES, 0);
            pawnSlices[slot].assign(PAWN_ENTRIES, 0);
            counterSlices[slot].assign(COUNTER_ENTRIES, Move());
            pawnCorrSlices[slot].assign(PAWN_CORR_ENTRIES, 0);
            nonPawnCorrSlices[slot].assign(NON_PAWN_CORR_ENTRIES, 0);
        }

        contHistory = contSlices[slot].data();
        pawnHistory = pawnSlices[slot].data();
        counterMoves = counterSlices[slot].data();
        pawnCorr = pawnCorrSlices[slot].data();
        nonPawnCorr = nonPawnCorrSlices[slot].data();
    }

    void clearHistorySlices()
    {
        std::lock_guard<std::mutex> lock(historyMutex);
        for (std::vector<int16_t> &slice : contSlices)
            std::fill(slice.begin(), slice.end(), 0);
        for (std::vector<int16_t> &slice : pawnSlices)
            std::fill(slice.begin(), slice.end(), 0);
        for (std::vector<Move> &slice : counterSlices)
            std::fill(slice.begin(), slice.end(), Move());
        for (std::vector<int16_t> &slice : pawnCorrSlices)
            std::fill(slice.begin(), slice.end(), 0);
        for (std::vector<int16_t> &slice : nonPawnCorrSlices)
            std::fill(slice.begin(), slice.end(), 0);
    }

    // Counter move slot for the reply to the previous move
    Move &counterMoveEntry(Color c, Move prev)
    {
        return counterMoves[(static_cast<size_t>(c) * SQUARE_NB + prev.from()) * SQUARE_NB + moveTarget(prev)];
    }

    int16_t *pawnHistoryRow(const Position &pos)
    {
        const size_t row = static_cast<uint32_t>(pos.pawnKey) & (PAWN_HISTORY_NB - 1);
        return pawnHistory + row * PIECE_TO_NB;
    }

    int16_t &pawnHistoryEntry(const Position &pos, Piece piece, Square to)
    {
        return pawnHistoryRow(pos)[pieceToIndex(piece, to)];
    }

    int16_t &pawnCorrEntry(const Position &pos)
    {
        return pawnCorr[static_cast<size_t>(pos.sideToMove) * CORR_NB + (pos.pawnKey & (CORR_NB - 1))];
    }

    int16_t &nonPawnCorrEntry(const Position &pos, Color c)
    {
        return nonPawnCorr[(static_cast<size_t>(c) * COLOR_NB + pos.sideToMove) * CORR_NB
                           + (pos.nonPawnKey[c] & (CORR_NB - 1))];
    }

    // Applies the correction history to a raw evaluation
    int correctedEval(const Position &pos, int raw)
    {
        const int corr = pawnCorrEntry(pos) + nonPawnCorrEntry(pos, WHITE) + nonPawnCorrEntry(pos, BLACK);
        return std::clamp(raw + corr / CORR_DIV, -MATE_THRESHOLD + 1, MATE_THRESHOLD - 1);
    }

    void updateCorrection(int16_t &h, int bonus)
    {
        int value = h;
        value += bonus - value * std::abs(bonus) / CORR_LIMIT;
        h = static_cast<int16_t>(std::clamp(value, -CORR_LIMIT, CORR_LIMIT));
    }

    // Moves the corrections toward the gap between search score and evaluation
    void updateCorrections(const Position &pos, int diff, int depth)
    {
        const int bonus = std::clamp(diff * depth / 8, -CORR_LIMIT / 4, CORR_LIMIT / 4);
        updateCorrection(pawnCorrEntry(pos), bonus);
        updateCorrection(nonPawnCorrEntry(pos, WHITE), bonus);
        updateCorrection(nonPawnCorrEntry(pos, BLACK), bonus);
    }

    // Points the continuation rows of this ply at the earlier moves
    void setContinuationRows(const Position &pos, int ply)
    {
        movedPieceStack[ply] = moveStack[ply] == Move() ? NO_PIECE : pos.board[moveTarget(moveStack[ply])];

        for (int i = 0; i < CONT_PLIES; ++i)
        {
            const int back = ply + 1 - CONT_DISTANCE[i];
            const Piece piece = back < 0 ? NO_PIECE : movedPieceStack[back];
            contRows[i][ply] = piece == NO_PIECE ? nullptr
                                                 : &contHistory[(static_cast<size_t>(i) * PIECE_TO_NB
                                                                 + pieceToIndex(piece, moveTarget(moveStack[back])))
                                                                * PIECE_TO_NB];
        }
    }

    constexpr int16_t EMPTY_CONT_ROW[PIECE_TO_NB] = {};

    // Combined quiet move history used for ordering and pruning
    struct QuietHistory
    {
        const int (*mainRows)[SQUARE_NB];
        const int16_t *pawnRow;
        const int16_t *contRow[CONT_PLIES];

        QuietHistory(const Position &pos, int ply) : mainRows(history[pos.sideToMove]), pawnRow(pawnHistoryRow(pos))
        {
            for (int i = 0; i < CONT_PLIES; ++i)
                contRow[i] = contRows[i][ply] != nullptr ? contRows[i][ply] : EMPTY_CONT_ROW;
        }

        int score(const Position &pos, Move m) const
        {
            const Square to = moveTarget(m);
            const int pieceTo = pieceToIndex(pos.board[m.from()], to);
            int cont = 0;
            for (int i = 0; i < CONT_PLIES; ++i)
                cont += CONT_WEIGHT[i] * contRow[i][pieceTo];

            return mainRows[m.from()][to] + CONT_SCALE * (cont / CONT_WEIGHT_SUM) / 100
                   + PAWN_SCALE * pawnRow[pieceTo] / 100;
        }
    };

    int quietHistoryScore(const Position &pos, Move m, int ply) { return QuietHistory(pos, ply).score(pos, m); }

    struct ScoredMove
    {
        int score;
        Move move;
        int history;
    };

    // One MultiPV line of a finished root search
    struct RootLine
    {
        Move move{};
        int score = 0;
        int seldepth = 0;
        int pvLength = 0;
        Move pv[MAX_PLY]{};
    };

    // Move ordering bands from good captures down to quiet history
    constexpr int CAPTURE_BAND = 6000000;
    constexpr int KILLER1_SCORE = 5000000;
    constexpr int KILLER2_SCORE = 4900000;
    constexpr int COUNTERMOVE_SCORE = 4800000;

    // Staged move picker that yields tactical moves before quiets
    struct MovePicker
    {
        ScoredMove moves[MoveList::MAX_MOVES];
        ScoredMove deferred[MoveList::MAX_MOVES];
        int count = 0;
        int index = 0;
        int deferredCount = 0;
        int deferredIndex = 0;
        Move ttMove{};
        int lastSee = 0;           // Result of the SEE test for the last returned move.
        bool lastSeeValid = false; // False when SEE was not evaluated for the move.
        bool qsearch = false;
        int lastHistory = 0;

        MoveList *source = nullptr;
        Move counter{};
        int ply = 0;
        bool ttPending = false;
        bool tacticalScored = false;
        bool quietsScored = false;
        bool quietsPending = false;

        void init(const Position &pos, MoveList &list, Move ttBest, Move counterMove, int plyIndex, bool capturesOnly,
                  bool deferQuiets = false)
        {
            source = &list;
            counter = counterMove;
            ply = plyIndex;
            qsearch = capturesOnly;
            count = 0;
            index = 0;
            deferredCount = 0;
            deferredIndex = 0;
            tacticalScored = false;
            quietsScored = capturesOnly;
            quietsPending = deferQuiets;

            ttMove = Move();
            ttPending = false;
            if (ttBest != Move() && (!capturesOnly || movegen::isTactical(pos, ttBest)))
            {
                if (!movegen::isTactical(pos, ttBest))
                    appendQuiets(pos);
                for (int i = 0; i < list.size; ++i)
                    if (list.moves[i] == ttBest)
                    {
                        ttMove = ttBest;
                        ttPending = true;
                        break;
                    }
            }
        }

        void appendQuiets(const Position &pos)
        {
            if (!quietsPending)
                return;
            quietsPending = false;
            movegen::generateQuietMoves(pos, *source);
        }

        int historyOf(const Position &pos, Move m) const
        {
            return movegen::isTactical(pos, m) ? captureHistoryEntry(pos, m) : quietHistoryScore(pos, m, ply);
        }

        void score(const Position &pos, bool tacticalPhase)
        {
            if (tacticalPhase)
                tacticalScored = true;
            else
            {
                quietsScored = true;
                appendQuiets(pos);
            }

            const QuietHistory quietHistory(pos, ply);
            const MoveList &list = *source;
            for (int i = 0; i < list.size; ++i)
            {
                const Move m = list.moves[i];
                if (m == ttMove)
                    continue;

                const bool tactical = movegen::isTactical(pos, m);
                if (tactical != tacticalPhase)
                    continue;

                const int h = tactical ? captureHistoryEntry(pos, m) : quietHistory.score(pos, m);
                int value;
                if (m.isPromotion() && m.promoType() != QUEEN)
                    value = h;
                else if (tactical)
                    value = CAPTURE_BAND + captureScore(pos, m);
                else if (m == killers[0][ply])
                    value = KILLER1_SCORE;
                else if (m == killers[1][ply])
                    value = KILLER2_SCORE;
                else if (m == counter)
                    value = COUNTERMOVE_SCORE;
                else
                    value = h;

                moves[count] = {value, m, h};
                ++count;
            }
        }

        void selectBest()
        {
            int best = index;
            int bestScore = moves[index].score;
            for (int j = index + 1; j < count; ++j)
                if (moves[j].score > bestScore)
                {
                    best = j;
                    bestScore = moves[j].score;
                }
            if (best != index)
                std::swap(moves[index], moves[best]);
        }

        // Drops the remaining quiets and returns how many legal ones were skipped
        int skipQuiets(const Position &pos, Move excluded, movegen::Legality &legality)
        {
            int dropped = 0;
            if (!quietsScored)
            {
                quietsScored = true;
                appendQuiets(pos);
                const MoveList &list = *source;
                for (int i = 0; i < list.size; ++i)
                {
                    const Move m = list.moves[i];
                    if (m != ttMove && m != excluded && !movegen::isTactical(pos, m)
                        && movegen::isLegal(pos, m, legality))
                        ++dropped;
                }
            }

            int kept = index;
            for (int j = index; j < count; ++j)
            {
                if (movegen::isTactical(pos, moves[j].move))
                    moves[kept++] = moves[j];
                else if (moves[j].move != excluded && movegen::isLegal(pos, moves[j].move, legality))
                    ++dropped;
            }
            count = kept;
            return dropped;
        }

        // Returns the next move to search, or Move when the node is exhausted.
        Move next(const Position &pos)
        {
            if (ttPending)
            {
                ttPending = false;
                lastSeeValid = false;
                lastHistory = historyOf(pos, ttMove);
                return ttMove;
            }

            if (!tacticalScored)
                score(pos, true);

            while (true)
            {
                if (index < count)
                    selectBest();

                if (!quietsScored && (index >= count || moves[index].score < CAPTURE_BAND))
                {
                    score(pos, false);
                    continue;
                }

                if (index >= count)
                    break;

                const ScoredMove sm = moves[index++];
                const Move m = sm.move;
                lastSeeValid = false;
                lastHistory = sm.history;

                if (sm.score < CAPTURE_BAND)
                    return m;

                lastSee = see::ge(pos, m, qsearch ? 0 : -(sm.score - CAPTURE_BAND) / tuned::SEE_ORDER_DIV) ? 1 : -1;
                lastSeeValid = true;
                if (lastSee < 0)
                {
                    deferred[deferredCount++] = sm;
                    continue;
                }
                return m;
            }

            if (deferredIndex < deferredCount)
            {
                // Deferred moves failed the SEE test, so lastSee is known negative.
                lastSee = -1;
                lastSeeValid = true;
                lastHistory = deferred[deferredIndex].history;
                return deferred[deferredIndex++].move;
            }

            lastSeeValid = false;
            return Move();
        }
    };

    // Root filters for MultiPV lines already searched and for searchmoves
    bool isExcludedRootMove(Move m)
    {
        for (Move x : excludedRootMoves)
            if (x == m)
                return true;
        return false;
    }

    bool inSearchMoves(Move m)
    {
        if (activeLimits.searchmoves.empty())
            return true;
        for (Move x : activeLimits.searchmoves)
            if (x == m)
                return true;
        return false;
    }

    // Returns the process CPU load in permill since the search started
    int cpuLoadPermill(long long elapsedMs)
    {
        const std::clock_t now = std::clock();
        if (elapsedMs <= 0 || searchCpuStart == 0 || now < searchCpuStart)
            return 0;

        const double cpuMs = 1000.0 * static_cast<double>(now - searchCpuStart) / CLOCKS_PER_SEC;
        return std::clamp(static_cast<int>(cpuMs * 1000.0 / static_cast<double>(elapsedMs)), 0, 1000);
    }

    void printRefutation(const Move *pv, int length)
    {
        if (silentOutput || !showRefutations || length <= 0)
            return;

        std::lock_guard<std::mutex> lock(outputMutex);
        std::cout << "info refutation " << moveToUci(pv[0]);
        for (int i = 1; i < length; ++i)
            std::cout << ' ' << moveToUci(pv[i]);
        std::cout << std::endl;
    }

    // Caller holds outputMutex; a whole MultiPV set must be emitted together.
    void printInfoLocked(int depth, int score, uint64_t nodeCount, long long elapsedMs, const Move *pv, int pvLen,
                         int mpv, bool lowerBound = false)
    {
        std::cout << "info depth " << depth << " seldepth " << seldepth << " multipv " << mpv;

        if (score >= MATE_THRESHOLD)
            std::cout << " score mate " << (MATE - score + 1) / 2;
        else if (score <= -MATE_THRESHOLD)
            std::cout << " score mate " << -(MATE + score) / 2;
        else if (score >= endgame::KNOWN_WIN)
            std::cout << " score cp " << KNOWN_WIN_CP;
        else if (score <= -endgame::KNOWN_WIN)
            std::cout << " score cp " << -KNOWN_WIN_CP;
        else
            std::cout << " score cp " << toCentipawns(score);

        if (lowerBound)
            std::cout << " lowerbound";

        std::cout << " nodes " << nodeCount;
        if (elapsedMs > 0)
            std::cout << " nps " << (nodeCount * 1000 / elapsedMs);
        std::cout << " hashfull " << tt::hashfull();
        std::cout << " cpuload " << cpuLoadPermill(elapsedMs);
        std::cout << " time " << elapsedMs;

        if (pvLen > 0)
        {
            std::cout << " pv";
            for (int i = 0; i < pvLen; ++i)
                std::cout << ' ' << moveToUci(pv[i]);
        }
        std::cout << std::endl;
    }

    // Prints one info line when output is enabled
    void printInfo(int depth, int score, uint64_t nodeCount, long long elapsedMs, const Move *pv, int pvLen,
                   int mpv = 1)
    {
        if (silentOutput)
            return;

        std::lock_guard<std::mutex> lock(outputMutex);
        printInfoLocked(depth, score, nodeCount, elapsedMs, pv, pvLen, mpv);
    }

    int quiescence(Position &pos, int alpha, int beta, int ply);

    bool isCheckmated(Position &pos)
    {
        movegen::Legality legality = movegen::legality(pos);
        if (!legality.checkers)
            return false;

        MoveList list;
        movegen::generateEvasions(pos, legality, list);
        for (int i = 0; i < list.count(); ++i)
            if (movegen::isLegal(pos, list[i], legality))
                return false;

        return true;
    }

    // Returns the first legal move in generation order, or Move when none exists.
    Move firstLegalMove(const Position &pos)
    {
        MoveList list;
        movegen::generatePseudoLegalMoves(pos, list);
        for (int i = 0; i < list.size; ++i)
        {
            Position next = pos;
            if (next.doMove(list.moves[i]))
                return list.moves[i];
        }
        return Move();
    }

    // A search stopped before its first completed iteration still has to name
    // a move and searchmoves has to remain an absolute root restriction.
    Move fallbackBestMove(const Position &root)
    {
        for (Move m : activeLimits.searchmoves)
        {
            Position probe = root;
            if (probe.doMove(m))
                return m;
        }
        return firstLegalMove(root);
    }

    // Verifies a table mate score by replaying a forced mate.
    bool hasMateProof(Position &pos, int ply, int score)
    {
        const int need = (score > 0 ? MATE - score : MATE + score) - ply;
        if (need <= 0 || need > MAX_PLY - 1 - ply)
            return false;

        const Color us = pos.sideToMove;
        const Color mated = score > 0 ? static_cast<Color>(us ^ 1) : us;
        int n = 0;
        while (n < need)
        {
            const tt::Entry *e = tt::probe(pos.zobristKey);
            if (e == nullptr || e->move == Move() || !pos.doMove(e->move))
                break;

            pvTable[ply][ply + n] = e->move;
            ++n;
        }

        if (n == need - 1)
        {
            MoveList list;
            movegen::generatePseudoLegalMoves(pos, list);
            movegen::Legality legality = movegen::legality(pos);
            for (int i = 0; i < list.count(); ++i)
            {
                const Move m = list[i];
                if (!movegen::isLegal(pos, m, legality))
                    continue;
                pos.doMove(m, true);

                if (pos.sideToMove == mated && isCheckmated(pos))
                {
                    // Keep the mating move applied so the undo loop removes it.
                    pvTable[ply][ply + n] = m;
                    ++n;
                    break;
                }

                pos.undoMove(m);
            }
        }

        const bool mate = n == need && pos.sideToMove == mated && isCheckmated(pos);
        while (n > 0)
            pos.undoMove(pvTable[ply][ply + --n]);

        if (mate)
            pvLength[ply] = ply + need;

        return mate;
    }

    // History bonus that grows with depth up to a cap
    int historyBonus(int depth) { return std::min(tuned::HIST_BONUS_MUL * depth * depth, tuned::HIST_BONUS_MAX); }

    // Rewards the cutoff move and penalizes the moves searched before it
    void updateCutoffHistories(const Position &pos, Move m, Move prevMove, int depth, int ply, bool quiet,
                               const Move *searchedQuiets, int searchedQuietCount, const Move *searchedCaptures,
                               int searchedCaptureCount)
    {
        const Color us = pos.sideToMove;
        const int bonus = historyBonus(depth);
        if (quiet)
        {
            if (prevMove != Move())
                counterMoveEntry(us, prevMove) = m;

            if (killers[0][ply] != m)
            {
                killers[1][ply] = killers[0][ply];
                killers[0][ply] = m;
            }

            updateHistory(history[us][m.from()][moveTarget(m)], bonus);
            for (int k = 0; k < searchedQuietCount - 1; ++k)
                updateHistory(history[us][searchedQuiets[k].from()][moveTarget(searchedQuiets[k])], -bonus);

            const Piece piece = pos.board[m.from()];
            const Square to = moveTarget(m);
            for (int i = 0; i < CONT_PLIES; ++i)
            {
                if (contRows[i][ply] == nullptr)
                    continue;
                updateHistory(contRows[i][ply][pieceToIndex(piece, to)], bonus);
                for (int k = 0; k < searchedQuietCount - 1; ++k)
                {
                    const Move q = searchedQuiets[k];
                    updateHistory(contRows[i][ply][pieceToIndex(pos.board[q.from()], moveTarget(q))], -bonus);
                }
            }

            updateHistory(pawnHistoryEntry(pos, piece, to), bonus);
            for (int k = 0; k < searchedQuietCount - 1; ++k)
            {
                const Move q = searchedQuiets[k];
                updateHistory(pawnHistoryEntry(pos, pos.board[q.from()], moveTarget(q)), -bonus);
            }
        }
        else
            updateHistory(captureHistoryEntry(pos, m), bonus);

        for (int k = 0; k < searchedCaptureCount - !quiet; ++k)
            updateHistory(captureHistoryEntry(pos, searchedCaptures[k]), -bonus);
    }

    // Principal variation search with pruning and extensions
    int alphaBeta(Position &pos, int depth, int alpha, int beta, int ply, bool pvNode, bool cutNode)
    {
        if (depth <= 0)
            return quiescence(pos, alpha, beta, ply);

        // Each node owns one PV slot. Reset it before any early return so a
        // parent cannot copy stale moves into its line.
        pvLength[ply] = ply;

        if (ply >= MAX_PLY - 1)
            return evaluate::evaluate(pos);

        if ((++nodes & 2047) == 0)
            checkTime();
        if (stopFlag.load(std::memory_order_relaxed))
            return 0;

        if (ply > seldepth)
            seldepth = ply;

        // Apply mate distance pruning to the search window.
        if (alpha < -MATE + ply)
            alpha = -MATE + ply;
        if (beta > MATE - ply - 1)
            beta = MATE - ply - 1;
        if (alpha >= beta)
            return alpha;

        const Color us = pos.sideToMove;
        const int originalAlpha = alpha;
        const uint64_t key = pos.zobristKey;
        const Move excluded = excludedStack[ply];

        const Move prevMove = moveStack[ply];
        const Move counter = prevMove == Move() ? Move() : counterMoveEntry(us, prevMove);

        if (ply > 0
            && ((pos.halfmoveClock >= 100 && !isCheckmated(pos)) || isInsufficientMaterial(pos)
                || pos.isRepetition(ply)))
            return drawScore(pos) + DRAW_JITTER - static_cast<int>(nodes & 2);

        const bool rootFiltered = ply == 0 && !excludedRootMoves.empty();
        const tt::Entry *tte = (excluded == Move() && !rootFiltered) ? tt::probe(key) : nullptr;
        const bool ttHit = tte != nullptr;
        Move ttMove{};
        int ttScore = 0;
        int ttDepth = 0;
        int ttBound = BOUND_NONE;
        int ttEval = NO_EVAL;
        if (ttHit)
        {
            ttMove = tte->move;
            ttScore = tt::scoreFromTT(tte->score, ply);
            ttDepth = tte->depth();
            ttBound = tte->bound();
            ttEval = tte->eval;

            const bool mate = ttScore >= MATE_THRESHOLD || ttScore <= -MATE_THRESHOLD;
            if (ttBound == BOUND_EXACT && ply > 0 && mate && (!pvNode || hasMateProof(pos, ply, ttScore)))
            {
                ++stats::current().ttCutoffs;
                return ttScore;
            }

            if (ttDepth >= depth && !pvNode)
            {
                if (ttBound == BOUND_EXACT || (ttBound == BOUND_LOWER && ttScore >= beta)
                    || (ttBound == BOUND_UPPER && ttScore <= alpha))
                {
                    ++stats::current().ttCutoffs;
                    return ttScore;
                }
            }
        }

        const bool ttPv = (!inShadowSearch && pvNode) || (ttHit && tte->pv());

        setContinuationRows(pos, ply);

        movegen::Legality legality = movegen::legality(pos);
        const bool inCheck = legality.checkers != 0;

        int staticEval;
        int rawEval = NO_EVAL;
        if (inCheck)
            staticEval = NO_EVAL;
        else if (excluded != Move())
            staticEval = staticEvalStack[ply];
        else
        {
            if (ttEval != NO_EVAL)
                rawEval = ttEval;
            else
            {
                rawEval = evaluate::evaluate(pos);
                if (!ttHit)
                    tt::store(key, Move(), 0, 0, BOUND_NONE, ply, rawEval, ttPv);
            }
            staticEval = correctedEval(pos, rawEval);
        }
        staticEvalStack[ply] = staticEval;

        int eval = staticEval;
        if (!inCheck && ttHit && ttScore > -MATE_THRESHOLD && ttScore < MATE_THRESHOLD
            && (ttBound == BOUND_EXACT || (ttBound == BOUND_LOWER && ttScore > eval)
                || (ttBound == BOUND_UPPER && ttScore < eval)))
            eval = ttScore;

        const int pastEval = ply >= 2 && staticEvalStack[ply - 2] != NO_EVAL ? staticEvalStack[ply - 2]
                             : ply >= 4                                      ? staticEvalStack[ply - 4]
                                                                             : NO_EVAL;
        const bool improving = !inCheck && pastEval != NO_EVAL && staticEval > pastEval;
        const bool mateWindow = beta >= MATE_THRESHOLD || beta <= -MATE_THRESHOLD;
        const bool shallowSearch = rootDepth <= FULL_WIDTH_DEPTH;

        const Bitboard nonPawnPieces = pos.byType[KNIGHT] | pos.byType[BISHOP] | pos.byType[ROOK] | pos.byType[QUEEN];
        const bool hasNonPawn = (nonPawnPieces & pos.byColor[us]) != 0;

        if (!pvNode && !inCheck && !mateWindow && !shallowSearch)
        {
            // Razoring drops into quiescence when the evaluation is far below alpha
            if (!cutNode && depth <= tuned::RAZOR_DEPTH && eval + tuned::RAZOR_MARGIN * depth < alpha)
            {
                const int razorScore = quiescence(pos, alpha, beta, ply);
                if (razorScore <= alpha)
                {
                    ++stats::current().razorCutoffs;
                    return razorScore;
                }
            }

            // Reverse futility pruning trusts a static evaluation well above beta
            if (!ttPv && depth <= tuned::RFP_DEPTH && eval - tuned::RFP_MARGIN * (depth - improving) >= beta)
            {
                ++stats::current().rfpCutoffs;
                return (eval + beta) / 2;
            }
        }

        // Null move pruning gives the opponent a free move and checks that beta still holds
        const bool nmpGate = !pvNode && !inNullVerification && !inCheck && !mateWindow && excluded == Move()
                             && prevMove != Move() && depth >= tuned::NMP_MIN_DEPTH && hasNonPawn;
        if (nmpGate)
            ++stats::current().nmpEligible;
        if (nmpGate && eval >= beta && staticEval >= beta)
        {
            int nullReduction =
                tuned::NMP_BASE + depth / tuned::NMP_DEPTH_DIV + std::min(2, (eval - beta) / tuned::NMP_EVAL_DIV);
            nullReduction = std::min(nullReduction, depth - 1);

            moveStack[ply + 1] = Move();
            pos.doNullMove();
            const int nullScore =
                -alphaBeta(pos, depth - 1 - nullReduction, -beta, -beta + 1, ply + 1, false, !cutNode);
            pos.undoNullMove();

            if (stopFlag.load(std::memory_order_relaxed))
                return 0;

            if (nullScore >= beta)
            {
                const int cutoffScore = nullScore >= MATE_THRESHOLD ? beta : nullScore;

                if (depth >= tuned::NMP_VERIFY_DEPTH)
                {
                    inNullVerification = true;
                    const int verify = alphaBeta(pos, depth - nullReduction, beta - 1, beta, ply, false, false);
                    inNullVerification = false;

                    if (verify >= beta)
                    {
                        ++stats::current().nmpCutoffs;
                        return cutoffScore;
                    }
                }
                else
                {
                    ++stats::current().nmpCutoffs;
                    return cutoffScore;
                }
            }
        }

        // ProbCut follows the Xiphos implementation.
        const int probcutBeta = beta + tuned::PROBCUT_MARGIN;
        if (!pvNode && !inCheck && !mateWindow && excluded == Move() && depth >= tuned::PROBCUT_DEPTH
            && probcutBeta < MATE_THRESHOLD
            && !(ttBound != BOUND_NONE && ttDepth >= depth - 3 && ttScore < probcutBeta))
        {
            ++stats::current().probcutEligible;

            MoveList probcutList;
            movegen::generateTacticalMoves(pos, probcutList);

            for (int i = 0; i < probcutList.size; ++i)
            {
                const Move m = probcutList.moves[i];
                if (!see::ge(pos, m, probcutBeta - staticEval) || !movegen::isLegal(pos, m, legality))
                    continue;
                pos.doMove(m, true);

                moveStack[ply + 1] = m;
                int score = -quiescence(pos, -probcutBeta, -probcutBeta + 1, ply + 1);
                if (score >= probcutBeta)
                    score = -alphaBeta(pos, depth - tuned::PROBCUT_DEPTH + 1, -probcutBeta, -probcutBeta + 1, ply + 1,
                                       false, !cutNode);
                pos.undoMove(m);

                if (stopFlag.load(std::memory_order_relaxed))
                    return 0;
                if (score >= probcutBeta)
                {
                    ++stats::current().probcutCutoffs;
                    tt::store(key, m, score, depth - tuned::PROBCUT_DEPTH + 2, BOUND_LOWER, ply, rawEval, ttPv);
                    return score;
                }
            }
        }

        // Internal iterative reduction searches nodes without a table move one ply shallower
        if ((pvNode || cutNode) && excluded == Move() && ttMove == Move() && depth >= tuned::IIR_DEPTH)
        {
            ++stats::current().iidCount;
            --depth;
        }

        MoveList list;
        if (inCheck)
            movegen::generateEvasions(pos, legality, list);
        else
            movegen::generateTacticalMoves(pos, list);

        MovePicker picker;
        picker.init(pos, list, ttMove, counter, ply, false, !inCheck);

        Move bestMove{};
        int bestScore = -INF;
        int legalMoves = 0;
        const bool ttCapture = ttMove != Move() && movegen::isTactical(pos, ttMove);

        Move searchedQuiets[MoveList::MAX_MOVES];
        int searchedQuietCount = 0;
        Move searchedCaptures[MoveList::MAX_MOVES];
        int searchedCaptureCount = 0;

        int moveCount = 0;
        CheckInfo checkInfo;
        ++stats::current().listNodes;
        for (Move m = picker.next(pos); m != Move(); m = picker.next(pos))
        {
            if (m == excluded || (ply == 0 && (!inSearchMoves(m) || isExcludedRootMove(m))))
                continue;
            if (!movegen::isLegal(pos, m, legality))
                continue;
            tt::prefetch(pos.keyAfter(m));

            const bool quiet = !movegen::isTactical(pos, m);
            const int histScore = picker.lastHistory;
            ++moveCount;

            const bool canPrune = ply > 0 && !shallowSearch && hasNonPawn && bestScore > -MATE_THRESHOLD;

            // Late move pruning skips the remaining quiets once enough moves were tried
            if (canPrune && quiet && !inCheck && depth <= tuned::LMP_DEPTH
                && moveCount > (tuned::LMP_BASE + depth * depth) / (2 - improving))
            {
                const int skipped = picker.skipQuiets(pos, excluded, legality);
                moveCount += skipped;
                stats::current().lmpPruned += static_cast<uint64_t>(1 + skipped);
                continue;
            }

            const bool checks = givesCheck(pos, m, checkInfo);

            if (canPrune)
            {
                // History and futility and SEE pruning use the depth after the expected reduction
                const int lmrDepth =
                    std::max(0, depth - 1 - lmrTable[std::min(depth, MAX_DEPTH - 1)][std::min(moveCount, 63)]);

                if (quiet && !checks)
                {
                    if (lmrDepth < tuned::HIST_PRUNE_DEPTH && histScore < -tuned::HIST_PRUNE_MARGIN * depth)
                    {
                        ++stats::current().futilityPruned;
                        continue;
                    }

                    if (!inCheck && lmrDepth <= tuned::FUTILITY_DEPTH
                        && staticEval + tuned::FUTILITY_BASE + tuned::FUTILITY_MARGIN * lmrDepth <= alpha)
                    {
                        ++stats::current().futilityPruned;
                        continue;
                    }

                    if (!see::ge(pos, m, -tuned::SEE_QUIET_MARGIN * lmrDepth * lmrDepth))
                    {
                        ++stats::current().seeQuietPruned;
                        continue;
                    }
                }
                else
                {
                    if (!quiet && !checks && !inCheck && lmrDepth < tuned::CAPTURE_FUTILITY_DEPTH
                        && staticEval + tuned::CAPTURE_FUTILITY_BASE + tuned::CAPTURE_FUTILITY_MARGIN * lmrDepth
                                   + pieceValue(typeOf(victimOf(pos, m)))
                               <= alpha)
                    {
                        ++stats::current().futilityPruned;
                        continue;
                    }

                    if (!see::ge(pos, m, -tuned::SEE_CAPTURE_MARGIN * depth))
                    {
                        ++stats::current().seeQuietPruned;
                        continue;
                    }
                }
            }

            // Singular extension extends a table move that beats every alternative by a margin
            int extension = 0;
            if (ply > 0 && ply < 2 * rootDepth && m == ttMove && excluded == Move() && depth >= tuned::SE_DEPTH
                && ttDepth >= depth - 3 && (ttBound == BOUND_LOWER || ttBound == BOUND_EXACT)
                && ttScore > -MATE_THRESHOLD && ttScore < MATE_THRESHOLD)
            {
                const int singularBeta = ttScore - depth * tuned::SE_MARGIN / 8;

                excludedStack[ply] = m;
                const int singularScore =
                    alphaBeta(pos, (depth - 1) / 2, singularBeta - 1, singularBeta, ply, false, cutNode);
                excludedStack[ply] = Move();
                pvLength[ply] = ply;

                if (stopFlag.load(std::memory_order_relaxed))
                    return 0;

                if (singularScore < singularBeta)
                    extension =
                        !pvNode && singularScore < singularBeta - tuned::SE_DOUBLE_MARGIN && doubleExtensions[ply] < 6
                            ? 2
                            : 1;
                else if (singularBeta >= beta)
                    return singularBeta;
                else if (ttScore >= beta || cutNode)
                    extension = -1;
            }
            else if (checks && ply < 2 * rootDepth)
                extension = 1;

            const uint64_t nodesBefore = nodes;
            pos.doMove(m, true);

            moveStack[ply + 1] = m;
            doubleExtensions[ply + 1] = doubleExtensions[ply] + (extension == 2);
            ++legalMoves;
            ++stats::current().movesSearched;
            if (quiet)
                searchedQuiets[searchedQuietCount++] = m;
            else if (!m.isCastling())
                searchedCaptures[searchedCaptureCount++] = m;

            const int newDepth = depth - 1 + extension;

            int score;
            if (legalMoves == 1)
            {
                score = -alphaBeta(pos, newDepth, -beta, -alpha, ply + 1, pvNode, !pvNode && !cutNode);
            }
            else
            {
                // Late move reduction searches later moves shallower and verifies fail highs
                int r = 0;
                if (depth >= 3)
                {
                    if (quiet)
                    {
                        r = lmrTable[std::min(depth, MAX_DEPTH - 1)][std::min(legalMoves, 63)];
                        r += !pvNode + !improving;
                        r -= m == killers[0][ply] || m == killers[1][ply] || m == counter;
                        r += ttCapture;
                        r -= histScore / tuned::LMR_HIST_DIV;
                    }
                    else
                        r = tuned::LMR_CAPTURE_BASE - histScore / tuned::LMR_CAPHIST_DIV;

                    r -= checks + ttPv;
                    if (ply == 0 && sharpEyeSetting && multiPVSetting == 1 && rootVolatility >= SHADOW_MOD_VOLATILITY)
                    {
                        if (m == shadowCandidates[0] || m == shadowCandidates[1])
                            --r;
                        else if (rootVolatility >= SHADOW_HIGH_VOLATILITY && legalMoves <= 6)
                            --r;
                    }
                    r = std::clamp(r, 0, std::max(0, newDepth - 1));
                }
                if (r > 0)
                {
                    ++stats::current().lmrCount;
                    stats::current().lmrReduction += static_cast<uint64_t>(r);
                }

                score = -alphaBeta(pos, newDepth - r, -alpha - 1, -alpha, ply + 1, false, r > 0 || !cutNode);

                if (r > 0 && score > alpha)
                {
                    ++stats::current().lmrFailHigh;
                    ++stats::current().lmrResearch;
                    const uint64_t reSearchStart = nodes;
                    score = -alphaBeta(pos, newDepth, -alpha - 1, -alpha, ply + 1, false, !cutNode);
                    stats::current().lmrResearchNodes += nodes - reSearchStart;
                    if (score > alpha)
                        ++stats::current().lmrVerified;
                    else
                        ++stats::current().lmrRefuted;
                }

                if (pvNode && score > alpha && score < beta)
                    score = -alphaBeta(pos, newDepth, -beta, -alpha, ply + 1, true, false);
            }

            pos.undoMove(m);

            if (ply == 0 && currentMultiPV == 1)
            {
                rootMoveNodes[m.from()][m.to()] += nodes - nodesBefore;
                rootNodesTotal += nodes - nodesBefore;
            }

            if (stopFlag.load(std::memory_order_relaxed))
                return 0;

            if (ply == 0 && workerId == 0 && showRefutations && !refutationSent && bestScore > -INF
                && score < bestScore)
            {
                Move line[MAX_PLY];
                int length = 1;
                line[0] = m;
                for (int i = ply + 1; i < pvLength[ply + 1] && length < MAX_PLY; ++i)
                    line[length++] = pvTable[ply + 1][i];
                printRefutation(line, length);
                refutationSent = true;
            }

            if (score > bestScore)
            {
                bestScore = score;
                bestMove = m;

                if (score > alpha)
                {
                    alpha = score;
                    if (ply == 0)
                        rootBestScore = score;

                    pvTable[ply][ply] = m;
                    for (int j = ply + 1; j < pvLength[ply + 1]; ++j)
                        pvTable[ply][j] = pvTable[ply + 1][j];
                    pvLength[ply] = pvLength[ply + 1];

                    if (alpha >= beta)
                    {
                        ++stats::current().cutNodes;
                        if (legalMoves == 1)
                            ++stats::current().firstCutoffs;
                        if (legalMoves <= 3)
                            ++stats::current().earlyCutoffs;
                        if (ttMove != Move() && m == ttMove)
                            ++stats::current().ttMoveCutoffs;

                        updateCutoffHistories(pos, m, prevMove, depth + (!inCheck && staticEval <= score), ply, quiet,
                                              searchedQuiets, searchedQuietCount, searchedCaptures,
                                              searchedCaptureCount);
                        break;
                    }
                }
            }
        }

        if (legalMoves == 0)
        {
            if (excluded != Move() || rootFiltered)
                return alpha;
            const int score = inCheck ? -MATE + ply : drawScore(pos);
            tt::store(key, Move(), score, depth, BOUND_EXACT, ply, NO_EVAL, ttPv);
            return score;
        }

        if (excluded == Move() && !rootFiltered)
        {
            int bound;
            if (bestScore <= originalAlpha)
                bound = BOUND_UPPER;
            else if (bestScore >= beta)
                bound = BOUND_LOWER;
            else
                bound = BOUND_EXACT;

            tt::store(key, bound == BOUND_UPPER ? Move() : bestMove, bestScore, depth, bound, ply, rawEval, ttPv);

            if (!inShadowSearch && !inCheck && (bound == BOUND_UPPER || !movegen::isTactical(pos, bestMove))
                && !(bound == BOUND_LOWER && bestScore <= staticEval)
                && !(bound == BOUND_UPPER && bestScore >= staticEval) && bestScore > -MATE_THRESHOLD
                && bestScore < MATE_THRESHOLD)
                updateCorrections(pos, bestScore - staticEval, depth);
        }

        return bestScore;
    }

    // Searches tactical moves until the position is quiet
    int quiescence(Position &pos, int alpha, int beta, int ply)
    {
        ++stats::current().qnodes;

        // As in alphaBeta, reset the PV slot before any early return.
        pvLength[ply] = ply;

        if (ply >= MAX_PLY - 1)
            return evaluate::evaluate(pos);

        if ((++nodes & 2047) == 0)
            checkTime();
        if (stopFlag.load(std::memory_order_relaxed))
            return 0;

        if (ply > seldepth)
            seldepth = ply;

        const Color us = pos.sideToMove;
        movegen::Legality legality = movegen::legality(pos);
        const bool inCheck = legality.checkers != 0;
        const uint64_t key = pos.zobristKey;
        const int originalAlpha = alpha;

        const Move prevMove = moveStack[ply];
        const Move counter = prevMove == Move() ? Move() : counterMoveEntry(us, prevMove);

        if ((pos.halfmoveClock >= 100 && !isCheckmated(pos)) || pos.isRepetition(ply) || isInsufficientMaterial(pos))
            return drawScore(pos);

        const tt::Entry *tte = tt::probe(key);
        const bool ttPv = tte != nullptr && tte->pv();
        Move ttMove{};
        int ttEval = NO_EVAL;
        int ttScore = 0;
        int ttBound = BOUND_NONE;
        if (tte != nullptr)
        {
            ttMove = tte->move;
            ttEval = tte->eval;
            ttScore = tt::scoreFromTT(tte->score, ply);
            ttBound = tte->bound();
            const bool mate = ttScore >= MATE_THRESHOLD || ttScore <= -MATE_THRESHOLD;
            const bool pvNode = beta - alpha > 1;
            if ((ttBound == BOUND_EXACT || (ttBound == BOUND_LOWER && ttScore >= beta)
                 || (ttBound == BOUND_UPPER && ttScore <= alpha))
                && (!pvNode || !mate || hasMateProof(pos, ply, ttScore)))
                return ttScore;
        }

        int rawEval = NO_EVAL;
        int standPat = NO_EVAL;
        int bestScore = -MATE + ply;
        if (!inCheck)
        {
            rawEval = ttEval != NO_EVAL ? ttEval : evaluate::evaluate(pos);
            standPat = correctedEval(pos, rawEval);
            bestScore = standPat;
            if (ttBound != BOUND_NONE && ttScore > -MATE_THRESHOLD && ttScore < MATE_THRESHOLD
                && (ttBound == BOUND_EXACT || (ttBound == BOUND_LOWER && ttScore > standPat)
                    || (ttBound == BOUND_UPPER && ttScore < standPat)))
                bestScore = ttScore;
            if (bestScore >= beta)
            {
                ++stats::current().standPatCutoffs;
                if (ttBound == BOUND_NONE)
                    tt::store(key, Move(), standPat, 0, BOUND_LOWER, ply, rawEval);
                return bestScore;
            }
            if (bestScore > alpha)
                alpha = bestScore;
        }

        MoveList list;
        if (inCheck)
            movegen::generateEvasions(pos, legality, list);
        else
            movegen::generateTacticalMoves(pos, list);

        setContinuationRows(pos, ply);

        MovePicker picker;
        picker.init(pos, list, ttMove, counter, ply, !inCheck);

        const int futilityBase = standPat + tuned::QS_FUTILITY_MARGIN;
        CheckInfo checkInfo;
        Move bestMove{};
        int legalMoves = 0;
        for (Move m = picker.next(pos); m != Move(); m = picker.next(pos))
        {
            tt::prefetch(pos.keyAfter(m));
            if (!inCheck)
            {
                const int seeScore = picker.lastSeeValid ? picker.lastSee : (see::ge(pos, m, 0) ? 1 : -1);
                if (seeScore < 0)
                {
                    ++stats::current().seeRejects;
                    continue;
                }

                if (!m.isPromotion() && !givesCheck(pos, m, checkInfo))
                {
                    const int futility = futilityBase + pieceValue(typeOf(victimOf(pos, m)));
                    if (futility <= alpha)
                    {
                        bestScore = std::max(bestScore, futility);
                        continue;
                    }
                    if (futilityBase <= alpha && !see::ge(pos, m, 1))
                    {
                        bestScore = std::max(bestScore, futilityBase);
                        continue;
                    }
                }
            }
            else if (bestScore > -MATE_THRESHOLD && !movegen::isTactical(pos, m))
                continue;

            if (!movegen::isLegal(pos, m, legality))
                continue;
            pos.doMove(m, true);

            moveStack[ply + 1] = m;
            ++legalMoves;
            const int score = -quiescence(pos, -beta, -alpha, ply + 1);
            pos.undoMove(m);

            if (stopFlag.load(std::memory_order_relaxed))
                return 0;

            if (score > bestScore)
            {
                bestScore = score;
                if (score > alpha)
                {
                    alpha = score;
                    bestMove = m;
                    pvTable[ply][ply] = m;
                    for (int j = ply + 1; j < pvLength[ply + 1]; ++j)
                        pvTable[ply][j] = pvTable[ply + 1][j];
                    pvLength[ply] = pvLength[ply + 1];

                    if (score >= beta)
                    {
                        ++stats::current().qsearchCutoffs;
                        break;
                    }
                }
            }
        }

        if (inCheck && legalMoves == 0)
            return -MATE + ply;

        const int bound = bestScore >= beta ? BOUND_LOWER : bestScore > originalAlpha ? BOUND_EXACT : BOUND_UPPER;
        tt::store(key, bestMove, bestScore, 0, bound, ply, rawEval, ttPv);
        return bestScore;
    }

    // Searches the root at the given depth, widening the aspiration window after a fail.
    int aspirationSearch(Position &pos, int depth, int prevScore)
    {
        constexpr int INITIAL_DELTA = 16;
        constexpr int ASPIRATION_MIN_DEPTH = 4;

        int delta = INITIAL_DELTA;
        int alpha = -INF;
        int beta = INF;

        // Skip the narrow window for mate scores and shallow depths.
        if (depth >= ASPIRATION_MIN_DEPTH && prevScore > -MATE_THRESHOLD && prevScore < MATE_THRESHOLD)
        {
            alpha = std::max(-INF, prevScore - delta);
            beta = std::min(INF, prevScore + delta);
        }

        partialPvLength = 0;
        const bool isMain = workerId == 0 && currentMultiPV == 1;
        if (isMain)
        {
            aspirationFails = 0;
            aspirationFailLows = 0;
        }

        while (true)
        {
            const int score = alphaBeta(pos, depth, alpha, beta, 0, true, false);

            if (pvLength[0] > 0)
            {
                partialPvLength = pvLength[0];
                std::copy(pvTable[0], pvTable[0] + pvLength[0], partialPv);
                partialScore = rootBestScore;
                partialLowerBound = rootBestScore >= beta;
            }

            if (stopFlag.load(std::memory_order_relaxed))
                return score;

            if (score <= alpha)
            {
                if (alpha <= -INF)
                {
                    if (isMain)
                        manager::rootFailing(false);
                    return score;
                }
                if (isMain)
                {
                    manager::rootFailing(true);
                    ++aspirationFails;
                    ++aspirationFailLows;
                    if (sharpEyeSetting && multiPVSetting == 1)
                        rootVolatility = std::max(rootVolatility, SHADOW_MOD_VOLATILITY);
                }
                // On a fail-low, lower alpha and tighten beta toward the score.
                beta = (alpha + beta) / 2;
                alpha = (score <= -MATE_THRESHOLD) ? -INF : std::max(-INF, score - delta);
            }
            else if (score >= beta)
            {
                if (isMain)
                    ++aspirationFails;
                beta = (score >= MATE_THRESHOLD) ? INF : std::min(INF, score + delta);
            }
            else
            {
                if (isMain)
                    manager::rootFailing(false);
                return score;
            }

            delta += delta / 2;
        }
    }

    // Extends a PV with table moves and stops at repetitions
    int extendPVFromTT(Position &pos, Move *pv, int length)
    {
        uint64_t seen[MAX_PLY + 1];
        int seenCount = 0;
        int played = 0;
        bool complete = true;

        seen[seenCount++] = pos.zobristKey;

        for (int i = 0; i < length && played < MAX_PLY - 1; ++i)
        {
            if (!pos.doMove(pv[i]))
            {
                complete = false;
                break;
            }
            seen[seenCount++] = pos.zobristKey;
            ++played;
        }

        while (complete && played < MAX_PLY - 1)
        {
            const tt::Entry *e = tt::probe(pos.zobristKey);
            if (e == nullptr || e->move == Move())
                break;

            const Move m = e->move;
            if (!pos.doMove(m))
                break;

            bool repeated = pos.isRepetition(played + 1);
            for (int i = 0; i < seenCount && !repeated; ++i)
                if (seen[i] == pos.zobristKey)
                    repeated = true;
            if (repeated)
            {
                pos.undoMove(m);
                break;
            }

            seen[seenCount++] = pos.zobristKey;
            pv[played++] = m;
        }

        for (int i = played - 1; i >= 0; --i)
            pos.undoMove(pv[i]);

        return played;
    }

    // Publishes the best line of an interrupted iteration
    void adoptPartialLine(Position &pos, int depth, std::chrono::steady_clock::time_point start)
    {
        Move previousBest;
        {
            std::lock_guard<std::mutex> lock(bestMutex);
            previousBest = finalBestMove;
        }

        partialPvLength = extendPVFromTT(pos, partialPv, partialPvLength);

        if (!silentOutput && partialPv[0] != previousBest)
        {
            const long long elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
            const uint64_t reported =
                searchedNodes.load(std::memory_order_relaxed) + static_cast<uint64_t>(nodes & 2047);
            std::lock_guard<std::mutex> lock(outputMutex);
            printInfoLocked(depth, partialScore, reported, elapsed, partialPv, partialPvLength, 1, partialLowerBound);
        }

        std::lock_guard<std::mutex> lock(bestMutex);
        finalBestMove = partialPv[0];
        finalPonderMove = partialPvLength > 1 ? partialPv[1] : Move();
    }

    // Holds the bestmove until stop or ponderhit as UCI requires
    void waitForStop()
    {
        if (activeLimits.infinite)
        {
            while (!stopRequested.load(std::memory_order_relaxed))
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return;
        }

        if (ponderFlag.load(std::memory_order_relaxed) && !ponderHitFlag.load(std::memory_order_relaxed))
        {
            while (!stopRequested.load(std::memory_order_relaxed) && !ponderHitFlag.load(std::memory_order_relaxed))
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    // Clears the per thread tables before a new search
    void resetWorkerState()
    {
        nodes = 0;
        seldepth = 0;
        std::memset(killers, 0, sizeof(killers));
        std::memset(history, 0, sizeof(history));
        std::memset(captureHistory, 0, sizeof(captureHistory));
        acquireHistorySlices();
        std::fill(moveStack, moveStack + MAX_PLY + 2, Move());
        std::fill(excludedStack, excludedStack + MAX_PLY + 2, Move());
        doubleExtensions[0] = 0;
        std::memset(pvTable, 0, sizeof(pvTable));
        std::memset(pvLength, 0, sizeof(pvLength));
        excludedRootMoves.clear();
        stats::current() = stats::Tally{};
        std::memset(rootMoveNodes, 0, sizeof(rootMoveNodes));
        rootNodesTotal = 0;
        rootVolatility = 0.0;
        shadowCandidates[0] = Move();
        shadowCandidates[1] = Move();
        aspirationFails = 0;
        aspirationFailLows = 0;
        inShadowSearch = false;
    }

    // Share of the root nodes spent below the given move
    double rootMoveEffort(Move m)
    {
        if (rootNodesTotal == 0)
            return 0.0;
        return static_cast<double>(rootMoveNodes[m.from()][m.to()]) / static_cast<double>(rootNodesTotal);
    }

    constexpr int INSTANT_FORCED_DEPTH = 8;
    constexpr int INSTANT_RECAPTURE_DEPTH = 10;
    constexpr int INSTANT_STABLE_ITERATIONS = 2;
    constexpr int INSTANT_MARGIN = INTERNAL_PAWN * 3 / 2;
    constexpr int INSTANT_MAX_DROP = INTERNAL_PAWN / 4;
    constexpr double INSTANT_TIME_SHARE = 0.25;
    constexpr int INSTANT_MATE_DEPTH_SLACK = 2;
    constexpr int INSTANT_MATE_STABLE_ITERATIONS = 1;

    bool instantAllowed()
    {
        return instant::enabled() && !analyseMode && multiPVSetting == 1 && mateGoal == 0 && activeLimits.depth == 0
               && activeLimits.nodes == 0 && activeLimits.softNodes == 0 && activeLimits.searchmoves.empty()
               && manager::budgeted();
    }

    bool alternativesFailBelow(Position &pos, int depth, Move best, int beta)
    {
        const int savedMultiPV = currentMultiPV;
        const bool savedRefutation = refutationSent;
        currentMultiPV = 0;
        refutationSent = true;
        excludedStack[0] = best;
        const int score = alphaBeta(pos, depth / 2 + 2, beta - 1, beta, 0, false, false);
        excludedStack[0] = Move();
        pvLength[0] = 0;
        currentMultiPV = savedMultiPV;
        refutationSent = savedRefutation;
        return !stopFlag.load(std::memory_order_relaxed) && score < beta;
    }

    bool deliversMate(const Position &pos, int depth, const RootLine &line, int scoreDrop, int stableIterations)
    {
        if (line.score < MATE_THRESHOLD || scoreDrop > 0 || stableIterations < INSTANT_MATE_STABLE_ITERATIONS)
            return false;

        const int plies = MATE - line.score;
        if (plies > line.pvLength || depth < plies + INSTANT_MATE_DEPTH_SLACK)
            return false;

        Position probe = pos;
        for (int i = 0; i < plies; ++i)
            if (probe.halfmoveClock >= 100 || !probe.doMove(line.pv[i]) || probe.isRepetition(i + 1))
                return false;
        return isCheckmated(probe);
    }

    instant::Kind playsInstantly(Position &pos, int depth, const RootLine &line, int scoreDrop, int stableIterations,
                                 double volatility, int pvGap, bool hasPvGap)
    {
        if (!instantAllowed())
            return instant::Kind::NONE;

        if (deliversMate(pos, depth, line, scoreDrop, stableIterations))
            return instant::Kind::MATE;

        const Move best = line.move;
        const int score = line.score;
        const instant::Kind kind = instant::kindOf(best);
        if (kind == instant::Kind::NONE)
            return instant::Kind::NONE;

        if (kind == instant::Kind::FORCED)
            return depth >= INSTANT_FORCED_DEPTH ? kind : instant::Kind::NONE;

        if (depth < INSTANT_RECAPTURE_DEPTH || stableIterations < INSTANT_STABLE_ITERATIONS
            || scoreDrop > INSTANT_MAX_DROP || score >= MATE_THRESHOLD || score <= -MATE_THRESHOLD
            || volatility >= SHADOW_MOD_VOLATILITY || (hasPvGap && pvGap < INSTANT_MARGIN))
            return instant::Kind::NONE;

        const double share = static_cast<double>(manager::optimumMs()) * INSTANT_TIME_SHARE;
        if (static_cast<double>(manager::elapsedMs()) > share)
            return instant::Kind::NONE;

        return alternativesFailBelow(pos, depth, best, score - INSTANT_MARGIN) ? kind : instant::Kind::NONE;
    }

    void reportInstant(instant::Kind kind)
    {
        if (silentOutput)
            return;
        std::lock_guard<std::mutex> lock(outputMutex);
        std::cout << "info string instant " << instant::name(kind) << std::endl;
    }

    // Sorts MultiPV lines by score and keeps ties in search order
    void sortRootLines(RootLine *lines, int lineCount)
    {
        for (int i = 1; i < lineCount; ++i)
        {
            const RootLine key = lines[i];
            int j = i - 1;
            while (j >= 0 && lines[j].score < key.score)
            {
                lines[j + 1] = lines[j];
                --j;
            }
            lines[j + 1] = key;
        }
    }

    int countRootLegalMoves(const Position &pos)
    {
        MoveList list;
        movegen::generatePseudoLegalMoves(pos, list);
        movegen::Legality legality = movegen::legality(pos);
        int count = 0;
        for (int i = 0; i < list.size; ++i)
            if (inSearchMoves(list.moves[i]) && movegen::isLegal(pos, list.moves[i], legality))
                ++count;
        return count;
    }

    int scoreSwing(int current, int previous)
    {
        const bool curMate = current >= MATE_THRESHOLD || current <= -MATE_THRESHOLD;
        const bool prevMate = previous >= MATE_THRESHOLD || previous <= -MATE_THRESHOLD;
        if (curMate && prevMate)
            return (current > 0) == (previous > 0) ? 0 : SHADOW_SWING_REF * 2;
        if (curMate != prevMate)
            return SHADOW_SWING_REF * 2;
        return std::abs(current - previous);
    }

    // Single-pass bounded search for a reduced-depth shadow PV line.
    // Fails low cheaply when no rival reaches minAlpha, or fails high above PV #1.
    int shadowSearch(Position &pos, int depth, int minAlpha, int pv1Score)
    {
        const int cap = std::max(pv1Score, minAlpha);
        const int beta = cap >= MATE_THRESHOLD ? INF : std::min(INF, cap + 64);
        inShadowSearch = true;
        const int score = alphaBeta(pos, depth, minAlpha, beta, 0, true, false);
        inShadowSearch = false;
        return score;
    }

    // Verifies a promising shadow candidate at full depth; promotes it if it beats PV #1.
    bool verifyRootMove(Position &pos, int depth, Move candMove, int pv1Score, RootLine &promoted)
    {
        const uint64_t nodesBefore = nodes;
        ++stats::current().shadowVerifies;

        rootDepth = depth;
        seldepth = 0;

        const int extension = givesCheck(pos, candMove) ? 1 : 0;
        const int newDepth = depth - 1 + extension;

        pos.doMove(candMove, true);
        moveStack[1] = candMove;
        doubleExtensions[1] = 0;

        int score = -alphaBeta(pos, newDepth, -pv1Score - 1, -pv1Score, 1, false, true);
        if (!stopFlag.load(std::memory_order_relaxed) && score > pv1Score)
            score = -alphaBeta(pos, newDepth, -INF, -pv1Score, 1, true, false);

        pos.undoMove(candMove);

        const uint64_t spent = nodes - nodesBefore;
        stats::current().shadowNodes += spent;

        if (stopFlag.load(std::memory_order_relaxed) || score <= pv1Score)
            return false;

        rootMoveNodes[candMove.from()][candMove.to()] += spent;
        rootNodesTotal += spent;

        promoted.move = candMove;
        promoted.score = score;
        promoted.seldepth = seldepth;
        promoted.pv[0] = candMove;
        int length = 1;
        for (int i = 1; i < pvLength[1] && length < MAX_PLY; ++i)
            promoted.pv[length++] = pvTable[1][i];
        promoted.pvLength = extendPVFromTT(pos, promoted.pv, length);
        return true;
    }

    // Tracks score volatility and runs reduced-depth PV #2 / PV #3 searches when MultiPV == 1.
    struct ShadowTracker
    {
        double swingEma = 0.0;
        double flipEma = 0.0;
        double volatility = 0.0;
        int prevDelta = 0;
        bool hasPrevDelta = false;
        Move prevBestMove{};
        Move prevMoves[SHADOW_PV_COUNT]{};
        int prevScores[SHADOW_PV_COUNT]{};
        bool hasPrev[SHADOW_PV_COUNT]{};
        int lastShadowJump = 0;
        int lastPvGap = 0;
        bool hasLastPvGap = false;
        bool dominant = false;
        int lastCalmDepth = 0;
        Move lastCalmPV1{};

        void updateFromPV1(int depth, Move bestMove, int score, int prevScore)
        {
            int swing = 0;
            bool oscillated = false;
            bool flipped = false;

            if (depth >= 2)
            {
                swing = scoreSwing(score, prevScore);
                swingEma = 0.6 * static_cast<double>(swing) + 0.4 * swingEma;

                const int delta = score - prevScore;
                const bool nonMate = score > -MATE_THRESHOLD && score < MATE_THRESHOLD && prevScore > -MATE_THRESHOLD
                                     && prevScore < MATE_THRESHOLD;
                if (nonMate && hasPrevDelta && std::abs(delta) >= SHADOW_OSCILLATION_MIN
                    && std::abs(prevDelta) >= SHADOW_OSCILLATION_MIN && ((delta > 0) != (prevDelta > 0)))
                    oscillated = true;
                if (nonMate)
                {
                    prevDelta = delta;
                    hasPrevDelta = true;
                }
                else
                    hasPrevDelta = false;

                flipped = bestMove != Move() && prevBestMove != Move() && bestMove != prevBestMove;
            }

            prevBestMove = bestMove;
            flipEma = flipped ? std::min(1.0, flipEma * 0.5 + 0.65) : flipEma * 0.6;

            const double swingTerm =
                std::min(1.0, std::max(static_cast<double>(swing), swingEma) / static_cast<double>(SHADOW_SWING_REF));
            const double aspTerm = std::min(1.0, 0.35 * static_cast<double>(aspirationFails)
                                                     + 0.25 * static_cast<double>(aspirationFailLows));
            const double shadowTerm =
                std::min(1.0, static_cast<double>(lastShadowJump) / static_cast<double>(SHADOW_SWING_REF));
            const double oscTerm = oscillated ? 0.30 : 0.0;
            const double tensionTerm =
                (swing >= SHADOW_OSCILLATION_MIN || aspirationFails > 0) ? 0.10 * manager::tension() : 0.0;
            const double flipWeight = swing >= SHADOW_OSCILLATION_MIN ? 0.20 : 0.10;

            volatility = std::clamp(0.40 * swingTerm + 0.25 * aspTerm + flipWeight * flipEma + 0.20 * shadowTerm
                                        + tensionTerm + oscTerm,
                                    0.0, 1.0);
            rootVolatility = volatility;
        }

        int shadowDepthFor(int depth) const
        {
            if (volatility >= SHADOW_HIGH_VOLATILITY)
                return std::max(2, std::min(depth - SHADOW_HIGH_REDUCTION, (depth * 3) / 4));
            if (volatility >= SHADOW_MOD_VOLATILITY)
                return std::max(2, std::min(depth - SHADOW_MOD_REDUCTION, (depth * 2) / 3));
            return std::max(2, std::min(depth - SHADOW_CALM_REDUCTION, depth / 2 + 1));
        }

        bool findPrevScore(Move m, int &outScore) const
        {
            for (int i = 0; i < SHADOW_PV_COUNT; ++i)
                if (hasPrev[i] && prevMoves[i] == m)
                {
                    outScore = prevScores[i];
                    return true;
                }
            return false;
        }

        void run(Position &pos, int depth, int rootLegalMoves, RootLine &pv1)
        {
            if (depth < SHADOW_MIN_DEPTH || rootLegalMoves < 2 || pv1.move == Move() || pv1.score >= MATE_THRESHOLD
                || stopFlag.load(std::memory_order_relaxed) || !manager::shadowAllowed(volatility))
                return;

            const int shadowDepth = shadowDepthFor(depth);
            const bool calm = volatility < SHADOW_MOD_VOLATILITY;
            if (calm && shadowDepth == lastCalmDepth && pv1.move == lastCalmPV1)
                return;

            const int targetShadows = std::min(SHADOW_PV_COUNT, rootLegalMoves - 1);

            const bool savedRefutation = refutationSent;
            const int savedSeldepth = pv1.seldepth;
            refutationSent = true;

            Move iterMoves[SHADOW_PV_COUNT]{};
            int iterScores[SHADOW_PV_COUNT]{};
            int iterCount = 0;
            bool failedLowAll = false;
            int appliedFloor = SHADOW_FLOOR_CALM;

            for (int s = 0; s < targetShadows; ++s)
            {
                if (stopFlag.load(std::memory_order_relaxed))
                    break;

                const int floor = volatility >= SHADOW_MOD_VOLATILITY ? SHADOW_FLOOR_VOLATILE : SHADOW_FLOOR_CALM;
                appliedFloor = floor;
                const int minAlpha =
                    pv1.score <= -MATE_THRESHOLD ? -MATE_THRESHOLD : std::max(-MATE_THRESHOLD, pv1.score - floor);

                const int lineDepth = std::max(2, shadowDepth - s);
                currentMultiPV = s + 2;
                rootDepth = lineDepth;
                seldepth = 0;

                const uint64_t startNodes = nodes;
                const int candScore = shadowSearch(pos, lineDepth, minAlpha, pv1.score);
                stats::current().shadowNodes += nodes - startNodes;
                ++stats::current().shadowSearches;

                if (stopFlag.load(std::memory_order_relaxed))
                    break;

                if (candScore <= minAlpha || pvLength[0] <= 0)
                {
                    if (s == 0)
                        failedLowAll = true;
                    break;
                }

                const Move candMove = pvTable[0][0];
                excludedRootMoves.push_back(candMove);

                const int slot = iterCount++;
                iterMoves[slot] = candMove;
                iterScores[slot] = candScore;

                const bool beatsPV1 = candScore > pv1.score;
                const bool tiedAndVolatile = volatility >= SHADOW_HIGH_VOLATILITY && pv1.score < MATE_THRESHOLD
                                             && candScore >= pv1.score - SHADOW_VERIFY_MARGIN;
                if (beatsPV1 || tiedAndVolatile)
                {
                    RootLine promoted;
                    if (verifyRootMove(pos, depth, candMove, pv1.score, promoted))
                    {
                        ++stats::current().shadowPromotions;

                        // Demote the previous PV #1 into this shadow slot.
                        iterMoves[slot] = pv1.move;
                        iterScores[slot] = pv1.score;
                        pv1 = promoted;
                        prevBestMove = pv1.move;

                        tt::store(pos.zobristKey, pv1.move, pv1.score, depth, BOUND_EXACT, 0, NO_EVAL, true);

                        volatility = std::min(1.0, volatility + 0.35);
                        rootVolatility = volatility;

                        if (mateGoal > 0 && pv1.score >= MATE_THRESHOLD && (MATE - pv1.score + 1) / 2 <= mateGoal)
                        {
                            stopFlag.store(true, std::memory_order_relaxed);
                            break;
                        }
                    }
                }
            }

            currentMultiPV = 1;
            rootDepth = depth;
            refutationSent = savedRefutation;
            seldepth = pv1.seldepth > 0 ? pv1.seldepth : savedSeldepth;

            if (failedLowAll)
            {
                for (int i = 0; i < SHADOW_PV_COUNT; ++i)
                {
                    shadowCandidates[i] = Move();
                    prevMoves[i] = Move();
                    hasPrev[i] = false;
                }
                lastShadowJump = 0;
                lastPvGap = appliedFloor;
                hasLastPvGap = true;
                dominant = true;
                lastCalmDepth = calm ? shadowDepth : 0;
                lastCalmPV1 = calm ? pv1.move : Move();
                return;
            }

            if (iterCount == 0)
                return;

            int maxJump = 0;
            int bestShadowScore = -INF;
            for (int i = 0; i < SHADOW_PV_COUNT; ++i)
            {
                if (i < iterCount)
                {
                    int prevSc = 0;
                    if (findPrevScore(iterMoves[i], prevSc))
                        maxJump = std::max(maxJump, scoreSwing(iterScores[i], prevSc));
                    else if (hasPrev[i])
                        maxJump = std::max(maxJump, scoreSwing(iterScores[i], prevScores[i]));

                    bestShadowScore = std::max(bestShadowScore, iterScores[i]);
                    shadowCandidates[i] = iterMoves[i];
                    prevMoves[i] = iterMoves[i];
                    prevScores[i] = iterScores[i];
                    hasPrev[i] = true;
                }
                else
                {
                    shadowCandidates[i] = Move();
                    prevMoves[i] = Move();
                    hasPrev[i] = false;
                }
            }

            lastShadowJump = maxJump;
            lastPvGap = pv1.score - bestShadowScore;
            hasLastPvGap = true;
            dominant = false;
            lastCalmDepth = calm ? shadowDepth : 0;
            lastCalmPV1 = calm ? pv1.move : Move();
        }
    };

    // Deepens the search one ply at a time and applies the time rules per iteration
    void iterativeDeepening(Position &pos)
    {
        resetWorkerState();

        // Checkmate or stalemate at the root leaves nothing to search.
        const int rootLegalMoves = countRootLegalMoves(pos);
        const bool rootHasLegalMove = rootLegalMoves > 0;

        const bool isMain = (workerId == 0);

        if (isMain && rootHasLegalMove)
        {
            const tt::Entry *e = tt::probe(pos.zobristKey);
            if (e != nullptr && e->move != Move() && inSearchMoves(e->move))
            {
                const int s = tt::scoreFromTT(e->score, 0);
                if ((s >= MATE_THRESHOLD || s <= -MATE_THRESHOLD) && hasMateProof(pos, 0, s))
                {
                    seldepth = pvLength[0];
                    printInfo(1, s, searchedNodes.load(std::memory_order_relaxed), 0, pvTable[0], pvLength[0]);
                    std::lock_guard<std::mutex> lock(bestMutex);
                    if (1 > completedDepth)
                    {
                        completedDepth = 1;
                        finalScore = s;
                        finalBestMove = pvTable[0][0];
                        finalPonderMove = Move();
                    }
                }
            }
        }

        const auto start = std::chrono::steady_clock::now();
        int previousScore = 0;
        int lastCompletedScore = 0;

        Move stableMove{};
        int stableIterations = 0;
        int scoreDrop = 0;
        ShadowTracker shadow;

        for (int depth = 1; depth <= maxDepth; ++depth)
        {
            if (!isMain && depth > 1 && depth < maxDepth)
            {
                const int pattern = (workerId - 1) % SKIP_PATTERNS;
                if (((depth + SKIP_PHASE[pattern]) / SKIP_SIZE[pattern]) % 2 != 0)
                    continue;
            }

            const int mpvCount = isMain ? multiPVSetting : 1;
            const int64_t iterationStart = manager::elapsedMs();
            excludedRootMoves.clear();
            refutationSent = false;

            RootLine lines[search::MULTIPV_MAX];
            int lineCount = 0;
            bool stoppedIteration = false;

            for (int mpv = 1; mpv <= mpvCount; ++mpv)
            {
                currentMultiPV = mpv;
                rootDepth = depth;
                seldepth = 0;
                const int score = (mpv == 1) ? aspirationSearch(pos, depth, previousScore)
                                             : alphaBeta(pos, depth, -INF, INF, 0, true, false);

                if (stopFlag.load(std::memory_order_relaxed))
                {
                    stoppedIteration = true;
                    if (isMain && mpv == 1 && partialPvLength > 0)
                        adoptPartialLine(pos, depth, start);
                    break;
                }

                if (pvLength[0] <= 0)
                {
                    if (mpv == 1)
                    {
                        RootLine &line = lines[lineCount++];
                        line.score = score;
                        line.seldepth = seldepth;
                    }
                    break;
                }

                RootLine &line = lines[lineCount++];
                line.move = pvTable[0][0];
                line.score = score;
                line.seldepth = seldepth;
                line.pvLength = extendPVFromTT(pos, pvTable[0], pvLength[0]);
                for (int i = 0; i < line.pvLength; ++i)
                    line.pv[i] = pvTable[0][i];

                if (mateGoal > 0 && score >= MATE_THRESHOLD && (MATE - score + 1) / 2 <= mateGoal)
                {
                    stoppedIteration = true;
                    stopFlag.store(true, std::memory_order_relaxed);
                    break;
                }

                excludedRootMoves.push_back(line.move);
            }

            if (lineCount > 0)
            {
                sortRootLines(lines, lineCount);

                if (isMain && sharpEyeSetting && multiPVSetting == 1 && !stoppedIteration)
                {
                    shadow.updateFromPV1(depth, lines[0].move, lines[0].score, previousScore);
                    shadow.run(pos, depth, rootLegalMoves, lines[0]);
                    manager::observeShadow(shadow.volatility, shadow.lastPvGap, shadow.hasLastPvGap, shadow.dominant);
                }

                scoreDrop = previousScore - lines[0].score;
                previousScore = lines[0].score;
                lastCompletedScore = lines[0].score;

                if (isMain)
                {
                    const bool completeSet = !stoppedIteration || lineCount == mpvCount;
                    if (completeSet && !silentOutput)
                    {
                        const long long elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                      std::chrono::steady_clock::now() - start)
                                                      .count();
                        // Report aggregate nodes plus the unflushed batch so nps scales with
                        // thread count and shallow searches do not report zero.
                        const uint64_t reported =
                            searchedNodes.load(std::memory_order_relaxed) + static_cast<uint64_t>(nodes & 2047);
                        std::lock_guard<std::mutex> lock(outputMutex);
                        for (int i = 0; i < lineCount; ++i)
                        {
                            seldepth = lines[i].seldepth;
                            printInfoLocked(depth, lines[i].score, reported, elapsed, lines[i].pv, lines[i].pvLength,
                                            i + 1);
                        }
                        seldepth = lines[0].seldepth;
                    }

                    std::lock_guard<std::mutex> lock(bestMutex);
                    if (depth > completedDepth)
                    {
                        completedDepth = depth;
                        finalScore = lines[0].score;
                        finalBestMove = lines[0].move;
                        finalPonderMove = lines[0].pvLength > 1 ? lines[0].pv[1] : Move();
                    }
                }
            }

            if (stopFlag.load(std::memory_order_relaxed))
                break;

            if (!rootHasLegalMove)
                break;

            if (isMain && depth >= 4 && !activeLimits.infinite
                && !(ponderFlag.load(std::memory_order_relaxed) && !ponderHitFlag.load(std::memory_order_relaxed)))
            {
                const Move iterationBest = lineCount > 0 ? lines[0].move : Move();
                if (iterationBest == stableMove)
                    ++stableIterations;
                else
                {
                    stableMove = iterationBest;
                    stableIterations = 0;
                }

                manager::observe(previousScore, scoreDrop, stableIterations, rootMoveEffort(iterationBest));

                const instant::Kind instantKind =
                    lineCount > 0 ? playsInstantly(pos, depth, lines[0], scoreDrop, stableIterations, shadow.volatility,
                                                   shadow.lastPvGap, shadow.hasLastPvGap)
                                  : instant::Kind::NONE;
                if (instantKind != instant::Kind::NONE)
                {
                    reportInstant(instantKind);
                    stopFlag.store(true, std::memory_order_relaxed);
                }
                else if (manager::budgeted()
                         && manager::shouldStop(pos, previousScore, scoreDrop, stableIterations, depth,
                                                manager::elapsedMs() - iterationStart))
                    stopFlag.store(true, std::memory_order_relaxed);
            }

            if (isMain && activeLimits.softNodes > 0
                && searchedNodes.load(std::memory_order_relaxed) + (nodes & 2047)
                       >= static_cast<uint64_t>(activeLimits.softNodes))
                stopFlag.store(true, std::memory_order_relaxed);

            if (depth >= maxDepth)
                break;
        }

        if (isMain && completedDepth > 0)
            manager::recordScore(lastCompletedScore, completedDepth);

        globalNodes.fetch_add(nodes, std::memory_order_relaxed);

        stats::Tally &tally = stats::current();
        tally.nodes = nodes;
        stats::record(workerId, seldepth, isMain ? completedDepth : 0);

        waitForStop();
    }

    // Thread entry where the main thread stops the helpers when it finishes
    void worker(Position *pos, int id)
    {
        workerId = id;
        iterativeDeepening(*pos);
        if (id == 0)
            stopFlag.store(true, std::memory_order_relaxed);
    }
}

int search::clampOption(const char *name, int value, int minValue, int maxValue)
{
    const int clamped = std::clamp(value, minValue, maxValue);
    if (clamped != value)
    {
        std::lock_guard<std::mutex> lock(outputMutex);
        std::cout << "info string " << name << " value " << value << " is out of range [" << minValue << ", "
                  << maxValue << "], set to " << clamped << std::endl;
    }
    return clamped;
}

void search::init()
{
    movegen::init();
    endgame::init();
    initReductions();
    tt::resize(static_cast<size_t>(hashSizeMb));
}

void search::clear()
{
    tt::clear();
    clearHistorySlices();
    manager::reset();
}

void search::prepare(const Position &root, const SearchLimits &limits)
{
    activeLimits = limits;

    // A searchmoves list with no legal move would leave the root empty.
    if (!activeLimits.searchmoves.empty())
    {
        std::vector<Move> usable;
        for (Move requested : activeLimits.searchmoves)
        {
            Position probe = root;
            if (probe.doMove(requested))
                usable.push_back(requested);
        }

        if (usable.empty())
        {
            activeLimits.searchmoves.clear();
            if (!silentOutput)
            {
                std::lock_guard<std::mutex> lock(outputMutex);
                std::cout << "info string no legal searchmoves, searching all moves" << std::endl;
            }
        }
        else
        {
            activeLimits.searchmoves = std::move(usable);
        }
    }

    activeUs = root.sideToMove;
    nodesLimit = limits.nodes;
    mateGoal = limits.mate;
    ponderFlag.store(limits.ponder, std::memory_order_relaxed);
    ponderHitFlag.store(false, std::memory_order_relaxed);
    stopRequested.store(false, std::memory_order_relaxed);
    stopFlag.store(false, std::memory_order_relaxed);
    instant::classify(root, limits.previousMove, limits.previousVictim, !activeLimits.searchmoves.empty());
    manager::analyzeRoot(root, static_cast<int>(activeLimits.searchmoves.size()));
    manager::computeDeadline(limits, root.sideToMove);
    searching.store(true, std::memory_order_relaxed);
}

void search::go(const Position &root, const SearchLimits &limits)
{
    // Initialize attack tables and the transposition table on first use.
    if (!tt::allocated())
    {
        movegen::init();
        tt::resize(static_cast<size_t>(hashSizeMb));
    }
    endgame::init();

    globalNodes.store(0, std::memory_order_relaxed);
    searchedNodes.store(0, std::memory_order_relaxed);
    completedDepth = 0;
    finalScore = 0;
    finalBestMove = Move();
    finalPonderMove = Move();

    tt::newSearch();
    searchCpuStart = std::clock();

    if (stats::reporting())
        stats::clearRecords();

    maxDepth = limits.depth > 0 ? std::min(limits.depth, MAX_DEPTH) : MAX_DEPTH;

    const unsigned nThreads = static_cast<unsigned>(threadCount());

    std::vector<Position> positions;
    positions.reserve(nThreads);
    for (unsigned i = 0; i < nThreads; ++i)
        positions.push_back(root);

    std::vector<std::thread> threads;
    threads.reserve(nThreads - 1);
    for (unsigned i = 1; i < nThreads; ++i)
        threads.emplace_back(worker, &positions[i], static_cast<int>(i));

    worker(&positions[0], 0);

    for (auto &t : threads)
        t.join();

    // Never report 0000 while the root position has a legal move.
    if (finalBestMove == Move() || !inSearchMoves(finalBestMove))
    {
        finalBestMove = fallbackBestMove(root);
        finalPonderMove = Move();
    }
    searching.store(false, std::memory_order_relaxed);

    if (stats::reporting())
    {
        std::lock_guard<std::mutex> lock(outputMutex);
        stats::print();
    }

    if (!silentOutput)
    {
        std::lock_guard<std::mutex> lock(outputMutex);
        std::cout << "bestmove " << (finalBestMove == Move() ? "0000" : moveToUci(finalBestMove));
        if (finalPonderMove != Move())
            std::cout << " ponder " << moveToUci(finalPonderMove);
        std::cout << std::endl;
    }

    ponderFlag.store(false, std::memory_order_relaxed);
    ponderHitFlag.store(false, std::memory_order_relaxed);
    stopRequested.store(false, std::memory_order_relaxed);
    stopFlag.store(false, std::memory_order_relaxed);
}

void search::stop()
{
    stopRequested.store(true, std::memory_order_relaxed);
    stopFlag.store(true, std::memory_order_relaxed);
}

bool search::isRunning() { return searching.load(std::memory_order_relaxed); }

std::mutex &search::outputLock() { return outputMutex; }

Move search::bestMove()
{
    std::lock_guard<std::mutex> lock(bestMutex);
    return finalBestMove;
}

int search::bestScore()
{
    std::lock_guard<std::mutex> lock(bestMutex);
    return finalScore;
}

uint64_t search::totalNodes() { return globalNodes.load(std::memory_order_relaxed); }

void search::setHashSize(int megabytes)
{
    megabytes = clampOption("Hash", megabytes, HASH_MIN, HASH_MAX);
    if (megabytes == hashSizeMb)
        return;

    // The table is allocated lazily, so only a live table can fail to grow.
    if (!tt::allocated())
    {
        hashSizeMb = megabytes;
        return;
    }

    try
    {
        tt::resize(static_cast<size_t>(megabytes));
    }
    catch (const std::bad_alloc &)
    {
        std::lock_guard<std::mutex> lock(outputMutex);
        std::cout << "info string Hash " << megabytes << " MB could not be allocated, keeping " << hashSizeMb << " MB"
                  << std::endl;
        return;
    }
    hashSizeMb = megabytes;
}

void search::setThreads(int count)
{
    threadCountSetting = clampOption("Threads", count, THREADS_MIN, maxThreadCount());
}

int search::threadSetting() { return threadCountSetting; }

void search::setSilent(bool enabled) { silentOutput = enabled; }

int search::hashSize() { return hashSizeMb; }

int search::threadCount() { return threadCountSetting; }

int search::maxThreadCount() { return hardwareThreads(); }

void search::setMultiPV(int value) { multiPVSetting = clampOption("MultiPV", value, MULTIPV_MIN, MULTIPV_MAX); }

void search::setSharpEye(bool enabled) { sharpEyeSetting = enabled; }

bool search::sharpEye() { return sharpEyeSetting; }

void search::setContempt(int value)
{
    const int clamped = clampOption("Contempt", value, CONTEMPT_MIN, CONTEMPT_MAX);
    if (clamped != contemptSetting)
    {
        contemptSetting = clamped;
        clear();
    }
}

void search::setAnalyseMode(bool enabled)
{
    if (enabled == analyseMode)
        return;

    analyseMode = enabled;
    clear();
}

void search::setShowRefutations(bool enabled) { showRefutations = enabled; }

void search::setMoveOverhead(int ms)
{
    manager::setMoveOverhead(clampOption("Move Overhead", ms, MOVE_OVERHEAD_MIN, MOVE_OVERHEAD_MAX));
}

void search::ponderhit()
{
    if (!ponderFlag.load(std::memory_order_relaxed))
        return;
    if (ponderHitFlag.load(std::memory_order_relaxed))
        return;
    ponderHitFlag.store(true, std::memory_order_relaxed);
    manager::computeDeadline(activeLimits, activeUs, true);

    const bool limited = activeLimits.infinite || activeLimits.depth > 0 || activeLimits.nodes > 0
                         || activeLimits.mate > 0 || activeLimits.softNodes > 0 || manager::budgeted();
    if (!limited)
        stopFlag.store(true, std::memory_order_relaxed);
}

bool search::setTuningOption(const std::string &name, int value)
{
    for (const TuningParam &p : tuningParams)
    {
        if (sameOptionName(p.name, name))
        {
            *p.value = clampOption(p.name, value, p.minValue, p.maxValue);
            initReductions();
            return true;
        }
    }
    return false;
}
