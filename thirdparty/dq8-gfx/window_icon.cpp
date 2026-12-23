// Replaces DQ8-Recompiled's sdlgpu_window_icon.cpp, which embeds that
// project's icon. No icon is set; on Windows DQ8's version did not set one
// either.

#include "gfx/backends/sdlgpu/sdlgpu_window.h"

#include <atomic>
#include <cstdint>

// Profiling counters referenced by sdlgpu_backend.cpp's stats reporter.
std::atomic<bool> g_gsFrontendTiming{false};
std::atomic<uint64_t> g_gsFrontendPacketNanos{0u};
std::atomic<uint64_t> g_gsFrontendPacketCount{0u};
std::atomic<uint64_t> g_gsUploadNativeNanos{0u};
std::atomic<uint64_t> g_gsUploadNativeCount{0u};
std::atomic<uint64_t> g_mpegGetPictureNanos{0u};
std::atomic<uint64_t> g_mpegGetPictureCount{0u};
std::atomic<uint64_t> g_mpegWriteFrameNanos{0u};
std::atomic<uint64_t> g_mpegWriteFrameCount{0u};
std::atomic<uint64_t> g_mpegDemuxNanos{0u};
std::atomic<uint64_t> g_mpegDemuxCount{0u};
std::atomic<uint64_t> g_mpegDemuxRefusedCount{0u};
std::atomic<uint64_t> g_mpegPendingEsPeakBytes{0u};
std::atomic<uint64_t> g_eeGuestDispatchCount{0u};
std::atomic<uint64_t> g_eeTransferThrowCount{0u};
std::atomic<uint64_t> g_eeTransferSuspendCount{0u};
std::atomic<uint64_t> g_eeRunLoopIterations{0u};
std::atomic<uint64_t> g_eeRunLoopResumeCount{0u};
std::atomic<uint64_t> g_eeProcessPendingEventsCount{0u};
std::atomic<uint64_t> g_eeEnterGuestCount{0u};
std::atomic<uint32_t> g_mpegDemuxThreadId{0u};
std::atomic<uint32_t> g_mpegGetPictureThreadId{0u};

namespace dq8::gfx
{

void setWindowIcon(SDL_Window *window)
{
    (void)window;
}

} // namespace dq8::gfx
