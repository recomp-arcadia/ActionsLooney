#include "runtime/ps2_vu1.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "ps2_vu1_detail.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cfenv>
#include <chrono>
#include <cmath>
#include <cstdio>
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <emmintrin.h>
#include <xmmintrin.h>
#endif
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <ps2_log.h>

namespace
{
    constexpr uint8_t laneForComponent(uint32_t component)
    {
        return static_cast<uint8_t>(1u << (3u - component));
    }

    std::atomic<uint32_t> s_diagXgStarts{0u};
    std::atomic<uint32_t> s_diagXgFinishes{0u};
    std::atomic<uint64_t> s_diagXgBytes{0u};
}

namespace
{

    struct VfRingEntry
    {
        uint64_t sequence = 0u;
        float value[4]{};
        uint8_t reg = 0u;
        uint8_t laneMask = 0u;
    };

    struct ViRingEntry
    {
        uint64_t sequence = 0u;
        int32_t value = 0;
        uint8_t reg = 0u;
    };

    struct AccRingEntry
    {
        uint64_t sequence = 0u;
        float value[4]{};
        uint8_t laneMask = 0u;
    };

    struct StoreRingEntry
    {
        uint32_t address = 0u;
        uint32_t words[4]{};
        uint8_t laneMask = 0u;
    };

    struct FlagRingEntry
    {
        uint64_t issueCycle = 0u;
        uint32_t mac = 0u;
        uint32_t status = 0u;
        uint32_t extraSticky = 0u;
        uint32_t clip = 0u;
        uint8_t kind = 0u; // bit0=mac, bit1=status, bit2=sticky, bit3=clip
    };

    struct VuCycleRing
    {
        VfRingEntry vf[8][4]{};
        ViRingEntry vi[8][2]{};
        AccRingEntry acc[8][2]{};
        StoreRingEntry store[8][2]{};
        FlagRingEntry flag[8][3]{};
        uint8_t vfCount[8]{};
        uint8_t viCount[8]{};
        uint8_t accCount[8]{};
        uint8_t storeCount[8]{};
        uint8_t flagCount[8]{};
        uint8_t nonEmptyMask = 0u;
        uint32_t efuMask = 0u;

        void reset() noexcept
        {
            nonEmptyMask = 0u;
            efuMask = 0u;
            std::memset(vfCount, 0, sizeof(vfCount));
            std::memset(viCount, 0, sizeof(viCount));
            std::memset(accCount, 0, sizeof(accCount));
            std::memset(storeCount, 0, sizeof(storeCount));
            std::memset(flagCount, 0, sizeof(flagCount));
        }
    };

    struct FastPairInfo
    {
        uint32_t upper = 0u;
        uint32_t lower = 0u;
        uint8_t vfReadReg[4]{};
        uint8_t vfReadLanes[4]{};
        uint8_t vfReadCount = 0u;
        uint16_t viReadMask = 0u;
        uint8_t accReadMask = 0u;
        uint8_t stallFlags = 0u; // bit0=waitQ, 1=waitP, 2=fdiv, 3=efu, 4=xgkick
        uint8_t upperWriteReg = 0u;
        uint8_t upperWriteLanes = 0u;
        uint8_t upperWriteLat = 0u;
        uint8_t lowerWriteReg = 0u;
        uint8_t lowerWriteLanes = 0u;
        uint8_t lowerWriteLat = 0u;
        uint8_t writtenVi = 0u;
        uint8_t viLat = 0u;
        uint8_t accWrite = 0u;
        uint8_t upperOp = 0u;
        uint8_t upperSpecial = 0u;
        uint8_t upperDest = 0u;
        uint8_t upperFs = 0u;
        uint8_t upperFt = 0u;
        uint8_t upperFd = 0u;
        uint8_t lowerOp = 0u;
        uint8_t lowerDirect = 0u;
        uint8_t lowerFunct2 = 0u;
        uint8_t lowerDest = 0u;
        uint8_t lowerFs = 0u;
        uint8_t lowerFt = 0u;
        uint8_t lowerIs = 0u;
        uint8_t lowerIt = 0u;
        uint8_t lowerId = 0u;
        int16_t lowerImm11 = 0;
        int16_t lowerImm15 = 0;
        uint8_t flags = 0u; // bit0=needsFmacFlags, 1=delaysNextBranch, 2=hasHaltBit, 3=eBit, 4=iBit, 5=upperFast, 6=lowerFast, 7=upperIsNop
    };

    constexpr uint8_t kFastNeedsFmacFlags = 0x01u;
    constexpr uint8_t kFastDelaysBranch = 0x02u;
    constexpr uint8_t kFastHasHaltBit = 0x04u;
    constexpr uint8_t kFastEBit = 0x08u;
    constexpr uint8_t kFastIBit = 0x10u;
    constexpr uint8_t kFastUpperFast = 0x20u;
    constexpr uint8_t kFastLowerFast = 0x40u;
    constexpr uint8_t kFastUpperNop = 0x80u;

    thread_local VuCycleRing s_cycleRing[2]{};
    thread_local std::array<FastPairInfo, 2048u> s_fastPairs[2]{};

    inline VuCycleRing &cycleRing(VU1Interpreter::Unit u) noexcept
    {
        return s_cycleRing[static_cast<size_t>(u) & 1u];
    }

    inline std::array<FastPairInfo, 2048u> &fastPairTable(VU1Interpreter::Unit u) noexcept
    {
        return s_fastPairs[static_cast<size_t>(u) & 1u];
    }

    inline uint32_t firstFreeBit(uint32_t mask, uint32_t capacity) noexcept
    {
        const uint32_t freeMask = (~mask) & ((1u << capacity) - 1u);
        return freeMask ? static_cast<uint32_t>(std::countr_zero(freeMask)) : capacity;
    }

    inline int32_t vuOrderedBitsFast(float v) noexcept
    {
        int32_t i = 0;
        std::memcpy(&i, &v, sizeof(i));
        if (i < 0)
            i = static_cast<int32_t>(0x80000000u - static_cast<uint32_t>(i));
        return i;
    }

    inline float vuMaxFast(float a, float b) noexcept
    {
        return (vuOrderedBitsFast(a) >= vuOrderedBitsFast(b)) ? a : b;
    }

    inline float vuMinFast(float a, float b) noexcept
    {
        return (vuOrderedBitsFast(a) <= vuOrderedBitsFast(b)) ? a : b;
    }

    inline int32_t vuFloatToIntFast(float value, float scale) noexcept
    {
        const double scaled = static_cast<double>(value) * static_cast<double>(scale);
        if (scaled >= static_cast<double>(std::numeric_limits<int32_t>::max()))
            return std::numeric_limits<int32_t>::max();
        if (scaled <= static_cast<double>(std::numeric_limits<int32_t>::min()))
            return std::numeric_limits<int32_t>::min();
        return static_cast<int32_t>(scaled);
    }

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    inline __m128 clampFinitePs(__m128 v) noexcept
    {
        const __m128 posMax = _mm_set1_ps(std::numeric_limits<float>::max());
        const __m128 negMax = _mm_set1_ps(-std::numeric_limits<float>::max());
        return _mm_min_ps(_mm_max_ps(v, negMax), posMax);
    }
#endif
}

void VU1Interpreter::addVfRead(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (lanes == 0u)
        return;
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
        {
            usage.vfRead[index].lanes |= lanes;
            return;
        }
    }
    if (usage.vfReadCount < usage.vfRead.size())
        usage.vfRead[usage.vfReadCount++] = {reg, lanes};
}

void VU1Interpreter::addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (reg == 0u || lanes == 0u)
        return;
    if (usage.vfWrite.reg == 0u)
        usage.vfWrite = {reg, lanes};
    else if (usage.vfWrite.reg == reg)
        usage.vfWrite.lanes |= lanes;
}

uint8_t VU1Interpreter::vfReadLanes(const InstructionUsage &usage, uint8_t reg)
{
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
            return usage.vfRead[index].lanes;
    }
    return 0u;
}

VU1Interpreter::VU1Interpreter(Unit unit)
    : m_unit(unit)
{
    reset();
}

void VU1Interpreter::resetScheduler()
{
    m_fdiv = {};
    m_efu = {};
    cycleRing(m_unit).reset();
    m_xgkick.active = false;
    m_xgkick.sourceAddress = 0u;
    m_xgkick.totalBytes = 0u;
    m_xgkick.copiedBytes = 0u;
    m_xgkick.currentTagEnd = 0u;
    m_xgkick.cycleCredit = 0u;
    m_xgkick.issueCycle = 0u;
    m_xgkick.currentTagEop = false;
    m_vfReady = {};
    m_viReady = {};
    m_accReady = {};
    m_vfLatestWrite = {};
    m_viLatestWrite = {};
    m_accLatestWrite = {};
    m_nextWriteSequence = 0;
    m_efuResourceReady = 0;
    m_workingClip = m_state.clip;
    m_viBranchBackupValue = 0;
    m_viBranchBackupReg = 0;
    m_viBranchBackupValid = false;
    m_stopRequested = false;
    m_pendingHaltD = false;
    m_pendingHaltT = false;
}

void VU1Interpreter::reset()
{
    std::memset(&m_state, 0, sizeof(m_state));
    m_state.vf[0][3] = 1.0f;
    m_state.q = 1.0f;
    m_state.r = 0x3F800000u;
    m_cycle = 0;
    resetScheduler();
}

float VU1Interpreter::broadcast(const float *vf, uint8_t bc)
{
    return normalizeOperand(vf[bc & 3u]);
}

float VU1Interpreter::normalizeOperand(float value) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t exponent = (bits >> 23) & 0xFFu;
    if (exponent == 0u)
    {
        bits &= 0x80000000u;
    }
    else if (exponent == 0xFFu)
    {
        bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
    }
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

float VU1Interpreter::normalizeResult(float value, uint32_t &laneFlags) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = bits & 0x80000000u;
    const uint32_t magnitude = bits & 0x7FFFFFFFu;
    const uint32_t exponent = (bits >> 23) & 0xFFu;

    laneFlags = sign != 0u ? 0x2u : 0u;
    if (magnitude == 0u)
    {
        laneFlags |= 0x1u;
    }
    else if (exponent == 0u)
    {
        laneFlags |= 0x5u;
        bits = sign;
    }
    else if (exponent == 0xFFu)
    {
        laneFlags |= 0x8u;
        bits = sign | 0x7F7FFFFFu;
    }

    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint32_t VU1Interpreter::microAddressMask() const
{
    return m_unit == Unit::VU1 ? 0x3FFFu : 0x0FFFu;
}

int32_t VU1Interpreter::readBranchVi(uint8_t reg) const
{
    if (reg == 0u)
        return 0;
    if (m_viBranchBackupValid &&
        m_viBranchBackupReg == reg)
    {
        return m_viBranchBackupValue;
    }
    return m_state.vi[reg];
}

void VU1Interpreter::recordViWriteForBranch(uint8_t reg, int32_t oldValue)
{
    if (reg == 0u)
        return;
    m_viBranchBackupValue = oldValue;
    m_viBranchBackupReg = reg;
    m_viBranchBackupValid = true;
}

void VU1Interpreter::applyDest(float *dst, const float *result, uint8_t dest)
{
    if (dest & 0x8u)
        dst[0] = result[0];
    if (dest & 0x4u)
        dst[1] = result[1];
    if (dest & 0x2u)
        dst[2] = result[2];
    if (dest & 0x1u)
        dst[3] = result[3];
}

void VU1Interpreter::applyDestAcc(const float *result, uint8_t dest)
{
    applyDest(m_state.acc, result, dest);
}

void VU1Interpreter::normalizeFmacResult(float *result, uint8_t dest,
                                         uint8_t laneFlags[4])
{
    for (uint32_t component = 0; component < 4u; ++component)
    {
        laneFlags[component] = 0u;
        if ((dest & laneForComponent(component)) == 0u)
            continue;

        long double exactResult = 0.0L;
        if (calculateFmacExactResult(component, exactResult))
        {
            laneFlags[component] = normalizeFmacExactResult(result[component], exactResult);
            continue;
        }

        uint32_t flags = 0u;
        result[component] = normalizeResult(result[component], flags);
        laneFlags[component] = static_cast<uint8_t>(flags);
    }
}

bool VU1Interpreter::calculateFmacExactResult(uint32_t component,
                                               long double &result) const
{
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu
                                ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu))
                                : 0xFFu;
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);

    const auto operand = [this](float value)
    {
        return static_cast<long double>(normalizeOperand(value));
    };
    const auto vs = [&](uint32_t lane)
    {
        return operand(m_state.vf[fs][lane]);
    };
    const auto vt = [&](uint32_t lane)
    {
        return operand(m_state.vf[ft][lane]);
    };
    const auto acc = [&](uint32_t lane)
    {
        return operand(m_state.acc[lane]);
    };

    const long double q = operand(m_state.q);
    const long double i = operand(m_state.i);

    if (op < 0x3Cu)
    {
        if (op <= 0x03u)
            result = vs(component) + vt(op & 3u);
        else if (op <= 0x07u)
            result = vs(component) - vt(op & 3u);
        else if (op <= 0x0Bu)
            result = acc(component) + vs(component) * vt(op & 3u);
        else if (op <= 0x0Fu)
            result = acc(component) - vs(component) * vt(op & 3u);
        else if (op >= 0x18u && op <= 0x1Bu)
            result = vs(component) * vt(op & 3u);
        else
        {
            switch (op)
            {
            case 0x1Cu:
                result = vs(component) * q;
                break;
            case 0x1Eu:
                result = vs(component) * i;
                break;
            case 0x20u:
                result = vs(component) + q;
                break;
            case 0x21u:
                result = acc(component) + vs(component) * q;
                break;
            case 0x22u:
                result = vs(component) + i;
                break;
            case 0x23u:
                result = acc(component) + vs(component) * i;
                break;
            case 0x24u:
                result = vs(component) - q;
                break;
            case 0x25u:
                result = acc(component) - vs(component) * q;
                break;
            case 0x26u:
                result = vs(component) - i;
                break;
            case 0x27u:
                result = acc(component) - vs(component) * i;
                break;
            case 0x28u:
                result = vs(component) + vt(component);
                break;
            case 0x29u:
                result = acc(component) + vs(component) * vt(component);
                break;
            case 0x2Au:
                result = vs(component) * vt(component);
                break;
            case 0x2Cu:
                result = vs(component) - vt(component);
                break;
            case 0x2Du:
                result = acc(component) - vs(component) * vt(component);
                break;
            case 0x2Eu:
            {
                static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
                static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
                result = component == 3u
                             ? 0.0L
                             : acc(component) - vs(left[component]) * vt(right[component]);
                break;
            }
            default:
                return false;
            }
        }
        return true;
    }

    if (special <= 0x03u)
        result = vs(component) + vt(special & 3u);
    else if (special <= 0x07u)
        result = vs(component) - vt(special & 3u);
    else if (special <= 0x0Bu)
        result = acc(component) + vs(component) * vt(special & 3u);
    else if (special <= 0x0Fu)
        result = acc(component) - vs(component) * vt(special & 3u);
    else if (special >= 0x18u && special <= 0x1Bu)
        result = vs(component) * vt(special & 3u);
    else
    {
        switch (special)
        {
        case 0x1Cu:
            result = vs(component) * q;
            break;
        case 0x1Eu:
            result = vs(component) * i;
            break;
        case 0x20u:
            result = vs(component) + q;
            break;
        case 0x21u:
            result = acc(component) + vs(component) * q;
            break;
        case 0x22u:
            result = vs(component) + i;
            break;
        case 0x23u:
            result = acc(component) + vs(component) * i;
            break;
        case 0x24u:
            result = vs(component) - q;
            break;
        case 0x25u:
            result = acc(component) - vs(component) * q;
            break;
        case 0x26u:
            result = vs(component) - i;
            break;
        case 0x27u:
            result = acc(component) - vs(component) * i;
            break;
        case 0x28u:
            result = vs(component) + vt(component);
            break;
        case 0x29u:
            result = acc(component) + vs(component) * vt(component);
            break;
        case 0x2Au:
            result = vs(component) * vt(component);
            break;
        case 0x2Cu:
            result = vs(component) - vt(component);
            break;
        case 0x2Du:
            result = acc(component) - vs(component) * vt(component);
            break;
        case 0x2Eu:
        {
            static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
            static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
            result = component == 3u
                         ? 0.0L
                         : vs(left[component]) * vt(right[component]);
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

uint8_t VU1Interpreter::normalizeFmacExactResult(float &value,
                                                  long double exactResult) const
{
    const bool negative = std::signbit(exactResult);
    const long double magnitude = std::fabs(exactResult);
    const long double maximum = static_cast<long double>(std::numeric_limits<float>::max());
    const long double minimum = static_cast<long double>(std::numeric_limits<float>::min());
    uint8_t flags = negative ? 0x2u : 0u;

    uint32_t bits = negative ? 0x80000000u : 0u;
    if (magnitude == 0.0L)
    {
        flags |= 0x1u;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude > maximum)
    {
        flags |= 0x8u;
        bits |= 0x7F7FFFFFu;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude < minimum)
    {
        flags |= 0x5u;
        std::memcpy(&value, &bits, sizeof(value));
    }

    return flags;
}

uint32_t VU1Interpreter::calculateFmacProductSticky(uint8_t dest) const
{
    uint32_t extraSticky = 0u;
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu)) : 0xFFu;
    const bool productSum =
        (op >= 0x08u && op <= 0x0Fu) ||
        op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
        op == 0x29u || op == 0x2Du || op == 0x2Eu ||
        (special >= 0x08u && special <= 0x0Fu) ||
        special == 0x21u || special == 0x23u || special == 0x25u ||
        special == 0x27u || special == 0x29u || special == 0x2Du;
    if (!productSum)
        return 0u;

    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((dest & laneForComponent(component)) == 0u)
            continue;
        static constexpr uint8_t crossLeft[4] = {1u, 2u, 0u, 3u};
        static constexpr uint8_t crossRight[4] = {2u, 0u, 1u, 3u};
        const uint8_t leftComponent = op == 0x2Eu ? crossLeft[component] : static_cast<uint8_t>(component);
        const float left = normalizeOperand(m_state.vf[fs][leftComponent]);
        float right = 0.0f;
        if ((op >= 0x08u && op <= 0x0Fu) || (special >= 0x08u && special <= 0x0Fu))
        {
            right = normalizeOperand(m_state.vf[ft][(op >= 0x08u && op <= 0x0Fu ? op : special) & 3u]);
        }
        else if (op == 0x21u || op == 0x25u || special == 0x21u || special == 0x25u)
        {
            right = normalizeOperand(m_state.q);
        }
        else if (op == 0x23u || op == 0x27u || special == 0x23u || special == 0x27u)
        {
            right = normalizeOperand(m_state.i);
        }
        else if (op == 0x2Eu)
        {
            right = normalizeOperand(m_state.vf[ft][crossRight[component]]);
        }
        else
        {
            right = normalizeOperand(m_state.vf[ft][component]);
        }

        float product = left * right;
        const long double exactProduct = static_cast<long double>(left) * static_cast<long double>(right);
        const uint8_t productFlags = normalizeFmacExactResult(product, exactProduct);
        // Product-sum instructions report Z/S/U/O from the add/subtract result
        // as current flags, while every product condition accumulates into the
        // corresponding sticky flag.
        extraSticky |= productFlags & 0xFu;
    }
    return extraSticky;
}

void VU1Interpreter::updateFmacFlags(const uint8_t laneFlags[4], uint8_t dest,
                                     uint32_t extraSticky)
{
    if (dest == 0u)
        return;

    uint32_t mac = 0u;
    uint32_t status = 0u;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        const uint8_t lane = laneForComponent(component);
        if ((dest & lane) == 0u)
            continue;

        const uint32_t flags = laneFlags[component];
        if ((flags & 0x1u) != 0u)
            mac |= lane;
        if ((flags & 0x2u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 4;
        if ((flags & 0x4u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 8;
        if ((flags & 0x8u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 12;
        status |= flags;
    }

    VuCycleRing &ring = cycleRing(m_unit);
    const uint32_t slot = static_cast<uint32_t>((m_cycle + kFmacLatency) & 7u);
    uint8_t &cnt = ring.flagCount[slot];
    if (cnt >= 3u)
    {
        reportReservedInstruction(true, 0xFFFFFFFFu);
        return;
    }
    FlagRingEntry &entry = ring.flag[slot][cnt++];
    entry.issueCycle = m_cycle;
    entry.mac = mac;
    entry.status = status;
    entry.extraSticky = extraSticky;
    entry.clip = 0u;
    entry.kind = 0x3u; // writesMac | writesStatus
    ring.nonEmptyMask |= static_cast<uint8_t>(1u << slot);
}

void VU1Interpreter::applyFmacDest(float *dst, float *result, uint8_t dest)
{
    if (!m_fmacFlagsNeeded)
    {
        applyDest(dst, result, dest);
        return;
    }
    uint8_t laneFlags[4]{};
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((dest & laneForComponent(component)) == 0u)
            continue;
        uint32_t bits = 0u;
        std::memcpy(&bits, &result[component], sizeof(bits));
        const uint32_t sign = bits & 0x80000000u;
        const uint32_t mag = bits & 0x7FFFFFFFu;
        uint8_t flags = (sign != 0u) ? 0x2u : 0u;
        if (mag == 0u)
        {
            flags |= 0x1u;
        }
        else if ((mag & 0x7F800000u) == 0u)
        {
            flags |= 0x5u;
            bits = sign;
            std::memcpy(&result[component], &bits, sizeof(bits));
        }
        else if ((mag & 0x7F800000u) == 0x7F800000u)
        {
            flags |= 0x8u;
            bits = sign | 0x7F7FFFFFu;
            std::memcpy(&result[component], &bits, sizeof(bits));
        }
        laneFlags[component] = flags;
    }
    updateFmacFlags(laneFlags, dest, 0u);
    applyDest(dst, result, dest);
}

void VU1Interpreter::applyFmacDestAcc(float *result, uint8_t dest)
{
    if (!m_fmacFlagsNeeded)
    {
        applyDestAcc(result, dest);
        return;
    }
    uint8_t laneFlags[4]{};
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((dest & laneForComponent(component)) == 0u)
            continue;
        uint32_t bits = 0u;
        std::memcpy(&bits, &result[component], sizeof(bits));
        const uint32_t sign = bits & 0x80000000u;
        const uint32_t mag = bits & 0x7FFFFFFFu;
        uint8_t flags = (sign != 0u) ? 0x2u : 0u;
        if (mag == 0u)
        {
            flags |= 0x1u;
        }
        else if ((mag & 0x7F800000u) == 0u)
        {
            flags |= 0x5u;
            bits = sign;
            std::memcpy(&result[component], &bits, sizeof(bits));
        }
        else if ((mag & 0x7F800000u) == 0x7F800000u)
        {
            flags |= 0x8u;
            bits = sign | 0x7F7FFFFFu;
            std::memcpy(&result[component], &bits, sizeof(bits));
        }
        laneFlags[component] = flags;
    }
    updateFmacFlags(laneFlags, dest, 0u);
    applyDestAcc(result, dest);
}

void VU1Interpreter::queueFsset(uint16_t immediate)
{
    VuCycleRing &ring = cycleRing(m_unit);
    const uint32_t slot = static_cast<uint32_t>((m_cycle + kFmacLatency) & 7u);
    uint8_t &cnt = ring.flagCount[slot];
    for (uint8_t i = 0u; i < cnt; ++i)
    {
        if (ring.flag[slot][i].issueCycle == m_cycle)
            ring.flag[slot][i].kind &= ~0x2u; // clear writesStatus
    }
    if (cnt < 3u)
    {
        FlagRingEntry &entry = ring.flag[slot][cnt++];
        entry.issueCycle = m_cycle;
        entry.mac = 0u;
        entry.status = static_cast<uint32_t>(immediate) & 0xFC0u;
        entry.extraSticky = 0u;
        entry.clip = 0u;
        entry.kind = 0x4u; // writesSticky
        ring.nonEmptyMask |= static_cast<uint8_t>(1u << slot);
        return;
    }
    reportReservedInstruction(false, 0xFFFFFFFEu);
}

void VU1Interpreter::queueClip(uint32_t clip)
{
    m_workingClip = ((m_workingClip << 6) | (clip & 0x3Fu)) & 0xFFFFFFu;
    VuCycleRing &ring = cycleRing(m_unit);
    const uint32_t slot = static_cast<uint32_t>((m_cycle + kFmacLatency) & 7u);
    uint8_t &cnt = ring.flagCount[slot];
    if (cnt < 3u)
    {
        FlagRingEntry &entry = ring.flag[slot][cnt++];
        entry.issueCycle = m_cycle;
        entry.mac = 0u;
        entry.status = 0u;
        entry.extraSticky = 0u;
        entry.clip = m_workingClip;
        entry.kind = 0x8u; // writesClip
        ring.nonEmptyMask |= static_cast<uint8_t>(1u << slot);
        return;
    }
    reportReservedInstruction(true, 0xFFFFFFFDu);
}

void VU1Interpreter::queueFcset(uint32_t clip)
{
    m_workingClip = clip & 0xFFFFFFu;
    VuCycleRing &ring = cycleRing(m_unit);
    const uint32_t slot = static_cast<uint32_t>((m_cycle + kFmacLatency) & 7u);
    uint8_t &cnt = ring.flagCount[slot];
    for (uint8_t i = 0u; i < cnt; ++i)
    {
        if (ring.flag[slot][i].issueCycle == m_cycle)
            ring.flag[slot][i].kind &= ~0x8u; // clear writesClip
    }
    if (cnt < 3u)
    {
        FlagRingEntry &entry = ring.flag[slot][cnt++];
        entry.issueCycle = m_cycle;
        entry.mac = 0u;
        entry.status = 0u;
        entry.extraSticky = 0u;
        entry.clip = m_workingClip;
        entry.kind = 0x8u; // writesClip
        ring.nonEmptyMask |= static_cast<uint8_t>(1u << slot);
        return;
    }
    reportReservedInstruction(false, 0xFFFFFFFAu);
}

void VU1Interpreter::queueQ(float value, uint32_t latency, uint32_t statusDi)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    m_fdiv.valid = true;
    m_fdiv.readyCycle = m_cycle + latency;
    m_fdiv.value = value;
    m_fdiv.statusDi = statusDi & 0x30u;
}

void VU1Interpreter::queueP(float value, uint32_t latency)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    VuCycleRing &ring = cycleRing(m_unit);
    const uint32_t idx = firstFreeBit(ring.efuMask, 2u);
    if (idx < 2u)
    {
        ring.efuMask |= (1u << idx);
        ScalarPipelineEntry &entry = m_efu[idx];
        entry.valid = true;
        entry.readyCycle = m_cycle + latency;
        entry.value = value;
        m_efuResourceReady = m_cycle + (latency > 0u ? latency - 1u : 0u);
        return;
    }
    reportReservedInstruction(false, 0xFFFFFFF9u);
}

void VU1Interpreter::queueStore(uint32_t address, const uint32_t words[4], uint8_t laneMask)
{
    VuCycleRing &ring = cycleRing(m_unit);
    const uint32_t slot = static_cast<uint32_t>((m_cycle + 1u) & 7u);
    uint8_t &cnt = ring.storeCount[slot];
    if (cnt < 2u)
    {
        StoreRingEntry &store = ring.store[slot][cnt++];
        store.address = address;
        store.laneMask = laneMask;
        std::memcpy(store.words, words, 16u);
        ring.nonEmptyMask |= static_cast<uint8_t>(1u << slot);
        return;
    }
    reportReservedInstruction(false, 0xFFFFFFFCu);
}

void VU1Interpreter::queueVfWrite(uint8_t reg, uint8_t laneMask,
                                  const float value[4], uint32_t latency)
{
    if (reg == 0u || laneMask == 0u)
        return;
    VuCycleRing &ring = cycleRing(m_unit);
    const uint32_t slot = static_cast<uint32_t>((m_cycle + latency) & 7u);
    uint8_t &cnt = ring.vfCount[slot];
    if (cnt < 4u)
    {
        VfRingEntry &write = ring.vf[slot][cnt++];
        const uint64_t seq = ++m_nextWriteSequence;
        write.sequence = seq;
        write.reg = reg;
        write.laneMask = laneMask;
        std::memcpy(write.value, value, 16u);
        if (laneMask == 0xFu)
        {
            m_vfLatestWrite[reg][0] = seq;
            m_vfLatestWrite[reg][1] = seq;
            m_vfLatestWrite[reg][2] = seq;
            m_vfLatestWrite[reg][3] = seq;
        }
        else
        {
            if (laneMask & 0x8u) m_vfLatestWrite[reg][0] = seq;
            if (laneMask & 0x4u) m_vfLatestWrite[reg][1] = seq;
            if (laneMask & 0x2u) m_vfLatestWrite[reg][2] = seq;
            if (laneMask & 0x1u) m_vfLatestWrite[reg][3] = seq;
        }
        ring.nonEmptyMask |= static_cast<uint8_t>(1u << slot);
        return;
    }
    reportReservedInstruction(false, 0xFFFFFFF7u);
}

void VU1Interpreter::queueViWrite(uint8_t reg, int32_t value, uint32_t latency)
{
    if (reg == 0u)
        return;
    VuCycleRing &ring = cycleRing(m_unit);
    const uint32_t slot = static_cast<uint32_t>((m_cycle + latency) & 7u);
    uint8_t &cnt = ring.viCount[slot];
    if (cnt < 2u)
    {
        ViRingEntry &write = ring.vi[slot][cnt++];
        const uint64_t seq = ++m_nextWriteSequence;
        write.sequence = seq;
        write.reg = reg;
        write.value = value;
        m_viLatestWrite[reg] = seq;
        ring.nonEmptyMask |= static_cast<uint8_t>(1u << slot);
        return;
    }
    reportReservedInstruction(false, 0xFFFFFFF6u);
}

void VU1Interpreter::queueAccWrite(uint8_t laneMask, const float value[4], uint32_t latency)
{
    if (laneMask == 0u)
        return;
    VuCycleRing &ring = cycleRing(m_unit);
    const uint32_t slot = static_cast<uint32_t>((m_cycle + latency) & 7u);
    uint8_t &cnt = ring.accCount[slot];
    if (cnt < 2u)
    {
        AccRingEntry &write = ring.acc[slot][cnt++];
        const uint64_t seq = ++m_nextWriteSequence;
        write.sequence = seq;
        write.laneMask = laneMask;
        std::memcpy(write.value, value, 16u);
        if (laneMask == 0xFu)
        {
            m_accLatestWrite[0] = seq;
            m_accLatestWrite[1] = seq;
            m_accLatestWrite[2] = seq;
            m_accLatestWrite[3] = seq;
        }
        else
        {
            if (laneMask & 0x8u) m_accLatestWrite[0] = seq;
            if (laneMask & 0x4u) m_accLatestWrite[1] = seq;
            if (laneMask & 0x2u) m_accLatestWrite[2] = seq;
            if (laneMask & 0x1u) m_accLatestWrite[3] = seq;
        }
        ring.nonEmptyMask |= static_cast<uint8_t>(1u << slot);
        return;
    }
    reportReservedInstruction(true, 0xFFFFFFF5u);
}

void VU1Interpreter::commitReadyPipelines()
{
    VuCycleRing &ring = cycleRing(m_unit);
    const uint32_t slot = static_cast<uint32_t>(m_cycle & 7u);
    if ((ring.nonEmptyMask & (1u << slot)) != 0u)
    {
        ring.nonEmptyMask &= static_cast<uint8_t>(~(1u << slot));

        const uint8_t fCnt = ring.flagCount[slot];
        if (fCnt != 0u)
        {
            ring.flagCount[slot] = 0u;
            for (uint8_t i = 0u; i < fCnt; ++i)
            {
                const FlagRingEntry &entry = ring.flag[slot][i];
                if (entry.kind & 0x1u)
                    m_state.mac = entry.mac;
                if (entry.kind & 0x2u)
                {
                    const uint32_t current = entry.status & 0xFu;
                    m_state.status = (m_state.status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
                }
                if (entry.kind & 0x4u)
                    m_state.status = (m_state.status & 0x03Fu) | (entry.status & 0xFC0u);
                if (entry.kind & 0x8u)
                    m_state.clip = entry.clip;
            }
        }

        const uint8_t sCnt = ring.storeCount[slot];
        if (sCnt != 0u)
        {
            ring.storeCount[slot] = 0u;
            for (uint8_t i = 0u; i < sCnt; ++i)
            {
                const StoreRingEntry &store = ring.store[slot][i];
                if (m_activeVuData && store.address + 16u <= m_activeVuDataSize)
                {
                    if (store.laneMask == 0xFu)
                    {
                        std::memcpy(m_activeVuData + store.address, store.words, 16u);
                    }
                    else
                    {
                        uint32_t oldWords[4]{};
                        std::memcpy(oldWords, m_activeVuData + store.address, sizeof(oldWords));
                        if (store.laneMask & 0x8u) oldWords[0] = store.words[0];
                        if (store.laneMask & 0x4u) oldWords[1] = store.words[1];
                        if (store.laneMask & 0x2u) oldWords[2] = store.words[2];
                        if (store.laneMask & 0x1u) oldWords[3] = store.words[3];
                        std::memcpy(m_activeVuData + store.address, oldWords, sizeof(oldWords));
                    }
                }
            }
        }

        const uint8_t vfCnt = ring.vfCount[slot];
        if (vfCnt != 0u)
        {
            ring.vfCount[slot] = 0u;
            for (uint8_t i = 0u; i < vfCnt; ++i)
            {
                const VfRingEntry &write = ring.vf[slot][i];
                float *dst = m_state.vf[write.reg];
                const auto &latest = m_vfLatestWrite[write.reg];
                if (write.laneMask == 0xFu &&
                    latest[0] == write.sequence && latest[1] == write.sequence &&
                    latest[2] == write.sequence && latest[3] == write.sequence)
                {
                    std::memcpy(dst, write.value, 16u);
                }
                else
                {
                    if ((write.laneMask & 0x8u) && latest[0] == write.sequence) dst[0] = write.value[0];
                    if ((write.laneMask & 0x4u) && latest[1] == write.sequence) dst[1] = write.value[1];
                    if ((write.laneMask & 0x2u) && latest[2] == write.sequence) dst[2] = write.value[2];
                    if ((write.laneMask & 0x1u) && latest[3] == write.sequence) dst[3] = write.value[3];
                }
            }
        }

        const uint8_t viCnt = ring.viCount[slot];
        if (viCnt != 0u)
        {
            ring.viCount[slot] = 0u;
            for (uint8_t i = 0u; i < viCnt; ++i)
            {
                const ViRingEntry &write = ring.vi[slot][i];
                if (m_viLatestWrite[write.reg] == write.sequence)
                    m_state.vi[write.reg] = static_cast<int16_t>(write.value);
            }
        }

        const uint8_t accCnt = ring.accCount[slot];
        if (accCnt != 0u)
        {
            ring.accCount[slot] = 0u;
            for (uint8_t i = 0u; i < accCnt; ++i)
            {
                const AccRingEntry &write = ring.acc[slot][i];
                if (write.laneMask == 0xFu &&
                    m_accLatestWrite[0] == write.sequence && m_accLatestWrite[1] == write.sequence &&
                    m_accLatestWrite[2] == write.sequence && m_accLatestWrite[3] == write.sequence)
                {
                    std::memcpy(m_state.acc, write.value, 16u);
                }
                else
                {
                    if ((write.laneMask & 0x8u) && m_accLatestWrite[0] == write.sequence) m_state.acc[0] = write.value[0];
                    if ((write.laneMask & 0x4u) && m_accLatestWrite[1] == write.sequence) m_state.acc[1] = write.value[1];
                    if ((write.laneMask & 0x2u) && m_accLatestWrite[2] == write.sequence) m_state.acc[2] = write.value[2];
                    if ((write.laneMask & 0x1u) && m_accLatestWrite[3] == write.sequence) m_state.acc[3] = write.value[3];
                }
            }
        }
    }

    if (m_fdiv.valid && m_fdiv.readyCycle <= m_cycle)
    {
        m_state.q = m_fdiv.value;
        const uint32_t currentDi = m_fdiv.statusDi & 0x30u;
        m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
        m_fdiv.valid = false;
    }

    if (ring.efuMask != 0u)
    {
        for (uint32_t m = ring.efuMask; m != 0u; m &= (m - 1u))
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
            ScalarPipelineEntry &entry = m_efu[idx];
            if (entry.readyCycle <= m_cycle)
            {
                m_state.p = entry.value;
                entry.valid = false;
                ring.efuMask &= ~(1u << idx);
            }
        }
    }
}

void VU1Interpreter::progressXgkick()
{
    if (!m_xgkick.active || !m_activeVuData || m_activeVuDataSize == 0u)
        return;

    ++m_xgkick.cycleCredit;
    while (m_xgkick.active && m_xgkick.cycleCredit >= 2u)
    {
        m_xgkick.cycleCredit -= 2u;
        if (m_xgkick.copiedBytes > XgkickPipeline::kBufferSize - 16u)
        {
            static uint32_t s_xgDropLogs = 0u;
            if (s_xgDropLogs < 5u)
            {
                ++s_xgDropLogs;
                RUNTIME_ERROR(
                    "[VU1 xgkick] drop overflow pc=0x" << std::hex << m_state.pc
                                                       << " srcQw=0x" << (m_xgkick.sourceAddress / 16u)
                                                       << std::dec << " off=" << m_xgkick.copiedBytes
                                                       << std::hex << " top=0x" << m_state.top
                                                       << std::dec << '\n');
            }
            m_xgkick.active = false;
            return;
        }

        const uint32_t qwordOffset = m_xgkick.copiedBytes;
        const uint32_t dataMask = m_activeVuDataSize - 1u;
        if ((m_activeVuDataSize & dataMask) == 0u && ((m_xgkick.sourceAddress + qwordOffset) & 15u) == 0u)
        {
            const uint32_t src = (m_xgkick.sourceAddress + qwordOffset) & dataMask;
            std::memcpy(m_xgkick.packet.data() + qwordOffset, m_activeVuData + src, 16u);
        }
        else
        {
            for (uint32_t i = 0; i < 16u; ++i)
            {
                const uint32_t source = (m_xgkick.sourceAddress + qwordOffset + i) % m_activeVuDataSize;
                m_xgkick.packet[qwordOffset + i] = m_activeVuData[source];
            }
        }
        m_xgkick.copiedBytes += 16u;

        if (m_xgkick.currentTagEnd == 0u)
        {
            uint64_t tagLo = 0;
            std::memcpy(&tagLo, m_xgkick.packet.data() + qwordOffset, sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else if (format == 2u || format == 3u) // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
                tagBytes += static_cast<uint64_t>(nloop) * 16u;
            else
            {
                reportReservedInstruction(false, 0xFFFFFFF8u);
                m_xgkick.active = false;
                return;
            }

            if (tagBytes > XgkickPipeline::kBufferSize - qwordOffset)
            {
                static uint32_t s_xgTagDropLogs = 0u;
                if (s_xgTagDropLogs < 5u)
                {
                    ++s_xgTagDropLogs;
                    RUNTIME_ERROR(
                        "[VU1 xgkick] drop malformed/overflow pc=0x" << std::hex << m_state.pc
                                                                     << " srcQw=0x" << (m_xgkick.sourceAddress / 16u)
                                                                     << std::dec << " off=" << qwordOffset
                                                                     << std::hex << " top=0x" << m_state.top
                                                                     << " tagLo=0x" << tagLo
                                                                     << std::dec << " tagBytes=" << tagBytes << '\n');
                }
                m_xgkick.active = false;
                return;
            }
            m_xgkick.currentTagEnd = qwordOffset + static_cast<uint32_t>(tagBytes);
            m_xgkick.currentTagEop = ((tagLo >> 15) & 1u) != 0u;
            if (m_xgkick.currentTagEop)
                m_xgkick.totalBytes = m_xgkick.currentTagEnd;
        }

        if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
        {
            if (m_xgkick.currentTagEop)
                finishXgkick();
            else
            {
                // The next transferred qword is another GIFtag.
                m_xgkick.currentTagEnd = 0u;
                m_xgkick.currentTagEop = false;
            }
        }
    }
}

void VU1Interpreter::finishXgkick()
{
    if (!m_xgkick.active)
        return;

    s_diagXgFinishes.fetch_add(1u, std::memory_order_relaxed);
    s_diagXgBytes.fetch_add(m_xgkick.totalBytes, std::memory_order_relaxed);

    if (m_activeMemory)
        m_activeMemory->submitGifPacket(GifPathId::Path1, m_xgkick.packet.data(), m_xgkick.totalBytes);
    else if (m_activeGs)
        m_activeGs->processGIFPacket(m_xgkick.packet.data(), m_xgkick.totalBytes);
    m_xgkick.active = false;
}

void VU1Interpreter::startXgkick(uint32_t qwordAddress)
{
    if (m_unit != Unit::VU1 || !m_activeVuData || m_activeVuDataSize < 16u)
        return;

    s_diagXgStarts.fetch_add(1u, std::memory_order_relaxed);

    const uint32_t sourceAddress = (qwordAddress * 16u) % m_activeVuDataSize;
    m_xgkick.sourceAddress = sourceAddress;
    m_xgkick.totalBytes = 0u;
    m_xgkick.copiedBytes = 0u;
    m_xgkick.currentTagEnd = 0u;
    m_xgkick.cycleCredit = 1u; // XGKICK's issue cycle counts toward PATH1.
    m_xgkick.issueCycle = m_cycle;
    m_xgkick.active = true;
    m_xgkick.currentTagEop = false;
}

void VU1Interpreter::advanceOneCycle()
{
    ++m_cycle;
    m_state.cycles = m_cycle;
    // LSU commits become visible at the cycle boundary before PATH1 consumes
    // its next qword from VU memory.
    commitReadyPipelines();
    progressXgkick();
}

void VU1Interpreter::advanceTo(uint64_t targetCycle)
{
    while (m_cycle < targetCycle)
        advanceOneCycle();
}

bool VU1Interpreter::pipelinesPending() const
{
    const VuCycleRing &ring = cycleRing(m_unit);
    return ring.nonEmptyMask != 0u || ring.efuMask != 0u || m_fdiv.valid || m_xgkick.active;
}

void VU1Interpreter::flushPipelines()
{
    VuCycleRing &ring = cycleRing(m_unit);
    while (ring.nonEmptyMask != 0u || ring.efuMask != 0u || m_fdiv.valid)
        advanceOneCycle();

    if (!m_xgkick.active)
        return;

    // Bulk-gather the rest of the active XGKICK packet now that all LSU stores
    // have committed (equivalent to stepping progressXgkick 2 cycles per qword).
    if (!m_activeVuData || m_activeVuDataSize == 0u)
    {
        m_xgkick.active = false;
        return;
    }

    const auto copyChunk = [&](uint32_t offset, uint32_t bytes)
    {
        while (bytes != 0u)
        {
            const uint32_t source = (m_xgkick.sourceAddress + offset) % m_activeVuDataSize;
            const uint32_t run = std::min(bytes, m_activeVuDataSize - source);
            std::memcpy(m_xgkick.packet.data() + offset, m_activeVuData + source, run);
            offset += run;
            bytes -= run;
        }
    };

    uint32_t copiedQwords = 0u;
    for (;;)
    {
        if (m_xgkick.currentTagEnd == 0u)
        {
            const uint32_t offset = m_xgkick.copiedBytes;
            if (offset > XgkickPipeline::kBufferSize - 16u)
            {
                m_xgkick.active = false;
                break;
            }
            copyChunk(offset, 16u);
            m_xgkick.copiedBytes += 16u;
            ++copiedQwords;

            uint64_t tagLo = 0u;
            std::memcpy(&tagLo, m_xgkick.packet.data() + offset, sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else
                tagBytes += static_cast<uint64_t>(nloop) * 16u;

            if (tagBytes > XgkickPipeline::kBufferSize - offset)
            {
                m_xgkick.active = false;
                break;
            }
            m_xgkick.currentTagEnd = offset + static_cast<uint32_t>(tagBytes);
            m_xgkick.currentTagEop = ((tagLo >> 15) & 1u) != 0u;
            if (m_xgkick.currentTagEop)
                m_xgkick.totalBytes = m_xgkick.currentTagEnd;
        }

        if (m_xgkick.copiedBytes < m_xgkick.currentTagEnd)
        {
            const uint32_t rem = m_xgkick.currentTagEnd - m_xgkick.copiedBytes;
            copyChunk(m_xgkick.copiedBytes, rem);
            m_xgkick.copiedBytes += rem;
            copiedQwords += rem / 16u;
        }

        if (m_xgkick.currentTagEop)
        {
            if (copiedQwords != 0u)
            {
                const uint32_t neededCycles = copiedQwords * 2u > m_xgkick.cycleCredit
                                                  ? copiedQwords * 2u - m_xgkick.cycleCredit
                                                  : 0u;
                m_cycle += neededCycles;
                m_state.cycles = m_cycle;
                m_xgkick.cycleCredit = 0u;
            }
            finishXgkick();
            break;
        }
        m_xgkick.currentTagEnd = 0u;
        m_xgkick.currentTagEop = false;
    }
}

uint64_t VU1Interpreter::calculatePairReadyCycle(const DecodedInstructionPair &decoded) const
{
    uint64_t ready = m_cycle;
    const InstructionUsage *usages[2] = {
        &decoded.upperUsage,
        &decoded.lowerUsage};
    for (const InstructionUsage *usage : usages)
    {
        if (!usage)
            continue;
        for (uint32_t index = 0; index < usage->vfReadCount; ++index)
        {
            const VfAccess &access = usage->vfRead[index];
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((access.lanes & laneForComponent(component)) != 0u)
                    ready = std::max(ready, m_vfReady[access.reg][component]);
            }
        }
        if (usage->viRead != 0u)
        {
            for (uint32_t reg = 1; reg < m_viReady.size(); ++reg)
            {
                if ((usage->viRead & (1u << reg)) != 0u)
                    ready = std::max(ready, m_viReady[reg]);
            }
        }
        if (usage->accRead != 0u)
        {
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((usage->accRead & laneForComponent(component)) != 0u)
                    ready = std::max(ready, m_accReady[component]);
            }
        }
    }

    if (decoded.lowerUsage.pipeline == PipelineFdiv && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.pipeline == PipelineEfu)
        ready = std::max(ready, m_efuResourceReady);
    if (decoded.lowerUsage.waitQ && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.waitP)
    {
        for (const ScalarPipelineEntry &entry : m_efu)
            if (entry.valid)
                ready = std::max(ready, entry.readyCycle);
    }
    if (decoded.lowerUsage.pipeline == PipelineXgkick && m_xgkick.active)
        ready = std::max(ready, m_cycle + 1u);
    return ready;
}

void VU1Interpreter::markPairWrites(const DecodedInstructionPair &decoded)
{
    const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
    if (lowerWrite.reg != 0u &&
        decoded.suppressedLowerVf != lowerWrite.reg)
    {
        const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                     ? decoded.lowerUsage.vfLatency
                                     : decoded.lowerUsage.latency;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((lowerWrite.lanes & laneForComponent(component)) != 0u)
                m_vfReady[lowerWrite.reg][component] = m_cycle + latency;
        }
    }

    const VfAccess upperWrite = decoded.upperUsage.vfWrite;
    if (upperWrite.reg != 0u)
    {
        const uint32_t latency = decoded.upperUsage.vfLatency != 0u
                                     ? decoded.upperUsage.vfLatency
                                     : decoded.upperUsage.latency;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((upperWrite.lanes & laneForComponent(component)) != 0u)
                m_vfReady[upperWrite.reg][component] = m_cycle + latency;
        }
    }

    for (uint32_t reg = 1; reg < m_viReady.size(); ++reg)
    {
        if ((decoded.lowerUsage.viWrite & (1u << reg)) != 0u)
            m_viReady[reg] = m_cycle + (decoded.lowerUsage.viLatency != 0u ? decoded.lowerUsage.viLatency : decoded.lowerUsage.latency);
    }
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((decoded.upperUsage.accWrite & laneForComponent(component)) != 0u)
            m_accReady[component] = m_cycle + kAccForwardLatency;
    }
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeUpperUsage(uint32_t upper) const
{
    InstructionUsage usage;
    usage.pipeline = PipelineFmac;
    usage.latency = kFmacLatency;

    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t dest = DEST(upper);
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    const uint8_t fd = FD(upper);

    if (op <= 0x2Fu)
    {
        addVfRead(usage, fs, dest);
        addVfWrite(usage, fd, dest);
        if (op <= 0x1Bu)
            addVfRead(usage, ft, laneForComponent(op & 3u));
        else if (op >= 0x28u)
            addVfRead(usage, ft, op == 0x2Eu ? 0xEu : dest);
        if (op == 0x08u || op == 0x09u || op == 0x0Au || op == 0x0Bu ||
            op == 0x0Cu || op == 0x0Du || op == 0x0Eu || op == 0x0Fu ||
            op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
            op == 0x29u || op == 0x2Du || op == 0x2Eu)
        {
            usage.accRead = dest;
        }
        return usage;
    }

    if (op >= 0x3Cu)
    {
        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        const bool writesAcc =
            special <= 0x0Fu ||
            (special >= 0x18u && special <= 0x1Cu) ||
            special == 0x1Eu ||
            (special >= 0x20u && special <= 0x2Au) ||
            (special >= 0x2Cu && special <= 0x2Eu);
        if (writesAcc)
        {
            addVfRead(usage, fs, dest);
            if (special <= 0x1Bu)
                addVfRead(usage, ft, laneForComponent(special & 3u));
            else if ((special >= 0x28u && special <= 0x2Eu))
                addVfRead(usage, ft, special == 0x2Eu ? 0xEu : dest);
            usage.accWrite = dest;
            if ((special >= 0x08u && special <= 0x0Fu) ||
                special == 0x21u || special == 0x23u || special == 0x25u ||
                special == 0x27u || special == 0x29u || special == 0x2Du)
            {
                usage.accRead = dest;
            }
        }
        else if (special >= 0x10u && special <= 0x17u)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Du)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Fu)
        {
            addVfRead(usage, fs, 0xEu);
            addVfRead(usage, ft, 0x1u);
            usage.writesClip = true;
        }
        else if (special != 0x2Fu && special != 0x30u)
        {
            usage.reserved = true;
        }
        return usage;
    }

    usage.reserved = true;
    return usage;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeLowerUsage(uint32_t lower) const
{
    InstructionUsage usage;
    if (lower == 0u || lower == 0x8000033Cu)
        return usage;

    const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
    const uint8_t vfT = FT(lower);
    const uint8_t vfS = FS(lower);
    const uint8_t viT = VIT(lower);
    const uint8_t viS = VIS(lower);
    const uint8_t viD = VID(lower);
    const uint8_t dest = DEST(lower);
    auto readVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viRead |= static_cast<uint16_t>(1u << reg);
    };
    auto writeVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viWrite |= static_cast<uint16_t>(1u << reg);
    };

    switch (opHi)
    {
    case 0x00:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        return usage;
    case 0x01:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viT);
        addVfRead(usage, vfS, dest);
        return usage;
    case 0x04:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x05:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x08:
    case 0x09:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x10:
    case 0x12:
    case 0x13:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(1u);
        return usage;
    case 0x11:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        usage.writesClip = true;
        return usage;
    case 0x14:
    case 0x16:
    case 0x17:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x15:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        return usage;
    case 0x18:
    case 0x1A:
    case 0x1B:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x1C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(viT);
        return usage;
    case 0x20:
        usage.pipeline = PipelineBranch;
        return usage;
    case 0x21:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x24:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x25:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x28:
    case 0x29:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x2C:
    case 0x2D:
    case 0x2E:
    case 0x2F:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x40:
        break;
    default:
        usage.reserved = true;
        return usage;
    }

    const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
    if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        readVi(viT);
        writeVi(viD);
        return usage;
    }
    if (direct == 0x32u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    }
    if (direct < 0x3Cu)
    {
        usage.reserved = true;
        return usage;
    }

    const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
    switch (special)
    {
    case 0x30:
    case 0x31:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfRead(usage, vfS, special == 0x31u ? 0xFu : dest);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x34:
    case 0x36:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        usage.viLatency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x35:
    case 0x37:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viT);
        writeVi(viT);
        addVfRead(usage, vfS, dest);
        break;
    case 0x38:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x39:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3A:
        usage.pipeline = PipelineFdiv;
        usage.latency = 13u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3B:
        usage.pipeline = PipelineFdiv;
        usage.waitQ = true;
        break;
    case 0x3C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        writeVi(viT);
        break;
    case 0x3D:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x3E:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        break;
    case 0x3F:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        break;
    case 0x40:
    case 0x41:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x42:
    case 0x43:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x64:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x68:
    case 0x69:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        break;
    case 0x6C:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineXgkick;
        usage.latency = 2u;
        readVi(viS);
        break;
    case 0x70:
    case 0x71:
    case 0x72:
    case 0x73:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x78:
    case 0x79:
    case 0x7A:
    case 0x7C:
    case 0x7D:
    case 0x7E:
        // EFU (PCSX2 LowerOP_T3_xx): ESADD 70, ERSADD 71, ELENG 72, ERLENG 73, EATANxy 74, EATANxz 75, ESUM 76, ESQRT 78,
        // ERSQRT 79, ERCPR 7A, ESIN 7C, EATAN 7D, EEXP 7E (77 is invalid)
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        switch (special)
        {
        case 0x70:
            usage.latency = 11u;
            break;
        case 0x71:
        case 0x72:
        case 0x79:
            usage.latency = 18u;
            break;
        case 0x73:
            usage.latency = 24u;
            break;
        case 0x74:
        case 0x75:
        case 0x7D:
            usage.latency = 54u;
            break;
        case 0x76:
        case 0x78:
        case 0x7A:
            usage.latency = 12u;
            break;
        case 0x7C:
            usage.latency = 29u;
            break;
        case 0x7E:
            usage.latency = 44u;
            break;
        default:
            break;
        }
        if (special >= 0x70u && special <= 0x73u)
            addVfRead(usage, vfS, 0xEu);
        else if (special == 0x74u)
            addVfRead(usage, vfS, 0xCu);
        else if (special == 0x75u)
            addVfRead(usage, vfS, 0xAu);
        else if (special == 0x76u)
            addVfRead(usage, vfS, 0xFu);
        else
            addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x7B:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        usage.waitP = true;
        break;
    default:
        usage.reserved = true;
        break;
    }
    return usage;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::decodeInstructionPair(const uint8_t *vuCode, uint32_t pc) const
{
    DecodedInstructionPair decoded;
    std::memcpy(&decoded.lower, vuCode + pc, sizeof(decoded.lower));
    std::memcpy(&decoded.upper, vuCode + pc + sizeof(decoded.lower), sizeof(decoded.upper));
    decoded.iBit = (decoded.upper & 0x80000000u) != 0u;
    decoded.eBit = (decoded.upper & 0x40000000u) != 0u;
    decoded.mBit = (decoded.upper & 0x20000000u) != 0u;
    decoded.dBit = (decoded.upper & 0x10000000u) != 0u;
    decoded.tBit = (decoded.upper & 0x08000000u) != 0u;
    decoded.upperUsage = decodeUpperUsage(decoded.upper);
    if (!decoded.iBit)
        decoded.lowerUsage = decodeLowerUsage(decoded.lower);

    const uint8_t upperWriteReg = decoded.upperUsage.vfWrite.reg;
    if (upperWriteReg != 0u && (vfReadLanes(decoded.lowerUsage, upperWriteReg) != 0u || decoded.lowerUsage.vfWrite.reg == upperWriteReg))
    {
        decoded.upperVfShadowReg = upperWriteReg;
        if (decoded.lowerUsage.vfWrite.reg == upperWriteReg)
            decoded.suppressedLowerVf = upperWriteReg;
    }
    return decoded;
}

void VU1Interpreter::rebuildDecodedCodeCache(const uint8_t *vuCode, uint32_t codeSize,
                                             const PS2Memory *memory, uint64_t generation)
{
    const uint32_t pairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
    auto &fastTable = fastPairTable(m_unit);
    bool readsStatusFlags = (m_unit == Unit::VU0);
    bool readsFmacFlags = (m_unit == Unit::VU0);
    std::array<uint8_t, kMaxDecodedPairs> isBranchTarget{};
    std::array<uint8_t, kMaxDecodedPairs> isBranchOrHalt{};
    std::array<uint8_t, kMaxDecodedPairs> readsMac{};
    std::array<uint8_t, kMaxDecodedPairs> writesMac{};
    const uint32_t pairMask = microAddressMask() >> 3u;

    for (uint32_t i = 0; i < pairCount; ++i)
    {
        const DecodedInstructionPair pair = decodeInstructionPair(vuCode, i * 8u);
        m_decodedCodeCache[i] = pair;

        FastPairInfo fp{};
        fp.upper = pair.upper;
        fp.lower = pair.lower;
        fp.upperOp = static_cast<uint8_t>(pair.upper & 0x3Fu);
        fp.upperSpecial = fp.upperOp >= 0x3Cu
                              ? static_cast<uint8_t>((pair.upper & 3u) | ((pair.upper >> 4) & 0x7Cu))
                              : 0xFFu;
        fp.upperDest = DEST(pair.upper);
        fp.upperFs = FS(pair.upper);
        fp.upperFt = FT(pair.upper);
        fp.upperFd = FD(pair.upper);

        // Flatten VF reads from both upper and lower usages.
        const auto addRead = [&](const VfAccess &a)
        {
            if (a.reg == 0u || a.lanes == 0u)
                return;
            for (uint8_t r = 0u; r < fp.vfReadCount; ++r)
            {
                if (fp.vfReadReg[r] == a.reg)
                {
                    fp.vfReadLanes[r] |= a.lanes;
                    return;
                }
            }
            if (fp.vfReadCount < 4u)
            {
                fp.vfReadReg[fp.vfReadCount] = a.reg;
                fp.vfReadLanes[fp.vfReadCount] = a.lanes;
                ++fp.vfReadCount;
            }
        };
        for (uint32_t r = 0; r < pair.upperUsage.vfReadCount; ++r)
            addRead(pair.upperUsage.vfRead[r]);
        for (uint32_t r = 0; r < pair.lowerUsage.vfReadCount; ++r)
            addRead(pair.lowerUsage.vfRead[r]);

        fp.viReadMask = static_cast<uint16_t>((pair.upperUsage.viRead | pair.lowerUsage.viRead) & 0xFFFEu);
        fp.accReadMask = static_cast<uint8_t>(pair.upperUsage.accRead | pair.lowerUsage.accRead);
        if (pair.lowerUsage.waitQ) fp.stallFlags |= 0x01u;
        if (pair.lowerUsage.waitP) fp.stallFlags |= 0x02u;
        if (pair.lowerUsage.pipeline == PipelineFdiv) fp.stallFlags |= 0x04u;
        if (pair.lowerUsage.pipeline == PipelineEfu) fp.stallFlags |= 0x08u;
        if (pair.lowerUsage.pipeline == PipelineXgkick) fp.stallFlags |= 0x10u;

        if (pair.upperUsage.vfWrite.reg != 0u)
        {
            fp.upperWriteReg = pair.upperUsage.vfWrite.reg;
            fp.upperWriteLanes = pair.upperUsage.vfWrite.lanes;
            fp.upperWriteLat = static_cast<uint8_t>(pair.upperUsage.vfLatency != 0u ? pair.upperUsage.vfLatency : pair.upperUsage.latency);
        }
        if (pair.lowerUsage.vfWrite.reg != 0u && pair.suppressedLowerVf != pair.lowerUsage.vfWrite.reg)
        {
            fp.lowerWriteReg = pair.lowerUsage.vfWrite.reg;
            fp.lowerWriteLanes = pair.lowerUsage.vfWrite.lanes;
            fp.lowerWriteLat = static_cast<uint8_t>(pair.lowerUsage.vfLatency != 0u ? pair.lowerUsage.vfLatency : pair.lowerUsage.latency);
        }
        if (pair.lowerUsage.viWrite != 0u)
        {
            const uint32_t m = pair.lowerUsage.viWrite & 0xFFFEu;
            if (m != 0u)
            {
                fp.writtenVi = static_cast<uint8_t>(std::countr_zero(m));
                fp.viLat = static_cast<uint8_t>(pair.lowerUsage.viLatency != 0u ? pair.lowerUsage.viLatency : pair.lowerUsage.latency);
            }
        }
        fp.accWrite = pair.upperUsage.accWrite;

        if (pair.lowerUsage.delaysNextBranchRead) fp.flags |= kFastDelaysBranch;
        if (pair.dBit || pair.tBit) fp.flags |= kFastHasHaltBit;
        if (pair.eBit) fp.flags |= kFastEBit;
        if (pair.iBit) fp.flags |= kFastIBit;

        const uint32_t low11 = pair.upper & 0x7FFu;
        const bool upperNop = (low11 == 0x2FFu || low11 == 0x33Cu);
        if (upperNop)
            fp.flags |= kFastUpperNop;

        const bool upperWritesMac =
            !upperNop && fp.upperDest != 0u &&
            ((fp.upperOp <= 0x0Fu) ||
             (fp.upperOp >= 0x18u && fp.upperOp <= 0x1Cu) ||
             fp.upperOp == 0x1Eu ||
             (fp.upperOp >= 0x20u && fp.upperOp <= 0x2Au) ||
             (fp.upperOp >= 0x2Cu && fp.upperOp <= 0x2Eu) ||
             (fp.upperOp >= 0x3Cu &&
              (fp.upperSpecial <= 0x0Fu ||
               (fp.upperSpecial >= 0x18u && fp.upperSpecial <= 0x1Cu) ||
               fp.upperSpecial == 0x1Eu ||
               (fp.upperSpecial >= 0x20u && fp.upperSpecial <= 0x2Au) ||
               (fp.upperSpecial >= 0x2Cu && fp.upperSpecial <= 0x2Eu))));
        if (upperWritesMac)
            writesMac[i] = 1u;

        if (pair.eBit || pair.dBit || pair.tBit)
            isBranchOrHalt[i] = 1u;

        if (!pair.iBit)
        {
            const uint8_t lop = static_cast<uint8_t>((pair.lower >> 25u) & 0x7Fu);
            fp.lowerOp = lop;
            fp.lowerDirect = static_cast<uint8_t>(pair.lower & 0x3Fu);
            fp.lowerFunct2 = fp.lowerDirect >= 0x3Cu
                                 ? static_cast<uint8_t>((pair.lower & 3u) | ((pair.lower >> 4) & 0x7Cu))
                                 : 0xFFu;
            fp.lowerDest = static_cast<uint8_t>((pair.lower >> 21u) & 0xFu);
            fp.lowerFs = FS(pair.lower);
            fp.lowerFt = FT(pair.lower);
            fp.lowerIs = VIS(pair.lower);
            fp.lowerIt = VIT(pair.lower);
            fp.lowerId = VID(pair.lower);
            fp.lowerImm11 = IMM11(pair.lower);
            fp.lowerImm15 = static_cast<int16_t>((pair.lower & 0x7FFu) | ((pair.lower >> 10u) & 0x7800u));

            if (lop == 0x14u || lop == 0x16u || lop == 0x17u)
            {
                readsStatusFlags = true;
                readsFmacFlags = true;
            }
            if (lop == 0x18u || lop == 0x1Au || lop == 0x1Bu)
            {
                readsMac[i] = 1u;
                readsFmacFlags = true;
            }
            if (pair.lowerUsage.pipeline == PipelineBranch)
            {
                isBranchOrHalt[i] = 1u;
                if (lop == 0x20u || lop == 0x21u || lop == 0x28u || lop == 0x29u ||
                    (lop >= 0x2Cu && lop <= 0x2Fu))
                {
                    const uint32_t target = (i + 1u + static_cast<uint32_t>(static_cast<int32_t>(fp.lowerImm11))) & pairMask;
                    if (target < pairCount)
                        isBranchTarget[target] = 1u;
                }
            }

            const bool lowerNop = (pair.lower == 0u || pair.lower == 0x8000033Cu);
            const bool lowerCanFast =
                lowerNop ||
                lop == 0x00u || lop == 0x01u || lop == 0x04u || lop == 0x05u ||
                lop == 0x08u || lop == 0x09u ||
                lop == 0x10u || lop == 0x12u || lop == 0x13u ||
                lop == 0x18u || lop == 0x1Au || lop == 0x1Bu ||
                lop == 0x20u || lop == 0x28u || lop == 0x29u ||
                (lop >= 0x2Cu && lop <= 0x2Fu) ||
                (lop == 0x40u &&
                 (fp.lowerDirect == 0x30u || fp.lowerDirect == 0x31u || fp.lowerDirect == 0x32u ||
                  fp.lowerDirect == 0x34u || fp.lowerDirect == 0x35u ||
                  (fp.lowerDirect >= 0x3Cu &&
                   (fp.lowerFunct2 == 0x30u || fp.lowerFunct2 == 0x31u ||
                    fp.lowerFunct2 == 0x34u || fp.lowerFunct2 == 0x35u ||
                    fp.lowerFunct2 == 0x36u || fp.lowerFunct2 == 0x37u ||
                    fp.lowerFunct2 == 0x3Cu || fp.lowerFunct2 == 0x3Du))));
            if (lowerCanFast)
                fp.flags |= kFastLowerFast;
        }

        fastTable[i] = fp;
    }

    // Per-pair FMAC flag liveness: if no instruction reads sticky status flags
    // (FSEQ/FSAND/FSOR), an FMAC op whose MAC flags are unconditionally
    // overwritten by a subsequent straight-line FMAC before any FM* read or
    // branch/halt can skip flag computation entirely.
    for (uint32_t i = 0; i < pairCount; ++i)
    {
        FastPairInfo &fp = fastTable[i];
        bool needsFlags = false;
        if (writesMac[i])
        {
            if (readsStatusFlags)
            {
                needsFlags = true;
            }
            else if (i > 0u && isBranchOrHalt[i - 1u])
            {
                needsFlags = true;
            }
            else if (isBranchOrHalt[i])
            {
                needsFlags = true;
            }
            else
            {
                uint32_t nextW = pairCount;
                bool unsafe = false;
                for (uint32_t j = i + 1u; j < pairCount && j <= i + 16u; ++j)
                {
                    if (isBranchTarget[j] || readsMac[j])
                    {
                        unsafe = true;
                        break;
                    }
                    if (writesMac[j])
                    {
                        nextW = j;
                        break;
                    }
                    if (isBranchOrHalt[j])
                    {
                        unsafe = true;
                        break;
                    }
                }
                if (unsafe || nextW >= pairCount)
                {
                    needsFlags = true;
                }
                else
                {
                    const uint32_t checkEnd = std::min<uint32_t>(pairCount - 1u, nextW + 4u);
                    for (uint32_t k = nextW; k <= checkEnd; ++k)
                    {
                        if (readsMac[k] || isBranchOrHalt[k])
                        {
                            needsFlags = true;
                            break;
                        }
                    }
                }
            }
        }
        if (needsFlags)
            fp.flags |= kFastNeedsFmacFlags;

        const bool upperNop = (fp.flags & kFastUpperNop) != 0u;
        const bool upperNonFmacFast =
            upperNop ||
            (fp.upperOp >= 0x10u && fp.upperOp <= 0x17u) ||
            fp.upperOp == 0x1Du || fp.upperOp == 0x1Fu ||
            fp.upperOp == 0x2Bu || fp.upperOp == 0x2Fu ||
            (fp.upperOp >= 0x3Cu &&
             (fp.upperSpecial == 0x10u || fp.upperSpecial == 0x14u ||
              fp.upperSpecial == 0x15u || fp.upperSpecial == 0x1Du ||
              fp.upperSpecial == 0x1Fu));
        const bool upperFmacFast =
            !needsFlags && writesMac[i];
        if ((upperNonFmacFast || upperFmacFast) && !m_decodedCodeCache[i].upperUsage.reserved)
            fp.flags |= kFastUpperFast;
    }

    m_cachedVuCode = vuCode;
    m_cachedMemory = memory;
    m_cachedCodeSize = codeSize;
    m_cachedCodeGeneration = generation;
    m_cachedCodeReadsFmacFlags = readsFmacFlags;
    m_decodedCodeCacheValid = true;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::getDecodedInstructionPairForPc(
    const uint8_t *vuCode, uint32_t codeSize, PS2Memory *memory, uint32_t pc)
{
    if ((pc & 7u) != 0u)
        return decodeInstructionPair(vuCode, pc);

    const bool trackedVu1Code = memory != nullptr &&
                                ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                                 (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    if (!trackedVu1Code)
        return decodeInstructionPair(vuCode, pc);

    const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
    if (!m_decodedCodeCacheValid ||
        m_cachedVuCode != vuCode ||
        m_cachedMemory != memory ||
        m_cachedCodeSize != codeSize ||
        m_cachedCodeGeneration != generation)
    {
        rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
    }
    const uint32_t pairIndex = pc / 8u;
    if (pairIndex >= kMaxDecodedPairs)
        return decodeInstructionPair(vuCode, pc);
    return m_decodedCodeCache[pairIndex];
}

void VU1Interpreter::reportReservedInstruction(bool upper, uint32_t instruction)
{
    static uint32_t s_logCount = 0u;
    if (s_logCount < 10u)
    {
        ++s_logCount;
        RUNTIME_ERROR(
            "[VU" << (m_unit == Unit::VU1 ? "1" : "0")
                  << " reserved " << (upper ? "upper" : "lower")
                  << "] cycle=" << m_cycle
                  << " pc=0x" << std::hex << m_state.pc
                  << " instruction=0x" << instruction
                  << std::dec << '\n');
        if (s_logCount == 10u)
        {
            RUNTIME_ERROR("[VU reserved] further reserved instruction logs suppressed\n");
        }
    }
    m_stopRequested = true;
}

void VU1Interpreter::execute(uint8_t *vuCode, uint32_t codeSize,
                             uint8_t *vuData, uint32_t dataSize,
                             GS &gs, PS2Memory *memory,
                             uint32_t startPC, uint32_t top, uint32_t itop,
                             uint32_t maxCycles)
{
    resetScheduler();
    m_state.pc = startPC & microAddressMask();
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    m_state.top = top;
    m_state.itop = itop;
    m_state.branchPending = false;
    m_state.branchTarget = 0;
    m_state.branchDelay = 0;
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::resume(uint8_t *vuCode, uint32_t codeSize,
                            uint8_t *vuData, uint32_t dataSize,
                            GS &gs, PS2Memory *memory,
                            uint32_t top, uint32_t itop, uint32_t maxCycles)
{
    m_stopRequested = false;
    m_state.top = top;
    m_state.itop = itop;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

extern std::atomic<uint64_t> g_perfVu1Nanos;

void VU1Interpreter::run(uint8_t *vuCode, uint32_t codeSize,
                         uint8_t *vuData, uint32_t dataSize,
                         GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    struct Vu1PerfScope
    {
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~Vu1PerfScope()
        {
            g_perfVu1Nanos.fetch_add(
                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now() - start)
                                          .count()),
                std::memory_order_relaxed);
        }
    } vu1PerfScope;
    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    const uint32_t previousMxcsr = _mm_getcsr();
    _mm_setcsr((previousMxcsr & ~0x6000u) | 0x6000u /* RZ */ | 0x8000u /* FTZ */ | 0x0040u /* DAZ */);
#else
    const int previousRoundingMode = std::fegetround();
    const bool useVuRounding = std::fesetround(FE_TOWARDZERO) == 0;
#endif
    const bool trackedCode = memory != nullptr &&
                             ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                              (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    if (trackedCode)
    {
        const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
        if (!m_decodedCodeCacheValid ||
            m_cachedVuCode != vuCode ||
            m_cachedMemory != memory ||
            m_cachedCodeSize != codeSize ||
            m_cachedCodeGeneration != generation)
        {
            rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
        }
        m_fmacFlagsNeeded = m_cachedCodeReadsFmacFlags;
    }
    else
    {
        m_fmacFlagsNeeded = true;
    }
    const uint64_t budgetEnd = m_cycle + maxCycles;
    bool programEnded = false;
    static const bool s_diagBl1 = std::getenv("PS2X_DIAG_BL1") != nullptr;
    static std::atomic<uint32_t> s_diagVu1Count{0u};
    const uint32_t diagStartPc = m_state.pc;
    const uint32_t diagTop = m_state.top;
    const uint32_t diagItop = m_state.itop;
    const uint32_t xgStarts0 = s_diagXgStarts.load(std::memory_order_relaxed);
    const uint32_t xgFinishes0 = s_diagXgFinishes.load(std::memory_order_relaxed);
    const uint64_t xgBytes0 = s_diagXgBytes.load(std::memory_order_relaxed);
    uint32_t diagSteps = 0u;
    DecodedInstructionPair uncachedPair{};
    VuCycleRing &ring = cycleRing(m_unit);
    const auto &fastTable = fastPairTable(m_unit);
    const uint32_t pcMask = microAddressMask();
    const uint32_t dataMask = dataSize - 1u;
    const bool dataPow2 = dataSize >= 16u && (dataSize & dataMask) == 0u;

    const auto commitFast = [&]() noexcept
    {
        const uint32_t slot = static_cast<uint32_t>(m_cycle & 7u);
        if ((ring.nonEmptyMask & (1u << slot)) != 0u)
        {
            ring.nonEmptyMask &= static_cast<uint8_t>(~(1u << slot));

            if (const uint8_t fCnt = ring.flagCount[slot]; fCnt != 0u)
            {
                ring.flagCount[slot] = 0u;
                for (uint8_t i = 0u; i < fCnt; ++i)
                {
                    const FlagRingEntry &entry = ring.flag[slot][i];
                    if (entry.kind & 0x1u)
                        m_state.mac = entry.mac;
                    if (entry.kind & 0x2u)
                    {
                        const uint32_t current = entry.status & 0xFu;
                        m_state.status = (m_state.status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
                    }
                    if (entry.kind & 0x4u)
                        m_state.status = (m_state.status & 0x03Fu) | (entry.status & 0xFC0u);
                    if (entry.kind & 0x8u)
                        m_state.clip = entry.clip;
                }
            }

            if (const uint8_t sCnt = ring.storeCount[slot]; sCnt != 0u)
            {
                ring.storeCount[slot] = 0u;
                for (uint8_t i = 0u; i < sCnt; ++i)
                {
                    const StoreRingEntry &store = ring.store[slot][i];
                    if (m_activeVuData && store.address + 16u <= m_activeVuDataSize)
                    {
                        if (store.laneMask == 0xFu)
                        {
                            std::memcpy(m_activeVuData + store.address, store.words, 16u);
                        }
                        else
                        {
                            uint32_t oldWords[4]{};
                            std::memcpy(oldWords, m_activeVuData + store.address, 16u);
                            if (store.laneMask & 0x8u) oldWords[0] = store.words[0];
                            if (store.laneMask & 0x4u) oldWords[1] = store.words[1];
                            if (store.laneMask & 0x2u) oldWords[2] = store.words[2];
                            if (store.laneMask & 0x1u) oldWords[3] = store.words[3];
                            std::memcpy(m_activeVuData + store.address, oldWords, 16u);
                        }
                    }
                }
            }

            if (const uint8_t vfCnt = ring.vfCount[slot]; vfCnt != 0u)
            {
                ring.vfCount[slot] = 0u;
                for (uint8_t i = 0u; i < vfCnt; ++i)
                {
                    const VfRingEntry &write = ring.vf[slot][i];
                    float *dst = m_state.vf[write.reg];
                    const auto &latest = m_vfLatestWrite[write.reg];
                    if (write.laneMask == 0xFu &&
                        latest[0] == write.sequence && latest[1] == write.sequence &&
                        latest[2] == write.sequence && latest[3] == write.sequence)
                    {
                        std::memcpy(dst, write.value, 16u);
                    }
                    else
                    {
                        if ((write.laneMask & 0x8u) && latest[0] == write.sequence) dst[0] = write.value[0];
                        if ((write.laneMask & 0x4u) && latest[1] == write.sequence) dst[1] = write.value[1];
                        if ((write.laneMask & 0x2u) && latest[2] == write.sequence) dst[2] = write.value[2];
                        if ((write.laneMask & 0x1u) && latest[3] == write.sequence) dst[3] = write.value[3];
                    }
                }
            }

            if (const uint8_t viCnt = ring.viCount[slot]; viCnt != 0u)
            {
                ring.viCount[slot] = 0u;
                for (uint8_t i = 0u; i < viCnt; ++i)
                {
                    const ViRingEntry &write = ring.vi[slot][i];
                    if (m_viLatestWrite[write.reg] == write.sequence)
                        m_state.vi[write.reg] = static_cast<int16_t>(write.value);
                }
            }

            if (const uint8_t accCnt = ring.accCount[slot]; accCnt != 0u)
            {
                ring.accCount[slot] = 0u;
                for (uint8_t i = 0u; i < accCnt; ++i)
                {
                    const AccRingEntry &write = ring.acc[slot][i];
                    if (write.laneMask == 0xFu &&
                        m_accLatestWrite[0] == write.sequence && m_accLatestWrite[1] == write.sequence &&
                        m_accLatestWrite[2] == write.sequence && m_accLatestWrite[3] == write.sequence)
                    {
                        std::memcpy(m_state.acc, write.value, 16u);
                    }
                    else
                    {
                        if ((write.laneMask & 0x8u) && m_accLatestWrite[0] == write.sequence) m_state.acc[0] = write.value[0];
                        if ((write.laneMask & 0x4u) && m_accLatestWrite[1] == write.sequence) m_state.acc[1] = write.value[1];
                        if ((write.laneMask & 0x2u) && m_accLatestWrite[2] == write.sequence) m_state.acc[2] = write.value[2];
                        if ((write.laneMask & 0x1u) && m_accLatestWrite[3] == write.sequence) m_state.acc[3] = write.value[3];
                    }
                }
            }
        }

        if (m_fdiv.valid && m_fdiv.readyCycle <= m_cycle)
        {
            m_state.q = m_fdiv.value;
            const uint32_t currentDi = m_fdiv.statusDi & 0x30u;
            m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
            m_fdiv.valid = false;
        }

        if (ring.efuMask != 0u)
        {
            for (uint32_t m = ring.efuMask; m != 0u; m &= (m - 1u))
            {
                const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
                ScalarPipelineEntry &entry = m_efu[idx];
                if (entry.readyCycle <= m_cycle)
                {
                    m_state.p = entry.value;
                    entry.valid = false;
                    ring.efuMask &= ~(1u << idx);
                }
            }
        }
    };

    const auto advanceCycleFast = [&]()
    {
        ++m_cycle;
        commitFast();
        if (m_xgkick.active)
            progressXgkick();
    };

    const auto queueVfFast = [&](uint8_t reg, uint8_t laneMask, const float value[4], uint32_t latency)
    {
        const uint32_t slot = static_cast<uint32_t>((m_cycle + latency) & 7u);
        uint8_t &cnt = ring.vfCount[slot];
        if (cnt < 4u)
        {
            VfRingEntry &write = ring.vf[slot][cnt++];
            const uint64_t seq = ++m_nextWriteSequence;
            write.sequence = seq;
            write.reg = reg;
            write.laneMask = laneMask;
            std::memcpy(write.value, value, 16u);
            auto &latest = m_vfLatestWrite[reg];
            if (laneMask == 0xFu)
            {
                latest[0] = latest[1] = latest[2] = latest[3] = seq;
            }
            else
            {
                if (laneMask & 0x8u) latest[0] = seq;
                if (laneMask & 0x4u) latest[1] = seq;
                if (laneMask & 0x2u) latest[2] = seq;
                if (laneMask & 0x1u) latest[3] = seq;
            }
            ring.nonEmptyMask |= static_cast<uint8_t>(1u << slot);
        }
        else
        {
            reportReservedInstruction(false, 0xFFFFFFF7u);
        }
    };

    const auto queueViFast = [&](uint8_t reg, int32_t value, uint32_t latency)
    {
        const uint32_t slot = static_cast<uint32_t>((m_cycle + latency) & 7u);
        uint8_t &cnt = ring.viCount[slot];
        if (cnt < 2u)
        {
            ViRingEntry &write = ring.vi[slot][cnt++];
            const uint64_t seq = ++m_nextWriteSequence;
            write.sequence = seq;
            write.reg = reg;
            write.value = value;
            m_viLatestWrite[reg] = seq;
            ring.nonEmptyMask |= static_cast<uint8_t>(1u << slot);
        }
        else
        {
            reportReservedInstruction(false, 0xFFFFFFF6u);
        }
    };

    const auto queueAccFast = [&](uint8_t laneMask, const float value[4])
    {
        const uint32_t slot = static_cast<uint32_t>((m_cycle + kAccForwardLatency) & 7u);
        uint8_t &cnt = ring.accCount[slot];
        if (cnt < 2u)
        {
            AccRingEntry &write = ring.acc[slot][cnt++];
            const uint64_t seq = ++m_nextWriteSequence;
            write.sequence = seq;
            write.laneMask = laneMask;
            std::memcpy(write.value, value, 16u);
            if (laneMask == 0xFu)
            {
                m_accLatestWrite[0] = m_accLatestWrite[1] = m_accLatestWrite[2] = m_accLatestWrite[3] = seq;
            }
            else
            {
                if (laneMask & 0x8u) m_accLatestWrite[0] = seq;
                if (laneMask & 0x4u) m_accLatestWrite[1] = seq;
                if (laneMask & 0x2u) m_accLatestWrite[2] = seq;
                if (laneMask & 0x1u) m_accLatestWrite[3] = seq;
            }
            ring.nonEmptyMask |= static_cast<uint8_t>(1u << slot);
        }
        else
        {
            reportReservedInstruction(true, 0xFFFFFFF5u);
        }
    };

    const auto queueStoreFast = [&](uint32_t address, const uint32_t words[4], uint8_t laneMask)
    {
        const uint32_t slot = static_cast<uint32_t>((m_cycle + 1u) & 7u);
        uint8_t &cnt = ring.storeCount[slot];
        if (cnt < 2u)
        {
            StoreRingEntry &store = ring.store[slot][cnt++];
            store.address = address;
            store.laneMask = laneMask;
            std::memcpy(store.words, words, 16u);
            ring.nonEmptyMask |= static_cast<uint8_t>(1u << slot);
        }
        else
        {
            reportReservedInstruction(false, 0xFFFFFFFCu);
        }
    };

    const auto queueClipFast = [&](uint32_t clip)
    {
        m_workingClip = ((m_workingClip << 6) | (clip & 0x3Fu)) & 0xFFFFFFu;
        const uint32_t slot = static_cast<uint32_t>((m_cycle + kFmacLatency) & 7u);
        uint8_t &cnt = ring.flagCount[slot];
        if (cnt < 3u)
        {
            FlagRingEntry &entry = ring.flag[slot][cnt++];
            entry.issueCycle = m_cycle;
            entry.mac = 0u;
            entry.status = 0u;
            entry.extraSticky = 0u;
            entry.clip = m_workingClip;
            entry.kind = 0x8u;
            ring.nonEmptyMask |= static_cast<uint8_t>(1u << slot);
        }
        else
        {
            reportReservedInstruction(true, 0xFFFFFFFDu);
        }
    };

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    const __m128 kPosMaxPs = _mm_set1_ps(std::numeric_limits<float>::max());
    const __m128 kNegMaxPs = _mm_set1_ps(-std::numeric_limits<float>::max());
    const __m128i kIntMinI32 = _mm_set1_epi32(std::numeric_limits<int32_t>::min());
    const __m128 kAbsMaskPs = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    const auto clampFast = [&](__m128 v) noexcept -> __m128
    {
        return _mm_min_ps(_mm_max_ps(v, kNegMaxPs), kPosMaxPs);
    };
#endif

    commitFast();
    while (m_cycle < budgetEnd && !m_stopRequested)
    {
        ++diagSteps;
        if (m_state.pc + 8u > codeSize)
            break;

        const uint32_t pairIndex = m_state.pc >> 3u;
        const bool useFastCache = trackedCode && (m_state.pc & 7u) == 0u && pairIndex < kMaxDecodedPairs;
        const DecodedInstructionPair &decoded =
            useFastCache ? m_decodedCodeCache[pairIndex] : (uncachedPair = decodeInstructionPair(vuCode, m_state.pc));
        if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved)
        {
            reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
            break;
        }

        if (useFastCache)
        {
            const FastPairInfo &fp = fastTable[pairIndex];
            const auto calcFastReady = [&]() noexcept -> uint64_t
            {
                uint64_t ready = m_cycle;
                for (uint8_t r = 0u; r < fp.vfReadCount; ++r)
                {
                    const uint8_t lanes = fp.vfReadLanes[r];
                    const auto &vr = m_vfReady[fp.vfReadReg[r]];
                    if (lanes == 0xFu)
                    {
                        const uint64_t m01 = vr[0] > vr[1] ? vr[0] : vr[1];
                        const uint64_t m23 = vr[2] > vr[3] ? vr[2] : vr[3];
                        const uint64_t m03 = m01 > m23 ? m01 : m23;
                        if (m03 > ready) ready = m03;
                    }
                    else
                    {
                        if ((lanes & 0x8u) && vr[0] > ready) ready = vr[0];
                        if ((lanes & 0x4u) && vr[1] > ready) ready = vr[1];
                        if ((lanes & 0x2u) && vr[2] > ready) ready = vr[2];
                        if ((lanes & 0x1u) && vr[3] > ready) ready = vr[3];
                    }
                }
                if (fp.viReadMask != 0u)
                {
                    for (uint32_t m = fp.viReadMask; m != 0u; m &= (m - 1u))
                    {
                        const uint64_t r = m_viReady[std::countr_zero(m)];
                        if (r > ready) ready = r;
                    }
                }
                if (fp.accReadMask != 0u)
                {
                    if ((fp.accReadMask & 0x8u) && m_accReady[0] > ready) ready = m_accReady[0];
                    if ((fp.accReadMask & 0x4u) && m_accReady[1] > ready) ready = m_accReady[1];
                    if ((fp.accReadMask & 0x2u) && m_accReady[2] > ready) ready = m_accReady[2];
                    if ((fp.accReadMask & 0x1u) && m_accReady[3] > ready) ready = m_accReady[3];
                }
                if (fp.stallFlags != 0u)
                {
                    if ((fp.stallFlags & 0x05u) && m_fdiv.valid && m_fdiv.readyCycle > ready)
                        ready = m_fdiv.readyCycle;
                    if ((fp.stallFlags & 0x08u) && m_efuResourceReady > ready)
                        ready = m_efuResourceReady;
                    if ((fp.stallFlags & 0x02u))
                    {
                        for (const ScalarPipelineEntry &entry : m_efu)
                            if (entry.valid && entry.readyCycle > ready)
                                ready = entry.readyCycle;
                    }
                    if ((fp.stallFlags & 0x10u) && m_xgkick.active)
                        ready = std::max(ready, m_cycle + 1u);
                }
                return ready;
            };

            uint64_t readyCycle = calcFastReady();
            while (readyCycle > m_cycle)
            {
                const uint64_t stop = readyCycle >= budgetEnd ? budgetEnd : readyCycle;
                while (m_cycle < stop)
                    advanceCycleFast();
                if (m_cycle >= budgetEnd)
                    break;
                readyCycle = calcFastReady();
            }
            if (m_cycle >= budgetEnd)
                break;

            const uint8_t writtenVi = fp.writtenVi;
            const int32_t oldVi = writtenVi != 0u ? m_state.vi[writtenVi] : 0;

            bool upperHandled = false;
            float upperOut[4]{};
            bool upperQueuedVf = false;
            bool upperQueuedAcc = false;

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
            if ((fp.flags & kFastUpperFast) != 0u)
            {
                upperHandled = true;
                if ((fp.flags & kFastUpperNop) == 0u)
                {
                    const uint8_t op = fp.upperOp;
                    const float *vs = m_state.vf[fp.upperFs];
                    const float *vt = m_state.vf[fp.upperFt];
                    if (op < 0x3Cu)
                    {
                        if (op <= 0x0Fu)
                        {
                            const __m128 vsv = _mm_loadu_ps(vs);
                            const __m128 bc = _mm_set1_ps(vt[op & 3u]);
                            __m128 r;
                            if (op <= 0x03u) r = _mm_add_ps(vsv, bc);
                            else if (op <= 0x07u) r = _mm_sub_ps(vsv, bc);
                            else if (op <= 0x0Bu) r = _mm_add_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(vsv, bc));
                            else r = _mm_sub_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(vsv, bc));
                            _mm_storeu_ps(upperOut, clampFast(r));
                            upperQueuedVf = true;
                        }
                        else if (op <= 0x17u)
                        {
                            const float bc = vt[op & 3u];
                            if (op <= 0x13u)
                                for (int c = 0; c < 4; ++c) upperOut[c] = vuMaxFast(vs[c], bc);
                            else
                                for (int c = 0; c < 4; ++c) upperOut[c] = vuMinFast(vs[c], bc);
                            upperQueuedVf = true;
                        }
                        else if (op <= 0x1Bu)
                        {
                            const __m128 r = _mm_mul_ps(_mm_loadu_ps(vs), _mm_set1_ps(vt[op & 3u]));
                            _mm_storeu_ps(upperOut, clampFast(r));
                            upperQueuedVf = true;
                        }
                        else if (op == 0x1Cu)
                        {
                            _mm_storeu_ps(upperOut, clampFast(_mm_mul_ps(_mm_loadu_ps(vs), _mm_set1_ps(m_state.q))));
                            upperQueuedVf = true;
                        }
                        else if (op == 0x1Du)
                        {
                            for (int c = 0; c < 4; ++c) upperOut[c] = vuMaxFast(vs[c], m_state.i);
                            upperQueuedVf = true;
                        }
                        else if (op == 0x1Eu)
                        {
                            _mm_storeu_ps(upperOut, clampFast(_mm_mul_ps(_mm_loadu_ps(vs), _mm_set1_ps(m_state.i))));
                            upperQueuedVf = true;
                        }
                        else if (op == 0x1Fu)
                        {
                            for (int c = 0; c < 4; ++c) upperOut[c] = vuMinFast(vs[c], m_state.i);
                            upperQueuedVf = true;
                        }
                        else if (op <= 0x27u)
                        {
                            const __m128 vsv = _mm_loadu_ps(vs);
                            const __m128 s = _mm_set1_ps((op & 2u) ? m_state.i : m_state.q);
                            __m128 r;
                            if (op == 0x20u || op == 0x22u) r = _mm_add_ps(vsv, s);
                            else if (op == 0x21u || op == 0x23u) r = _mm_add_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(vsv, s));
                            else if (op == 0x24u || op == 0x26u) r = _mm_sub_ps(vsv, s);
                            else r = _mm_sub_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(vsv, s));
                            _mm_storeu_ps(upperOut, clampFast(r));
                            upperQueuedVf = true;
                        }
                        else if (op == 0x28u)
                        {
                            _mm_storeu_ps(upperOut, clampFast(_mm_add_ps(_mm_loadu_ps(vs), _mm_loadu_ps(vt))));
                            upperQueuedVf = true;
                        }
                        else if (op == 0x29u)
                        {
                            _mm_storeu_ps(upperOut, clampFast(_mm_add_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(vs), _mm_loadu_ps(vt)))));
                            upperQueuedVf = true;
                        }
                        else if (op == 0x2Au)
                        {
                            _mm_storeu_ps(upperOut, clampFast(_mm_mul_ps(_mm_loadu_ps(vs), _mm_loadu_ps(vt))));
                            upperQueuedVf = true;
                        }
                        else if (op == 0x2Bu)
                        {
                            for (int c = 0; c < 4; ++c) upperOut[c] = vuMaxFast(vs[c], vt[c]);
                            upperQueuedVf = true;
                        }
                        else if (op == 0x2Cu)
                        {
                            _mm_storeu_ps(upperOut, clampFast(_mm_sub_ps(_mm_loadu_ps(vs), _mm_loadu_ps(vt))));
                            upperQueuedVf = true;
                        }
                        else if (op == 0x2Du)
                        {
                            _mm_storeu_ps(upperOut, clampFast(_mm_sub_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(vs), _mm_loadu_ps(vt)))));
                            upperQueuedVf = true;
                        }
                        else if (op == 0x2Eu)
                        {
                            upperOut[0] = m_state.acc[0] - vs[1] * vt[2];
                            upperOut[1] = m_state.acc[1] - vs[2] * vt[0];
                            upperOut[2] = m_state.acc[2] - vs[0] * vt[1];
                            upperOut[3] = 0.0f;
                            _mm_storeu_ps(upperOut, clampFast(_mm_loadu_ps(upperOut)));
                            upperQueuedVf = true;
                        }
                        else if (op == 0x2Fu)
                        {
                            for (int c = 0; c < 4; ++c) upperOut[c] = vuMinFast(vs[c], vt[c]);
                            upperQueuedVf = true;
                        }
                    }
                    else
                    {
                        const uint8_t sp = fp.upperSpecial;
                        if (sp <= 0x0Fu)
                        {
                            const __m128 vsv = _mm_loadu_ps(vs);
                            const __m128 bc = _mm_set1_ps(vt[sp & 3u]);
                            __m128 r;
                            if (sp <= 0x03u) r = _mm_add_ps(vsv, bc);
                            else if (sp <= 0x07u) r = _mm_sub_ps(vsv, bc);
                            else if (sp <= 0x0Bu) r = _mm_add_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(vsv, bc));
                            else r = _mm_sub_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(vsv, bc));
                            _mm_storeu_ps(upperOut, clampFast(r));
                            upperQueuedAcc = true;
                        }
                        else if (sp == 0x10u) // ITOF0
                        {
                            const __m128i iv = _mm_loadu_si128(reinterpret_cast<const __m128i *>(vs));
                            _mm_storeu_ps(upperOut, _mm_cvtepi32_ps(iv));
                            upperQueuedVf = true;
                        }
                        else if (sp == 0x14u || sp == 0x15u) // FTOI0 / FTOI4
                        {
                            const float sc = (sp == 0x15u) ? 16.0f : 1.0f;
                            const __m128 scaled = (sp == 0x15u) ? _mm_mul_ps(_mm_loadu_ps(vs), _mm_set1_ps(16.0f)) : _mm_loadu_ps(vs);
                            const __m128i iv = _mm_cvttps_epi32(scaled);
                            if (_mm_movemask_epi8(_mm_cmpeq_epi32(iv, kIntMinI32)) == 0)
                            {
                                _mm_storeu_si128(reinterpret_cast<__m128i *>(upperOut), iv);
                            }
                            else
                            {
                                for (int c = 0; c < 4; ++c)
                                {
                                    const int32_t v = vuFloatToIntFast(vs[c], sc);
                                    std::memcpy(&upperOut[c], &v, 4u);
                                }
                            }
                            upperQueuedVf = true;
                        }
                        else if (sp >= 0x18u && sp <= 0x1Bu) // MULAbc
                        {
                            _mm_storeu_ps(upperOut, clampFast(_mm_mul_ps(_mm_loadu_ps(vs), _mm_set1_ps(vt[sp & 3u]))));
                            upperQueuedAcc = true;
                        }
                        else if (sp == 0x1Cu) // MULAq
                        {
                            _mm_storeu_ps(upperOut, clampFast(_mm_mul_ps(_mm_loadu_ps(vs), _mm_set1_ps(m_state.q))));
                            upperQueuedAcc = true;
                        }
                        else if (sp == 0x1Du) // ABS
                        {
                            _mm_storeu_ps(upperOut, _mm_and_ps(_mm_loadu_ps(vs), kAbsMaskPs));
                            upperQueuedVf = true;
                        }
                        else if (sp == 0x1Eu) // MULAi
                        {
                            _mm_storeu_ps(upperOut, clampFast(_mm_mul_ps(_mm_loadu_ps(vs), _mm_set1_ps(m_state.i))));
                            upperQueuedAcc = true;
                        }
                        else if (sp == 0x1Fu) // CLIP
                        {
                            uint32_t wBits = 0u;
                            std::memcpy(&wBits, &vt[3], sizeof(wBits));
                            const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;
                            const auto exceeds = [limit](float val, uint32_t signMask) noexcept -> bool
                            {
                                uint32_t bits = 0u;
                                std::memcpy(&bits, &val, 4u);
                                bits ^= signMask;
                                int32_t ob = 0;
                                std::memcpy(&ob, &bits, 4u);
                                return ob > limit;
                            };
                            uint32_t cflags = 0u;
                            if (exceeds(vs[0], 0x00000000u)) cflags |= 0x01u;
                            if (exceeds(vs[0], 0x80000000u)) cflags |= 0x02u;
                            if (exceeds(vs[1], 0x00000000u)) cflags |= 0x04u;
                            if (exceeds(vs[1], 0x80000000u)) cflags |= 0x08u;
                            if (exceeds(vs[2], 0x00000000u)) cflags |= 0x10u;
                            if (exceeds(vs[2], 0x80000000u)) cflags |= 0x20u;
                            queueClipFast(cflags);
                        }
                        else if (sp >= 0x20u && sp <= 0x27u)
                        {
                            const __m128 vsv = _mm_loadu_ps(vs);
                            const __m128 s = _mm_set1_ps((sp & 2u) ? m_state.i : m_state.q);
                            __m128 r;
                            if (sp == 0x20u || sp == 0x22u) r = _mm_add_ps(vsv, s);
                            else if (sp == 0x21u || sp == 0x23u) r = _mm_add_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(vsv, s));
                            else if (sp == 0x24u || sp == 0x26u) r = _mm_sub_ps(vsv, s);
                            else r = _mm_sub_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(vsv, s));
                            _mm_storeu_ps(upperOut, clampFast(r));
                            upperQueuedAcc = true;
                        }
                        else if (sp == 0x28u)
                        {
                            _mm_storeu_ps(upperOut, clampFast(_mm_add_ps(_mm_loadu_ps(vs), _mm_loadu_ps(vt))));
                            upperQueuedAcc = true;
                        }
                        else if (sp == 0x29u)
                        {
                            _mm_storeu_ps(upperOut, clampFast(_mm_add_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(vs), _mm_loadu_ps(vt)))));
                            upperQueuedAcc = true;
                        }
                        else if (sp == 0x2Au)
                        {
                            _mm_storeu_ps(upperOut, clampFast(_mm_mul_ps(_mm_loadu_ps(vs), _mm_loadu_ps(vt))));
                            upperQueuedAcc = true;
                        }
                        else if (sp == 0x2Cu)
                        {
                            _mm_storeu_ps(upperOut, clampFast(_mm_sub_ps(_mm_loadu_ps(vs), _mm_loadu_ps(vt))));
                            upperQueuedAcc = true;
                        }
                        else if (sp == 0x2Du)
                        {
                            _mm_storeu_ps(upperOut, clampFast(_mm_sub_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(vs), _mm_loadu_ps(vt)))));
                            upperQueuedAcc = true;
                        }
                        else if (sp == 0x2Eu) // OPMULA
                        {
                            upperOut[0] = vs[1] * vt[2];
                            upperOut[1] = vs[2] * vt[0];
                            upperOut[2] = vs[0] * vt[1];
                            upperOut[3] = 0.0f;
                            _mm_storeu_ps(upperOut, clampFast(_mm_loadu_ps(upperOut)));
                            upperQueuedAcc = true;
                        }
                    }
                }
            }
#endif

            float oldUpperVf[4]{};
            float oldAcc[4]{};
            bool upperSlowMutatedVf = false;
            bool upperSlowMutatedAcc = false;
            if (!upperHandled)
            {
                m_fmacFlagsNeeded = (fp.flags & kFastNeedsFmacFlags) != 0u;
                if (fp.upperWriteReg != 0u)
                {
                    std::memcpy(oldUpperVf, m_state.vf[fp.upperWriteReg], 16u);
                    upperSlowMutatedVf = true;
                }
                if (fp.accWrite != 0u)
                {
                    std::memcpy(oldAcc, m_state.acc, 16u);
                    upperSlowMutatedAcc = true;
                }
                execUpper(fp.upper);
                if (upperSlowMutatedVf)
                {
                    std::memcpy(upperOut, m_state.vf[fp.upperWriteReg], 16u);
                    std::memcpy(m_state.vf[fp.upperWriteReg], oldUpperVf, 16u);
                    upperQueuedVf = true;
                }
                if (upperSlowMutatedAcc)
                {
                    std::memcpy(upperOut, m_state.acc, 16u);
                    std::memcpy(m_state.acc, oldAcc, 16u);
                    upperQueuedAcc = true;
                }
                m_state.vf[0][0] = 0.0f;
                m_state.vf[0][1] = 0.0f;
                m_state.vf[0][2] = 0.0f;
                m_state.vf[0][3] = 1.0f;
            }

            bool lowerQueuedVf = false;
            bool lowerQueuedVi = false;
            float lowerOut[4]{};
            int32_t newViVal = oldVi;

            if ((fp.flags & kFastIBit) != 0u)
            {
                std::memcpy(&m_state.i, &fp.lower, sizeof(m_state.i));
            }
            else if ((fp.flags & kFastLowerFast) != 0u)
            {
                if (fp.lower != 0u && fp.lower != 0x8000033Cu)
                {
                    const uint8_t lop = fp.lowerOp;
                    switch (lop)
                    {
                    case 0x00u: // LQ
                    {
                        uint32_t addr = static_cast<uint32_t>(static_cast<int32_t>(m_state.vi[fp.lowerIs] + fp.lowerImm11)) * 16u;
                        addr = dataPow2 ? (addr & dataMask) : (addr % dataSize);
                        if (addr + 16u <= dataSize && fp.lowerWriteReg != 0u)
                        {
                            std::memcpy(lowerOut, vuData + addr, 16u);
                            lowerQueuedVf = true;
                        }
                        break;
                    }
                    case 0x01u: // SQ
                    {
                        uint32_t addr = static_cast<uint32_t>(static_cast<int32_t>(m_state.vi[fp.lowerIt] + fp.lowerImm11)) * 16u;
                        addr = dataPow2 ? (addr & dataMask) : (addr % dataSize);
                        if (addr + 16u <= dataSize)
                        {
                            uint32_t words[4];
                            std::memcpy(words, m_state.vf[fp.lowerFs], 16u);
                            queueStoreFast(addr, words, fp.lowerDest);
                        }
                        break;
                    }
                    case 0x04u: // ILW
                    {
                        uint32_t addr = static_cast<uint32_t>(static_cast<int32_t>(m_state.vi[fp.lowerIs] + fp.lowerImm11)) * 16u;
                        addr = dataPow2 ? (addr & dataMask) : (addr % dataSize);
                        if (addr + 16u <= dataSize && writtenVi != 0u)
                        {
                            const int comp = (fp.lowerDest & 0x8u) ? 0 : (fp.lowerDest & 0x4u) ? 1 : (fp.lowerDest & 0x2u) ? 2 : 3;
                            uint32_t v = 0u;
                            std::memcpy(&v, vuData + addr + comp * 4, 4u);
                            newViVal = static_cast<int32_t>(static_cast<int16_t>(v & 0xFFFFu));
                            lowerQueuedVi = true;
                        }
                        break;
                    }
                    case 0x05u: // ISW
                    {
                        uint32_t addr = static_cast<uint32_t>(static_cast<int32_t>(m_state.vi[fp.lowerIs] + fp.lowerImm11)) * 16u;
                        addr = dataPow2 ? (addr & dataMask) : (addr % dataSize);
                        if (addr + 16u <= dataSize)
                        {
                            const uint32_t val = static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lowerIt] & 0xFFFF));
                            const uint32_t words[4] = {val, val, val, val};
                            queueStoreFast(addr, words, fp.lowerDest);
                        }
                        break;
                    }
                    case 0x08u: // IADDIU
                        if (writtenVi != 0u)
                        {
                            newViVal = static_cast<int16_t>(m_state.vi[fp.lowerIs] + fp.lowerImm15);
                            lowerQueuedVi = true;
                        }
                        break;
                    case 0x09u: // ISUBIU
                        if (writtenVi != 0u)
                        {
                            newViVal = static_cast<int16_t>(m_state.vi[fp.lowerIs] - fp.lowerImm15);
                            lowerQueuedVi = true;
                        }
                        break;
                    case 0x10u: // FCEQ
                        newViVal = ((m_state.clip & 0xFFFFFFu) == (fp.lower & 0xFFFFFFu)) ? 1 : 0;
                        lowerQueuedVi = true;
                        break;
                    case 0x12u: // FCAND
                        newViVal = ((m_state.clip & (fp.lower & 0xFFFFFFu)) != 0u) ? 1 : 0;
                        lowerQueuedVi = true;
                        break;
                    case 0x13u: // FCOR
                        newViVal = (((m_state.clip | (fp.lower & 0xFFFFFFu)) & 0xFFFFFFu) == 0xFFFFFFu) ? 1 : 0;
                        lowerQueuedVi = true;
                        break;
                    case 0x18u: // FMEQ
                        if (writtenVi != 0u)
                        {
                            newViVal = ((m_state.mac & 0xFFFFu) == static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lowerIs]))) ? 1 : 0;
                            lowerQueuedVi = true;
                        }
                        break;
                    case 0x1Au: // FMAND
                        if (writtenVi != 0u)
                        {
                            newViVal = static_cast<int32_t>(m_state.mac & static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lowerIs])));
                            lowerQueuedVi = true;
                        }
                        break;
                    case 0x1Bu: // FMOR
                        if (writtenVi != 0u)
                        {
                            newViVal = static_cast<int32_t>(m_state.mac | static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lowerIs])));
                            lowerQueuedVi = true;
                        }
                        break;
                    case 0x20u: // B
                        m_state.branchPending = true;
                        m_state.branchTarget = (m_state.pc + 8u + static_cast<uint32_t>(static_cast<int32_t>(fp.lowerImm11) * 8)) & pcMask;
                        m_state.branchDelay = 1u;
                        break;
                    case 0x28u: // IBEQ
                        if (static_cast<uint16_t>(readBranchVi(fp.lowerIt)) == static_cast<uint16_t>(readBranchVi(fp.lowerIs)))
                        {
                            m_state.branchPending = true;
                            m_state.branchTarget = (m_state.pc + 8u + static_cast<uint32_t>(static_cast<int32_t>(fp.lowerImm11) * 8)) & pcMask;
                            m_state.branchDelay = 1u;
                        }
                        break;
                    case 0x29u: // IBNE
                        if (static_cast<uint16_t>(readBranchVi(fp.lowerIt)) != static_cast<uint16_t>(readBranchVi(fp.lowerIs)))
                        {
                            m_state.branchPending = true;
                            m_state.branchTarget = (m_state.pc + 8u + static_cast<uint32_t>(static_cast<int32_t>(fp.lowerImm11) * 8)) & pcMask;
                            m_state.branchDelay = 1u;
                        }
                        break;
                    case 0x2Cu: // IBLTZ
                        if (static_cast<int16_t>(readBranchVi(fp.lowerIs)) < 0)
                        {
                            m_state.branchPending = true;
                            m_state.branchTarget = (m_state.pc + 8u + static_cast<uint32_t>(static_cast<int32_t>(fp.lowerImm11) * 8)) & pcMask;
                            m_state.branchDelay = 1u;
                        }
                        break;
                    case 0x2Du: // IBGTZ
                        if (static_cast<int16_t>(readBranchVi(fp.lowerIs)) > 0)
                        {
                            m_state.branchPending = true;
                            m_state.branchTarget = (m_state.pc + 8u + static_cast<uint32_t>(static_cast<int32_t>(fp.lowerImm11) * 8)) & pcMask;
                            m_state.branchDelay = 1u;
                        }
                        break;
                    case 0x2Eu: // IBLEZ
                        if (static_cast<int16_t>(readBranchVi(fp.lowerIs)) <= 0)
                        {
                            m_state.branchPending = true;
                            m_state.branchTarget = (m_state.pc + 8u + static_cast<uint32_t>(static_cast<int32_t>(fp.lowerImm11) * 8)) & pcMask;
                            m_state.branchDelay = 1u;
                        }
                        break;
                    case 0x2Fu: // IBGEZ
                        if (static_cast<int16_t>(readBranchVi(fp.lowerIs)) >= 0)
                        {
                            m_state.branchPending = true;
                            m_state.branchTarget = (m_state.pc + 8u + static_cast<uint32_t>(static_cast<int32_t>(fp.lowerImm11) * 8)) & pcMask;
                            m_state.branchDelay = 1u;
                        }
                        break;
                    case 0x40u:
                    {
                        const uint8_t dir = fp.lowerDirect;
                        if (dir == 0x30u) // IADD
                        {
                            if (writtenVi != 0u) { newViVal = static_cast<int16_t>(m_state.vi[fp.lowerIs] + m_state.vi[fp.lowerIt]); lowerQueuedVi = true; }
                        }
                        else if (dir == 0x31u) // ISUB
                        {
                            if (writtenVi != 0u) { newViVal = static_cast<int16_t>(m_state.vi[fp.lowerIs] - m_state.vi[fp.lowerIt]); lowerQueuedVi = true; }
                        }
                        else if (dir == 0x32u) // IADDI
                        {
                            if (writtenVi != 0u)
                            {
                                const int16_t imm5 = static_cast<int16_t>((static_cast<int32_t>((fp.lower >> 6u) & 0x1Fu) << 27) >> 27);
                                newViVal = static_cast<int16_t>(m_state.vi[fp.lowerIs] + imm5);
                                lowerQueuedVi = true;
                            }
                        }
                        else if (dir == 0x34u) // IAND
                        {
                            if (writtenVi != 0u) { newViVal = m_state.vi[fp.lowerIs] & m_state.vi[fp.lowerIt]; lowerQueuedVi = true; }
                        }
                        else if (dir == 0x35u) // IOR
                        {
                            if (writtenVi != 0u) { newViVal = m_state.vi[fp.lowerIs] | m_state.vi[fp.lowerIt]; lowerQueuedVi = true; }
                        }
                        else
                        {
                            switch (fp.lowerFunct2)
                            {
                            case 0x30u: // MOVE
                                if (fp.lowerWriteReg != 0u)
                                {
                                    std::memcpy(lowerOut, m_state.vf[fp.lowerFs], 16u);
                                    lowerQueuedVf = true;
                                }
                                break;
                            case 0x31u: // MR32
                                if (fp.lowerWriteReg != 0u)
                                {
                                    lowerOut[0] = m_state.vf[fp.lowerFs][1];
                                    lowerOut[1] = m_state.vf[fp.lowerFs][2];
                                    lowerOut[2] = m_state.vf[fp.lowerFs][3];
                                    lowerOut[3] = m_state.vf[fp.lowerFs][0];
                                    lowerQueuedVf = true;
                                }
                                break;
                            case 0x34u: // LQI
                            {
                                uint32_t addr = static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lowerIs])) * 16u;
                                addr = dataPow2 ? (addr & dataMask) : (addr % dataSize);
                                if (addr + 16u <= dataSize && fp.lowerWriteReg != 0u)
                                {
                                    std::memcpy(lowerOut, vuData + addr, 16u);
                                    lowerQueuedVf = true;
                                }
                                if (writtenVi != 0u)
                                {
                                    newViVal = static_cast<int16_t>(m_state.vi[fp.lowerIs] + 1);
                                    lowerQueuedVi = true;
                                }
                                break;
                            }
                            case 0x35u: // SQI
                            {
                                uint32_t addr = static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lowerIt])) * 16u;
                                addr = dataPow2 ? (addr & dataMask) : (addr % dataSize);
                                if (addr + 16u <= dataSize)
                                {
                                    uint32_t words[4];
                                    std::memcpy(words, m_state.vf[fp.lowerFs], 16u);
                                    queueStoreFast(addr, words, fp.lowerDest);
                                }
                                if (writtenVi != 0u)
                                {
                                    newViVal = static_cast<int16_t>(m_state.vi[fp.lowerIt] + 1);
                                    lowerQueuedVi = true;
                                }
                                break;
                            }
                            case 0x36u: // LQD
                            {
                                int32_t dec = m_state.vi[fp.lowerIs];
                                if (writtenVi != 0u)
                                {
                                    dec = static_cast<int16_t>(dec - 1);
                                    newViVal = dec;
                                    lowerQueuedVi = true;
                                }
                                uint32_t addr = static_cast<uint32_t>(static_cast<uint16_t>(dec)) * 16u;
                                addr = dataPow2 ? (addr & dataMask) : (addr % dataSize);
                                if (addr + 16u <= dataSize && fp.lowerWriteReg != 0u)
                                {
                                    std::memcpy(lowerOut, vuData + addr, 16u);
                                    lowerQueuedVf = true;
                                }
                                break;
                            }
                            case 0x37u: // SQD
                            {
                                int32_t dec = m_state.vi[fp.lowerIt];
                                if (writtenVi != 0u)
                                {
                                    dec = static_cast<int16_t>(dec - 1);
                                    newViVal = dec;
                                    lowerQueuedVi = true;
                                }
                                uint32_t addr = static_cast<uint32_t>(static_cast<uint16_t>(dec)) * 16u;
                                addr = dataPow2 ? (addr & dataMask) : (addr % dataSize);
                                if (addr + 16u <= dataSize)
                                {
                                    uint32_t words[4];
                                    std::memcpy(words, m_state.vf[fp.lowerFs], 16u);
                                    queueStoreFast(addr, words, fp.lowerDest);
                                }
                                break;
                            }
                            case 0x3Cu: // MTIR
                                if (writtenVi != 0u)
                                {
                                    const uint32_t comp = (fp.lower >> 21u) & 3u;
                                    uint32_t fval = 0u;
                                    std::memcpy(&fval, &m_state.vf[fp.lowerFs][comp], 4u);
                                    newViVal = static_cast<int32_t>(static_cast<int16_t>(fval & 0xFFFFu));
                                    lowerQueuedVi = true;
                                }
                                break;
                            case 0x3Du: // MFIR
                                if (fp.lowerWriteReg != 0u)
                                {
                                    const int32_t val = static_cast<int32_t>(static_cast<int16_t>(m_state.vi[fp.lowerIs] & 0xFFFF));
                                    float fv = 0.0f;
                                    std::memcpy(&fv, &val, 4u);
                                    lowerOut[0] = lowerOut[1] = lowerOut[2] = lowerOut[3] = fv;
                                    lowerQueuedVf = true;
                                }
                                break;
                            default:
                                break;
                            }
                        }
                        break;
                    }
                    default:
                        break;
                    }
                }
            }
            else
            {
                float oldLowerVf[4]{};
                if (fp.lowerWriteReg != 0u)
                    std::memcpy(oldLowerVf, m_state.vf[fp.lowerWriteReg], 16u);
                execLower(fp.lower, vuData, dataSize, gs, memory, fp.upper);
                if (fp.lowerWriteReg != 0u)
                {
                    std::memcpy(lowerOut, m_state.vf[fp.lowerWriteReg], 16u);
                    std::memcpy(m_state.vf[fp.lowerWriteReg], oldLowerVf, 16u);
                    lowerQueuedVf = true;
                }
                if (writtenVi != 0u)
                {
                    newViVal = m_state.vi[writtenVi];
                    m_state.vi[writtenVi] = oldVi;
                    lowerQueuedVi = true;
                }
                m_state.vf[0][0] = 0.0f;
                m_state.vf[0][1] = 0.0f;
                m_state.vf[0][2] = 0.0f;
                m_state.vf[0][3] = 1.0f;
                m_state.vi[0] = 0;
            }

            m_viBranchBackupValid = false;

            if (upperQueuedVf && fp.upperWriteReg != 0u)
            {
                queueVfFast(fp.upperWriteReg, fp.upperWriteLanes, upperOut, fp.upperWriteLat);
                const uint64_t r = m_cycle + fp.upperWriteLat;
                auto &vr = m_vfReady[fp.upperWriteReg];
                if (fp.upperWriteLanes == 0xFu)
                {
                    vr[0] = vr[1] = vr[2] = vr[3] = r;
                }
                else
                {
                    if (fp.upperWriteLanes & 0x8u) vr[0] = r;
                    if (fp.upperWriteLanes & 0x4u) vr[1] = r;
                    if (fp.upperWriteLanes & 0x2u) vr[2] = r;
                    if (fp.upperWriteLanes & 0x1u) vr[3] = r;
                }
            }
            if (lowerQueuedVf && fp.lowerWriteReg != 0u)
            {
                queueVfFast(fp.lowerWriteReg, fp.lowerWriteLanes, lowerOut, fp.lowerWriteLat);
                const uint64_t r = m_cycle + fp.lowerWriteLat;
                auto &vr = m_vfReady[fp.lowerWriteReg];
                if (fp.lowerWriteLanes == 0xFu)
                {
                    vr[0] = vr[1] = vr[2] = vr[3] = r;
                }
                else
                {
                    if (fp.lowerWriteLanes & 0x8u) vr[0] = r;
                    if (fp.lowerWriteLanes & 0x4u) vr[1] = r;
                    if (fp.lowerWriteLanes & 0x2u) vr[2] = r;
                    if (fp.lowerWriteLanes & 0x1u) vr[3] = r;
                }
            }
            if (upperQueuedAcc && fp.accWrite != 0u)
            {
                queueAccFast(fp.accWrite, upperOut);
                const uint64_t r = m_cycle + kAccForwardLatency;
                if (fp.accWrite == 0xFu)
                {
                    m_accReady[0] = m_accReady[1] = m_accReady[2] = m_accReady[3] = r;
                }
                else
                {
                    if (fp.accWrite & 0x8u) m_accReady[0] = r;
                    if (fp.accWrite & 0x4u) m_accReady[1] = r;
                    if (fp.accWrite & 0x2u) m_accReady[2] = r;
                    if (fp.accWrite & 0x1u) m_accReady[3] = r;
                }
            }
            if (lowerQueuedVi && writtenVi != 0u)
            {
                queueViFast(writtenVi, newViVal, fp.viLat);
                m_viReady[writtenVi] = m_cycle + fp.viLat;
                if ((fp.flags & kFastDelaysBranch) != 0u)
                    recordViWriteForBranch(writtenVi, oldVi);
            }

            uint32_t nextPc = m_state.pc + 8u;
            if (nextPc >= codeSize)
                nextPc = 0u;
            m_state.pc = nextPc;

            if (m_state.branchPending)
            {
                if (m_state.branchDelay == 0u)
                {
                    m_state.pc = m_state.branchTarget & pcMask;
                    m_state.branchPending = false;
                }
                else
                {
                    --m_state.branchDelay;
                }
            }

            if ((fp.flags & (kFastEBit | kFastHasHaltBit)) != 0u || m_state.ebit || m_state.haltAfterDelaySlot)
            {
                const bool dHalt = decoded.dBit && m_state.dBitEnabled;
                const bool tHalt = decoded.tBit && m_state.tBitEnabled;
                const bool haltBit = dHalt || tHalt;
                const bool haltBranch = haltBit && decoded.lowerUsage.pipeline == PipelineBranch;

                if (m_state.haltAfterDelaySlot)
                {
                    m_state.stoppedByD = m_pendingHaltD;
                    m_state.stoppedByT = m_pendingHaltT;
                    programEnded = true;
                }
                else if (m_state.ebit)
                    programEnded = true;
                else if (haltBit && !haltBranch)
                {
                    m_state.stoppedByD = dHalt;
                    m_state.stoppedByT = tHalt;
                    programEnded = true;
                }
                else if (decoded.eBit)
                    m_state.ebit = true;
                else if (haltBranch)
                {
                    m_state.haltAfterDelaySlot = true;
                    m_pendingHaltD = dHalt;
                    m_pendingHaltT = tHalt;
                }
            }

            advanceCycleFast();
            if (programEnded)
                break;
            continue;
        }

        m_fmacFlagsNeeded = true;
        uint64_t readyCycle = calculatePairReadyCycle(decoded);
        while (readyCycle > m_cycle)
        {
            if (readyCycle >= budgetEnd)
            {
                advanceTo(budgetEnd);
                break;
            }
            advanceTo(readyCycle);
            readyCycle = calculatePairReadyCycle(decoded);
        }
        if (m_cycle >= budgetEnd)
            break;

        uint8_t writtenVi = 0u;
        int32_t oldVi = 0;
        if (decoded.lowerUsage.viWrite != 0u)
        {
            for (uint32_t reg = 1; reg < 16u; ++reg)
            {
                if ((decoded.lowerUsage.viWrite & (1u << reg)) != 0u)
                {
                    writtenVi = static_cast<uint8_t>(reg);
                    oldVi = m_state.vi[reg];
                    break;
                }
            }
        }

        const VfAccess upperWrite = decoded.upperUsage.vfWrite;
        const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
        const bool hasUpperWrite = upperWrite.reg != 0u;
        const bool hasLowerWrite = lowerWrite.reg != 0u && decoded.suppressedLowerVf != lowerWrite.reg;
        const bool hasDistinctLowerWrite = hasLowerWrite && (!hasUpperWrite || lowerWrite.reg != upperWrite.reg);
        float oldUpperVf[4]{};
        float newUpperVf[4]{};
        float oldLowerVf[4]{};
        float newLowerVf[4]{};
        float oldAcc[4]{};
        float newAcc[4]{};
        if (hasUpperWrite)
            std::memcpy(oldUpperVf, m_state.vf[upperWrite.reg], sizeof(oldUpperVf));
        if (hasDistinctLowerWrite)
            std::memcpy(oldLowerVf, m_state.vf[lowerWrite.reg], sizeof(oldLowerVf));
        if (decoded.upperUsage.accWrite != 0u)
            std::memcpy(oldAcc, m_state.acc, sizeof(oldAcc));

        if (decoded.iBit)
        {
            execUpper(decoded.upper);
            std::memcpy(&m_state.i, &decoded.lower, sizeof(m_state.i));
        }
        else if (decoded.upperVfShadowReg != 0u)
        {
            float oldVf[4]{};
            float upperVf[4]{};
            std::memcpy(oldVf,
                        m_state.vf[decoded.upperVfShadowReg],
                        sizeof(oldVf));
            execUpper(decoded.upper);
            std::memcpy(upperVf,
                        m_state.vf[decoded.upperVfShadowReg],
                        sizeof(upperVf));
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        oldVf,
                        sizeof(oldVf));
            execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        upperVf,
                        sizeof(upperVf));
        }
        else
        {
            execUpper(decoded.upper);
            m_state.vf[0][0] = 0.0f;
            m_state.vf[0][1] = 0.0f;
            m_state.vf[0][2] = 0.0f;
            m_state.vf[0][3] = 1.0f;
            execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
        }

        m_viBranchBackupValid = false;

        if (hasUpperWrite)
        {
            std::memcpy(newUpperVf, m_state.vf[upperWrite.reg], sizeof(newUpperVf));
            std::memcpy(m_state.vf[upperWrite.reg], oldUpperVf, sizeof(oldUpperVf));
            const uint32_t latency =
                decoded.upperUsage.vfLatency != 0u
                    ? decoded.upperUsage.vfLatency
                    : decoded.upperUsage.latency;
            queueVfWrite(upperWrite.reg, upperWrite.lanes, newUpperVf, latency);
        }
        if (hasDistinctLowerWrite)
        {
            std::memcpy(newLowerVf, m_state.vf[lowerWrite.reg], sizeof(newLowerVf));
            std::memcpy(m_state.vf[lowerWrite.reg], oldLowerVf, sizeof(oldLowerVf));
            const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                         ? decoded.lowerUsage.vfLatency
                                         : decoded.lowerUsage.latency;
            queueVfWrite(lowerWrite.reg, lowerWrite.lanes, newLowerVf, latency);
        }
        if (decoded.upperUsage.accWrite != 0u)
        {
            std::memcpy(newAcc, m_state.acc, sizeof(newAcc));
            std::memcpy(m_state.acc, oldAcc, sizeof(oldAcc));
            queueAccWrite(decoded.upperUsage.accWrite, newAcc,
                          kAccForwardLatency);
        }
        if (writtenVi != 0u)
        {
            const int32_t newVi = m_state.vi[writtenVi];
            m_state.vi[writtenVi] = oldVi;
            const uint32_t latency =
                decoded.lowerUsage.viLatency != 0u
                    ? decoded.lowerUsage.viLatency
                    : decoded.lowerUsage.latency;
            queueViWrite(writtenVi, newVi, latency);
        }

        markPairWrites(decoded);
        if (writtenVi != 0u && decoded.lowerUsage.delaysNextBranchRead)
            recordViWriteForBranch(writtenVi, oldVi);

        m_state.vf[0][0] = 0.0f;
        m_state.vf[0][1] = 0.0f;
        m_state.vf[0][2] = 0.0f;
        m_state.vf[0][3] = 1.0f;
        m_state.vi[0] = 0;

        uint32_t nextPc = m_state.pc + 8u;
        if (nextPc >= codeSize)
            nextPc = 0u;
        m_state.pc = nextPc;

        if (m_state.branchPending)
        {
            if (m_state.branchDelay == 0u)
            {
                m_state.pc = m_state.branchTarget & pcMask;
                m_state.branchPending = false;
            }
            else
            {
                --m_state.branchDelay;
            }
        }

        const bool dHalt = decoded.dBit && m_state.dBitEnabled;
        const bool tHalt = decoded.tBit && m_state.tBitEnabled;
        const bool haltBit = dHalt || tHalt;
        const bool haltBranch = haltBit && decoded.lowerUsage.pipeline == PipelineBranch;

        if (m_state.haltAfterDelaySlot)
        {
            m_state.stoppedByD = m_pendingHaltD;
            m_state.stoppedByT = m_pendingHaltT;
            programEnded = true;
        }
        else if (m_state.ebit)
            programEnded = true;
        else if (haltBit && !haltBranch)
        {
            m_state.stoppedByD = dHalt;
            m_state.stoppedByT = tHalt;
            programEnded = true;
        }
        else if (decoded.eBit)
            m_state.ebit = true;
        else if (haltBranch)
        {
            m_state.haltAfterDelaySlot = true;
            m_pendingHaltD = dHalt;
            m_pendingHaltT = tHalt;
        }

        advanceOneCycle();
        if (programEnded)
            break;
    }

    if (programEnded)
    {
        flushPipelines();
        m_state.ebit = false;
        m_state.haltAfterDelaySlot = false;
        m_pendingHaltD = false;
        m_pendingHaltT = false;
    }
    m_state.cycles = m_cycle;
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    _mm_setcsr(previousMxcsr);
#else
    if (useVuRounding && previousRoundingMode != -1)
        std::fesetround(previousRoundingMode);
#endif
    if (s_diagBl1 && (s_diagVu1Count.fetch_add(1u, std::memory_order_relaxed) < 12u))
    {
        std::fprintf(stderr,
                     "[diag:vu1] startPC=0x%x endPC=0x%x top=0x%x itop=0x%x steps=%u xgStarts=%u xgFinishes=%u xgBytes=%llu stoppedByD=%u stoppedByT=%u\n",
                     diagStartPc, m_state.pc, diagTop, diagItop, diagSteps,
                     s_diagXgStarts.load(std::memory_order_relaxed) - xgStarts0,
                     s_diagXgFinishes.load(std::memory_order_relaxed) - xgFinishes0,
                     static_cast<unsigned long long>(s_diagXgBytes.load(std::memory_order_relaxed) - xgBytes0),
                     m_state.stoppedByD ? 1u : 0u, m_state.stoppedByT ? 1u : 0u);
    }
}
