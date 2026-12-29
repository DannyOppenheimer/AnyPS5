#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include <cstdlib>
#include <string_view>

namespace AgcDriver::Unified {

bool RouteOn() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_ROUTE");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return on;
}

}
