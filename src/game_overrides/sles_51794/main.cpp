#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#include "games_database.h"
#include "overrides.h"
#if defined(LTBIA_HAS_SDLGPU)
#include "gfx/backends/sdlgpu/sdlgpu_backend.h"
#endif
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "ps2_debug_panel.h"
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

namespace
{
    void setupTerminateLogger()
    {
        std::set_terminate([]()
                           {
                               std::cerr << "[terminate] unhandled exception" << std::endl;
                               const std::exception_ptr ep = std::current_exception();
                               if (ep)
                               {
                                   try
                                   {
                                       std::rethrow_exception(ep);
                                   }
                                   catch (const std::system_error &e)
                                   {
                                       std::cerr << "[terminate] std::system_error code=" << e.code().value()
                                                 << " category=" << e.code().category().name()
                                                 << " message=" << e.what() << std::endl;
                                   }
                                   catch (const std::exception &e)
                                   {
                                       std::cerr << "[terminate] std::exception: " << e.what() << std::endl;
                                   }
                                   catch (...)
                                   {
                                       std::cerr << "[terminate] non-std exception" << std::endl;
                                   }
                               }
                               std::abort(); });
    }

    std::string normalizeGameId(const std::string &folderName)
    {
        std::string result = folderName;
        size_t underscore = result.find('_');
        if (underscore != std::string::npos)
            result[underscore] = '-';
        size_t dot = result.find('.');
        if (dot != std::string::npos)
            result.erase(dot, 1);
        std::ranges::transform(result, result.begin(), [](unsigned char c)
                               { return static_cast<char>(std::toupper(c)); });
        return result;
    }

    struct CliOptions
    {
        std::filesystem::path elfPath;
        std::filesystem::path gameDataDir;
        std::filesystem::path inputImage;
        int timeoutSeconds = 0;
    };

    CliOptions parseCli(int argc, char *argv[])
    {
        CliOptions opts;
        for (int i = 1; i < argc; ++i)
        {
            std::string arg = argv[i] ? argv[i] : "";
            if (arg == "--game-data" && i + 1 < argc)
            {
                opts.gameDataDir = argv[++i];
            }
            else if (arg == "--input" && i + 1 < argc)
            {
                opts.inputImage = argv[++i];
            }
            else if (arg == "--elf" && i + 1 < argc)
            {
                opts.elfPath = argv[++i];
            }
            else if (arg == "--timeout" && i + 1 < argc)
            {
                opts.timeoutSeconds = std::max(0, std::atoi(argv[++i]));
            }
            else if (!arg.empty() && arg[0] != '-' && opts.elfPath.empty())
            {
                opts.elfPath = arg;
            }
        }

        if (opts.elfPath.empty())
        {
            opts.elfPath = std::filesystem::path("dumps") / "elf" / "SLES_517.94";
        }
        if (opts.gameDataDir.empty() && std::filesystem::exists("assets"))
        {
            opts.gameDataDir = std::filesystem::path("assets");
        }
        return opts;
    }
}

int main(int argc, char *argv[])
{
    setupTerminateLogger();

    try
    {
        const CliOptions opts = parseCli(argc, argv);
        const std::string filePathStr = opts.elfPath.string();
        const std::string elfName = opts.elfPath.filename().string();
        const std::string normalizedId = normalizeGameId(elfName);

        std::string windowTitle = "PS2-Recomp | ";
        if (const char *gameName = getGameName(normalizedId))
        {
            windowTitle += std::string(gameName) + " | " + elfName;
        }
        else
        {
            windowTitle += elfName;
        }

        PS2Runtime runtime;
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
        PS2DebugPanel debugPanel;
        runtime.setDebugUiCallbacks(
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->initialize();
            },
            [](PS2Runtime &rt, void *userData)
            {
                static_cast<PS2DebugPanel *>(userData)->draw(rt);
            },
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->shutdown();
            },
            &debugPanel);
#endif
        if (!runtime.initialize(windowTitle.c_str()))
        {
            std::cerr << "Failed to initialize PS2 runtime" << std::endl;
            return 1;
        }

#if defined(LTBIA_HAS_SDLGPU)
        {
            const char *gsEnv = std::getenv("LTBIA_GS");
            const bool wantSw = gsEnv && (std::strcmp(gsEnv, "sw") == 0 || std::strcmp(gsEnv, "cpu") == 0);
            if (!wantSw)
            {
                std::string gpuError;
                auto sdlGpu = dq8::gfx::createSdlGpuBackend(gpuError);
                if (sdlGpu)
                {
                    uint32_t scale = 1u;
                    if (const char *scaleEnv = std::getenv("LTBIA_GS_SCALE"); scaleEnv && *scaleEnv)
                    {
                        scale = std::clamp<uint32_t>(static_cast<uint32_t>(std::strtoul(scaleEnv, nullptr, 10)), 1u, 4u);
                    }
                    sdlGpu->setResolutionScale(scale);
                    std::cerr << "[main] GS backend: sdlgpu (" << sdlGpu->driverName()
                              << "), internal scale " << sdlGpu->resolutionScale() << "x" << std::endl;
                    runtime.gs().setRasterBackend(std::move(sdlGpu));
                }
                else
                {
                    std::cerr << "[main] SDL GPU backend unavailable (" << gpuError
                              << "); falling back to software rasterizer" << std::endl;
                }
            }
            else
            {
                std::cerr << "[main] GS backend: software (LTBIA_GS=" << gsEnv << ")" << std::endl;
            }
        }
#endif

        if (!runtime.loadELF(filePathStr))
        {
            std::cerr << "Failed to load ELF file: " << filePathStr << std::endl;
            return 1;
        }

        PS2Runtime::IoPaths ioPaths = PS2Runtime::getIoPaths();
        if (!opts.gameDataDir.empty())
        {
            const std::filesystem::path absData = std::filesystem::absolute(opts.gameDataDir).lexically_normal();
            ioPaths.cdRoot = absData;
            ioPaths.hostRoot = absData;
        }
        if (!opts.inputImage.empty())
        {
            std::string ext = opts.inputImage.extension().string();
            std::ranges::transform(ext, ext.begin(), [](unsigned char c)
                                   { return static_cast<char>(std::tolower(c)); });
            if (ext == ".chd" && !ioPaths.cdRoot.empty())
            {
                std::cerr << "[main] .chd input uses extracted cdRoot virtual ISO ("
                          << ioPaths.cdRoot.string() << ")" << std::endl;
            }
            else
            {
                ioPaths.cdImage = std::filesystem::absolute(opts.inputImage).lexically_normal();
            }
        }
        PS2Runtime::setIoPaths(ioPaths);

        sles_51794::installOverrides(runtime);

        std::atomic<bool> watcherStop{false};
        std::thread watcherThread([&]()
                                  {
            const auto startTime = std::chrono::steady_clock::now();
            int lastSec = -1;
            while (!watcherStop.load(std::memory_order_acquire))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                if (watcherStop.load(std::memory_order_acquire))
                {
                    break;
                }
                const auto elapsedSec = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now() - startTime)
                        .count());
                if (elapsedSec <= lastSec)
                {
                    continue;
                }
                lastSec = elapsedSec;

                const EeKernelSnapshot ee = runtime.eeScheduler().snapshot();
                PS2Memory &mem = runtime.memory();
                const GSRegisters &gs = mem.gs();
                const ps2x::iop::DebugSnapshot iop = runtime.iopDebugSnapshot();

                std::cerr << "[watch] t=" << elapsedSec << "s"
                          << " eeCycle=" << ee.eeCycle
                          << " running=" << ee.runningThreadId
                          << " dma=" << mem.dmaStartCount()
                          << " gif=" << mem.gifCopyCount()
                          << " gsw=" << mem.gsWriteCount()
                          << " vif=" << mem.vifWriteCount()
                          << std::hex
                          << " dispfb1=0x" << gs.dispfb1
                          << " display1=0x" << gs.display1
                          << std::dec
                          << " iopMods=" << iop.emulatorLoadedModules
                          << " iopSvcs=" << iop.services.size()
                          << std::endl;
                for (const EeThreadSnapshot &thr : ee.threads)
                {
                    std::cerr << "[watch:thr] id=" << thr.id
                              << std::hex
                              << " pc=0x" << thr.pc
                              << " ra=0x" << thr.ra
                              << " sp=0x" << thr.sp
                              << " entry=0x" << thr.entry
                              << std::dec
                              << " status=" << static_cast<int>(thr.status)
                              << " wait=" << static_cast<int>(thr.waitReason)
                              << " waitId=" << thr.waitId
                              << std::endl;

                    const uint8_t *rdram = mem.getRDRAM();
                    if (rdram != nullptr && thr.sp >= 0x00100000u && thr.sp + 0x400u <= PS2_RAM_SIZE && (thr.sp & 3u) == 0u)
                    {
                        std::cerr << "[watch:bt] id=" << thr.id << std::hex;
                        int printed = 0;
                        for (uint32_t off = 0u; off < 0x400u && printed < 24; off += 4u)
                        {
                            uint32_t val = 0u;
                            std::memcpy(&val, rdram + thr.sp + off, sizeof(val));
                            if (val >= 0x00100008u && val < 0x002f5458u && (val & 3u) == 0u)
                            {
                                std::cerr << " +0x" << off << ":0x" << val;
                                ++printed;
                            }
                        }
                        std::cerr << std::dec << std::endl;
                    }
                }

                auto logVerifyGs = [&](int secTag)
                {
                    const uint8_t *vram = mem.getGSVRAM();
                    if (vram == nullptr)
                        return;
                    constexpr uint32_t kVramSize = 4u * 1024u * 1024u;
                    const uint32_t dispFbp = static_cast<uint32_t>(gs.dispfb1 & 0x1FFu);
                    const uint32_t fbw = static_cast<uint32_t>((gs.dispfb1 >> 9) & 0x3Fu);
                    const uint32_t psm = static_cast<uint32_t>((gs.dispfb1 >> 15) & 0x1Fu);
                    auto countNonZeroRgb = [&](uint32_t fbp) -> uint32_t
                    {
                        const uint32_t base = fbp * 8192u;
                        if (base >= kVramSize)
                            return 0u;
                        const uint32_t maxPixels = (kVramSize - base) / 4u;
                        const uint32_t scanPixels = std::min<uint32_t>(640u * 448u, maxPixels);
                        uint32_t count = 0u;
                        for (uint32_t p = 0u; p < scanPixels; ++p)
                        {
                            uint32_t px = 0u;
                            std::memcpy(&px, vram + base + p * 4u, sizeof(px));
                            if ((px & 0x00FFFFFFu) != 0u)
                                ++count;
                        }
                        return count;
                    };
                    uint32_t vramNonZero = 0u;
                    for (uint32_t off = 0u; off < kVramSize; off += 4u)
                    {
                        uint32_t px = 0u;
                        std::memcpy(&px, vram + off, sizeof(px));
                        if ((px & 0x00FFFFFFu) != 0u)
                            ++vramNonZero;
                    }
                    std::cerr << "[verify:gs] t=" << secTag << "s"
                              << " dispFbp=" << dispFbp
                              << " fbw=" << fbw
                              << " psm=0x" << std::hex << psm << std::dec
                              << " dispNonZero=" << countNonZeroRgb(dispFbp)
                              << " fbp0NonZero=" << countNonZeroRgb(0u)
                              << " vramNonZero=" << vramNonZero
                              << std::endl;
                };

                static const bool s_diagBl1 = std::getenv("PS2X_DIAG_BL1") != nullptr;
                if (s_diagBl1 && (elapsedSec == 3 || elapsedSec == 6 || elapsedSec == 9 || elapsedSec == 11 || elapsedSec == 12 || elapsedSec == 14))
                {
                    logVerifyGs(elapsedSec);
                }

                if (opts.timeoutSeconds > 0 && elapsedSec >= opts.timeoutSeconds)
                {
                    logVerifyGs(elapsedSec);
                    std::cerr << "[watch] timeout (" << opts.timeoutSeconds << "s) reached, stopping" << std::endl;
                    runtime.requestStop();
                    break;
                }
            } });

        runtime.run();
        watcherStop.store(true, std::memory_order_release);
        if (watcherThread.joinable())
        {
            watcherThread.join();
        }

        std::cout.flush();
        std::cerr.flush();
        std::_Exit(0);
    }
    catch (const std::exception &e)
    {
        std::cerr << "[main] fatal exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[main] fatal exception: unknown" << std::endl;
    }

    std::cout.flush();
    std::cerr.flush();
    std::_Exit(1);
}
