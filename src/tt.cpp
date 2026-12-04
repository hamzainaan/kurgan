#include "tt.h"

#include "stats.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <new>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace
{
    tt::Cluster *table = nullptr;
    size_t clusterCount = 0;
    size_t tableBytes = 0;
    uint64_t clusterMask = 0;
    int generation = 0;
    uint64_t keySalt = 0; // Salt mixed into stored keys so a clear needs no memory pass
    uint64_t saltState = 0;

    constexpr int CLEAR_GENERATION_STEP = 32;
    constexpr int MATE_PROTECT_AGE = 4;
    constexpr size_t HASHFULL_CLUSTERS = 250;
    constexpr size_t HUGE_PAGE = 2 * 1024 * 1024;

    uint64_t nextSalt() { return splitMix64(saltState); }

    // Allocates zeroed memory aligned for huge pages
    void *allocateZeroed(size_t bytes)
    {
#if defined(_WIN32)
        return VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
        if (bytes > std::numeric_limits<size_t>::max() - HUGE_PAGE)
            return nullptr;

        const size_t span = bytes + HUGE_PAGE;
        void *raw = mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (raw == MAP_FAILED)
            return nullptr;

        const uintptr_t base = reinterpret_cast<uintptr_t>(raw);
        const uintptr_t aligned = (base + HUGE_PAGE - 1) & ~static_cast<uintptr_t>(HUGE_PAGE - 1);
        const uintptr_t end = aligned + bytes;
        if (aligned > base)
            munmap(raw, aligned - base);
        if (base + span > end)
            munmap(reinterpret_cast<void *>(end), base + span - end);
#if defined(MADV_HUGEPAGE)
        madvise(reinterpret_cast<void *>(aligned), bytes, MADV_HUGEPAGE);
#endif
        return reinterpret_cast<void *>(aligned);
#endif
    }

    void release(void *memory, size_t bytes)
    {
        if (memory == nullptr)
            return;
#if defined(_WIN32)
        (void)bytes;
        VirtualFree(memory, 0, MEM_RELEASE);
#else
        munmap(memory, bytes);
#endif
    }

    // A proven mate belongs to the position, not to the search that found it.
    bool protectedMate(const tt::Entry &e, uint64_t stored, int bound)
    {
        return e.bound() == tt::BOUND_EXACT && e.mate() && e.age(generation) < MATE_PROTECT_AGE
               && (e.key != stored || bound != tt::BOUND_EXACT);
    }

    // Writes an entry and counts the store by bound
    void save(tt::Entry &e, uint64_t stored, Move move, int score, int depth, int bound, int ply, int eval, bool pv)
    {
        if (bound == tt::BOUND_EXACT)
            ++stats::current().ttStoresExact;
        else if (bound == tt::BOUND_LOWER)
            ++stats::current().ttStoresLower;
        else if (bound == tt::BOUND_UPPER)
            ++stats::current().ttStoresUpper;

        e.key = stored;
        e.move = move;
        e.score = static_cast<int16_t>(tt::scoreToTT(score, ply));
        e.eval = static_cast<int16_t>(eval);
        e.depthPv = static_cast<uint8_t>(std::clamp(depth, 0, 127) | (pv ? 128 : 0));
        e.genBound = static_cast<uint8_t>((generation << 2) | bound);
    }
}

int tt::scoreFromTT(int score, int ply)
{
    return score >= MATE_THRESHOLD ? score - ply : (score <= -MATE_THRESHOLD ? score + ply : score);
}

int tt::scoreToTT(int score, int ply)
{
    return score >= MATE_THRESHOLD ? score + ply : (score <= -MATE_THRESHOLD ? score - ply : score);
}

void tt::resize(size_t megabytes)
{
    if (megabytes == 0)
        megabytes = 1;

    const uint64_t clusters = static_cast<uint64_t>(megabytes) * 1024 * 1024 / sizeof(Cluster);
    if (clusters > static_cast<uint64_t>(std::numeric_limits<size_t>::max() / sizeof(Cluster)))
        throw std::bad_alloc();

    size_t n = 1;
    while (static_cast<uint64_t>(n) * 2 <= clusters)
        n *= 2;

    const size_t bytes = n * sizeof(Cluster);
    void *memory = allocateZeroed(bytes);
    if (memory == nullptr)
        throw std::bad_alloc();

    release(table, tableBytes);
    table = static_cast<Cluster *>(memory);
    clusterCount = n;
    tableBytes = bytes;
    clusterMask = n - 1;
}

void tt::clear()
{
    keySalt = nextSalt();
    generation = (generation + CLEAR_GENERATION_STEP) & 63;
}

bool tt::allocated() { return table != nullptr; }

void tt::newSearch() { generation = (generation + 1) & 63; }

void tt::prefetch(uint64_t key)
{
#if defined(__GNUC__) || defined(__clang__)
    if (table != nullptr)
        __builtin_prefetch(&table[key & clusterMask]);
#else
    (void)key;
#endif
}

tt::Entry *tt::probe(uint64_t key)
{
    if (table == nullptr)
        return nullptr;

    stats::Tally &tally = stats::current();
    ++tally.ttProbes;

    // An occupied cluster without a matching key counts as a collision.
    const uint64_t stored = key ^ keySalt;
    bool occupied = false;
    for (Entry &e : table[key & clusterMask].entry)
    {
        if (!e.empty() && e.key == stored)
        {
            ++tally.ttHits;
            if (e.bound() == BOUND_EXACT)
                ++tally.ttExact;
            return &e;
        }
        occupied |= !e.empty();
    }

    if (occupied)
        ++tally.ttCollisions;

    return nullptr;
}

void tt::store(uint64_t key, Move move, int score, int depth, int bound, int ply, int eval, bool pv)
{
    if (table == nullptr)
        return;

    const uint64_t stored = key ^ keySalt;
    Cluster &cluster = table[key & clusterMask];

    // Refresh an existing entry before considering an empty slot.
    Entry *freeSlot = nullptr;
    for (Entry &e : cluster.entry)
    {
        if (!e.empty() && e.key == stored)
        {
            if (!protectedMate(e, stored, bound)
                && (bound == BOUND_EXACT || depth + 4 > e.depth() || e.age(generation) != 0))
                save(e, stored, move == Move() ? e.move : move, score, depth, bound, ply, eval, pv);
            return;
        }
        if (freeSlot == nullptr && e.empty())
            freeSlot = &e;
    }

    if (freeSlot != nullptr)
    {
        save(*freeSlot, stored, move, score, depth, bound, ply, eval, pv);
        return;
    }

    Entry *victim = nullptr;
    int worst = 0;
    for (Entry &e : cluster.entry)
    {
        if (protectedMate(e, stored, bound))
            continue;

        const int value = e.depth() - 8 * e.age(generation);
        if (victim == nullptr || value < worst)
        {
            worst = value;
            victim = &e;
        }
    }

    if (victim != nullptr)
        save(*victim, stored, move, score, depth, bound, ply, eval, pv);
}

int tt::hashfull()
{
    if (table == nullptr)
        return 0;

    const size_t sampled = std::min(clusterCount, HASHFULL_CLUSTERS);
    size_t used = 0;
    for (size_t i = 0; i < sampled; ++i)
        for (const Entry &e : table[i].entry)
            if (!e.empty() && e.age(generation) == 0)
                ++used;

    return static_cast<int>(used * 1000 / (sampled * CLUSTER_SIZE));
}
