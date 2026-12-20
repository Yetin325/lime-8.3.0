#ifndef LIME_GRAPHICS_FRAME_DRIVER_TRACE_H
#define LIME_GRAPHICS_FRAME_DRIVER_TRACE_H

#include <cstdint>

namespace lime {
namespace FrameTimeline {

#ifdef HX_WINDOWS
    bool DriverTraceEnabled();
    std::uint64_t DriverThreadCycles();
    void WriteSlowDriverCommand(std::uint64_t frame, std::uint64_t batch,
        std::uint64_t index, std::uintptr_t address, std::uint64_t begin, std::uint64_t end);
#else
    inline bool DriverTraceEnabled() { return false; }
#endif

}
}

#endif
