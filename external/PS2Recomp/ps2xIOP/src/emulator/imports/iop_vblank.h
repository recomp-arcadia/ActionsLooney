#pragma once

#include <cstdint>
#include <vector>

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopGuestExecutor;
    class IopKernel;

    class IopVblank
    {
    public:
        explicit IopVblank(IopKernel &kernel) noexcept;

        void reset() noexcept;
        [[nodiscard]] bool dispatchImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle);
        void serviceDue(uint64_t currentCycle, IopGuestExecutor &executor);
        [[nodiscard]] uint64_t nextEventCycle(uint64_t fallback) const noexcept;

    private:
        struct Handler
        {
            int startEnd = 0;
            int priority = 0;
            uint32_t function = 0u;
            uint32_t arg = 0u;
            uint32_t gp = 0u;
        };

        IopKernel &m_kernel;
        std::vector<Handler> m_handlers;
        uint64_t m_nextStartCycle = 0u;
        uint64_t m_nextEndCycle = 0u;
        bool m_servicing = false;
    };
}
