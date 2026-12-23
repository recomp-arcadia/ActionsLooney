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
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern std::atomic<uint64_t> g_perfEeActiveNanos;
extern std::atomic<uint64_t> g_perfVu1Nanos;
extern std::atomic<uint64_t> g_perfIopNanos;
extern std::atomic<uint64_t> g_perfGsUploadNanos;
extern std::atomic<uint64_t> g_perfGsRasterNanos;
extern std::atomic<uint64_t> g_perfGsReadbackNanos;
extern std::atomic<uint64_t> g_perfGsPresentNanos;
extern std::atomic<uint64_t> g_perfHostFrames;
extern std::atomic<uint64_t> g_perfHostFrameNanos;
extern std::atomic<bool> g_gsCustomBackendInstalled;
extern std::string g_gsActiveBackendName;
extern std::string g_gsFallbackReason;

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

    class AsyncGsBackend final : public GSRasterBackend
    {
    public:
        explicit AsyncGsBackend(std::unique_ptr<GSRasterBackend> inner)
            : m_inner(std::move(inner))
        {
            m_worker = std::thread([this]() { workerLoop(); });
        }

        ~AsyncGsBackend() override
        {
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                m_stop = true;
            }
            m_workCv.notify_all();
            if (m_worker.joinable())
                m_worker.join();
        }

        void Initialize(uint8_t *vram, uint32_t vramSize) override
        {
            drain();
            std::lock_guard<std::mutex> execLock(m_execMutex);
            m_inner->Initialize(vram, vramSize);
        }

        void Reset() override
        {
            drain();
            std::lock_guard<std::mutex> execLock(m_execMutex);
            m_inner->Reset();
        }

        void Submit(const GSPrimitiveBatch &batch) override
        {
            Command cmd{};
            cmd.kind = Command::Kind::Submit;
            cmd.batch = batch;
            enqueue(std::move(cmd));
        }

        void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override
        {
            Command cmd{};
            cmd.kind = Command::Kind::LoadClut;
            cmd.tex0 = tex0;
            cmd.texclut = texclut;
            enqueue(std::move(cmd));
        }

        void BeginTransfer(const GSTransferCommand &command) override
        {
            Command cmd{};
            cmd.kind = Command::Kind::BeginTransfer;
            cmd.transfer = command;
            enqueue(std::move(cmd));
        }

        void UploadImage(const uint8_t *data, uint32_t sizeBytes) override
        {
            if (!data || sizeBytes == 0u)
                return;
            Command cmd{};
            cmd.kind = Command::Kind::UploadImage;
            cmd.bytes.assign(data, data + sizeBytes);
            enqueue(std::move(cmd));
        }

        void Flush() override
        {
            Command cmd{};
            cmd.kind = Command::Kind::Flush;
            enqueue(std::move(cmd));
        }

        void TextureFlush() override
        {
            Command cmd{};
            cmd.kind = Command::Kind::TextureFlush;
            enqueue(std::move(cmd));
        }

        void Sync(GSSyncReason reason) override
        {
            if (reason == GSSyncReason::Presentation)
                return;
            drain();
            std::lock_guard<std::mutex> execLock(m_execMutex);
            m_inner->Sync(reason);
        }

        PresentationFrame Present(const GSPresentationRequest &request) override
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            m_presentRequest = request;
            m_presentPending = true;
            m_presentDone = false;
            m_workCv.notify_one();
            m_presentCv.wait(lock, [this]() { return m_presentDone || m_stop; });
            return std::move(m_presentResult);
        }

        bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override
        {
            drain();
            std::lock_guard<std::mutex> execLock(m_execMutex);
            return m_inner->ClearFramebuffer(context, rgba);
        }

        uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override
        {
            drain();
            std::lock_guard<std::mutex> execLock(m_execMutex);
            return m_inner->ConsumeLocalToHostBytes(dst, maxBytes);
        }

        uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
        {
            const_cast<AsyncGsBackend *>(this)->drain();
            std::lock_guard<std::mutex> execLock(m_execMutex);
            return m_inner->ReadVram(psm, base, bw, x, y);
        }

        void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
        {
            drain();
            std::lock_guard<std::mutex> execLock(m_execMutex);
            m_inner->WriteVram(psm, base, bw, x, y, value);
        }

        void SnapshotVram(std::vector<uint8_t> &out) const override
        {
            const_cast<AsyncGsBackend *>(this)->drain();
            std::lock_guard<std::mutex> execLock(m_execMutex);
            m_inner->SnapshotVram(out);
        }

        GSTransferSnapshot GetTransferSnapshot() const override
        {
            const_cast<AsyncGsBackend *>(this)->drain();
            std::lock_guard<std::mutex> execLock(m_execMutex);
            return m_inner->GetTransferSnapshot();
        }

    private:
        struct Command
        {
            enum class Kind : uint8_t
            {
                Submit,
                LoadClut,
                BeginTransfer,
                UploadImage,
                Flush,
                TextureFlush,
            } kind = Kind::Flush;
            GSPrimitiveBatch batch{};
            GSTex0Reg tex0{};
            GSTexClutReg texclut{};
            GSTransferCommand transfer{};
            std::vector<uint8_t> bytes;
        };

        static constexpr size_t kMaxQueuedCommands = 32768u;

        void enqueue(Command &&cmd)
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            if (m_queue.size() >= kMaxQueuedCommands)
            {
                m_spaceCv.wait(lock, [this]() { return m_queue.size() < kMaxQueuedCommands / 2u || m_stop; });
            }
            if (m_stop)
                return;
            m_queue.push_back(std::move(cmd));
            if (m_queue.size() == 1u)
                m_workCv.notify_one();
        }

        void drain()
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            m_workCv.notify_one();
            m_drainCv.wait(lock, [this]() { return (m_queue.empty() && !m_busy) || m_stop; });
        }

        void workerLoop()
        {
            std::vector<Command> local;
            local.reserve(256u);
            while (true)
            {
                bool doPresent = false;
                GSPresentationRequest presentReq{};
                {
                    std::unique_lock<std::mutex> lock(m_queueMutex);
                    m_workCv.wait(lock, [this]() { return m_stop || !m_queue.empty() || m_presentPending; });
                    if (m_stop && m_queue.empty() && !m_presentPending)
                        break;
                    m_busy = true;
                    const size_t take = std::min<size_t>(m_queue.size(), 512u);
                    for (size_t i = 0; i < take; ++i)
                    {
                        local.push_back(std::move(m_queue.front()));
                        m_queue.pop_front();
                    }
                    if (m_queue.empty() && m_presentPending)
                    {
                        doPresent = true;
                        presentReq = m_presentRequest;
                        m_presentPending = false;
                    }
                    if (m_queue.size() < kMaxQueuedCommands / 2u)
                        m_spaceCv.notify_all();
                }

                {
                    std::lock_guard<std::mutex> execLock(m_execMutex);
                    for (const auto &cmd : local)
                    {
                        switch (cmd.kind)
                        {
                        case Command::Kind::Submit:
                            m_inner->Submit(cmd.batch);
                            break;
                        case Command::Kind::LoadClut:
                            m_inner->LoadClut(cmd.tex0, cmd.texclut);
                            break;
                        case Command::Kind::BeginTransfer:
                            m_inner->BeginTransfer(cmd.transfer);
                            break;
                        case Command::Kind::UploadImage:
                            m_inner->UploadImage(cmd.bytes.data(), static_cast<uint32_t>(cmd.bytes.size()));
                            break;
                        case Command::Kind::Flush:
                            m_inner->Flush();
                            break;
                        case Command::Kind::TextureFlush:
                            m_inner->TextureFlush();
                            break;
                        }
                    }
                    local.clear();

                    if (doPresent)
                    {
                        m_inner->Flush();
                        m_inner->Sync(GSSyncReason::Presentation);
                        PresentationFrame frame = m_inner->Present(presentReq);
                        std::lock_guard<std::mutex> lock(m_queueMutex);
                        m_presentResult = std::move(frame);
                        m_presentDone = true;
                        m_presentCv.notify_all();
                    }
                }

                {
                    std::lock_guard<std::mutex> lock(m_queueMutex);
                    m_busy = false;
                    if (m_queue.empty() && !m_presentPending)
                        m_drainCv.notify_all();
                }
            }
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                m_presentDone = true;
                m_presentCv.notify_all();
                m_drainCv.notify_all();
            }
        }

        std::unique_ptr<GSRasterBackend> m_inner;
        mutable std::mutex m_execMutex;
        std::mutex m_queueMutex;
        std::condition_variable m_workCv;
        std::condition_variable m_spaceCv;
        std::condition_variable m_drainCv;
        std::condition_variable m_presentCv;
        std::deque<Command> m_queue;
        GSPresentationRequest m_presentRequest{};
        PresentationFrame m_presentResult{};
        bool m_presentPending = false;
        bool m_presentDone = false;
        bool m_busy = false;
        bool m_stop = false;
        std::thread m_worker;
    };

    struct CliOptions
    {
        std::filesystem::path elfPath;
        std::filesystem::path gameDataDir;
        std::filesystem::path inputImage;
        int timeoutSeconds = 0;
        std::string gsBackend;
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
            else if (arg == "--gs" && i + 1 < argc)
            {
                opts.gsBackend = argv[++i];
            }
            else if (arg.rfind("--gs=", 0) == 0)
            {
                opts.gsBackend = arg.substr(5);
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
            std::string gsChoice = !opts.gsBackend.empty() ? opts.gsBackend : (gsEnv ? std::string(gsEnv) : std::string());
            const bool wantSw = (gsChoice == "sw" || gsChoice == "cpu");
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
                    const char *asyncGpuEnv = std::getenv("LTBIA_GS_ASYNC");
                    const bool useAsyncGpu = !asyncGpuEnv || asyncGpuEnv[0] != '0';
                    g_gsActiveBackendName = "sdlgpu (" + sdlGpu->driverName() + ", scale=" +
                                            std::to_string(sdlGpu->resolutionScale()) + "x" +
                                            (useAsyncGpu ? ", async" : ", sync") + ")";
                    g_gsFallbackReason = "none";
                    g_gsCustomBackendInstalled.store(true, std::memory_order_release);
                    std::cerr << "[main] GS backend: " << g_gsActiveBackendName << std::endl;
                    if (useAsyncGpu)
                        runtime.gs().setRasterBackend(std::make_unique<AsyncGsBackend>(std::move(sdlGpu)));
                    else
                        runtime.gs().setRasterBackend(std::move(sdlGpu));
                }
                else
                {
                    g_gsActiveBackendName = "gs_cpu_backend";
                    g_gsFallbackReason = gpuError.empty() ? "createSdlGpuBackend failed (unknown error)" : gpuError;
                    g_gsCustomBackendInstalled.store(false, std::memory_order_release);
                    std::cerr << "[main] WARNING: SDL GPU backend unavailable (" << g_gsFallbackReason
                              << "); FALLING BACK to gs_cpu_backend" << std::endl;
                }
            }
            else
            {
                g_gsActiveBackendName = "gs_cpu_backend";
                g_gsFallbackReason = "explicit_flag(" + gsChoice + ")";
                g_gsCustomBackendInstalled.store(false, std::memory_order_release);
                std::cerr << "[main] GS backend: gs_cpu_backend (explicit fallback: " << gsChoice << ")" << std::endl;
            }
        }
#else
        g_gsActiveBackendName = "gs_cpu_backend";
        g_gsFallbackReason = "compiled_without_LTBIA_HAS_SDLGPU";
        g_gsCustomBackendInstalled.store(false, std::memory_order_release);
        std::cerr << "[main] WARNING: compiled without LTBIA_HAS_SDLGPU; using gs_cpu_backend" << std::endl;
#endif

        std::filesystem::create_directories("logs");
        std::ofstream perfLog("logs/perf.log", std::ios::out | std::ios::trunc);
        if (perfLog)
        {
            perfLog << "[gs-status] active=" << g_gsActiveBackendName
                    << " fallback=" << g_gsFallbackReason << std::endl;
            perfLog.flush();
        }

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
            auto lastPerfTime = startTime;
            uint64_t prevVsync = runtime.eeScheduler().currentVSyncTick();
            uint64_t prevHostFrames = g_perfHostFrames.load(std::memory_order_relaxed);
            uint64_t prevHostFrameNs = g_perfHostFrameNanos.load(std::memory_order_relaxed);
            uint64_t prevEeNs = g_perfEeActiveNanos.load(std::memory_order_relaxed);
            uint64_t prevVu1Ns = g_perfVu1Nanos.load(std::memory_order_relaxed);
            uint64_t prevIopNs = g_perfIopNanos.load(std::memory_order_relaxed);
            uint64_t prevGsUpNs = g_perfGsUploadNanos.load(std::memory_order_relaxed);
            uint64_t prevGsRastNs = g_perfGsRasterNanos.load(std::memory_order_relaxed);
            uint64_t prevGsRbNs = g_perfGsReadbackNanos.load(std::memory_order_relaxed);
            uint64_t prevGsPresNs = g_perfGsPresentNanos.load(std::memory_order_relaxed);
            int lastSec = -1;
            while (!watcherStop.load(std::memory_order_acquire))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                if (watcherStop.load(std::memory_order_acquire))
                {
                    break;
                }
                const auto now = std::chrono::steady_clock::now();
                const auto elapsedSec = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::seconds>(now - startTime).count());
                if (elapsedSec <= lastSec)
                {
                    continue;
                }
                lastSec = elapsedSec;
                const double dtSec = std::max(0.001, std::chrono::duration<double>(now - lastPerfTime).count());
                const double dtNs = dtSec * 1e9;
                lastPerfTime = now;

                const uint64_t curVsync = runtime.eeScheduler().currentVSyncTick();
                const uint64_t curHostFrames = g_perfHostFrames.load(std::memory_order_relaxed);
                const uint64_t curHostFrameNs = g_perfHostFrameNanos.load(std::memory_order_relaxed);
                const uint64_t curEeNs = g_perfEeActiveNanos.load(std::memory_order_relaxed);
                const uint64_t curVu1Ns = g_perfVu1Nanos.load(std::memory_order_relaxed);
                const uint64_t curIopNs = g_perfIopNanos.load(std::memory_order_relaxed);
                const uint64_t curGsUpNs = g_perfGsUploadNanos.load(std::memory_order_relaxed);
                const uint64_t curGsRastNs = g_perfGsRasterNanos.load(std::memory_order_relaxed);
                const uint64_t curGsRbNs = g_perfGsReadbackNanos.load(std::memory_order_relaxed);
                const uint64_t curGsPresNs = g_perfGsPresentNanos.load(std::memory_order_relaxed);

                const double guestVps = static_cast<double>(curVsync - prevVsync) / dtSec;
                const uint64_t dFrames = curHostFrames - prevHostFrames;
                const double frameMs = dFrames > 0u
                                           ? (static_cast<double>(curHostFrameNs - prevHostFrameNs) / 1e6) / static_cast<double>(dFrames)
                                           : (dtSec * 1000.0);
                const double eePct = 100.0 * static_cast<double>(curEeNs - prevEeNs) / dtNs;
                const double vu1Pct = 100.0 * static_cast<double>(curVu1Ns - prevVu1Ns) / dtNs;
                const double iopPct = 100.0 * static_cast<double>(curIopNs - prevIopNs) / dtNs;
                const double gsUpPct = 100.0 * static_cast<double>(curGsUpNs - prevGsUpNs) / dtNs;
                const double gsRastPct = 100.0 * static_cast<double>(curGsRastNs - prevGsRastNs) / dtNs;
                const double gsRbPct = 100.0 * static_cast<double>(curGsRbNs - prevGsRbNs) / dtNs;
                const double gsPresPct = 100.0 * static_cast<double>(curGsPresNs - prevGsPresNs) / dtNs;
                const double gsTotPct = gsUpPct + gsRastPct + gsRbPct + gsPresPct;

                prevVsync = curVsync;
                prevHostFrames = curHostFrames;
                prevHostFrameNs = curHostFrameNs;
                prevEeNs = curEeNs;
                prevVu1Ns = curVu1Ns;
                prevIopNs = curIopNs;
                prevGsUpNs = curGsUpNs;
                prevGsRastNs = curGsRastNs;
                prevGsRbNs = curGsRbNs;
                prevGsPresNs = curGsPresNs;

                if (perfLog)
                {
                    perfLog << std::fixed << std::setprecision(1)
                            << "[perf] t=" << elapsedSec << "s"
                            << " guest_vps=" << guestVps
                            << " frametime_ms=" << frameMs
                            << " ee=" << eePct << "%"
                            << " vu1=" << vu1Pct << "%"
                            << " gs=" << gsTotPct << "%(upload=" << gsUpPct
                            << "% raster=" << gsRastPct
                            << "% readback=" << gsRbPct
                            << "% present=" << gsPresPct << "%)"
                            << " iop=" << iopPct << "%"
                            << std::endl;
                    perfLog.flush();
                }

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
