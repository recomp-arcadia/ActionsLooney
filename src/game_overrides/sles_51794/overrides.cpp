#include "overrides.h"
#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#include "ps2_runtime_macros.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "ps2_recompiled_functions.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iostream>

namespace sles_51794
{
namespace
{
void jr_ra_ret(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    (void)rdram;
    (void)runtime;
    ctx->pc = GPR_U32(ctx, 31);
}

template <void (*TargetFn)(uint8_t *, R5900Context *, PS2Runtime *)>
void traceCall(const char *name, std::atomic<uint32_t> &count, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t n = count.fetch_add(1u, std::memory_order_relaxed);
    if (n < 3u)
    {
        std::cerr << "[boot] enter " << name << " #" << (n + 1u) << " pc=0x" << std::hex << ctx->pc << std::dec << std::endl;
    }
    TargetFn(rdram, ctx, runtime);
    if (n < 3u)
    {
        std::cerr << "[boot] exit  " << name << " #" << (n + 1u) << " pc=0x" << std::hex << ctx->pc << std::dec << std::endl;
    }
}

#define WRAP_BOOT_FN(fnName, label)                                                              \
    void wrap_##fnName(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)                   \
    {                                                                                            \
        static std::atomic<uint32_t> s_count{0u};                                                \
        traceCall<fnName>(label, s_count, rdram, ctx, runtime);                                  \
    }

WRAP_BOOT_FN(sub_002BD620_0x2bd620, "_InitSys(0x2bd620)")
WRAP_BOOT_FN(sub_002BD438_0x2bd438, "0x2bd438")
WRAP_BOOT_FN(sub_002BD510_0x2bd510, "0x2bd510")
WRAP_BOOT_FN(sub_002BD8B0_0x2bd8b0, "0x2bd8b0")
WRAP_BOOT_FN(sub_002B9590_0x2b9590, "0x2b9590")
WRAP_BOOT_FN(sub_002BD730_0x2bd730, "0x2bd730")
WRAP_BOOT_FN(sub_002B8CE0_0x2b8ce0, "FlushCache(0x2b8ce0)")
WRAP_BOOT_FN(sub_001B93E8_0x1b93e8, "main(0x1b93e8)")
WRAP_BOOT_FN(sub_001BFB88_0x1bfb88, "0x1bfb88")
WRAP_BOOT_FN(sub_0020D740_0x20d740, "0x20d740")
WRAP_BOOT_FN(sub_0020D750_0x20d750, "0x20d750")
WRAP_BOOT_FN(sub_00100300_0x100300, "0x100300")
WRAP_BOOT_FN(sub_0020D1D0_0x20d1d0, "0x20d1d0")
WRAP_BOOT_FN(sub_00100EE0_0x100ee0, "0x100ee0")
WRAP_BOOT_FN(sub_0025B850_0x25b850, "0x25b850")
WRAP_BOOT_FN(sub_00259F58_0x259f58, "0x259f58")
WRAP_BOOT_FN(sub_001012E0_0x1012e0, "0x1012e0")
WRAP_BOOT_FN(sub_00101D30_0x101d30, "0x101d30")
WRAP_BOOT_FN(sub_00101340_0x101340, "0x101340")
WRAP_BOOT_FN(sub_00101B20_0x101b20, "0x101b20")
WRAP_BOOT_FN(sub_00101BF0_0x101bf0, "0x101bf0")
WRAP_BOOT_FN(sub_00101D58_0x101d58, "0x101d58")
WRAP_BOOT_FN(sub_00101198_0x101198, "0x101198")
WRAP_BOOT_FN(sub_0020D3F8_0x20d3f8, "0x20d3f8")
WRAP_BOOT_FN(sub_0020D7B8_0x20d7b8, "0x20d7b8")
WRAP_BOOT_FN(sub_001BFBA8_0x1bfba8, "0x1bfba8")

#undef WRAP_BOOT_FN

void wrap_sub_00244698_0x244698(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    sub_00244698_0x244698(rdram, ctx, runtime);
    const uint32_t requested = GPR_U32(ctx, 2);
    const uint32_t limit = runtime->guestHeapLimit();
    const uint32_t maxSafe = (limit > 0x00400000u) ? (limit - 0x00400000u) : requested;
    if (requested > maxSafe)
    {
        std::cerr << "[override] 0x244698 arena size clamped 0x" << std::hex << requested
                  << " -> 0x" << maxSafe << std::dec << std::endl;
        SET_GPR_S32(ctx, 2, static_cast<int32_t>(maxSafe));
    }
}

template <void (*StubFn)(uint8_t *, R5900Context *, PS2Runtime *)>
void wrapStubReturn(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    ctx->pc = GPR_U32(ctx, 31);
    StubFn(rdram, ctx, runtime);
}

template <void (*PollFn)(uint8_t *, R5900Context *, PS2Runtime *)>
void wrapPollSemaNeg1(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    ctx->pc = GPR_U32(ctx, 31);
    PollFn(rdram, ctx, runtime);
    if (GPR_S32(ctx, 2) < 0)
    {
        SET_GPR_S32(ctx, 2, -1);
    }
}

const char *readGuestCString(const uint8_t *rdram, uint32_t addr, char *buf, size_t bufSize)
{
    if (!rdram || addr == 0u || bufSize == 0u)
    {
        return "<null>";
    }
    const uint32_t phys = addr & 0x01FFFFFFu;
    if (phys >= PS2_RAM_SIZE)
    {
        return "<oob>";
    }
    size_t i = 0u;
    while (i + 1u < bufSize && (phys + i) < PS2_RAM_SIZE)
    {
        const char ch = static_cast<char>(rdram[phys + i]);
        buf[i] = ch;
        if (ch == '\0')
        {
            return buf;
        }
        ++i;
    }
    buf[i] = '\0';
    return buf;
}

void wrap_sceSifSendCmd_traced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    static const bool s_diagBl1 = std::getenv("PS2X_DIAG_BL1") != nullptr;
    static std::atomic<uint32_t> s_count{0u};
    const uint32_t cmd = GPR_U32(ctx, 4);
    const uint32_t pktAddr = GPR_U32(ctx, 5);
    const uint32_t pktSize = GPR_U32(ctx, 6);
    ctx->pc = GPR_U32(ctx, 31);
    ps2_stubs::sceSifSendCmd(rdram, ctx, runtime);
    if (s_diagBl1)
    {
        const uint32_t n = s_count.fetch_add(1u, std::memory_order_relaxed);
        if (n < 15u)
        {
            std::cerr << "[sif:cmd] #" << (n + 1u)
                      << " cmd=0x" << std::hex << cmd
                      << " pkt=0x" << pktAddr
                      << std::dec << " size=" << pktSize
                      << " ret=" << GPR_S32(ctx, 2) << std::endl;
        }
    }
}

void wrap_sceSifInitRpc_traced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    static std::atomic<uint32_t> s_count{0u};
    const uint32_t n = s_count.fetch_add(1u, std::memory_order_relaxed);
    const uint32_t ra = GPR_U32(ctx, 31);
    ctx->pc = ra;
    ps2_stubs::sceSifInitRpc(rdram, ctx, runtime);
    if (n < 25u)
    {
        std::cerr << "[sif] sceSifInitRpc #" << (n + 1u)
                  << " ra=0x" << std::hex << ra
                  << " ret=" << std::dec << GPR_S32(ctx, 2) << std::endl;
    }
}

void wrap_sceSifRebootIop_traced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    static std::atomic<uint32_t> s_count{0u};
    const uint32_t n = s_count.fetch_add(1u, std::memory_order_relaxed);
    char pathBuf[128];
    const char *path = readGuestCString(rdram, GPR_U32(ctx, 4), pathBuf, sizeof(pathBuf));
    ctx->pc = GPR_U32(ctx, 31);
    ps2_stubs::sceSifRebootIop(rdram, ctx, runtime);
    if (n < 25u)
    {
        std::cerr << "[sif] sceSifRebootIop #" << (n + 1u)
                  << " img=\"" << path << "\""
                  << " ret=" << GPR_S32(ctx, 2) << std::endl;
    }
}

void wrap_sceSifBindRpc_traced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    static std::atomic<uint32_t> s_count{0u};
    const uint32_t n = s_count.fetch_add(1u, std::memory_order_relaxed);
    const uint32_t client = GPR_U32(ctx, 4);
    const uint32_t sid = GPR_U32(ctx, 5);
    const uint32_t mode = GPR_U32(ctx, 6);
    ctx->pc = GPR_U32(ctx, 31);
    ps2_stubs::sceSifBindRpc(rdram, ctx, runtime);
    if (n < 25u)
    {
        std::cerr << "[sif] sceSifBindRpc #" << (n + 1u)
                  << " client=0x" << std::hex << client
                  << " sid=0x" << sid
                  << " mode=0x" << mode
                  << " ret=" << std::dec << GPR_S32(ctx, 2) << std::endl;
    }
}

void wrap_sceSifCallRpc_traced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    static const bool s_diagBl1 = std::getenv("PS2X_DIAG_BL1") != nullptr;
    static std::atomic<uint32_t> s_count{0u};
    static std::atomic<uint32_t> s_enterCount{0u};
    static std::atomic<uint32_t> s_specialCount{0u};
    const uint32_t client = GPR_U32(ctx, 4);
    const uint32_t rpc = GPR_U32(ctx, 5);
    const uint32_t mode = GPR_U32(ctx, 6);
    const uint32_t sendSize = GPR_U32(ctx, 8);
    const uint32_t recvSize = GPR_U32(ctx, 10);
    if (s_diagBl1)
    {
        const bool isSpecial = (client == 0x378e80u || client == 0x378300u);
        const uint32_t en = s_enterCount.fetch_add(1u, std::memory_order_relaxed);
        const bool logSpecial = isSpecial && (s_specialCount.fetch_add(1u, std::memory_order_relaxed) < 20u);
        if (en < 30u || logSpecial)
        {
            std::cerr << "[sif:rpc:enter] #" << (en + 1u)
                      << " client=0x" << std::hex << client
                      << " rpc=0x" << rpc
                      << " mode=0x" << mode
                      << std::dec
                      << " sendSize=" << sendSize
                      << " recvSize=" << recvSize << std::endl;
        }
    }
    ctx->pc = GPR_U32(ctx, 31);
    ps2_syscalls::sceSifCallRpc(rdram, ctx, runtime);
    if (s_diagBl1)
    {
        const uint32_t n = s_count.fetch_add(1u, std::memory_order_relaxed);
        if (n < 40u)
        {
            std::cerr << "[sif:rpc] #" << (n + 1u)
                      << " client=0x" << std::hex << client
                      << " rpc=0x" << rpc
                      << " mode=0x" << mode
                      << std::dec
                      << " sendSize=" << sendSize
                      << " recvSize=" << recvSize
                      << " ret=" << GPR_S32(ctx, 2) << std::endl;
        }
    }
}

void wrap_sceSifLoadModule_traced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    static std::atomic<uint32_t> s_count{0u};
    const uint32_t n = s_count.fetch_add(1u, std::memory_order_relaxed);
    char pathBuf[128];
    const char *path = readGuestCString(rdram, GPR_U32(ctx, 4), pathBuf, sizeof(pathBuf));
    ctx->pc = GPR_U32(ctx, 31);
    ps2_stubs::sceSifLoadModule(rdram, ctx, runtime);
    if (n < 25u)
    {
        std::cerr << "[sif] sceSifLoadModule #" << (n + 1u)
                  << " path=\"" << path << "\""
                  << " ret=" << GPR_S32(ctx, 2) << std::endl;
    }
}

void wrap_sceTtyWrite(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    (void)runtime;
    static std::atomic<uint32_t> s_count{0u};
    const uint32_t n = s_count.fetch_add(1u, std::memory_order_relaxed);
    const uint32_t addr = GPR_U32(ctx, 4);
    const int32_t len = GPR_S32(ctx, 5);
    if (n < 100u && rdram != nullptr && addr != 0u && len > 0)
    {
        const uint32_t phys = addr & 0x01FFFFFFu;
        if (phys < PS2_RAM_SIZE)
        {
            const uint32_t maxLen = static_cast<uint32_t>(len) < 256u ? static_cast<uint32_t>(len) : 256u;
            const uint32_t avail = PS2_RAM_SIZE - phys;
            const uint32_t count = maxLen < avail ? maxLen : avail;
            std::string msg;
            msg.reserve(count);
            for (uint32_t i = 0u; i < count; ++i)
            {
                const char ch = static_cast<char>(rdram[phys + i]);
                if (ch == '\0')
                    break;
                if (ch == '\r')
                    continue;
                if (ch == '\n' || (static_cast<unsigned char>(ch) >= 0x20u && static_cast<unsigned char>(ch) < 0x7Fu))
                    msg.push_back(ch);
            }
            if (!msg.empty())
            {
                std::cerr << "[tty] " << msg << std::endl;
            }
        }
    }
    SET_GPR_S32(ctx, 2, len > 0 ? len : 0);
    ctx->pc = GPR_U32(ctx, 31);
}

void wrap_sceOpen_traced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    static std::atomic<uint32_t> s_count{0u};
    const uint32_t n = s_count.fetch_add(1u, std::memory_order_relaxed);
    char pathBuf[128];
    const char *path = readGuestCString(rdram, GPR_U32(ctx, 4), pathBuf, sizeof(pathBuf));
    const uint32_t flags = GPR_U32(ctx, 5);
    ctx->pc = GPR_U32(ctx, 31);
    ps2_stubs::sceOpen(rdram, ctx, runtime);
    if (n < 20u)
    {
        std::cerr << "[fio] sceOpen #" << (n + 1u)
                  << " path=\"" << path << "\""
                  << " flags=0x" << std::hex << flags << std::dec
                  << " ret=" << GPR_S32(ctx, 2) << std::endl;
    }
}

void wrap_padUpdate_traced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    static const bool s_diagBl1 = std::getenv("PS2X_DIAG_BL1") != nullptr;
    static std::atomic<uint32_t> s_count{0u};
    static std::atomic<uint32_t> s_btnCount{0u};
    const uint32_t s1 = GPR_U32(ctx, 4);
    sub_0029CEC8_0x29cec8(rdram, ctx, runtime);
    if (!s_diagBl1 || !rdram)
        return;
    const uint32_t n = s_count.fetch_add(1u, std::memory_order_relaxed);
    const uint32_t p1 = s1 & 0x01FFFFFFu;
    uint32_t s0 = 0u, flags = 0u, smState = 0u, padState = 0u;
    uint16_t btns = 0u;
    if (p1 + 0x30u <= PS2_RAM_SIZE)
    {
        std::memcpy(&flags, rdram + p1 + 0x0u, 4);
        std::memcpy(&s0, rdram + p1 + 0x28u, 4);
    }
    const uint32_t p0 = s0 & 0x01FFFFFFu;
    if (s0 != 0u && p0 + 0x130u <= PS2_RAM_SIZE)
    {
        std::memcpy(&smState, rdram + p0 + 0x10Cu, 4);
        std::memcpy(&padState, rdram + p0 + 0x110u, 4);
        std::memcpy(&btns, rdram + p0 + 0x124u, 2);
    }
    const bool hitBtn = (btns != 0u && s_btnCount.fetch_add(1u, std::memory_order_relaxed) < 10u);
    if (hitBtn || n == 0u || n == 1u || n == 5u || n == 30u || n == 60u || n == 120u || n == 200u || n == 300u || n == 400u)
    {
        std::cerr << "[diag:padupd] n=" << n
                  << std::hex << " s1=0x" << s1 << " s0=0x" << s0
                  << " flags=0x" << flags << std::dec
                  << " smState=" << smState << " padState=" << padState
                  << std::hex << " btns=0x" << btns << std::dec << std::endl;
    }
}

void wrap_scePadRead_traced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    static const bool s_diagBl1 = std::getenv("PS2X_DIAG_BL1") != nullptr;
    static std::atomic<uint32_t> s_count{0u};
    static std::atomic<uint32_t> s_btnCount{0u};
    const uint32_t port = GPR_U32(ctx, 4);
    const uint32_t slot = GPR_U32(ctx, 5);
    const uint32_t dst = GPR_U32(ctx, 6);
    sub_0029FA38_0x29fa38(rdram, ctx, runtime);
    if (!s_diagBl1 || !rdram)
        return;
    const uint32_t n = s_count.fetch_add(1u, std::memory_order_relaxed);
    const int32_t ret = GPR_S32(ctx, 2);
    const uint32_t pdst = dst & 0x01FFFFFFu;
    uint8_t b[8]{};
    if (dst != 0u && pdst + 8u <= PS2_RAM_SIZE)
    {
        std::memcpy(b, rdram + pdst, 8);
    }
    const bool hitBtn = (ret > 0 && (b[2] != 0xFFu || b[3] != 0xFFu) && s_btnCount.fetch_add(1u, std::memory_order_relaxed) < 10u);
    if (hitBtn || n == 0u || n == 1u || n == 10u || n == 60u || n == 120u || n == 240u || n == 360u)
    {
        std::cerr << "[diag:padread] n=" << n
                  << " port=" << port << " slot=" << slot << " ret=" << ret
                  << std::hex
                  << " d0=" << static_cast<uint32_t>(b[0])
                  << " d1=" << static_cast<uint32_t>(b[1])
                  << " d2=" << static_cast<uint32_t>(b[2])
                  << " d3=" << static_cast<uint32_t>(b[3])
                  << std::dec << std::endl;
    }
}

void wrap_sceMpegCreate_ltbia(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t ra = GPR_U32(ctx, 31);
    const uint32_t workSize = GPR_U32(ctx, 6);
    ctx->pc = ra;
    if (ra == 0x00297810u || workSize > 0x1768u)
    {
        // Second create in 0x297520 after probing the sequence header:
        // preserve the FFmpeg decoder state that already parsed the header.
        ps2_stubs::sceMpegCreatePreserveDecoder(rdram, ctx, runtime);
    }
    else
    {
        // Initial probe create in 0x297520: starts a fresh movie stream.
        ps2_stubs::notifyMpegCdStreamStart(runtime);
        ps2_stubs::sceMpegCreate(rdram, ctx, runtime);
    }
}

void wrap_sceMpegAddStrCallback_ltbia(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t origType = GPR_U32(ctx, 5);
    ctx->pc = GPR_U32(ctx, 31);
    // SLES_517.94 uses newer Sony SDK enum: 0=M2V, 1=IPU, 3=PCM, 4=ADPCM.
    // PS2Recomp MPEG.cpp uses: 0=M2V, 1=PCM, 2=ADPCM.
    if (origType == 1u)
    {
        SET_GPR_U32(ctx, 2, 0u);
        return;
    }
    if (origType == 3u)
    {
        SET_GPR_U32(ctx, 5, 1u);
    }
    else if (origType == 4u)
    {
        SET_GPR_U32(ctx, 5, 2u);
    }
    ps2_stubs::sceMpegAddStrCallback(rdram, ctx, runtime);
    SET_GPR_U32(ctx, 5, origType);
}

void wrap_sceMpegGetPicture_ltbia(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t mpegAddr = GPR_U32(ctx, 4);
    const uint32_t savedRa = GPR_U32(ctx, 31);

    // SLES_517.94 is single-threaded for PSS demuxing: normally libmpeg's
    // sceMpegCbNodata (0x2982d0) calls 0x298458(mp, 1) to read & demux more
    // PSS chunks. Use invokeCurrentSequence so any semaphore wait inside
    // 0x298458 yields cleanly, then resumes right back at 0x002A2958u.
    if (ps2_stubs::mpegNeedsMoreInput(mpegAddr))
    {
        const uint32_t mpPhys = mpegAddr & 0x01FFFFFFu;
        if (rdram != nullptr && mpPhys + 0xB0u <= PS2_RAM_SIZE)
        {
            uint32_t writePtr = 0u;
            std::memcpy(&writePtr, rdram + mpPhys + 0xA4u, sizeof(writePtr));
            std::memcpy(rdram + mpPhys + 0xA8u, &writePtr, sizeof(writePtr));
            std::memcpy(rdram + mpPhys + 0xACu, &writePtr, sizeof(writePtr));
        }

        // Re-enter wrap_sceMpegGetPicture_ltbia once 0x298458 returns.
        ctx->pc = 0x002A2958u;

        R5900Context demuxCtx = *ctx;
        SET_GPR_U32(&demuxCtx, 4, mpegAddr);
        SET_GPR_U32(&demuxCtx, 5, 1u);
        SET_GPR_U32(&demuxCtx, 29, 0u);
        SET_GPR_U32(&demuxCtx, 31, 0u);
        demuxCtx.pc = 0x00298458u;

        GuestInvocation inv{};
        inv.kind = GuestInvocationKind::RpcCallback;
        inv.context = demuxCtx;
        inv.onComplete = [runtime](const R5900Context &doneCtx, R5900Context &)
        {
            const R5900Context *donePtr = &doneCtx;
            if (GPR_S32(donePtr, 2) == 0)
            {
                ps2_stubs::notifyMpegCdStreamEof(runtime);
            }
        };
        std::vector<GuestInvocation> seq;
        seq.push_back(std::move(inv));
        runtime->eeScheduler().invokeCurrentSequence(std::move(seq));
    }

    ctx->pc = savedRa;
    ps2_stubs::sceMpegGetPicture(rdram, ctx, runtime);
}
} // namespace

void installOverrides(PS2Runtime &runtime)
{
    std::cout << "[sles_51794] Installing title overrides" << std::endl;

    // Reserve 0x01FC0000..PS2_RAM_SIZE so SetupThread's downward-growing main stack
    // (sp=0x01FF0000, size=0x10000 -> 0x01FE0000..0x01FF0000) does not overlap
    // EeScheduler's async callback/interrupt stacks (carved downward from top).
    runtime.excludeAsyncCallbackStackRange(0x01FC0000u, PS2_RAM_SIZE);

    runtime.replaceFunction(0x002BD620u, wrap_sub_002BD620_0x2bd620);
    runtime.replaceFunction(0x002BD438u, wrap_sub_002BD438_0x2bd438);
    runtime.replaceFunction(0x002BD510u, wrap_sub_002BD510_0x2bd510);
    runtime.replaceFunction(0x002BD8B0u, wrap_sub_002BD8B0_0x2bd8b0);
    runtime.replaceFunction(0x002B9590u, wrap_sub_002B9590_0x2b9590);
    runtime.replaceFunction(0x002BD730u, wrap_sub_002BD730_0x2bd730);
    runtime.replaceFunction(0x002B8CE0u, wrap_sub_002B8CE0_0x2b8ce0);
    runtime.replaceFunction(0x001B93E8u, wrap_sub_001B93E8_0x1b93e8);
    runtime.replaceFunction(0x001BFB88u, wrap_sub_001BFB88_0x1bfb88);
    runtime.replaceFunction(0x0020D740u, wrap_sub_0020D740_0x20d740);
    runtime.replaceFunction(0x0020D750u, wrap_sub_0020D750_0x20d750);
    runtime.replaceFunction(0x00100300u, wrap_sub_00100300_0x100300);
    runtime.replaceFunction(0x0020D1D0u, wrap_sub_0020D1D0_0x20d1d0);
    runtime.replaceFunction(0x00100EE0u, wrap_sub_00100EE0_0x100ee0);
    runtime.replaceFunction(0x0025B850u, wrap_sub_0025B850_0x25b850);
    runtime.replaceFunction(0x00259F58u, wrap_sub_00259F58_0x259f58);
    runtime.replaceFunction(0x001012E0u, wrap_sub_001012E0_0x1012e0);
    runtime.replaceFunction(0x00101D30u, wrap_sub_00101D30_0x101d30);
    runtime.replaceFunction(0x00101340u, wrap_sub_00101340_0x101340);
    runtime.replaceFunction(0x00101B20u, wrap_sub_00101B20_0x101b20);
    runtime.replaceFunction(0x00101BF0u, wrap_sub_00101BF0_0x101bf0);
    runtime.replaceFunction(0x00101D58u, wrap_sub_00101D58_0x101d58);
    runtime.replaceFunction(0x00101198u, wrap_sub_00101198_0x101198);
    runtime.replaceFunction(0x0020D3F8u, wrap_sub_0020D3F8_0x20d3f8);
    runtime.replaceFunction(0x0020D7B8u, wrap_sub_0020D7B8_0x20d7b8);
    runtime.replaceFunction(0x001BFBA8u, wrap_sub_001BFBA8_0x1bfba8);
    runtime.replaceFunction(0x00244698u, wrap_sub_00244698_0x244698);

    // Stripped ELF Sony PS2 SDK SIF/RPC/IOP functions -> HLE runtime stubs
    runtime.replaceFunction(0x002BA620u, wrapStubReturn<ps2_stubs::sceSifInitCmd>);
    runtime.replaceFunction(0x002BA8A0u, wrapStubReturn<ps2_stubs::sceSifExitCmd>);
    runtime.replaceFunction(0x002BA8D8u, wrapStubReturn<ps2_stubs::sceSifAddCmdHandler>);
    runtime.replaceFunction(0x002BAA68u, wrap_sceSifSendCmd_traced);
    runtime.replaceFunction(0x002BACC0u, wrap_sceSifInitRpc_traced);
    runtime.replaceFunction(0x002BAE60u, wrapStubReturn<ps2_stubs::sceSifExitRpc>);
    runtime.replaceFunction(0x002BB2A8u, wrap_sceSifBindRpc_traced);
    runtime.replaceFunction(0x002BB478u, wrap_sceSifCallRpc_traced);
    runtime.replaceFunction(0x002BB668u, wrapStubReturn<ps2_stubs::sceSifCheckStatRpc>);
    runtime.replaceFunction(0x002BB6A8u, wrapStubReturn<ps2_stubs::sceSifSetRpcQueue>);
    runtime.replaceFunction(0x002BB740u, wrapStubReturn<ps2_stubs::sceSifRegisterRpc>);
    runtime.replaceFunction(0x002BB818u, wrapStubReturn<ps2_stubs::sceSifGetNextRequest>);
    runtime.replaceFunction(0x002BB870u, wrapStubReturn<ps2_stubs::sceSifExecRequest>);
    runtime.replaceFunction(0x002BBA38u, wrapStubReturn<ps2_stubs::sceSifRpcLoop>);
    runtime.replaceFunction(0x002BC2D0u, wrapStubReturn<ps2_stubs::sceSifLoadFileReset>);
    runtime.replaceFunction(0x002BD108u, wrap_sceSifLoadModule_traced);
    runtime.replaceFunction(0x002BD150u, wrapStubReturn<ps2_stubs::sceSifResetIop>);
    runtime.replaceFunction(0x002BD290u, wrapStubReturn<ps2_stubs::sceSifSyncIop>);
    runtime.replaceFunction(0x002BD2C8u, wrap_sceSifRebootIop_traced);

    // Stripped ELF Sony PS2 SDK libcdvd functions -> HLE runtime stubs
    runtime.replaceFunction(0x002A96A0u, wrapStubReturn<ps2_stubs::sceCdInit>);
    runtime.replaceFunction(0x002A9C38u, wrapStubReturn<ps2_stubs::sceCdGetDiskType>);
    runtime.replaceFunction(0x002A9B68u, wrapStubReturn<ps2_stubs::sceCdMmode>);
    runtime.replaceFunction(0x002A9980u, wrapStubReturn<ps2_stubs::sceCdDiskReady>);

    // Stripped ELF Sony PS2 SDK DECI2 TTY write -> host log
    runtime.replaceFunction(0x002B9948u, wrap_sceTtyWrite);

    // Stripped ELF Sony PS2 SDK FILEIO (0x80000001) -> HLE runtime stubs
    runtime.replaceFunction(0x002BC038u, wrapStubReturn<ps2_stubs::sceFsInit>);
    runtime.replaceFunction(0x002BC308u, wrap_sceOpen_traced);
    runtime.replaceFunction(0x002BC590u, wrapStubReturn<ps2_stubs::sceClose>);
    runtime.replaceFunction(0x002BC710u, wrapStubReturn<ps2_stubs::sceWrite>);

    // Stripped ELF Sony PS2 SDK IOPHEAP (0x80000003) -> HLE runtime stubs
    runtime.replaceFunction(0x002BCA30u, wrapStubReturn<ps2_stubs::sceSifInitIopHeap>);
    runtime.replaceFunction(0x002BCAB8u, wrapStubReturn<ps2_stubs::sceSifAllocIopHeap>);
    runtime.replaceFunction(0x002BCB28u, wrapStubReturn<ps2_stubs::sceSifFreeIopHeap>);

    // Stripped ELF Sony PS2 SDK LIBSDR (0x80000701) -> let recompiled libsdr call SDRDRV.IRX
    // runtime.replaceFunction(0x002A9CD0u, wrapStubReturn<ps2_stubs::sceSdRemoteInit>);
    // runtime.replaceFunction(0x002A9D80u, wrapStubReturn<ps2_stubs::sceSdRemote>);

    // EE BIOS PollSema/iPollSema return -1 (not KE_SEMA_ZERO=-419) on empty semaphore
    runtime.replaceFunction(0x002B8AB0u, wrapPollSemaNeg1<ps2_syscalls::PollSema>);
    runtime.replaceFunction(0x002B8AC0u, wrapPollSemaNeg1<ps2_syscalls::iPollSema>);

    // Stripped ELF Sony PS2 SDK libmpeg -> FFmpeg-backed HLE runtime stubs
    runtime.replaceFunction(0x002A2690u, wrapStubReturn<ps2_stubs::sceMpegInit>);
    runtime.replaceFunction(0x002A2740u, wrap_sceMpegCreate_ltbia);
    runtime.replaceFunction(0x002A2A70u, wrapStubReturn<ps2_stubs::sceMpegAddCallback>);
    runtime.replaceFunction(0x002A1E28u, wrap_sceMpegAddStrCallback_ltbia);
    runtime.replaceFunction(0x002A1E08u, wrapStubReturn<ps2_stubs::sceMpegDemuxPss>);
    runtime.replaceFunction(0x002A29B0u, wrapStubReturn<ps2_stubs::sceMpegIsEnd>);
    runtime.replaceFunction(0x002A2958u, wrap_sceMpegGetPicture_ltbia);

    // Diagnostic wrappers for EE pad update & scePadRead
    runtime.replaceFunction(0x0029CEC8u, wrap_padUpdate_traced);
    runtime.replaceFunction(0x0029FA38u, wrap_scePadRead_traced);

    const uint8_t *rdram = runtime.memory().getRDRAM();
    uint32_t registeredCount = 0u;
    if (rdram != nullptr)
    {
        constexpr uint32_t kTableBase = 0x00100008u;
        constexpr uint32_t kTableScanEnd = 0x002ce750u;
        for (uint32_t addr = kTableBase; addr < kTableScanEnd; addr += 4u)
        {
            if (runtime.hasFunction(addr))
            {
                continue;
            }
            uint32_t w0 = 0u;
            uint32_t w1 = 0u;
            std::memcpy(&w0, rdram + addr, sizeof(w0));
            std::memcpy(&w1, rdram + addr + 4u, sizeof(w1));
            if (w0 == 0x03e00008u && w1 == 0x00000000u)
            {
                if (runtime.replaceFunction(addr, jr_ra_ret))
                {
                    ++registeredCount;
                }
            }
        }
    }
    std::cout << "[sles_51794] Registered " << registeredCount << " missing jr $ra; nop epilogues" << std::endl;
}
} // namespace sles_51794
