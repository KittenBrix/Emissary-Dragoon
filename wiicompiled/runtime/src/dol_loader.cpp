// Runtime DOL loader for Emissary-Dragoon: replaces the static recompiler's embedded
// data_sections_init.cpp / data_sections_init_blobs.S by loading sys/main.dol directly
// from the configured disc image or extracted DATA folder into guest RAM at boot.

#include "brawl_dirty_memory.h"
#include "dragoon_backend.h"
#include "dvd_root.h"
#include "memory.h"
#include "runtime_config.h"
#include "runtime_log.h"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <vector>

#include "generated/gecko_codehandler_data.inc"

namespace {

uint32_t ReadBe32(const uint8_t* p) {
    return (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | uint32_t{p[3]};
}

uint32_t g_dolEntryPoint = 0x8000403Cu;

bool LoadDolBytes(const std::filesystem::path& dvdRoot, std::vector<uint8_t>& out, std::string& error) {
    if (dvdRoot.empty()) {
        error = "No DVD root is configured (set [paths] dvd_root in UserData/Config.toml)";
        return false;
    }
    if (DvdRoot::IsImage(dvdRoot)) {
        if (!DvdRoot::ReadImageFile(dvdRoot, "sys/main.dol", out)) {
            error = "Could not read sys/main.dol from disc image: " + RuntimeConfigFile::PathToUtf8(dvdRoot);
            return false;
        }
        return true;
    }
    const std::filesystem::path dolPath = dvdRoot / "sys" / "main.dol";
    std::ifstream in(dolPath, std::ios::binary | std::ios::ate);
    if (!in) {
        error = "Could not open " + RuntimeConfigFile::PathToUtf8(dolPath);
        return false;
    }
    const std::streamsize size = in.tellg();
    if (size < 0x100) {
        error = "sys/main.dol is too small (" + std::to_string(size) + " bytes)";
        return false;
    }
    out.resize(static_cast<size_t>(size));
    in.seekg(0, std::ios::beg);
    if (!in.read(reinterpret_cast<char*>(out.data()), size)) {
        error = "Failed reading " + RuntimeConfigFile::PathToUtf8(dolPath);
        return false;
    }
    return true;
}

}  // namespace

namespace DragoonBackend {
uint32_t DolEntryPoint() { return g_dolEntryPoint; }
}  // namespace DragoonBackend

// The iOS app's next game (EmissaryBridge.cpp): InitializeDataSections loads main.dol each time it is called, so there
// is nothing to start over here, unlike in the translator's version.
extern "C" void ResetDataSections() {}

extern "C" void InitializeDataSections() {
    const std::filesystem::path dvdRoot = RuntimeConfigFile::ResolvedDvdRoot();
    std::vector<uint8_t> dol;
    std::string error;
    if (!LoadDolBytes(dvdRoot, dol, error)) {
        throw std::runtime_error("[dragoon] " + error);
    }
    if (dol.size() < 0x100u) {
        throw std::runtime_error("[dragoon] sys/main.dol header is truncated");
    }

    // Zero BSS FIRST: in Metrowerks Wii DOLs, [bssAddr, bssAddr + bssSize) spans .bss/.sdata/.sbss/.sdata2/.sbss2,
    // so initialized .sdata/.sdata2 sections lie inside the BSS range and must be copied on top of it.
    const uint32_t bssAddr = ReadBe32(dol.data() + 0xD8u);
    const uint32_t bssSize = ReadBe32(dol.data() + 0xDCu);
    if (bssAddr != 0u && bssSize != 0u && Memory::Contains(bssAddr, bssSize)) {
        std::memset(Memory::GetPointer(bssAddr, bssSize), 0, bssSize);
        BrawlDirtyMemory::Mark(bssAddr, bssSize);
    }

    size_t textSections = 0;
    size_t dataSections = 0;
    size_t totalBytes = 0;

    // 7 text sections (indices 0..6) and 11 data sections (indices 7..17).
    for (uint32_t i = 0; i < 18u; ++i) {
        const uint32_t fileOffset = ReadBe32(dol.data() + i * 4u);
        const uint32_t loadAddr = ReadBe32(dol.data() + 0x48u + i * 4u);
        const uint32_t sectionSize = ReadBe32(dol.data() + 0x90u + i * 4u);
        if (sectionSize == 0u || loadAddr == 0u) {
            continue;
        }
        if (uint64_t{fileOffset} + sectionSize > dol.size()) {
            std::ostringstream oss;
            oss << "[dragoon] DOL section " << i << " out of bounds (off=0x" << std::hex << fileOffset
                << " size=0x" << sectionSize << " file=0x" << dol.size() << ")";
            throw std::runtime_error(oss.str());
        }
        if (!Memory::Contains(loadAddr, sectionSize)) {
            std::ostringstream oss;
            oss << "[dragoon] DOL section " << i << " target unmapped (addr=0x" << std::hex << loadAddr
                << " size=0x" << sectionSize << ")";
            throw std::runtime_error(oss.str());
        }
        void* dst = Memory::GetPointer(loadAddr, sectionSize);
        std::memcpy(dst, dol.data() + fileOffset, sectionSize);
        BrawlDirtyMemory::Mark(loadAddr, sectionSize);
        totalBytes += sectionSize;
        if (i < 7u) {
            ++textSections;
            DragoonBackend::NoteDolTextRange(loadAddr, sectionSize);
        } else {
            ++dataSections;
        }
    }

    g_dolEntryPoint = ReadBe32(dol.data() + 0xE0u);

    // Load the Gecko code handler into 0x80001800 so Gecko codes and cheats work directly in Dragoon.
    constexpr uint32_t kCodeHandlerAddr = 0x80001800u;
    if (sizeof(kGeckoCodeHandlerBin) > 16u && Memory::Contains(kCodeHandlerAddr, sizeof(kGeckoCodeHandlerBin))) {
        std::memcpy(Memory::GetPointer(kCodeHandlerAddr, sizeof(kGeckoCodeHandlerBin)),
                    kGeckoCodeHandlerBin, sizeof(kGeckoCodeHandlerBin));
        BrawlDirtyMemory::Mark(kCodeHandlerAddr, sizeof(kGeckoCodeHandlerBin));
    }

    RT_LOG(RT_TAG_RUNTIME) << "[dragoon] Loaded sys/main.dol (" << textSections << " text, " << dataSections
                           << " data, " << totalBytes << " bytes, bss=0x" << std::hex << std::uppercase << bssAddr
                           << "+0x" << bssSize << ", entry=0x" << g_dolEntryPoint << std::dec << std::nouppercase
                           << ")" << std::endl;
}
