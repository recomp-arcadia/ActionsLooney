#include "iop_vblank.h"

#include "../core/iop_cpu.h"
#include "../iop_emulator_const.h"
#include "../core/iop_kernel.h"
#include "../services/iop_rpc.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace ps2x::iop::detail
{
    IopVblank::IopVblank(IopKernel &kernel) noexcept
        : m_kernel(kernel)
    {
        reset();
    }

    void IopVblank::reset() noexcept
    {
        m_handlers.clear();
        m_nextStartCycle = kVblankPeriodCycles;
        m_nextEndCycle = kVblankEndPhaseCycles;
        m_servicing = false;
    }

    bool IopVblank::dispatchImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle)
    {
        switch (ordinal)
        {
        case 4: // WaitVblankStart
        case 5: // WaitVblankEnd
        case 6: // WaitVblank
        case 7: // WaitNonVblank
        {
            const bool waitForEnd = ordinal == 5u || ordinal == 7u;
            const uint64_t phase = waitForEnd ? kVblankEndPhaseCycles : 0u;
            const uint64_t fieldStart = currentCycle - (currentCycle % kVblankPeriodCycles);
            uint64_t wakeCycle = fieldStart + phase;
            if (wakeCycle <= currentCycle)
                wakeCycle += kVblankPeriodCycles;
            m_kernel.delayCurrentUntil(wakeCycle, cpu);
            cpu.gpr[2] = 0u;
            return true;
        }
        case 8: // RegisterVblankHandler
        {
            const int startEnd = static_cast<int>(cpu.gpr[4]) & 1;
            const int priority = static_cast<int>(cpu.gpr[5]);
            const uint32_t function = cpu.gpr[6];
            const uint32_t arg = cpu.gpr[7];
            const uint32_t gp = cpu.gpr[28];
            if (function == 0u)
            {
                cpu.gpr[2] = 0xFFFFFFFFu;
                return true;
            }
            if (m_handlers.empty())
            {
                const uint64_t fieldStart = currentCycle - (currentCycle % kVblankPeriodCycles);
                m_nextStartCycle = fieldStart + kVblankPeriodCycles;
                m_nextEndCycle = fieldStart + kVblankEndPhaseCycles;
                if (m_nextEndCycle <= currentCycle)
                    m_nextEndCycle += kVblankPeriodCycles;
            }
            const bool exists = std::any_of(m_handlers.begin(), m_handlers.end(),
                                            [&](const Handler &h)
                                            { return h.startEnd == startEnd && h.function == function; });
            if (!exists)
            {
                m_handlers.push_back(Handler{startEnd, priority, function, arg, gp});
                std::stable_sort(m_handlers.begin(), m_handlers.end(),
                                 [](const Handler &a, const Handler &b)
                                 { return a.priority < b.priority; });
                static const bool s_diagBl1 = std::getenv("PS2X_DIAG_BL1") != nullptr;
                if (s_diagBl1)
                {
                    std::fprintf(stderr,
                                 "[diag:iop_vblank] register startEnd=%d prio=%d fn=0x%x arg=0x%x total=%zu\n",
                                 startEnd, priority, function, arg, m_handlers.size());
                }
            }
            cpu.gpr[2] = 0u;
            return true;
        }
        case 9: // ReleaseVblankHandler
        {
            const int startEnd = static_cast<int>(cpu.gpr[4]) & 1;
            const uint32_t function = cpu.gpr[5];
            m_handlers.erase(
                std::remove_if(m_handlers.begin(), m_handlers.end(),
                               [&](const Handler &h)
                               { return h.startEnd == startEnd && h.function == function; }),
                m_handlers.end());
            cpu.gpr[2] = 0u;
            return true;
        }
        default:
            return false;
        }
    }

    void IopVblank::serviceDue(uint64_t currentCycle, IopGuestExecutor &executor)
    {
        if (m_servicing || m_handlers.empty())
            return;

        struct Guard
        {
            bool &flag;
            ~Guard() { flag = false; }
        };
        m_servicing = true;
        Guard guard{m_servicing};

        auto runPhase = [&](int phase)
        {
            const std::vector<Handler> snapshot = m_handlers;
            for (const Handler &h : snapshot)
            {
                if (h.startEnd != phase || h.function == 0u)
                    continue;
                const uint32_t keep = executor.executeGuestFunctionWithBudget(
                    h.function, h.arg, 0u, 0u, 0u, h.gp, 100000u);
                if (keep == 0u)
                {
                    m_handlers.erase(
                        std::remove_if(m_handlers.begin(), m_handlers.end(),
                                       [&](const Handler &entry)
                                       { return entry.startEnd == h.startEnd && entry.function == h.function; }),
                        m_handlers.end());
                }
            }
        };

        if (currentCycle >= m_nextStartCycle)
        {
            const uint64_t missed = (currentCycle - m_nextStartCycle) / kVblankPeriodCycles;
            m_nextStartCycle += (missed + 1ull) * kVblankPeriodCycles;
            runPhase(0);
        }
        if (currentCycle >= m_nextEndCycle)
        {
            const uint64_t missed = (currentCycle - m_nextEndCycle) / kVblankPeriodCycles;
            m_nextEndCycle += (missed + 1ull) * kVblankPeriodCycles;
            runPhase(1);
        }
    }

    uint64_t IopVblank::nextEventCycle(uint64_t fallback) const noexcept
    {
        if (m_handlers.empty())
            return fallback;
        uint64_t earliest = fallback;
        for (const Handler &h : m_handlers)
        {
            const uint64_t candidate = (h.startEnd == 0) ? m_nextStartCycle : m_nextEndCycle;
            earliest = std::min(earliest, candidate);
        }
        return earliest;
    }
}
