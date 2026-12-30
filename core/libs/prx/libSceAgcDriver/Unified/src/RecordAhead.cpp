#include "prx/libSceAgcDriver/Unified/include/RecordAhead.hpp"
#include <thread>

namespace AgcDriver::Unified::RecordAhead {

bool OnBuilders() {
    constexpr unsigned FewestThreads = 8u;
    static const bool prepares = std::thread::hardware_concurrency() >= FewestThreads;
    return prepares;
}

}
