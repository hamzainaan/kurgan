#include "progressive_search.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace
{
    using namespace progressive;
    using Clock = std::chrono::steady_clock;
    using Line = std::vector<Move>;

    constexpr int MATE = 32000;
    constexpr int MATE_BOUND = 30000;
    constexpr int LOST = 12000;
    constexpr int INF = 32500;
    constexpr int MAX_LEVEL = 16;
    constexpr int KILLER_PLIES = 8;
    constexpr int QUIET_WIDTH = 4096;
    constexpr size_t KILLER_LIMIT = 96;
    constexpr size_t PROOF_ENTRIES = 1 << 20;
    constexpr double REFERENCE_NODES_PER_MS = 18000.0;
    constexpr uint32_t PROVEN = std::numeric_limits<uint32_t>::max();

    struct Tunable
    {
        const char *name;
        int value;
    };

    enum Weight
    {
        KNIGHT_VALUE,
        BISHOP_VALUE,
        ROOK_VALUE,
        QUEEN_VALUE,
        PAWN_ADVANCE,
        PAWN_RUNNER,
        KING_FLIGHT,
        KING_ATTACKED,
        ENEMY_FLIGHT,
        HANGING,
        MOBILITY,
        CHECK_BONUS,
        KING_EDGE,
        ENEMY_EDGE,
        BARE_AREA,
        BARE_EDGE,
        BARE_LOOSE,
        BARE_STUCK,
        MATE_UNCOVERED,
        MATE_CHECK_READY,
        MATE_NEAR_KNIGHT,
        MATE_NEAR_BISHOP,
        MATE_NEAR_ROOK,
        MATE_NEAR_QUEEN,
        MATE_NEAR_KING,
        MATE_GUARD,
        MATE_PAWN,
        MATE_QUEEN,
        MATE_CAPTURE,
        MATE_BLOCKED,
        ROOT_MATE_RATE,
        ROOT_POOL_RATE,
        FIRST_MATE_NODES,
        FIRST_WIDTH,
        SECOND_MATE_NODES,
        SECOND_WIDTH,
        THIRD_MATE_NODES,
        THIRD_WIDTH,
        THIRD_REPLIES,
        WEIGHT_NB
    };

    std::array<Tunable, WEIGHT_NB> weights = {{
        {"ProgKnight", 159},        {"ProgBishop", 566},       {"ProgRook", 910},          {"ProgQueen", 1122},
        {"ProgPawnAdvance", 11},    {"ProgPawnRunner", 132},   {"ProgKingFlight", 41},     {"ProgKingAttacked", -54},
        {"ProgEnemyFlight", 13},    {"ProgHanging", 16},       {"ProgMobility", -1},       {"ProgCheck", 51},
        {"ProgKingEdge", 4},        {"ProgEnemyEdge", 6},      {"ProgBareArea", 15},       {"ProgBareEdge", 60},
        {"ProgBareLoose", 100},     {"ProgBareStuck", 600},    {"ProgMateUncovered", 100}, {"ProgMateCheckReady", 13},
        {"ProgMateNearKnight", 12}, {"ProgMateNearBishop", 1}, {"ProgMateNearRook", 23},   {"ProgMateNearQueen", 11},
        {"ProgMateNearKing", 10},   {"ProgMateGuard", 19},     {"ProgMatePawn", 27},       {"ProgMateQueen", 669},
        {"ProgMateCapture", 80},    {"ProgMateBlocked", -4},   {"ProgRootMate", 4693},     {"ProgRootPool", 3856},
        {"ProgFirstMate", 1570},    {"ProgFirstWidth", 4},     {"ProgSecondMate", 11681},  {"ProgSecondWidth", 3},
        {"ProgThirdMate", 100000},  {"ProgThirdWidth", 32},    {"ProgThirdReplies", 8},
    }};

    constexpr Bitboard bit(Square s) { return 1ULL << s; }

    constexpr Color opposite(Color c) { return static_cast<Color>(c ^ 1); }

    int weight(Weight w) { return weights[w].value; }

    int distance(Square a, Square b)
    {
        return std::max(std::abs(fileOf(a) - fileOf(b)), std::abs(rankOf(a) - rankOf(b)));
    }

    std::atomic<bool> stopFlag{false};
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> searching{false};
    std::atomic<bool> pondering{false};
    std::atomic<uint64_t> nodeCount{0};
    std::atomic<Clock::rep> deadlineRep{0};
    std::atomic<Clock::rep> startRep{0};

    search::SearchLimits activeLimits;
    History activeHistory;
    Color activeSide = WHITE;
    int activeRemaining = 1;
    int moveOverhead = search::MOVE_OVERHEAD_DEFAULT;
    int multiPV = 1;
    double speedFactor = 1.0;

    bool isMateScore(int score) { return std::abs(score) >= MATE_BOUND; }

    int64_t elapsedMs()
    {
        const Clock::time_point start{Clock::duration(startRep.load(std::memory_order_relaxed))};
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    }

    void setBudget(int64_t ms)
    {
        deadlineRep.store((Clock::now() + std::chrono::milliseconds(ms)).time_since_epoch().count(),
                          std::memory_order_relaxed);
    }

    void computeDeadline()
    {
        deadlineRep.store(Clock::time_point::max().time_since_epoch().count(), std::memory_order_relaxed);
        if (activeLimits.infinite || pondering.load(std::memory_order_relaxed))
            return;
        if (activeLimits.movetime > 0)
        {
            setBudget(std::max(1, activeLimits.movetime - moveOverhead));
            return;
        }
        const int64_t time = activeSide == WHITE ? activeLimits.wtime : activeLimits.btime;
        const int64_t increment = activeSide == WHITE ? activeLimits.winc : activeLimits.binc;
        if (time <= 0)
            return;
        const int64_t available = std::max<int64_t>(1, time - static_cast<int64_t>(moveOverhead) * activeRemaining);
        const int64_t share = available / 5 + increment * activeRemaining * 3 / 4;
        setBudget(std::clamp<int64_t>(share, 1, std::max<int64_t>(1, available / 2)));
    }

    bool limited()
    {
        return activeLimits.movetime > 0 || activeLimits.wtime > 0 || activeLimits.btime > 0 || activeLimits.depth > 0
               || activeLimits.nodes > 0;
    }

    bool pollStop()
    {
        if (stopFlag.load(std::memory_order_relaxed))
            return true;
        const uint64_t limit = static_cast<uint64_t>(activeLimits.nodes);
        if (Clock::now().time_since_epoch().count() >= deadlineRep.load(std::memory_order_relaxed)
            || (limit > 0 && nodeCount.load(std::memory_order_relaxed) >= limit))
        {
            stopFlag.store(true, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    struct ProofEntry
    {
        std::atomic<uint64_t> key{0};
        std::atomic<uint32_t> effort{0};
    };

    std::vector<ProofEntry> proofTable;

    uint32_t probeProof(uint64_t key)
    {
        const ProofEntry &entry = proofTable[key & (PROOF_ENTRIES - 1)];
        const uint32_t effort = entry.effort.load(std::memory_order_relaxed);
        return entry.key.load(std::memory_order_relaxed) == (key ^ effort) ? effort : 0;
    }

    void storeProof(uint64_t key, uint32_t effort)
    {
        ProofEntry &entry = proofTable[key & (PROOF_ENTRIES - 1)];
        entry.key.store(key ^ effort, std::memory_order_relaxed);
        entry.effort.store(effort, std::memory_order_relaxed);
    }

    class KeySet
    {
    public:
        void reset(size_t expected)
        {
            const size_t capacity = std::bit_ceil(std::max<size_t>(1024, expected * 2));
            slots.assign(capacity, 0);
            count = 0;
        }

        bool insert(uint64_t key)
        {
            key += key == 0;
            if ((count + 1) * 4 > slots.size() * 3)
                grow();
            size_t index = key & (slots.size() - 1);
            while (slots[index] != 0)
            {
                if (slots[index] == key)
                    return false;
                index = (index + 1) & (slots.size() - 1);
            }
            slots[index] = key;
            ++count;
            return true;
        }

    private:
        void grow()
        {
            std::vector<uint64_t> old(slots.size() * 2, 0);
            old.swap(slots);
            count = 0;
            for (uint64_t key : old)
                if (key != 0)
                    insert(key);
        }

        std::vector<uint64_t> slots;
        size_t count = 0;
    };

    struct Child
    {
        uint64_t key;
        int score;
        int parent;
        Move move;
    };

    struct Trail
    {
        int parent;
        Move move;
    };

    struct Final
    {
        State state;
        int score;
        int parent;
        int step;
        Move move;
        bool drawn;
    };

    struct Danger
    {
        std::array<int, SQUARE_NB> square{};
        int kingMoved = 0;
        Square kingFrom = SQ_NONE;
    };

    struct SeriesPool
    {
        std::vector<std::vector<Trail>> trail;
        std::vector<Final> finals;
        bool exhaustive = true;

        Line line(const Final &f) const
        {
            Line out;
            out.push_back(f.move);
            int parent = f.parent;
            for (int step = f.step; step > 0; --step)
            {
                const Trail &t = trail[static_cast<size_t>(step - 1)][static_cast<size_t>(parent)];
                out.push_back(t.move);
                parent = t.parent;
            }
            std::reverse(out.begin(), out.end());
            return out;
        }
    };

    int sideScore(const State &s, Color us, Bitboard occ, Bitboard attacked, Bitboard enemyAttacks, int movesAhead)
    {
        static constexpr std::array<int, 8> ADVANCE = {0, 0, 1, 2, 5, 11, 20, 0};
        int score = popCount(s.pieces(us, KNIGHT)) * weight(KNIGHT_VALUE)
                    + popCount(s.pieces(us, BISHOP)) * weight(BISHOP_VALUE)
                    + popCount(s.pieces(us, ROOK)) * weight(ROOK_VALUE)
                    + popCount(s.pieces(us, QUEEN)) * weight(QUEEN_VALUE);

        Bitboard pawns = s.pieces(us, PAWN);
        while (pawns)
        {
            const Square sq = popLsb(pawns);
            const int rank = us == WHITE ? rankOf(sq) : 7 - rankOf(sq);
            const Bitboard file = 0x0101010101010101ULL << fileOf(sq);
            const Bitboard ahead = us == WHITE ? file & ~((2ULL << sq) - 1) : file & (bit(sq) - 1);
            const int steps = 7 - rank - (rank == 1 ? 1 : 0);
            score += 100 + ADVANCE[static_cast<size_t>(rank)] * weight(PAWN_ADVANCE);
            if (!(ahead & occ) && steps <= movesAhead)
                score += weight(PAWN_RUNNER);
        }

        const Bitboard hanging = s.byColor[us] & enemyAttacks & ~s.byType[KING];
        for (int pt = PAWN; pt <= QUEEN; ++pt)
            score -= popCount(hanging & s.byType[pt]) * pieceValue(static_cast<PieceType>(pt)) * weight(HANGING) / 100;

        return score + popCount(attacked & ~s.byColor[us]) * weight(MOBILITY);
    }

    int edgeDistance(Square s)
    {
        return std::min(std::min<int>(fileOf(s), 7 - fileOf(s)), std::min<int>(rankOf(s), 7 - rankOf(s)));
    }

    Bitboard kingSpan(Bitboard squares)
    {
        Bitboard span = 0;
        while (squares)
            span |= movegen::attacks(KING, popLsb(squares), 0);
        return span;
    }

    int bareKingScore(const State &s, Color us, int moves)
    {
        const Square king = s.king(opposite(us));
        const Bitboard allowed = ~attackedBy(s, us, s.occupied() ^ bit(king));
        const Bitboard exits = allowed & kingSpan(allowed);

        Bitboard visited = 0;
        Bitboard current = bit(king);
        Bitboard previous = 0;
        bool stuck = false;
        for (int step = 0; step < moves; ++step)
        {
            const Bitboard next = kingSpan(current) & allowed;
            stuck = stuck || (step > 0 && (current & ~exits)) || (!next && (allowed & bit(king)));
            if (next == previous)
            {
                if ((moves - step) % 2 == 1)
                    current = next;
                break;
            }
            previous = current;
            current = next;
            visited |= next;
        }

        int loose = 0;
        for (int pt = PAWN; pt <= QUEEN; ++pt)
            loose +=
                popCount(visited & s.pieces(us, static_cast<PieceType>(pt))) * pieceValue(static_cast<PieceType>(pt));
        int edge = 0;
        for (Bitboard squares = current; squares;)
            edge = std::max(edge, edgeDistance(popLsb(squares)));
        return -popCount(current) * weight(BARE_AREA) - edge * weight(BARE_EDGE) - loose * weight(BARE_LOOSE) / 100
               - (stuck ? weight(BARE_STUCK) : 0);
    }

    int evaluateFor(const State &s, Color us, const Danger *danger)
    {
        const Color them = opposite(us);
        const Bitboard occ = s.occupied();
        const Bitboard ours = attackedBy(s, us, occ);
        const Bitboard theirs = attackedBy(s, them, occ);
        const Bitboard zone = movegen::attacks(KING, s.king(us), 0);
        const Bitboard enemyZone = movegen::attacks(KING, s.king(them), 0);
        const int next = s.side == us ? s.series + 1 : s.series;

        int score = sideScore(s, us, occ, ours, theirs, next + 1) - sideScore(s, them, occ, theirs, 0, next);
        score += popCount(zone & ~s.byColor[us] & ~theirs) * weight(KING_FLIGHT);
        score -= popCount(zone & theirs) * weight(KING_ATTACKED);
        score -= popCount(enemyZone & ~s.byColor[them] & ~ours) * weight(ENEMY_FLIGHT);
        if (s.side == them && (ours & s.pieces(them, KING)))
            score += weight(CHECK_BONUS);
        score += edgeDistance(s.king(us)) * weight(KING_EDGE) - edgeDistance(s.king(them)) * weight(ENEMY_EDGE);
        if (s.byColor[them] == s.pieces(them, KING))
            score += bareKingScore(s, us, next);
        else if (s.byColor[us] == s.pieces(us, KING))
            score -= bareKingScore(s, them, next);

        if (danger)
        {
            Bitboard pieces = s.byColor[them];
            while (pieces)
                score -= danger->square[popLsb(pieces)];
            if (s.king(us) != danger->kingFrom)
                score += danger->kingMoved;
        }
        return score;
    }

    int mateHeuristic(const State &s, std::span<const int, WEIGHT_NB> w)
    {
        const Color us = s.side;
        const Color them = opposite(us);
        const Square target = s.king(them);
        const Bitboard occ = s.occupied();
        const Bitboard through = occ ^ bit(target);
        const Bitboard zone = movegen::attacks(KING, target, 0);
        const Bitboard attacked = attackedBy(s, us, through);
        const Bitboard uncovered = zone & ~s.byColor[them] & ~attacked;

        int score = -popCount(uncovered) * w[MATE_UNCOVERED] - popCount(s.byColor[them]) * w[MATE_CAPTURE]
                    + popCount(zone & s.byColor[them]) * w[MATE_BLOCKED] + popCount(s.pieces(us, QUEEN)) * w[MATE_QUEEN]
                    - distance(s.king(us), target) * w[MATE_NEAR_KING];
        if (w[MATE_GUARD] != 0)
            score -= popCount(zone & attackedBy(s, them, occ, KING)) * w[MATE_GUARD];

        const Bitboard bishopLines = movegen::attacks(BISHOP, target, occ) & ~s.byColor[us];
        const Bitboard rookLines = movegen::attacks(ROOK, target, occ) & ~s.byColor[us];
        const std::array<Bitboard, 5> checkSquares = {0, movegen::attacks(KNIGHT, target, occ) & ~s.byColor[us],
                                                      bishopLines, rookLines, bishopLines | rookLines};
        const std::array<int, 5> near = {0, w[MATE_NEAR_KNIGHT], w[MATE_NEAR_BISHOP], w[MATE_NEAR_ROOK],
                                         w[MATE_NEAR_QUEEN]};
        bool ready = false;
        for (int p = KNIGHT; p <= QUEEN; ++p)
        {
            const PieceType pt = static_cast<PieceType>(p);
            Bitboard pieces = s.pieces(us, pt);
            while (pieces)
            {
                const Square sq = popLsb(pieces);
                score -= distance(sq, target) * near[static_cast<size_t>(p)];
                ready = ready || (movegen::attacks(pt, sq, occ) & checkSquares[static_cast<size_t>(p)]);
            }
        }
        if (ready)
            score += w[MATE_CHECK_READY];

        Bitboard pawns = s.pieces(us, PAWN);
        const int left = s.remaining();
        while (pawns)
        {
            const Square sq = popLsb(pawns);
            const int rank = us == WHITE ? rankOf(sq) : 7 - rankOf(sq);
            if (7 - rank <= left)
                score += rank * w[MATE_PAWN];
        }
        return score;
    }

    struct KillerStore
    {
        std::mutex mutex;
        std::array<std::vector<Line>, KILLER_PLIES> lines;
        std::array<int, SQUARE_NB> origins{};
        std::atomic<int> version{0};

        void clear()
        {
            const std::lock_guard lock(mutex);
            for (auto &list : lines)
                list.clear();
            origins.fill(0);
            ++version;
        }

        void add(int ply, const Line &line)
        {
            if (ply >= KILLER_PLIES)
                return;
            const std::lock_guard lock(mutex);
            auto &list = lines[static_cast<size_t>(ply)];
            const auto it = std::find(list.begin(), list.end(), line);
            if (it != list.end())
                return;
            if (ply == 1)
            {
                Bitboard visited = 0;
                for (Move m : line)
                {
                    if (!(visited & bit(m.from())))
                        ++origins[m.from()];
                    visited |= bit(m.to());
                }
            }
            list.insert(list.begin(), line);
            if (list.size() > KILLER_LIMIT)
                list.pop_back();
            ++version;
        }
    };

    KillerStore killerStore;

    struct Effort
    {
        int depth;
        uint32_t mateNodes;
        int width;
        int replies;
    };

    Effort effortFor(int level)
    {
        if (level == 1)
            return {0, static_cast<uint32_t>(weight(FIRST_MATE_NODES)), weight(FIRST_WIDTH), 1};
        if (level == 2)
            return {0, static_cast<uint32_t>(weight(SECOND_MATE_NODES)), weight(SECOND_WIDTH), 1};
        const int extra = std::min(level - 3, 5);
        return {level < 6 ? 1 : 2, static_cast<uint32_t>(weight(THIRD_MATE_NODES)) << (2 * extra),
                weight(THIRD_WIDTH) << std::min(extra, 4), weight(THIRD_REPLIES) << std::min(extra, 4)};
    }

    Effort childEffort(const Effort &e)
    {
        return {e.depth - 1, std::max(2000u, e.mateNodes / 16), std::max(6, e.width / 4), std::max(4, e.replies / 3)};
    }

    enum class MateResult
    {
        FOUND,
        NONE,
        UNKNOWN
    };

    class Worker
    {
    public:
        explicit Worker(int id)
        {
            uint64_t seed = 0xA24BAED4963EE407ULL + static_cast<uint64_t>(id);
            for (int i = 0; i < WEIGHT_NB; ++i)
            {
                const int base = weights[static_cast<size_t>(i)].value;
                mateWeights[static_cast<size_t>(i)] =
                    id == 0 ? base : base * static_cast<int>(50 + splitMix64(seed) % 101) / 100;
            }
        }

        void flushNodes()
        {
            nodeCount.fetch_add(pendingNodes, std::memory_order_relaxed);
            pendingNodes = 0;
        }

        MateResult findMate(const State &root, uint64_t budget, Line &line)
        {
            uint64_t used = 0;
            for (size_t width = 8;; width *= 8)
            {
                bool truncated = false;
                const uint64_t before = totalNodes;
                if (mateBeam(root, width, budget - used, truncated, line))
                    return MateResult::FOUND;
                used += totalNodes - before;
                if (stopFlag.load(std::memory_order_relaxed))
                    return MateResult::UNKNOWN;
                if (!truncated)
                    return MateResult::NONE;
                if (used >= budget)
                    return MateResult::UNKNOWN;
            }
        }

        bool generateSeries(const State &root, size_t width, size_t keep, const Danger *danger, SeriesPool &pool,
                            std::span<const Move> allowed = {})
        {
            const int steps = root.remaining();
            const Color us = root.side;
            pool.trail.assign(static_cast<size_t>(steps), {});
            pool.finals.clear();
            pool.exhaustive = allowed.empty();
            layer.assign(1, root);

            for (int step = 0; step < steps; ++step)
            {
                const bool last = step == steps - 1;
                children.clear();
                seen.reset(layer.size() * 40);
                for (size_t i = 0; i < layer.size(); ++i)
                {
                    MoveList list;
                    generate(layer[i], list);
                    if (list.size == 0 && step > 0)
                    {
                        const Trail t = pool.trail[static_cast<size_t>(step - 1)][i];
                        pool.finals.push_back({layer[i], 0, t.parent, step - 1, t.move, true});
                        continue;
                    }
                    for (int k = 0; k < list.size; ++k)
                    {
                        const Move m = list[k];
                        if (step == 0 && !allowed.empty()
                            && std::find(allowed.begin(), allowed.end(), m) == allowed.end())
                            continue;
                        State next = layer[i];
                        doMove(next, m);
                        countNode();
                        if (!seen.insert(next.key))
                            continue;
                        if (!last && activeHistory.repeated(next))
                            pool.finals.push_back({next, 0, static_cast<int>(i), step, m, true});
                        const int score = evaluateFor(next, us, danger);
                        children.push_back({next.key, score, static_cast<int>(i), m});
                    }
                    if (stopFlag.load(std::memory_order_relaxed))
                        return false;
                }

                if (selectBest(last ? keep : width))
                    pool.exhaustive = false;
                if (last)
                {
                    std::sort(children.begin(), children.end(), better);
                    pool.finals.reserve(pool.finals.size() + children.size());
                    for (const Child &c : children)
                    {
                        State next = layer[static_cast<size_t>(c.parent)];
                        doMove(next, c.move);
                        pool.finals.push_back({next, c.score, c.parent, step, c.move, false});
                    }
                }
                else
                {
                    advance(pool.trail[static_cast<size_t>(step)]);
                }
            }
            return true;
        }

        int solve(const State &s, const Effort &effort, int alpha, int beta, int ply, int distanceToRoot, Line &pv)
        {
            pv.clear();
            if (!hasMove(s))
                return inCheck(s, s.side) ? -(MATE - distanceToRoot) : 0;
            if (deadPosition(s))
                return 0;

            const int mateScore = MATE - distanceToRoot - s.remaining();
            if (tryKillers(s, ply, pv))
                return mateScore;

            const uint64_t key = s.fullKey();
            const uint32_t known = probeProof(key);
            if (known < effort.mateNodes)
            {
                const MateResult result = findMate(s, effort.mateNodes, pv);
                if (result == MateResult::FOUND)
                {
                    killerStore.add(ply, pv);
                    return mateScore;
                }
                if (stopFlag.load(std::memory_order_relaxed))
                    return 0;
                storeProof(key, result == MateResult::NONE ? PROVEN : effort.mateNodes);
            }

            const Claim claimed = claim(s, activeHistory);
            Effort used = effort;
            if (claimed == Claim::QUIET)
                used = {std::max(1, effort.depth), effort.mateNodes, std::max(QUIET_WIDTH, effort.width), QUIET_WIDTH};

            SeriesPool pool;
            if (!generateSeries(s, static_cast<size_t>(used.width), static_cast<size_t>(used.replies), nullptr, pool))
                return 0;

            int best = -INF;
            int searched = 0;
            for (const Final &f : pool.finals)
            {
                if (searched++ >= effort.replies && best > -MATE_BOUND)
                    break;
                int score = f.drawn ? 0 : f.score;
                Line reply;
                if (used.depth > 0 && !f.drawn)
                    score = -solve(f.state, childEffort(used), -beta, -std::max(alpha, best), ply + 1,
                                   distanceToRoot + s.remaining(), reply);
                if (stopFlag.load(std::memory_order_relaxed))
                    return 0;
                if (score > best)
                {
                    best = score;
                    pv = pool.line(f);
                    pv.insert(pv.end(), reply.begin(), reply.end());
                }
                if (best >= beta)
                    break;
            }

            const bool lost = best <= -MATE_BOUND;
            const bool claimHolds =
                claimed == Claim::REPETITION || (claimed == Claim::QUIET && !(lost && pool.exhaustive));
            if (claimHolds && best <= 0)
            {
                pv.clear();
                return 0;
            }
            return lost && !pool.exhaustive ? -LOST : best;
        }

    private:
        static bool better(const Child &a, const Child &b)
        {
            return a.score != b.score ? a.score > b.score : a.key < b.key;
        }

        void countNode()
        {
            ++totalNodes;
            if ((++pendingNodes & 1023) == 0)
            {
                flushNodes();
                pollStop();
            }
        }

        bool selectBest(size_t width)
        {
            if (children.size() <= width)
                return false;
            std::nth_element(children.begin(), children.begin() + static_cast<std::ptrdiff_t>(width), children.end(),
                             better);
            children.resize(width);
            return true;
        }

        void advance(std::vector<Trail> &trail)
        {
            nextLayer.clear();
            nextLayer.reserve(children.size());
            trail.clear();
            trail.reserve(children.size());
            for (const Child &c : children)
            {
                nextLayer.push_back(layer[static_cast<size_t>(c.parent)]);
                doMove(nextLayer.back(), c.move);
                trail.push_back({c.parent, c.move});
            }
            layer.swap(nextLayer);
        }

        bool finishMate(const State &s, Move &mate)
        {
            MoveList checks;
            generate(s, checks, Filter::CHECKS);
            for (int i = 0; i < checks.size; ++i)
            {
                State next = s;
                doMove(next, checks[i]);
                countNode();
                if (!hasMove(next))
                {
                    mate = checks[i];
                    return true;
                }
            }
            return false;
        }

        void rebuild(int step, int parent, Line &line)
        {
            for (; step > 0; --step)
            {
                const Trail &t = mateTrail[static_cast<size_t>(step - 1)][static_cast<size_t>(parent)];
                line.push_back(t.move);
                parent = t.parent;
            }
            std::reverse(line.begin(), line.end());
        }

        bool mateBeam(const State &root, size_t width, uint64_t budget, bool &truncated, Line &line)
        {
            const int steps = root.remaining();
            const uint64_t limit = totalNodes + budget;
            line.clear();

            Move mate;
            if (steps == 1)
            {
                if (!finishMate(root, mate))
                    return false;
                line.push_back(mate);
                return true;
            }

            mateTrail.resize(static_cast<size_t>(steps));
            layer.assign(1, root);
            for (int step = 0; step < steps - 1; ++step)
            {
                const bool penultimate = step == steps - 2;
                children.clear();
                seen.reset(layer.size() * 40);
                for (size_t i = 0; i < layer.size(); ++i)
                {
                    MoveList list;
                    generate(layer[i], list);
                    for (int k = 0; k < list.size; ++k)
                    {
                        State next = layer[i];
                        doMove(next, list[k]);
                        countNode();
                        if (!seen.insert(next.key))
                            continue;
                        if (!penultimate)
                        {
                            children.push_back(
                                {next.key, mateHeuristic(next, mateWeights), static_cast<int>(i), list[k]});
                        }
                        else if (finishMate(next, mate))
                        {
                            line.push_back(mate);
                            line.push_back(list[k]);
                            rebuild(step, static_cast<int>(i), line);
                            return true;
                        }
                    }
                    if (stopFlag.load(std::memory_order_relaxed) || totalNodes >= limit)
                    {
                        truncated = true;
                        return false;
                    }
                }
                if (!penultimate)
                {
                    if (selectBest(width))
                    {
                        truncated = true;
                        std::sort(children.begin(), children.end(), better);
                    }
                    advance(mateTrail[static_cast<size_t>(step)]);
                }
            }
            return false;
        }

        bool tryKillers(const State &s, int ply, Line &pv)
        {
            if (ply >= KILLER_PLIES)
                return false;
            const int version = killerStore.version.load(std::memory_order_relaxed);
            if (version != killerVersion)
            {
                const std::lock_guard lock(killerStore.mutex);
                killers = killerStore.lines;
                killerVersion = killerStore.version.load(std::memory_order_relaxed);
            }
            auto &list = killers[static_cast<size_t>(ply)];
            for (size_t i = 0; i < list.size(); ++i)
            {
                if (static_cast<int>(list[i].size()) != s.remaining() || !replay(s, list[i], pv))
                    continue;
                std::swap(list[i], list[i / 2]);
                return true;
            }
            return false;
        }

        bool replay(const State &s, const Line &line, Line &pv)
        {
            State current = s;
            for (size_t i = 0; i + 1 < line.size(); ++i)
            {
                const Move m = line[i];
                if (!(current.byColor[current.side] & bit(m.from())))
                    return false;
                MoveList list;
                generate(current, list);
                const Move *end = list.moves.data() + list.size;
                if (std::find(static_cast<const Move *>(list.moves.data()), end, m) == end)
                    return false;
                doMove(current, m);
                countNode();
            }
            Move mate;
            if (!finishMate(current, mate))
                return false;
            pv.assign(line.begin(), line.end() - 1);
            pv.push_back(mate);
            return true;
        }

        std::array<int, WEIGHT_NB> mateWeights{};
        std::vector<State> layer;
        std::vector<State> nextLayer;
        std::vector<Child> children;
        std::vector<std::vector<Trail>> mateTrail;
        KeySet seen;
        std::array<std::vector<Line>, KILLER_PLIES> killers;
        int killerVersion = -1;
        uint64_t totalNodes = 0;
        uint64_t pendingNodes = 0;
    };

    struct Candidate
    {
        State state;
        Line line;
        Line reply;
        int score = 0;
        int level = 0;
        bool busy = false;
        bool drawn = false;
    };

    struct Segment
    {
        size_t next;
        size_t end;
    };

    struct PlanStep
    {
        uint64_t key;
        Move move;
    };

    std::vector<PlanStep> plan;
    int planScore = 0;
    bool planWantsDraw = false;
    Line planLine;

    std::string scoreText(int score, const State &root)
    {
        if (!isMateScore(score))
            return "cp " + std::to_string(score);
        int plies = MATE - std::abs(score);
        int length = root.remaining();
        int next = root.series + 1;
        bool ours = true;
        int moves = 0;
        while (plies > 0)
        {
            const int taken = std::min(plies, length);
            if (ours == (score > 0))
                moves += taken;
            plies -= taken;
            length = next++;
            ours = !ours;
        }
        return "mate " + std::to_string(score > 0 ? moves : -moves);
    }

    void printInfo(int depth, int index, int score, const State &root, const Line &line, const Line &reply)
    {
        const int64_t ms = elapsedMs();
        const uint64_t nodes = nodeCount.load(std::memory_order_relaxed);
        std::cout << "info depth " << depth << " seldepth " << line.size() + reply.size() << " multipv " << index
                  << " score " << scoreText(score, root) << " nodes " << nodes << " nps "
                  << nodes * 1000 / static_cast<uint64_t>(std::max<int64_t>(1, ms)) << " time " << ms << " pv";
        for (const Line *part : {&line, &reply})
            for (Move m : *part)
                std::cout << ' ' << moveToUci(m);
        std::cout << std::endl;
    }

    class RootSearch
    {
    public:
        RootSearch(const State &rootState, const search::SearchLimits &searchLimits)
            : root(rootState), limits(searchLimits)
        {
            const int threads = std::max(1, search::threadCount());
            for (int i = 0; i < threads; ++i)
                workers.push_back(std::make_unique<Worker>(i));
            delta.fill(0);
            deltaCount.fill(0);
        }

        void run()
        {
            maxLevel = limits.depth > 0 ? std::min(limits.depth, MAX_LEVEL) : MAX_LEVEL;
            if (searchRootMate())
                return;

            const size_t width = rootWidth();
            addPool(*workers[0], width, width * 32, nullptr);
            if (candidates.empty())
                return;
            best = 0;

            std::vector<std::thread> threads;
            for (size_t i = 1; i < workers.size(); ++i)
                threads.emplace_back([this, i]() { verifyLoop(*workers[i]); });
            verifyLoop(*workers[0]);
            for (std::thread &t : threads)
                t.join();
            finalize();
        }

        Line bestLine;
        Line bestReply;
        int bestScore = 0;
        bool wantsDraw = false;

    private:
        static constexpr int COMPLETE = -1;
        static constexpr int WAIT = -2;

        static int64_t timeLeft(int64_t untimed)
        {
            const Clock::rep end = deadlineRep.load(std::memory_order_relaxed);
            if (end == Clock::time_point::max().time_since_epoch().count())
                return untimed;
            const Clock::duration left = Clock::duration(end) - Clock::now().time_since_epoch();
            return std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::milliseconds>(left).count());
        }

        static double nodeBudget(int64_t ms, Weight rate)
        {
            return static_cast<double>(ms) * weight(rate) * speedFactor;
        }

        size_t rootWidth() const
        {
            const double width = nodeBudget(timeLeft(10000), ROOT_POOL_RATE) / (35 * root.remaining());
            return static_cast<size_t>(std::clamp(width, 16.0, 2048.0));
        }

        bool searchRootMate()
        {
            const uint64_t budget =
                static_cast<uint64_t>(nodeBudget(std::max<int64_t>(5, timeLeft(10000)), ROOT_MATE_RATE));

            std::mutex found;
            std::atomic<bool> done{false};
            const auto attempt = [&](Worker &worker)
            {
                Line line;
                const MateResult result = worker.findMate(root, budget, line);
                worker.flushNodes();
                if (result != MateResult::FOUND
                    || (!limits.searchmoves.empty()
                        && std::find(limits.searchmoves.begin(), limits.searchmoves.end(), line.front())
                               == limits.searchmoves.end()))
                    return;
                const std::lock_guard lock(found);
                if (!done.exchange(true))
                    bestLine = line;
            };
            std::vector<std::thread> threads;
            for (size_t i = 1; i < workers.size(); ++i)
                threads.emplace_back([&, i]() { attempt(*workers[i]); });
            attempt(*workers[0]);
            for (std::thread &t : threads)
                t.join();
            if (!done)
                return false;
            bestScore = MATE - root.remaining();
            report(1, 1, bestScore, bestLine, {});
            return true;
        }

        void report(int depth, int index, int score, const Line &line, const Line &reply)
        {
            const std::lock_guard lock(search::outputLock());
            printInfo(depth, index, score, root, line, reply);
        }

        void addPool(Worker &worker, size_t width, size_t keep, const Danger *danger)
        {
            SeriesPool pool;
            const bool complete = worker.generateSeries(root, width, keep, danger, pool, limits.searchmoves);
            worker.flushNodes();
            if (!complete && candidates.empty())
            {
                fallback();
                return;
            }
            for (Final &f : pool.finals)
            {
                f.drawn = f.drawn || result(f.state) == Result::DRAW;
                if (f.drawn && known.insert(f.state.fullKey()))
                {
                    active.push_back(candidates.size());
                    addCandidate(pool, f);
                }
            }
            const size_t begin = candidates.size();
            for (const Final &f : pool.finals)
                if (!f.drawn && known.insert(f.state.fullKey()))
                    addCandidate(pool, f);
            segments.push_back({begin, candidates.size()});
        }

        void addCandidate(const SeriesPool &pool, const Final &f)
        {
            Candidate c;
            c.state = f.state;
            c.line = pool.line(f);
            c.score = f.drawn ? 0 : evaluateFor(f.state, root.side, nullptr);
            c.level = f.drawn ? MAX_LEVEL : 0;
            c.drawn = f.drawn;
            candidates.push_back(std::move(c));
        }

        void fallback()
        {
            Candidate c;
            c.state = root;
            while (c.state.side == root.side)
            {
                MoveList list;
                generate(c.state, list);
                Move chosen(0);
                for (int i = 0; i < list.size && chosen == Move(0); ++i)
                    if (!c.line.empty() || limits.searchmoves.empty()
                        || std::find(limits.searchmoves.begin(), limits.searchmoves.end(), list[i])
                               != limits.searchmoves.end())
                        chosen = list[i];
                if (chosen == Move(0))
                    break;
                doMove(c.state, chosen);
                c.line.push_back(chosen);
            }
            if (!c.line.empty())
            {
                segments.push_back({candidates.size(), candidates.size() + 1});
                candidates.push_back(std::move(c));
            }
        }

        int estimate(const Candidate &c) const
        {
            if (std::abs(c.score) >= LOST)
                return c.score;
            int value = c.score;
            for (int level = c.drawn ? 0 : c.level; level < target; ++level)
                value += delta[static_cast<size_t>(level)];
            return value;
        }

        void widenPool(Worker &worker)
        {
            ++widened;
            Danger danger;
            {
                const std::lock_guard lock(killerStore.mutex);
                int highest = 1;
                for (int count : killerStore.origins)
                    highest = std::max(highest, count);
                for (size_t sq = 0; sq < SQUARE_NB; ++sq)
                    danger.square[sq] = killerStore.origins[sq] * 600 * widened / highest;
            }
            danger.kingFrom = root.king(root.side);
            danger.kingMoved = widened % 2 == 0 ? 500 : 0;
            const size_t width = rootWidth();
            addPool(worker, width, width * 32, &danger);
        }

        void retire(size_t index)
        {
            std::erase(active, index);
            ++refuted;
            if (lastRefuted >= candidates.size() || candidates[index].score > candidates[lastRefuted].score)
                lastRefuted = index;
        }

        int pick(Worker &worker)
        {
            int chosen = -1;
            int chosenScore = -INF;
            int leader = -INF;
            int pending = -INF;
            for (size_t i : active)
            {
                const Candidate &c = candidates[i];
                const int value = estimate(c);
                if (c.level >= target)
                    leader = std::max(leader, value);
                else if (c.busy)
                    pending = std::max(pending, value);
                else if (value > chosenScore)
                {
                    chosen = static_cast<int>(i);
                    chosenScore = value;
                }
            }
            Segment *source = nullptr;
            for (Segment &segment : segments)
            {
                if (segment.next == segment.end)
                    continue;
                const int value = estimate(candidates[segment.next]);
                if (value > chosenScore)
                {
                    chosen = static_cast<int>(segment.next);
                    chosenScore = value;
                    source = &segment;
                }
            }

            const bool desperate = active.size() < 2 && busy == 0 && (refuted >= 400 || chosen < 0);
            if (desperate && widened < 4 && widened * 400 <= refuted && !stopFlag.load(std::memory_order_relaxed))
            {
                widenPool(worker);
                return pick(worker);
            }
            if (chosenScore <= leader && pending <= leader)
                return COMPLETE;
            if (chosen < 0)
                return busy > 0 ? WAIT : COMPLETE;
            if (source)
                active.push_back(source->next++);
            return chosen;
        }

        void selectBest()
        {
            int bestValue = -INF;
            const auto consider = [&](size_t i)
            {
                const int value = estimate(candidates[i]);
                if (value > bestValue)
                {
                    bestValue = value;
                    best = i;
                }
            };
            for (size_t i : active)
                if (candidates[i].level > 0 && candidates[i].level + 1 >= target)
                    consider(i);
            if (bestValue == -INF && lastRefuted < candidates.size())
                consider(lastRefuted);
        }

        void announce()
        {
            std::vector<const Candidate *> ranked;
            for (size_t i : active)
                if (candidates[i].level >= target)
                    ranked.push_back(&candidates[i]);
            if (ranked.empty())
                ranked.push_back(&candidates[best]);
            const size_t shown = std::min(ranked.size(), static_cast<size_t>(multiPV));
            std::partial_sort(ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(shown), ranked.end(),
                              [](const Candidate *a, const Candidate *b) { return a->score > b->score; });
            for (size_t i = 0; i < shown; ++i)
                report(target, static_cast<int>(i) + 1, ranked[i]->score, ranked[i]->line, ranked[i]->reply);
        }

        void verifyLoop(Worker &worker)
        {
            std::unique_lock lock(mutex);
            while (!finished && !pollStop())
            {
                const int index = pick(worker);
                if (index == WAIT)
                {
                    changed.wait_for(lock, std::chrono::milliseconds(5));
                    continue;
                }
                if (index == COMPLETE)
                {
                    selectBest();
                    announce();
                    if (target >= maxLevel || std::abs(candidates[best].score) >= MATE_BOUND || candidates.size() == 1)
                    {
                        finished = true;
                        stopFlag.store(true, std::memory_order_relaxed);
                    }
                    else
                        ++target;
                    changed.notify_all();
                    continue;
                }

                Candidate &c = candidates[static_cast<size_t>(index)];
                const State state = c.state;
                const int level = c.level + 1;
                const int previous = c.score;
                int leader = -INF;
                for (size_t i : active)
                    if (candidates[i].level >= level && !candidates[i].drawn)
                        leader = std::max(leader, candidates[i].score);
                c.busy = true;
                ++busy;
                lock.unlock();

                Line reply;
                const int alpha = multiPV > 1 || leader <= -LOST ? -INF : leader - 50;
                const int score = -worker.solve(state, effortFor(level), -INF, -alpha, 1, root.remaining(), reply);

                lock.lock();
                Candidate &updated = candidates[static_cast<size_t>(index)];
                updated.busy = false;
                --busy;
                if (!stopFlag.load(std::memory_order_relaxed))
                {
                    updated.score = score;
                    updated.level = level;
                    updated.drawn = score == 0;
                    updated.reply = std::move(reply);
                    if (score <= -MATE_BOUND)
                        retire(static_cast<size_t>(index));
                    if (score != 0 && previous != 0 && std::abs(score) < LOST && std::abs(previous) < LOST)
                    {
                        const size_t slot = static_cast<size_t>(level - 1);
                        deltaCount[slot] = std::min(deltaCount[slot] + 1, 32);
                        delta[slot] += (score - previous - delta[slot]) / deltaCount[slot];
                    }
                }
                changed.notify_all();
            }
            worker.flushNodes();
        }

        void finalize()
        {
            selectBest();
            const Candidate &c = candidates[best];
            bestLine = c.line;
            bestReply = c.reply;
            bestScore = c.score;
            int draw = 0;
            for (int level = 0; level < target; ++level)
                draw += delta[static_cast<size_t>(level)];
            wantsDraw = c.drawn || estimate(c) <= draw;
            report(std::max(1, c.level < MAX_LEVEL ? c.level : target), 1, bestScore, bestLine, bestReply);
        }

        const State root;
        const search::SearchLimits &limits;
        std::vector<std::unique_ptr<Worker>> workers;
        std::vector<Candidate> candidates;
        std::vector<size_t> active;
        std::vector<Segment> segments;
        size_t lastRefuted = std::numeric_limits<size_t>::max();
        int refuted = 0;
        KeySet known = makeSet();
        std::array<int, MAX_LEVEL + 1> delta{};
        std::array<int, MAX_LEVEL + 1> deltaCount{};
        std::mutex mutex;
        std::condition_variable changed;
        size_t best = 0;
        int target = 1;
        int maxLevel = MAX_LEVEL;
        int busy = 0;
        int widened = 0;
        bool finished = false;

        static KeySet makeSet()
        {
            KeySet set;
            set.reset(4096);
            return set;
        }
    };

    void rememberPlan(const State &root, const Line &line, int score)
    {
        plan.clear();
        planLine = line;
        planScore = score;
        State current = root;
        for (Move m : line)
        {
            plan.push_back({current.fullKey(), m});
            doMove(current, m);
        }
    }

    bool replayPlan(const State &root, Move &move)
    {
        if (activeLimits.infinite || !activeLimits.searchmoves.empty() || root.played == 0)
            return false;
        for (size_t i = 0; i < plan.size(); ++i)
        {
            if (plan[i].key != root.fullKey())
                continue;
            move = plan[i].move;
            const int score =
                isMateScore(planScore) ? planScore + (planScore > 0 ? 1 : -1) * static_cast<int>(i) : planScore;
            const Line rest(planLine.begin() + static_cast<std::ptrdiff_t>(i), planLine.end());
            const std::lock_guard lock(search::outputLock());
            printInfo(1, 1, score, root, rest, {});
            return true;
        }
        return false;
    }
}

void progressive::prepare(const State &root, const search::SearchLimits &limits, const History &history)
{
    activeLimits = limits;
    activeHistory = history;
    activeSide = root.side;
    activeRemaining = root.remaining();
    nodeCount.store(0, std::memory_order_relaxed);
    startRep.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    pondering.store(limits.ponder, std::memory_order_relaxed);
    stopRequested.store(false, std::memory_order_relaxed);
    stopFlag.store(false, std::memory_order_relaxed);
    computeDeadline();
    searching.store(true, std::memory_order_relaxed);
}

void progressive::go(const State &root, const search::SearchLimits &)
{
    if (proofTable.empty())
        proofTable = std::vector<ProofEntry>(PROOF_ENTRIES);

    Move move(0);
    if (result(root) != Result::MATE && hasMove(root) && !replayPlan(root, move))
    {
        killerStore.clear();
        RootSearch rootSearch(root, activeLimits);
        rootSearch.run();
        const int64_t ms = elapsedMs();
        if (ms >= 10)
        {
            const double rate = static_cast<double>(nodeCount.load(std::memory_order_relaxed))
                                / static_cast<double>(ms * std::max(1, search::threadCount()));
            speedFactor = std::clamp(rate / REFERENCE_NODES_PER_MS, 0.02, 4.0);
        }
        if (!rootSearch.bestLine.empty())
        {
            move = rootSearch.bestLine.front();
            Line line = rootSearch.bestLine;
            rememberPlan(root, line, rootSearch.bestScore);
            planWantsDraw = rootSearch.wantsDraw;
        }
    }

    while (!stopRequested.load(std::memory_order_relaxed)
           && (activeLimits.infinite || pondering.load(std::memory_order_relaxed)))
        std::this_thread::sleep_for(std::chrono::milliseconds(2));

    searching.store(false, std::memory_order_relaxed);
    const std::lock_guard lock(search::outputLock());
    const Claim available = claim(root, activeHistory);
    if (move != Move(0) && planWantsDraw && available != Claim::NONE)
        std::cout << "info string draw claim " << (available == Claim::REPETITION ? "repetition" : "quiet")
                  << std::endl;
    std::cout << "bestmove " << (move == Move(0) ? "0000" : moveToUci(move)) << std::endl;
}

void progressive::stop()
{
    stopRequested.store(true, std::memory_order_relaxed);
    stopFlag.store(true, std::memory_order_relaxed);
}

void progressive::ponderhit()
{
    if (!pondering.exchange(false, std::memory_order_relaxed))
        return;
    computeDeadline();
    if (!limited())
        stopFlag.store(true, std::memory_order_relaxed);
}

bool progressive::mateSuite()
{
    struct MateCase
    {
        const char *fen;
        bool mate;
    };
    static constexpr MateCase CASES[] = {
        {"rnbqkb1r/pppp1ppp/5n2/4p3/4P3/8/PPPP1PPP/RNBQKBNR w KQkq - 0 2", true},
        {"r1bk3r/ppp3pp/2n2B2/2Ppp3/8/8/PPPKPPPP/RN1Q1B1R b - - 0 3", true},
        {"2r2bnr/pp1pkp1p/4p3/4P3/8/n7/PPP2PPP/4K1NR w K - 0 4", true},
        {"8/1p2k1p1/8/8/5Pp1/3Q4/1P2K1P1/q5N1 b - - 0 5", true},
        {"8/8/5K2/8/3k4/2b5/7B/8 b - - 0 3", false},
        {"8/8/5K2/8/3k4/2b5/7B/8 w - - 0 3", true},
        {"rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1", false},
        {"rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 2", false},
        {"7k/8/8/8/8/8/8/K6B w - - 0 3", false},
    };

    stopFlag.store(false, std::memory_order_relaxed);
    deadlineRep.store(Clock::time_point::max().time_since_epoch().count(), std::memory_order_relaxed);
    activeLimits = {};
    activeHistory.clear();
    Worker worker(0);
    bool ok = true;
    int index = 0;
    for (const MateCase &test : CASES)
    {
        State state;
        Line line;
        const bool valid = setFen(state, test.fen);
        const MateResult found = worker.findMate(state, 20000000, line);
        State end = state;
        std::string text;
        for (Move m : line)
        {
            doMove(end, m);
            text += ' ' + moveToUci(m);
        }
        const bool pass =
            valid
            && (test.mate ? found == MateResult::FOUND && result(end) == Result::MATE : found == MateResult::NONE);
        ok = ok && pass;
        std::cout << "progressive mate " << ++index << (test.mate ? " found" + text : " none")
                  << (pass ? " ok" : " FAIL") << std::endl;
    }
    std::cout << "progressive mate suite " << (ok ? "passed" : "failed") << std::endl;
    return ok;
}

bool progressive::isRunning() { return searching.load(std::memory_order_relaxed); }

void progressive::clear()
{
    plan.clear();
    killerStore.clear();
    for (ProofEntry &entry : proofTable)
    {
        entry.key.store(0, std::memory_order_relaxed);
        entry.effort.store(0, std::memory_order_relaxed);
    }
}

void progressive::setMoveOverhead(int ms) { moveOverhead = ms; }

void progressive::setMultiPV(int value) { multiPV = std::max(1, value); }

bool progressive::setTuningOption(const std::string &name, int value)
{
    for (Tunable &tunable : weights)
        if (name == tunable.name)
        {
            tunable.value = value;
            return true;
        }
    return false;
}
