#include "iop_rpc.h"

#include "../core/iop_cpu.h"
#include "../core/iop_kernel.h"
#include "../core/iop_memory.h"
#include "ps2x/iop/iop_host.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

namespace ps2x::iop::detail
{
    IopRpcBridge::IopRpcBridge(IopHost &host, IopMemory &memory, IopKernel &kernel) noexcept
        : m_host(host), m_memory(memory), m_kernel(kernel)
    {
    }

    void IopRpcBridge::reset()
    {
        m_servers.clear();
        m_boundEeClients.clear();
        m_nextDmaId = 1u;
        m_sifInitialized = false;
    }

    bool IopRpcBridge::dispatchSifManImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        switch (ordinal)
        {
        case 4: // sceSifDma2Init
        case 5: // sceSifInit
            m_sifInitialized = true;
            setV0(0u);
            return true;
        case 7: // sceSifSetDma
        {
            static const bool s_diagBl1 = std::getenv("PS2X_DIAG_BL1") != nullptr;
            static std::atomic<uint32_t> s_iopDmaLogs{0u};
            auto logIopDma = [&](uint32_t src, uint32_t dst, uint32_t sz, const char *status, const uint8_t *buf)
            {
                if (!s_diagBl1)
                    return;
                const uint32_t n = s_iopDmaLogs.fetch_add(1u, std::memory_order_relaxed);
                uint32_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
                if (buf && sz >= 16u)
                {
                    std::memcpy(&w0, buf + 0, 4);
                    std::memcpy(&w1, buf + 4, 4);
                    std::memcpy(&w2, buf + 8, 4);
                    std::memcpy(&w3, buf + 12, 4);
                }
                const bool isPadBtn = (sz == 128u && buf && w0 != 0u && ((w0 >> 16u) != 0xFFFFu));
                if (isPadBtn)
                {
                    static std::atomic<uint32_t> s_padBtnLogs{0u};
                    if (s_padBtnLogs.fetch_add(1u, std::memory_order_relaxed) < 10u)
                    {
                        uint32_t frame = 0u;
                        std::memcpy(&frame, buf + 0x58, 4);
                        std::fprintf(stderr,
                                     "[diag:iop_dma:btn] n=%u dst=0x%x w0=0x%08x w1=0x%08x frame=%u st=%u/%u\n",
                                     n, dst, w0, w1, frame, buf[0x70], buf[0x71]);
                    }
                }
                if (sz == 128u && buf && (n % 60u == 0u))
                {
                    static std::atomic<uint32_t> s_padPeriodicLogs{0u};
                    if (s_padPeriodicLogs.fetch_add(1u, std::memory_order_relaxed) < 6u)
                    {
                        uint32_t frame = 0u;
                        std::memcpy(&frame, buf + 0x58, 4);
                        std::fprintf(stderr,
                                     "[diag:iop_dma:pad] n=%u dst=0x%x w0=0x%08x w1=0x%08x frame=%u st=%u/%u\n",
                                     n, dst, w0, w1, frame, buf[0x70], buf[0x71]);
                    }
                }
                if (n < 15u)
                {
                    if (buf && sz >= 16u)
                    {
                        std::fprintf(stderr,
                                     "[diag:iop_dma] n=%u src=0x%x dst=0x%x size=%u status=%s w0=0x%08x w1=0x%08x w2=0x%08x w3=0x%08x\n",
                                     n, src, dst, sz, status, w0, w1, w2, w3);
                    }
                    else
                    {
                        std::fprintf(stderr,
                                     "[diag:iop_dma] n=%u src=0x%x dst=0x%x size=%u status=%s\n",
                                     n, src, dst, sz, status);
                    }
                }
            };
            constexpr uint32_t kDescriptorSize = 16u;
            constexpr uint32_t kMaxDescriptors = 32u;
            const uint32_t descriptorAddress = cpu.gpr[4];
            const uint32_t descriptorCount = cpu.gpr[5];
            if (descriptorAddress == 0u || descriptorCount == 0u || descriptorCount > kMaxDescriptors)
            {
                logIopDma(descriptorAddress, 0u, descriptorCount, "bad_desc", nullptr);
                setV0(0u);
                return true;
            }

            struct PendingTransfer
            {
                uint32_t source = 0u;
                uint32_t destination = 0u;
                uint32_t size = 0u;
            };

            std::array<uint32_t, kMaxDescriptors * 4u> descriptorWords{};
            const size_t descriptorBytes = static_cast<size_t>(descriptorCount) * kDescriptorSize;
            if (!m_memory.readRam(descriptorAddress, descriptorWords.data(), descriptorBytes))
            {
                logIopDma(descriptorAddress, 0u, static_cast<uint32_t>(descriptorBytes), "bad_desc_read", nullptr);
                setV0(0u);
                return true;
            }

            std::array<PendingTransfer, kMaxDescriptors> pending{};
            uint32_t pendingCount = 0u;
            uint32_t largestTransfer = 0u;
            for (uint32_t i = 0u; i < descriptorCount; ++i)
            {
                const uint32_t source = descriptorWords[i * 4u + 0u];
                const uint32_t destination = descriptorWords[i * 4u + 1u];
                const int32_t signedSize = static_cast<int32_t>(descriptorWords[i * 4u + 2u]);
                if (signedSize <= 0)
                    continue;

                const uint32_t size = static_cast<uint32_t>(signedSize);
                if (!m_memory.ownsRamRange(source, size))
                {
                    logIopDma(source, destination, size, "unowned_ram", nullptr);
                    setV0(0u);
                    return true;
                }
                pending[pendingCount++] = {source, destination, size};
                largestTransfer = std::max(largestTransfer, size);
            }

            // IOP-side sceSifSetDma sends IOP RAM to the EE. Validate all EE
            // destinations before committing any write so a bad chain cannot
            // partially update guest memory, but maybe we could skip this check if we trust the EE-side SIF driver to validate the chain ?!
            // TODO check later
            std::vector<uint8_t> scratch(largestTransfer);
            for (uint32_t i = 0u; i < pendingCount; ++i)
            {
                const PendingTransfer &transfer = pending[i];
                if (!m_host.readGuest(transfer.destination, scratch.data(), transfer.size))
                {
                    logIopDma(transfer.source, transfer.destination, transfer.size, "bad_read_guest", nullptr);
                    setV0(0u);
                    return true;
                }
            }

            for (uint32_t i = 0u; i < pendingCount; ++i)
            {
                const PendingTransfer &transfer = pending[i];
                if (!m_memory.readRam(transfer.source, scratch.data(), transfer.size) || !m_host.writeGuest(transfer.destination, scratch.data(), transfer.size))
                {
                    logIopDma(transfer.source, transfer.destination, transfer.size, "bad_write_guest", nullptr);
                    setV0(0u);
                    return true;
                }
                logIopDma(transfer.source, transfer.destination, transfer.size, "ok", scratch.data());
            }

            const uint32_t dmaId = m_nextDmaId++;
            if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
            {
                m_nextDmaId = 1u;
            }
            setV0(dmaId);
            return true;
        }
        case 8: // sceSifDmaStat
            setV0(0xFFFFFFFFu);
            return true;
        case 29: // sceSifCheckInit
            setV0(m_sifInitialized ? 1u : 0u);
            return true;
        default:
            setV0(0u);
            return true;
        }
    }

    bool IopRpcBridge::dispatchSifCmdImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        switch (ordinal)
        {
        case 4: // InitCmd
        case 5:
        case 6:
        case 7:
        case 8:
        case 9:
        case 10:
        case 11:
        case 14: // InitRpc
            m_sifInitialized = true;
            setV0(0);
            return true;
        case 15: // sceSifBindRpc(cd, sid, mode)
        {
            const uint32_t clientData = cpu.gpr[4];
            const uint32_t sid = cpu.gpr[5];
            const uint32_t serverPtr = m_host.findEeRpcServer(sid);
            if (clientData != 0u && m_memory.ownsRamRange(clientData, 0x28u))
            {
                m_memory.write32(clientData + 0x0Cu, 0u);
                m_memory.write32(clientData + 0x24u, serverPtr);
            }
            if (serverPtr != 0u)
            {
                m_boundEeClients[clientData] = sid;
            }
            setV0(0);
            return true;
        }
        case 16: // sceSifCallRpc(cd, fno, mode, send, ssize, recv, rsize, end_func, end_param)
        {
            const uint32_t clientData = cpu.gpr[4];
            const uint32_t fno = cpu.gpr[5];
            const uint32_t mode = cpu.gpr[6];
            const uint32_t sendAddr = cpu.gpr[7];
            const uint32_t sp = cpu.gpr[29];
            const uint32_t sendSize = m_memory.read32(sp + 16u);
            const uint32_t recvAddr = m_memory.read32(sp + 20u);
            const uint32_t recvSize = m_memory.read32(sp + 24u);

            const auto bound = m_boundEeClients.find(clientData);
            if (bound == m_boundEeClients.end())
            {
                setV0(static_cast<uint32_t>(-1));
                return true;
            }

            std::vector<uint8_t> sendBuf;
            if (sendAddr != 0u && sendSize > 0u)
            {
                if (!m_memory.ownsRamRange(sendAddr, sendSize))
                {
                    setV0(static_cast<uint32_t>(-1));
                    return true;
                }
                sendBuf.resize(sendSize);
                if (!m_memory.readRam(sendAddr, sendBuf.data(), sendSize))
                {
                    setV0(static_cast<uint32_t>(-1));
                    return true;
                }
            }

            const int32_t wakeTid = ((mode & 1u) == 0u && m_kernel.inThread())
                                        ? static_cast<int32_t>(m_kernel.currentThreadId())
                                        : -1;
            if (!m_host.callEeRpc(bound->second,
                                  fno,
                                  sendBuf.empty() ? nullptr : sendBuf.data(),
                                  sendSize,
                                  recvAddr,
                                  recvSize,
                                  wakeTid))
            {
                setV0(static_cast<uint32_t>(-1));
                return true;
            }

            if (wakeTid > 0)
            {
                m_kernel.sleepCurrent(cpu);
            }
            setV0(0);
            return true;
        }
        case 12: // sceSifSendCmd
        case 13: // isceSifSendCmd
        {
            constexpr uint32_t kHeaderSize = 16u;
            constexpr uint32_t kMaxPacketSize = 112u;
            const uint32_t commandId = cpu.gpr[4];
            const uint32_t packetAddress = cpu.gpr[5];
            const uint32_t packetSize = cpu.gpr[6];
            const uint32_t extraSource = cpu.gpr[7];
            const uint32_t stackPointer = cpu.gpr[29];
            const uint32_t extraDestination = m_memory.read32(stackPointer + 16u);
            const int32_t signedExtraSize = static_cast<int32_t>(m_memory.read32(stackPointer + 20u));

            if (packetAddress == 0u || packetSize < kHeaderSize || packetSize > kMaxPacketSize ||
                !m_memory.ownsRamRange(packetAddress, packetSize))
            {
                setV0(0u);
                return true;
            }

            std::array<uint8_t, kMaxPacketSize> packet{};
            if (!m_memory.readRam(packetAddress, packet.data(), packetSize))
            {
                setV0(0u);
                return true;
            }

            uint32_t extraSize = 0u;
            if (signedExtraSize > 0)
            {
                extraSize = static_cast<uint32_t>(signedExtraSize);
                if (extraSource == 0u || extraDestination == 0u ||
                    !m_memory.ownsRamRange(extraSource, extraSize) ||
                    !m_host.writeGuest(extraDestination, m_memory.ram().data() + IopMemory::physicalAddress(extraSource), extraSize))
                {
                    setV0(0u);
                    return true;
                }
            }

            const uint32_t sizeWord = packetSize | (extraSize << 8u);
            std::memcpy(packet.data() + 0u, &sizeWord, sizeof(sizeWord));
            std::memcpy(packet.data() + 4u, &extraDestination, sizeof(extraDestination));
            std::memcpy(packet.data() + 8u, &commandId, sizeof(commandId));

            if (!m_host.sendSifCommand(commandId, packet.data(), packetSize))
            {
                // A command without an EE handler is still a completed DMA on  real hardware. Only malformed packets fail above.
            }

            const uint32_t dmaId = m_nextDmaId++;
            if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
                m_nextDmaId = 1u;
            setV0(dmaId);
            return true;
        }
        case 17: // sceSifRegisterRpc
        {
            RpcServer server;
            server.serverData = cpu.gpr[4];
            server.sid = cpu.gpr[5];
            server.function = cpu.gpr[6];
            server.gp = cpu.gpr[28];
            server.buffer = cpu.gpr[7];
            const uint32_t stackPointer = cpu.gpr[29];
            server.callback = m_memory.read32(stackPointer + 16u);
            server.callbackBuffer = m_memory.read32(stackPointer + 20u);
            server.queue = m_memory.read32(stackPointer + 24u);
            server.priority = m_kernel.currentPriority();
            m_servers[server.sid] = server;
            if (server.serverData != 0u)
            {
                m_memory.write32(server.serverData + 0x20u, server.sid);
                m_memory.write32(server.serverData + 0x28u, server.function);
                m_memory.write32(server.serverData + 0x2Cu, server.buffer);
            }
            setV0(server.serverData);
            return true;
        }
        case 18:
            setV0(0);
            return true;
        case 19: // SetRpcQueue
            setV0(cpu.gpr[4]);
            return true;
        case 20:
        case 21:
            setV0(0);
            return true;
        case 22: // RpcLoop
            m_kernel.sleepCurrent(cpu);
            setV0(0);
            return true;
        case 23: // sceSifGetOtherData(receiveData, eeSource, iopDestination, size, mode)
        {
            // Servers pull large payloads (e.g. memory card writes) straight from EE memory.
            const uint32_t source = cpu.gpr[5];
            const uint32_t destination = cpu.gpr[6];
            const int32_t size = static_cast<int32_t>(cpu.gpr[7]);
            if (size > 0)
            {
                std::vector<uint8_t> payload(static_cast<size_t>(size));
                if (!m_host.readGuest(source, payload.data(), payload.size()) ||
                    !m_memory.writeRam(destination, payload.data(), payload.size()))
                {
                    setV0(static_cast<uint32_t>(-1));
                    return true;
                }
            }
            setV0(0);
            return true;
        }
        case 24: // RemoveRpc
        {
            const uint32_t serverData = cpu.gpr[4];
            for (auto server = m_servers.begin(); server != m_servers.end(); ++server)
            {
                if (server->second.serverData == serverData)
                {
                    m_servers.erase(server);
                    break;
                }
            }
            setV0(0);
            return true;
        }
        case 25:
        case 26:
        case 27:
        case 28:
        case 29:
            setV0(0);
            return true;
        default:
            return false;
        }
    }

    RpcResult IopRpcBridge::handleRpc(const RpcRequest &request, IopGuestExecutor &executor)
    {
        RpcResult result{};
        const auto serverIt = m_servers.find(request.sid);
        if (serverIt == m_servers.end() || serverIt->second.function == 0u)
            return result;

        RpcServer &server = serverIt->second;
        if (request.send.size != 0u && server.buffer != 0u)
        {
            const uint32_t copySize = std::min<uint32_t>(request.send.size, IopMemory::RamSize - std::min(server.buffer, IopMemory::RamSize));
            if (copySize != 0u)
            {
                std::vector<uint8_t> payload(copySize);
                if (m_host.readGuest(request.send.address, payload.data(), payload.size()))
                    (void)m_memory.writeRam(server.buffer, payload.data(), payload.size());
            }
        }

        uint32_t returnPointer = executor.executeGuestFunction(server.function,
                                                               request.function,
                                                               server.buffer,
                                                               request.send.size,
                                                               0u,
                                                               server.gp);
        if (returnPointer == 0u)
            returnPointer = server.buffer;
        if (request.receive.address != 0u && request.receive.size != 0u && returnPointer != 0u)
        {
            const uint32_t physical = IopMemory::physicalAddress(returnPointer);
            if (physical < IopMemory::RamSize)
            {
                const uint32_t copySize = std::min<uint32_t>(request.receive.size, IopMemory::RamSize - physical);
                (void)m_host.writeGuest(request.receive.address, m_memory.ram().data() + physical, copySize);
                if (copySize < request.receive.size)
                    (void)m_host.zeroGuest(request.receive.address + copySize, request.receive.size - copySize);
            }
        }

        result.handled = true;
        result.resultAddress = request.receive.address;
        result.serverDispatchPolicy = ServerDispatchPolicy::Suppress;
        result.signalNowaitCompletion = true;
        result.signalCompletion = true;
        return result;
    }

    void IopRpcBridge::onSifTransfer(const SifTransfer &transfer)
    {
        // The EE SIF transport owns the actual directional memory movement.
        // Services still receive both phases through IopSubsystem, but mirroring
        // IOP bytes through an equal-numbered EE address would alias two distinct
        // PS2 address spaces and can overwrite live game data.
        (void)transfer;
    }

    void IopRpcBridge::removeServersInRange(uint32_t base, uint32_t size)
    {
        for (auto server = m_servers.begin(); server != m_servers.end();)
        {
            const uint32_t function = IopMemory::physicalAddress(server->second.function);
            if (function >= base && function < base + size)
                server = m_servers.erase(server);
            else
                ++server;
        }
    }

    int IopRpcBridge::serverPriority(uint32_t sid) const noexcept
    {
        const auto server = m_servers.find(sid);
        return server != m_servers.end() ? server->second.priority : -1;
    }

    bool IopRpcBridge::hasServer(uint32_t sid) const noexcept
    {
        const auto server = m_servers.find(sid);
        return server != m_servers.end() && server->second.function != 0u;
    }
}
