#include <iostream>

#include "nnue.h"
#include "uci.h"
#include "version.h"

int main()
{
    std::cerr << "Kurgan " << KURGAN_VERSION << " by Hamza Inan (build " << KURGAN_BUILD << ")" << std::endl;

    if (!nnue::load())
    {
        std::cerr << "the embedded network has the wrong size" << std::endl;
        return 1;
    }

    uci::loop();
    return 0;
}
