#pragma once

#include "position.h"
#include "search.h"

#include <chrono>
#include <cstdint>

namespace manager
{
    // Samples root tension and danger before the search begins.
    void analyzeRoot(const Position &root, int searchMoveCount);

    // Computes the time budget for the side to move.
    void computeDeadline(const search::SearchLimits &limits, Color us, bool ponderHit = false);
    void setMoveOverhead(int ms); // Reserves time for communication delay

    // Supplies the latest score stability data for time decisions.
    void observe(int score, int scoreDrop, int stableIterations, double bestMoveEffort);
    // Supplies shadow MultiPV volatility, PV1-PV2 score gap, and whether PV1 dominates.
    void observeShadow(double volatility, int pvGap, bool hasGap, bool dominant = false);
    // True when enough clock remains to justify shadow MultiPV work at this iteration.
    bool shadowAllowed(double volatility);
    // Tactical tension sampled at the root in [0, 1].
    double tension();

    // Extends the deadline for a tactical position and reports success.
    bool extend();
    void recordScore(int score, int depth); // Records the final score of a move for score pressure
    void reset(); // Forgets the scores of earlier moves

    // True when a clock budget limits the search
    bool budgeted();
    int64_t optimumMs();
    int64_t elapsedMs(); // Milliseconds since the search started
    void rootFailing(bool failing); // Marks whether the root currently fails low

    // Checks whether the current iteration should stop.
    bool shouldStop(const Position &pos, int score, int scoreDrop, int stableIterations, int depth,
                    int64_t lastIterationMs);

    // Hard deadline the search threads poll
    std::chrono::steady_clock::time_point deadline();
}
