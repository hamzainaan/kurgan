#pragma once

#include "progressive.h"
#include "search.h"

namespace progressive
{
    void prepare(const State &root, const search::SearchLimits &limits, const History &history);
    void go(const State &root, const search::SearchLimits &limits);
    void stop();
    void ponderhit();
    bool isRunning();
    void clear();
    bool mateSuite();
    void setMoveOverhead(int ms);
    void setMultiPV(int value);
    bool setTuningOption(const std::string &name, int value);
}
