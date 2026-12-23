#pragma once

#include "types.h"

#include <cstddef>
#include <cstdint>

class Position;

// KNet v3 uses 32 king buckets with mirrored files, a 512-wide SCReLU hidden
// layer and eight output buckets selected by piece count.
namespace nnue
{
    constexpr int KING_BUCKETS = 32;
    constexpr int FEATURES_PER_BUCKET = 768;
    constexpr int INPUT_SIZE = KING_BUCKETS * FEATURES_PER_BUCKET;
    constexpr int HALF_DIM = 512;
    constexpr int OUTPUT_BUCKETS = 8;

    constexpr int PIECE_STRIDE = 64;
    constexpr int COLOUR_STRIDE = 6 * PIECE_STRIDE;

    // QA scales the features and QB scales the output head.
    constexpr int QA = 255;
    constexpr int QB = 64;
    constexpr int EVAL_SCALE = 400;
    constexpr int64_t HEAD_DIVISOR = static_cast<int64_t>(QA) * QA * QB;

    // Byte size of a headerless little-endian int16 Bullet network.
    constexpr size_t NET_SIZE = static_cast<size_t>(INPUT_SIZE) * HALF_DIM * 2 + HALF_DIM * 2
                                + static_cast<size_t>(OUTPUT_BUCKETS) * 2 * HALF_DIM * 2 + OUTPUT_BUCKETS * 2;

    // Loads the network linked into the binary and returns false when its size is wrong.
    bool load();

    // Returns a short identifier of the network
    uint32_t hash();

    // Evaluates the position in engine centipawns from the side to move.
    int evaluate(const Position &pos);
}
