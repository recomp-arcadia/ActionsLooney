#include "iop_sio2.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <vector>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint8_t kModePad = 0x01;
        constexpr uint8_t kModeMemoryCard = 0x81;

        constexpr uint32_t kRecvConnected = 0x1100u;
        constexpr uint32_t kRecvDisconnected = 0x1D100u;
        constexpr uint32_t kRecvNoDevicesMissing = 0x1000u;
        constexpr uint32_t kRecvPort2Missing = 0x2D000u;
        constexpr uint32_t kRecvOnePortOpen = 0x100u;
        constexpr uint32_t kRecvTwoPortsOpen = 0x200u;
        constexpr uint32_t kCtrlStart = 0x1u;
        constexpr uint32_t kCtrlResetFifos = 0xCu;

        uint8_t ps2McByteParity(uint8_t b) noexcept
        {
            const auto odd = [](uint8_t v) noexcept -> uint8_t
            {
                v ^= static_cast<uint8_t>(v >> 4);
                v ^= static_cast<uint8_t>(v >> 2);
                v ^= static_cast<uint8_t>(v >> 1);
                return static_cast<uint8_t>(v & 1u);
            };
            uint8_t out = 0u;
            if (odd(static_cast<uint8_t>(b & 0x55u))) out |= 0x01u;
            if (odd(static_cast<uint8_t>(b & 0x33u))) out |= 0x02u;
            if (odd(static_cast<uint8_t>(b & 0x0Fu))) out |= 0x04u;
            if (odd(static_cast<uint8_t>(b & 0xAAu))) out |= 0x10u;
            if (odd(static_cast<uint8_t>(b & 0xCCu))) out |= 0x20u;
            if (odd(static_cast<uint8_t>(b & 0xF0u))) out |= 0x40u;
            if (odd(b)) out |= 0x80u;
            return out;
        }

        void computePs2McPageEcc(const uint8_t *pageData, uint8_t *spareOut) noexcept
        {
            for (size_t q = 0; q < 4u; ++q)
            {
                const uint8_t *chunk = pageData + q * 128u;
                uint8_t cp = 0x77u;
                uint8_t lp0 = 0x7Fu;
                uint8_t lp1 = 0x7Fu;
                for (size_t i = 0; i < 128u; ++i)
                {
                    const uint8_t p = ps2McByteParity(chunk[i]);
                    cp ^= static_cast<uint8_t>(p & 0x77u);
                    if ((p & 0x80u) != 0u)
                    {
                        lp0 ^= static_cast<uint8_t>((~i) & 0x7Fu);
                        lp1 ^= static_cast<uint8_t>(i & 0x7Fu);
                    }
                }
                spareOut[q * 3u + 0u] = cp;
                spareOut[q * 3u + 1u] = lp0;
                spareOut[q * 3u + 2u] = lp1;
            }
            spareOut[12] = 0xFFu;
            spareOut[13] = 0xFFu;
            spareOut[14] = 0xFFu;
            spareOut[15] = 0xFFu;
        }

        void writeLe16(uint8_t *dst, size_t off, uint16_t v) noexcept
        {
            dst[off + 0u] = static_cast<uint8_t>(v & 0xFFu);
            dst[off + 1u] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        }

        void writeLe32(uint8_t *dst, size_t off, uint32_t v) noexcept
        {
            dst[off + 0u] = static_cast<uint8_t>(v & 0xFFu);
            dst[off + 1u] = static_cast<uint8_t>((v >> 8) & 0xFFu);
            dst[off + 2u] = static_cast<uint8_t>((v >> 16) & 0xFFu);
            dst[off + 3u] = static_cast<uint8_t>((v >> 24) & 0xFFu);
        }

        // Format a blank 8 MB PS2 Memory Card (Sony PS2 Memory Card Format 1.2.0.0)
        // with superblock, indirect FAT, FAT, root directory ('.' / '..'), and valid ECC.
        void formatPs2MemoryCardImage(std::vector<uint8_t> &image)
        {
            constexpr uint32_t kPageSize = IopMemoryCard::kPageSize;
            constexpr uint32_t kRawPageSize = IopMemoryCard::kRawPageSize;
            constexpr uint32_t kPagesPerCluster = 2u;
            constexpr uint32_t kClustersPerCard = IopMemoryCard::kPageCount / kPagesPerCluster; // 8192
            constexpr uint32_t kIfcCluster = 8u;
            constexpr uint32_t kFatStartCluster = 9u;
            constexpr uint32_t kFatClusterCount = 32u;
            constexpr uint32_t kAllocOffset = kFatStartCluster + kFatClusterCount; // 41
            constexpr uint32_t kBackupBlock1 = 1023u;
            constexpr uint32_t kBackupBlock2 = 1022u;
            constexpr uint32_t kAllocEnd = (kBackupBlock2 * (IopMemoryCard::kPagesPerBlock / kPagesPerCluster)) - kAllocOffset; // 8135

            image.assign(static_cast<size_t>(kRawPageSize) * IopMemoryCard::kPageCount, 0xFFu);

            auto writePage = [&](uint32_t pageIdx, const uint8_t *data512)
            {
                uint8_t *dst = image.data() + static_cast<size_t>(pageIdx) * kRawPageSize;
                std::copy_n(data512, kPageSize, dst);
                computePs2McPageEcc(data512, dst + kPageSize);
            };

            // 1. Superblock (page 0)
            std::array<uint8_t, kPageSize> sb{};
            sb.fill(0x00u);
            static constexpr char kMagic[] = "Sony PS2 Memory Card Format ";
            static constexpr char kVersion[] = "1.2.0.0";
            std::copy_n(kMagic, 28, sb.data());
            std::copy_n(kVersion, 7, sb.data() + 0x1C);
            writeLe16(sb.data(), 0x28, static_cast<uint16_t>(kPageSize));
            writeLe16(sb.data(), 0x2A, static_cast<uint16_t>(kPagesPerCluster));
            writeLe16(sb.data(), 0x2C, static_cast<uint16_t>(IopMemoryCard::kPagesPerBlock));
            writeLe16(sb.data(), 0x2E, 0xFF00u);
            writeLe32(sb.data(), 0x30, kClustersPerCard);
            writeLe32(sb.data(), 0x34, kAllocOffset);
            writeLe32(sb.data(), 0x38, kAllocEnd);
            writeLe32(sb.data(), 0x3C, 0u); // rootdir_cluster (relative to alloc_offset)
            writeLe32(sb.data(), 0x40, kBackupBlock1);
            writeLe32(sb.data(), 0x44, kBackupBlock2);
            for (uint32_t i = 0; i < 32u; ++i)
                writeLe32(sb.data(), 0x50u + i * 4u, i == 0u ? kIfcCluster : 0u);
            for (uint32_t i = 0; i < 32u; ++i)
                writeLe32(sb.data(), 0xD0u + i * 4u, 0xFFFFFFFFu);
            sb[0x150] = 2u;    // PS2 memory card
            sb[0x151] = 0x2Bu; // CF_USE_ECC | CF_BAD_BLOCK (erases to 0xFF)
            writePage(0u, sb.data());

            // 2. Indirect FAT (cluster 8 = pages 16..17)
            std::array<uint8_t, kPageSize * kPagesPerCluster> ifc{};
            ifc.fill(0xFFu);
            for (uint32_t i = 0; i < kFatClusterCount; ++i)
                writeLe32(ifc.data(), i * 4u, kFatStartCluster + i);
            writePage(kIfcCluster * kPagesPerCluster + 0u, ifc.data());
            writePage(kIfcCluster * kPagesPerCluster + 1u, ifc.data() + kPageSize);

            // 3. FAT (clusters 9..40 = pages 18..81)
            for (uint32_t fc = 0; fc < kFatClusterCount; ++fc)
            {
                std::array<uint8_t, kPageSize * kPagesPerCluster> fat{};
                for (uint32_t e = 0; e < 256u; ++e)
                {
                    const uint32_t idx = fc * 256u + e;
                    uint32_t val = 0x7FFFFFFFu; // free cluster
                    if (idx == 0u || idx >= kAllocEnd)
                        val = 0xFFFFFFFFu; // root dir (EOF) or beyond alloc_end
                    writeLe32(fat.data(), e * 4u, val);
                }
                const uint32_t physCluster = kFatStartCluster + fc;
                writePage(physCluster * kPagesPerCluster + 0u, fat.data());
                writePage(physCluster * kPagesPerCluster + 1u, fat.data() + kPageSize);
            }

            // 4. Root directory (cluster 41 = pages 82..83): '.' and '..'
            const auto initDirEntry = [](uint8_t *entry, const char *name, uint32_t length)
            {
                std::fill_n(entry, kPageSize, uint8_t{0u});
                writeLe16(entry, 0x00, 0x8427u); // DF_READ|WRITE|EXEC|DIR|0400|EXISTS
                writeLe32(entry, 0x04, length);
                static constexpr uint8_t kTime[8] = {0u, 0u, 0u, 0u, 1u, 1u, 0xD4u, 0x07u}; // 2004-01-01
                std::copy_n(kTime, 8, entry + 0x08);
                writeLe32(entry, 0x10, 0u); // cluster 0
                writeLe32(entry, 0x14, 0u); // dir_entry 0
                std::copy_n(kTime, 8, entry + 0x18);
                writeLe32(entry, 0x20, 0u); // attr
                for (size_t i = 0; name[i] != '\0' && i < 31u; ++i)
                    entry[0x40u + i] = static_cast<uint8_t>(name[i]);
            };
            std::array<uint8_t, kPageSize> dotEntry{};
            std::array<uint8_t, kPageSize> dotDotEntry{};
            initDirEntry(dotEntry.data(), ".", 2u);
            initDirEntry(dotDotEntry.data(), "..", 0u);
            writePage(kAllocOffset * kPagesPerCluster + 0u, dotEntry.data());
            writePage(kAllocOffset * kPagesPerCluster + 1u, dotDotEntry.data());
        }
    }

    void IopMemoryCard::attach(const std::string &path)
    {
        if (path == m_attachedPath)
            return;
        close();
        m_attachedPath = path;
        m_openFailed = false;
    }

    bool IopMemoryCard::ensureOpen()
    {
        if (present())
            return true;
        if (m_attachedPath.empty() || m_openFailed)
            return false;
        m_openFailed = !open(m_attachedPath);
        if (m_openFailed)
            std::cerr << "[IOP] could not open or create memory card image " << m_attachedPath
                      << "; check the folder exists and is writable. Slot 1 reads as empty." << std::endl;
        return !m_openFailed;
    }

    bool IopMemoryCard::open(const std::string &path)
    {
        close();
        std::error_code ec;
        const size_t expected = static_cast<size_t>(kRawPageSize) * kPageCount;
        if (!std::filesystem::exists(path, ec))
        {
            // Initialize a new 8 MB card as a pre-formatted PS2 Memory Card (like PCSX2)
            // so games that do not offer an in-game format flow can save immediately.
            std::ofstream create(path, std::ios::binary);
            if (!create)
                return false;
            std::vector<uint8_t> formatted;
            formatPs2MemoryCardImage(formatted);
            create.write(reinterpret_cast<const char *>(formatted.data()), static_cast<std::streamsize>(formatted.size()));
            if (!create)
                return false;
        }

        m_file.open(path, std::ios::binary | std::ios::in | std::ios::out);
        if (!m_file)
            return false;
        m_image.assign(expected, 0xFFu);
        m_file.read(reinterpret_cast<char *>(m_image.data()), static_cast<std::streamsize>(m_image.size()));
        m_file.clear();
        // Auto-format previously created blank all-0xFF card images on first open.
        if (std::all_of(m_image.begin(), m_image.begin() + static_cast<std::ptrdiff_t>(kRawPageSize),
                        [](uint8_t b) { return b == 0xFFu; }))
        {
            formatPs2MemoryCardImage(m_image);
            flush(0u, m_image.size());
        }
        m_path = path;
        terminator = 0x55;
        m_transferAddress = 0;
        return true;
    }

    void IopMemoryCard::close()
    {
        if (m_file.is_open())
            m_file.close();
        m_image.clear();
        m_path.clear();
    }

    void IopMemoryCard::setSector(uint32_t page) noexcept
    {
        m_transferAddress = static_cast<size_t>(page) * kRawPageSize;
    }

    void IopMemoryCard::read(uint8_t *destination, size_t size)
    {
        for (size_t i = 0; i < size; ++i)
        {
            const size_t offset = m_transferAddress + i;
            destination[i] = offset < m_image.size() ? m_image[offset] : 0xFFu;
        }
        m_transferAddress += size;
    }

    void IopMemoryCard::write(const uint8_t *source, size_t size)
    {
        const size_t start = std::min(m_transferAddress, m_image.size());
        const size_t count = std::min(size, m_image.size() - start);
        for (size_t i = 0; i < count; ++i)
            m_image[start + i] &= source[i];
        flush(start, count);
        m_transferAddress += size;
    }

    void IopMemoryCard::eraseBlock()
    {
        const size_t blockBytes = static_cast<size_t>(kRawPageSize) * kPagesPerBlock;
        const size_t start = std::min(m_transferAddress, m_image.size());
        const size_t count = std::min(blockBytes, m_image.size() - start);
        std::fill_n(m_image.begin() + static_cast<std::ptrdiff_t>(start), count, uint8_t{0xFFu});
        flush(start, count);
    }

    void IopMemoryCard::flush(size_t offset, size_t size)
    {
        if (!m_file.is_open() || size == 0u)
            return;
        m_file.seekp(static_cast<std::streamoff>(offset));
        m_file.write(reinterpret_cast<const char *>(m_image.data() + offset), static_cast<std::streamsize>(size));
        m_file.flush();
    }

    void IopSio2::reset()
    {
        m_send3.fill(0u);
        m_send1.fill(0u);
        m_send2.fill(0u);
        m_ctrl = 0x3BCu;
        m_recv1 = kRecvDisconnected;
        m_recv2 = 0xFu;
        m_recv3 = 0u;
        m_unknown278 = 0u;
        m_unknown27c = 0u;
        m_istat = 0u;
        m_interruptPending = false;
        m_fifoOut.clear();
        m_port = 0;
        m_pad.reset();
        softReset();
    }

    void IopSio2::softReset()
    {
        m_queueRead = false;
        m_queuePosition = 0;
        m_commandLength = 0;
        m_dmaBlockSize = 0;
        m_queueComplete = false;
        m_fifoIn.clear();
        m_recv1 = 0u;
    }

    uint32_t IopSio2::read32(uint32_t address)
    {
        const uint32_t offset = address - kBase;
        if (offset < 0x40u)
            return m_send3[offset / 4u];
        if (offset < 0x60u)
            return (offset & 4u) != 0u ? m_send2[(offset - 0x40u) / 8u] : m_send1[(offset - 0x40u) / 8u];
        switch (address)
        {
        case kDataOut:
            return readData();
        case 0x1F808268u:
            return m_ctrl;
        case 0x1F80826Cu:
            return m_recv1;
        case 0x1F808270u:
            return m_recv2;
        case 0x1F808274u:
            return m_recv3;
        case 0x1F808278u:
            return m_unknown278;
        case 0x1F80827Cu:
            return m_unknown27c;
        case 0x1F808280u:
            return m_istat;
        default:
            return 0u;
        }
    }

    void IopSio2::write32(uint32_t address, uint32_t value)
    {
        const uint32_t offset = address - kBase;
        if (offset < 0x40u)
        {
            m_send3[offset / 4u] = value;
            // Writing the first queue entry begins a new packet.
            if (offset == 0u)
                softReset();
            return;
        }
        if (offset < 0x60u)
        {
            ((offset & 4u) != 0u ? m_send2 : m_send1)[(offset - 0x40u) / 8u] = value;
            return;
        }
        switch (address)
        {
        case kDataIn:
            writeData(static_cast<uint8_t>(value));
            break;
        case 0x1F808268u:
            m_ctrl = value;
            if ((value & kCtrlStart) != 0u)
            {
                // Replies are produced as bytes arrive, so the transfer is complete once it starts.
                static const bool s_diagBl1 = std::getenv("PS2X_DIAG_BL1") != nullptr;
                if (m_istat == 0u)
                    m_interruptPending = true;
                else if (s_diagBl1)
                {
                    static std::atomic<uint32_t> s_dropIrqLogs{0u};
                    if (s_dropIrqLogs.fetch_add(1u, std::memory_order_relaxed) < 10u)
                    {
                        std::fprintf(stderr, "[diag:sio2] kCtrlStart with m_istat=0x%x ctrl=0x%x\n", m_istat, value);
                    }
                }
                m_istat |= 1u;
            }
            else if ((value & kCtrlResetFifos) != 0u)
            {
                m_fifoIn.clear();
                m_fifoOut.clear();
            }
            break;
        case 0x1F80826Cu:
            m_recv1 = value;
            break;
        case 0x1F808270u:
            m_recv2 = value;
            break;
        case 0x1F808274u:
            m_recv3 = value;
            break;
        case 0x1F808278u:
            m_unknown278 = value;
            break;
        case 0x1F80827Cu:
            m_unknown27c = value;
            break;
        case 0x1F808280u:
            m_istat &= ~value;
            break;
        default:
            break;
        }
    }

    bool IopSio2::takeInterrupt() noexcept
    {
        const bool pending = m_interruptPending;
        m_interruptPending = false;
        return pending;
    }

    uint8_t IopSio2::readData()
    {
        if (m_fifoOut.empty())
            return 0xFFu;
        const uint8_t value = m_fifoOut.front();
        m_fifoOut.pop_front();
        return value;
    }

    void IopSio2::writeData(uint8_t value)
    {
        if (!m_queueRead)
        {
            if (m_queuePosition >= m_send3.size())
                return;
            const uint32_t command = m_send3[m_queuePosition];
            m_port = command & 1u;
            m_commandLength = (command >> 8u) & 0x3FFu;
            m_queueRead = true;
            if (m_commandLength == 0u)
                m_queueComplete = true;
            m_fifoIn.clear();
        }
        if (m_queueComplete)
            return;

        m_fifoIn.push_back(value);
        const bool fromDma = m_dmaBlockSize != 0u;
        if ((!fromDma && m_fifoIn.size() == m_commandLength) || (fromDma && m_fifoIn.size() == m_dmaBlockSize))
        {
            m_queueRead = false;
            ++m_queuePosition;
            process();
            if (fromDma)
            {
                while (m_fifoOut.size() % m_dmaBlockSize != 0u)
                    m_fifoOut.push_back(0x00u);
            }
        }
    }

    void IopSio2::dmaIn(const uint8_t *data, size_t size, size_t blockSize)
    {
        m_dmaBlockSize = blockSize;
        for (size_t i = 0; i < size; ++i)
            writeData(data[i]);
    }

    void IopSio2::dmaOut(uint8_t *data, size_t size)
    {
        for (size_t i = 0; i < size; ++i)
            data[i] = readData();
    }

    void IopSio2::process()
    {
        const uint8_t mode = m_fifoIn.front();
        m_fifoIn.pop_front();
        if (mode == kModeMemoryCard)
        {
            memoryCard();
            return;
        }

        if (mode == kModePad)
        {
            pad();
            return;
        }

        // Multitaps and infrared have nothing attached.
        m_recv1 = kRecvDisconnected;
        m_fifoOut.push_back(0xFFu);
        while (!m_fifoIn.empty())
        {
            m_fifoIn.pop_front();
            m_fifoOut.push_back(0xFFu);
        }
    }

    void IopSio2::pad()
    {
        // RECV1 is rebuilt per packet: bits 8-9 count the pad ports addressed, 0x1000 is always set,
        // and a missing controller adds 0x1D000 (port 0) or 0x2D000 (port 1).
        if ((m_recv1 & kRecvOnePortOpen) != 0u)
            m_recv1 = (m_recv1 & ~kRecvOnePortOpen) | kRecvTwoPortsOpen;
        else
            m_recv1 |= kRecvOnePortOpen;
        m_recv1 |= kRecvNoDevicesMissing;
        m_fifoOut.push_back(0xFFu);
        if (m_port == 0u)
        {
            m_pad.transfer(m_fifoIn, m_fifoOut);
            m_fifoIn.clear();
            return;
        }
        m_recv1 |= kRecvPort2Missing;
        while (!m_fifoIn.empty())
        {
            m_fifoIn.pop_front();
            m_fifoOut.push_back(0xFFu);
        }
    }

    void IopDualShock2::reset() noexcept
    {
        m_analog = false;
        m_config = false;
        m_pressure = false;
        m_vibrationMap = {0x00, 0x01, 0xFF, 0xFF, 0xFF, 0xFF};
        m_inputState.store(0x00007F7F7F7FFFFFull, std::memory_order_relaxed);
    }

    void IopDualShock2::setInputState(uint16_t buttons, uint8_t rx, uint8_t ry, uint8_t lx, uint8_t ly) noexcept
    {
        const uint64_t packed =
            static_cast<uint64_t>(buttons) |
            (static_cast<uint64_t>(rx) << 16u) |
            (static_cast<uint64_t>(ry) << 24u) |
            (static_cast<uint64_t>(lx) << 32u) |
            (static_cast<uint64_t>(ly) << 40u);
        m_inputState.store(packed, std::memory_order_relaxed);
    }

    uint8_t IopDualShock2::modeId() const noexcept
    {
        if (m_config)
            return 0xF3u;
        if (!m_analog)
            return 0x41u;
        return m_pressure ? 0x79u : 0x73u;
    }

    void IopDualShock2::transfer(const std::deque<uint8_t> &command, std::deque<uint8_t> &reply)
    {
        // Replies follow the DualShock 2 protocol: mode id, 0x5A, then command data. Buttons are active low.
        const auto arg = [&command](size_t index) -> uint8_t
        { return index < command.size() ? command[index] : 0u; };
        const uint8_t cmd = arg(0);
        const uint8_t id = modeId();
        static const bool s_diagBl1 = std::getenv("PS2X_DIAG_BL1") != nullptr;
        if (s_diagBl1)
        {
            static std::atomic<uint32_t> s_ds2Logs{0u};
            static std::atomic<uint32_t> s_ds2CfgLogs{0u};
            const uint32_t n = s_ds2Logs.fetch_add(1u, std::memory_order_relaxed);
            const uint16_t btns = static_cast<uint16_t>(m_inputState.load(std::memory_order_relaxed) & 0xFFFFu);
            if (n == 0u || n == 1u || n == 10u || n == 30u || n == 60u || n == 120u)
            {
                std::fprintf(stderr, "[diag:ds2] n=%u cmd=0x%02x id=0x%02x btns=0x%04x len=%zu\n",
                             n, static_cast<uint32_t>(cmd), static_cast<uint32_t>(id), static_cast<uint32_t>(btns), command.size());
            }
            if (btns != 0xFFFFu)
            {
                static std::atomic<uint32_t> s_ds2BtnLogs{0u};
                if (s_ds2BtnLogs.fetch_add(1u, std::memory_order_relaxed) < 10u)
                {
                    std::fprintf(stderr, "[diag:ds2:btn] cmd=0x%02x id=0x%02x btns=0x%04x\n",
                                 static_cast<uint32_t>(cmd), static_cast<uint32_t>(id), static_cast<uint32_t>(btns));
                }
            }
            if (cmd != 0x42u)
            {
                const uint32_t c = s_ds2CfgLogs.fetch_add(1u, std::memory_order_relaxed);
                if (c < 20u)
                {
                    std::fprintf(stderr, "[diag:ds2:cfg] c=%u cmd=0x%02x id=0x%02x len=%zu a1=0x%02x a2=0x%02x\n",
                                 c, static_cast<uint32_t>(cmd), static_cast<uint32_t>(id), command.size(),
                                 static_cast<uint32_t>(arg(1)), static_cast<uint32_t>(arg(2)));
                }
            }
        }
        std::vector<uint8_t> data;
        const auto pollData = [this]()
        {
            const uint64_t packed = m_inputState.load(std::memory_order_relaxed);
            const uint16_t buttons = static_cast<uint16_t>(packed & 0xFFFFu);
            const uint8_t rx = static_cast<uint8_t>((packed >> 16u) & 0xFFu);
            const uint8_t ry = static_cast<uint8_t>((packed >> 24u) & 0xFFu);
            const uint8_t lx = static_cast<uint8_t>((packed >> 32u) & 0xFFu);
            const uint8_t ly = static_cast<uint8_t>((packed >> 40u) & 0xFFu);
            std::vector<uint8_t> state = {
                static_cast<uint8_t>(buttons & 0xFFu),
                static_cast<uint8_t>(buttons >> 8u)};
            if (m_analog || m_config)
                state.insert(state.end(), {rx, ry, lx, ly});
            if (m_pressure && !m_config)
            {
                constexpr std::array<uint16_t, 12> kPressureMasks{
                    0x0020u, // Right
                    0x0080u, // Left
                    0x0010u, // Up
                    0x0040u, // Down
                    0x1000u, // Triangle
                    0x2000u, // Circle
                    0x4000u, // Cross
                    0x8000u, // Square
                    0x0400u, // L1
                    0x0800u, // R1
                    0x0100u, // L2
                    0x0200u  // R2
                };
                for (const uint16_t mask : kPressureMasks)
                    state.push_back((buttons & mask) == 0u ? 0xFFu : 0x00u);
            }
            return state;
        };

        switch (cmd)
        {
        case 0x42: // poll
            data = pollData();
            break;
        case 0x43: // enter or leave config mode
            data = m_config ? std::vector<uint8_t>(6u, 0x00u) : pollData();
            m_config = arg(2) == 1u;
            break;
        default:
            if (!m_config)
            {
                // Outside config mode only polling is answered; the rest reads like a poll.
                data = pollData();
                break;
            }
            switch (cmd)
            {
            case 0x40:
                data = {0x00, 0x00, 0x02, 0x00, 0x00, 0x5A};
                break;
            case 0x41: // which buttons report pressure
                data = m_analog ? std::vector<uint8_t>{0xFF, 0xFF, 0x03, 0x00, 0x00, 0x5A} : std::vector<uint8_t>(6u, 0x00u);
                break;
            case 0x44: // set analog mode
                m_analog = arg(2) == 1u;
                if (!m_analog)
                    m_pressure = false;
                data = std::vector<uint8_t>(6u, 0x00u);
                break;
            case 0x45: // model and current mode
                data = {0x03, 0x02, static_cast<uint8_t>(m_analog ? 0x01 : 0x00), 0x02, 0x01, 0x00};
                break;
            case 0x46:
                data = arg(2) == 0u ? std::vector<uint8_t>{0x00, 0x00, 0x01, 0x02, 0x00, 0x0A}
                                    : std::vector<uint8_t>{0x00, 0x00, 0x01, 0x01, 0x01, 0x14};
                break;
            case 0x47:
                data = {0x00, 0x00, 0x02, 0x00, 0x01, 0x00};
                break;
            case 0x4C:
                data = arg(2) == 0u ? std::vector<uint8_t>{0x00, 0x00, 0x00, 0x04, 0x00, 0x00}
                                    : std::vector<uint8_t>{0x00, 0x00, 0x00, 0x07, 0x00, 0x00};
                break;
            case 0x4D: // vibration motor map: answer with the previous one
                data.assign(m_vibrationMap.begin(), m_vibrationMap.end());
                for (size_t i = 0; i < m_vibrationMap.size(); ++i)
                    m_vibrationMap[i] = arg(2u + i);
                break;
            case 0x4F: // enable pressure reporting
                m_pressure = m_analog;
                data = {0x00, 0x00, 0x00, 0x00, 0x00, 0x5A};
                break;
            default:
                data = std::vector<uint8_t>(6u, 0x00u);
                break;
            }
            break;
        }

        // The address byte was answered by the caller; the rest of the reply mirrors the request length.
        std::vector<uint8_t> bytes = {id, 0x5Au};
        bytes.insert(bytes.end(), data.begin(), data.end());
        for (size_t i = 0; i < command.size(); ++i)
            reply.push_back(i < bytes.size() ? bytes[i] : 0x00u);
    }

    void IopSio2::memoryCard()
    {
        IopMemoryCard &mc = m_cards[m_port];
        (void)mc.ensureOpen();
        m_recv1 = mc.present() ? kRecvConnected : kRecvDisconnected;
        const uint8_t command = m_fifoIn.front();
        m_fifoIn.pop_front();
        const uint8_t echo = mc.present() ? 0x00u : 0xFFu;
        // Reply lengths count from this command's first byte; earlier packets may still be queued.
        const size_t base = m_fifoOut.size();
        m_fifoOut.push_back(echo);
        m_fifoOut.push_back(echo);

        const auto pop = [this]() -> uint8_t
        {
            if (m_fifoIn.empty())
                return 0u;
            const uint8_t value = m_fifoIn.front();
            m_fifoIn.pop_front();
            return value;
        };
        // Most replies are zero padding ending in 0x2B and the terminator byte.
        const auto finish = [this, &mc, base](size_t length)
        {
            while (m_fifoOut.size() - base + 2u < length)
                m_fifoOut.push_back(0x00u);
            m_fifoOut.push_back(0x2Bu);
            m_fifoOut.push_back(mc.terminator);
        };

        if (!mc.present())
        {
            while (!m_fifoIn.empty())
            {
                m_fifoIn.pop_front();
                m_fifoOut.push_back(0xFFu);
            }
            return;
        }

        switch (command)
        {
        case 0x11: // probe
        case 0x12:
        case 0x81: // read/write end
            finish(4);
            break;
        case 0x21: // set erase sector
        case 0x22: // set write sector
        case 0x23: // set read sector
        {
            uint32_t page = 0;
            for (int i = 0; i < 4; ++i)
                page |= static_cast<uint32_t>(pop()) << (8 * i);
            (void)pop(); // XOR checksum of the address bytes
            mc.setSector(page);
            finish(9);
            break;
        }
        case 0x26: // get specs: page size, erase block size, page count, XOR
        {
            const uint8_t specs[8] = {
                static_cast<uint8_t>(IopMemoryCard::kPageSize), static_cast<uint8_t>(IopMemoryCard::kPageSize >> 8),
                static_cast<uint8_t>(IopMemoryCard::kPagesPerBlock), static_cast<uint8_t>(IopMemoryCard::kPagesPerBlock >> 8),
                static_cast<uint8_t>(IopMemoryCard::kPageCount), static_cast<uint8_t>(IopMemoryCard::kPageCount >> 8),
                static_cast<uint8_t>(IopMemoryCard::kPageCount >> 16), static_cast<uint8_t>(IopMemoryCard::kPageCount >> 24)};
            uint8_t checksum = 0;
            m_fifoOut.push_back(0x2Bu);
            for (const uint8_t value : specs)
            {
                checksum ^= value;
                m_fifoOut.push_back(value);
            }
            m_fifoOut.push_back(checksum);
            m_fifoOut.push_back(mc.terminator);
            break;
        }
        case 0x27: // set terminator
            mc.terminator = pop();
            m_fifoOut.push_back(0x00u);
            m_fifoOut.push_back(0x2Bu);
            m_fifoOut.push_back(mc.terminator);
            break;
        case 0x28: // get terminator
            m_fifoOut.push_back(0x2Bu);
            m_fifoOut.push_back(mc.terminator);
            m_fifoOut.push_back(mc.terminator);
            break;
        case 0x42: // write data
        {
            m_fifoOut.push_back(0x00u);
            m_fifoOut.push_back(0x2Bu);
            const uint8_t length = pop();
            std::vector<uint8_t> data(length);
            uint8_t checksum = 0;
            for (uint8_t &value : data)
            {
                value = pop();
                checksum ^= value;
                m_fifoOut.push_back(0x00u);
            }
            mc.write(data.data(), data.size());
            m_fifoOut.push_back(checksum);
            m_fifoOut.push_back(mc.terminator);
            break;
        }
        case 0x43: // read data
        {
            const uint8_t length = pop();
            m_fifoOut.push_back(0x00u);
            m_fifoOut.push_back(0x2Bu);
            std::vector<uint8_t> data(length);
            mc.read(data.data(), data.size());
            uint8_t checksum = 0;
            for (const uint8_t value : data)
            {
                checksum ^= value;
                m_fifoOut.push_back(value);
            }
            m_fifoOut.push_back(checksum);
            m_fifoOut.push_back(mc.terminator);
            break;
        }
        case 0x82: // erase block
            mc.eraseBlock();
            finish(4);
            break;
        case 0xBF:
            finish(5);
            break;
        case 0xF0: // MagicGate authentication; the card side only echoes or XORs
        {
            const uint8_t step = pop();
            switch (step)
            {
            case 0x01: case 0x02: case 0x04: case 0x0F: case 0x11: case 0x13:
            {
                m_fifoOut.push_back(0x00u);
                m_fifoOut.push_back(0x2Bu);
                uint8_t checksum = 0;
                for (int i = 0; i < 8; ++i)
                {
                    checksum ^= pop();
                    m_fifoOut.push_back(0x00u);
                }
                m_fifoOut.push_back(checksum);
                m_fifoOut.push_back(mc.terminator);
                break;
            }
            case 0x06: case 0x07: case 0x0B:
                finish(14);
                break;
            default:
                finish(5);
                break;
            }
            break;
        }
        case 0xF3: // reset authentication
            mc.terminator = 0x55;
            finish(5);
            break;
        case 0xF7:
            finish(5);
            break;
        default:
            break;
        }
    }
}
