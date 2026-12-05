#pragma once

#include <cstdint>
#include <string>
#include <type_traits>

namespace stats
{
#ifdef KURGAN_STATS
    constexpr bool ENABLED = true;
#else
    constexpr bool ENABLED = false;
#endif

    struct NoCounter
    {
        NoCounter &operator++() { return *this; }
        NoCounter &operator+=(uint64_t) { return *this; }
        operator uint64_t() const { return 0; }
    };

    using Counter = std::conditional_t<ENABLED, uint64_t, NoCounter>;

    // Search counters collected per thread
    struct Tally
    {
        uint64_t nodes = 0;
        Counter qnodes{};

        Counter ttProbes{};
        Counter ttHits{};
        Counter ttExact{};
        Counter ttCutoffs{};
        Counter ttCollisions{};
        Counter ttStoresExact{};
        Counter ttStoresLower{};
        Counter ttStoresUpper{};

        Counter listNodes{};
        Counter cutNodes{};
        Counter ttMoveCutoffs{};
        Counter firstCutoffs{};
        Counter earlyCutoffs{}; // Cutoffs within the first three moves.
        Counter movesSearched{};

        // LMR statistics distinguish verified fail-highs from refuted ones.
        Counter lmrCount{};
        Counter lmrReduction{}; // Sum of all reductions.
        Counter lmrFailHigh{};
        Counter lmrResearch{};
        Counter lmrVerified{};
        Counter lmrRefuted{};
        Counter lmrResearchNodes{};

        Counter iidCount{};

        Counter nmpEligible{}; // Nodes that passed the NMP gate.
        Counter nmpCutoffs{};
        Counter rfpCutoffs{};
        Counter razorCutoffs{};
        Counter probcutEligible{}; // Nodes that scanned their captures.
        Counter probcutCutoffs{};
        Counter lmpPruned{};
        Counter futilityPruned{};
        Counter seeQuietPruned{};

        Counter seeRejects{};
        Counter qsearchCutoffs{};
        Counter standPatCutoffs{};

        Counter evalCalls{};
        Counter evalRebuilds{}; // Half accumulators rebuilt from scratch.
        Counter evalRefills{}; // Half accumulators refilled from the king cache.
        Counter evalUpdates{}; // Feature rows applied incrementally.

        Counter shadowSearches{};
        Counter shadowNodes{};
        Counter shadowVerifies{};
        Counter shadowPromotions{};
    };

    // Returns the calling thread's counters.
    Tally &current();

    // Records a finished worker's counters.
    void record(int worker, int depth, int completed);
    // Drops every recorded worker tally
    void clearRecords();

    // True when each search prints its statistics table.
    bool reporting();
    void setReporting(bool value);

    // Returns the aggregate table accumulated since the last clearRecords call.
    std::string report();
    // Prints the report as info string lines
    void print();
}
