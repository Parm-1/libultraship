// Fast3D rendering backend on deko3d. See include/fast/backends/gfx_deko3d.h for the overview.
//
// Layout of this file:
//   1. small utilities (hash, debug callback, image tile-size fix)
//   2. GPU memory: linear rings (commands, uploads), an image heap with deferred frees, code heap
//   3. the shader compiler service (uam on its own thread with a big stack, DKSH cache on SD)
//   4. GfxRenderingAPIDeko3d::Impl: device, frames, textures, framebuffers, shaders, draws
//   5. the ImGui renderer
//   6. the GfxRenderingAPI entry points, forwarding to Impl
#ifdef GHOSTSHIP_SWITCH_DEKO3D
#include "fast/backends/gfx_deko3d.h"
#include "fast/current_phase_witness.h"
#ifdef GHOSTSHIP_SWITCH_TRACE
#include "fast/switch_trace.h"
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <variant>

#include <switch.h>
#ifndef GHOSTSHIP_SWITCH_TRACE
#include <fcntl.h>
#endif
#include <unistd.h>
#include <imgui.h>
#include <prism/processor.h>
#include <spdlog/spdlog.h>
#include <uam_api.h>

#include "fast/interpreter.h"
#include "fast/lus_gbi.h"
#include "ship/Context.h"
#include "ship/config/ConsoleVariable.h"
#include "ship/resource/ResourceManager.h"
#include "ship/resource/factory/ShaderFactory.h"
#include "ship/resource/type/Shader.h"
#include "ship/port/switch/SwitchImpl.h"

// Bring-up trace: straight to stderr (nxlink), only for the first frames
static int gDkTraceFrames = 0; // set > 0 to trace the first frames
#define DKTRACE(...)                                  \
    do {                                              \
        if (gDkTraceFrames > 0) {                     \
            fprintf(stderr, "[dktrace] " __VA_ARGS__); \
            fputc('\n', stderr);                     \
        }                                             \
    } while (0)

namespace Fast {
namespace {

// Expression builder from the modern LUS Vulkan combiner. Both templates
// consume the same shade, per-draw inputs and texture operands.
#define DK_RAND_NOISE \
    "((random(vec3(floor(gl_FragCoord.xy * frameU.noise_scale), float(frameU.frame_count))) + 1.0) / 2.0)"

static const char* dk_shader_item_to_str(uint32_t item, bool with_alpha, bool only_alpha, bool inputs_have_alpha,
                                         bool first_cycle, bool hint_single_element) {
    static thread_local char buf[64];
    if (!only_alpha) {
        switch (item) {
            case SHADER_0:
                return with_alpha ? "vec4(0.0, 0.0, 0.0, 0.0)" : "vec3(0.0, 0.0, 0.0)";
            case SHADER_1:
                return with_alpha ? "vec4(1.0, 1.0, 1.0, 1.0)" : "vec3(1.0, 1.0, 1.0)";
            case SHADER_INPUT_1:
            case SHADER_INPUT_2:
            case SHADER_INPUT_3:
            case SHADER_INPUT_4:
            case SHADER_INPUT_5:
            case SHADER_INPUT_6:
                snprintf(buf, sizeof(buf), with_alpha ? "drawU.inputs[%d]" : "drawU.inputs[%d].rgb",
                         (int)(item - SHADER_INPUT_1));
                return buf;
            case SHADER_INPUT_7:
                return with_alpha || !inputs_have_alpha ? "vShade" : "vShade.rgb";
            case SHADER_TEXEL0:
                return first_cycle ? (with_alpha ? "texVal0" : "texVal0.rgb")
                                   : (with_alpha ? "texVal1" : "texVal1.rgb");
            case SHADER_TEXEL0A:
                return first_cycle
                           ? (hint_single_element ? "texVal0.a"
                                                  : (with_alpha ? "vec4(texVal0.a, texVal0.a, texVal0.a, texVal0.a)"
                                                                : "vec3(texVal0.a, texVal0.a, texVal0.a)"))
                           : (hint_single_element ? "texVal1.a"
                                                  : (with_alpha ? "vec4(texVal1.a, texVal1.a, texVal1.a, texVal1.a)"
                                                                : "vec3(texVal1.a, texVal1.a, texVal1.a)"));
            case SHADER_TEXEL1A:
                return first_cycle
                           ? (hint_single_element ? "texVal1.a"
                                                  : (with_alpha ? "vec4(texVal1.a, texVal1.a, texVal1.a, texVal1.a)"
                                                                : "vec3(texVal1.a, texVal1.a, texVal1.a)"))
                           : (hint_single_element ? "texVal0.a"
                                                  : (with_alpha ? "vec4(texVal0.a, texVal0.a, texVal0.a, texVal0.a)"
                                                                : "vec3(texVal0.a, texVal0.a, texVal0.a)"));
            case SHADER_TEXEL1:
                return first_cycle ? (with_alpha ? "texVal1" : "texVal1.rgb")
                                   : (with_alpha ? "texVal0" : "texVal0.rgb");
            case SHADER_COMBINED:
                return with_alpha ? "texel" : "texel.rgb";
            case SHADER_NOISE:
                return with_alpha ? "vec4(" DK_RAND_NOISE ", " DK_RAND_NOISE ", " DK_RAND_NOISE ", " DK_RAND_NOISE ")"
                                  : "vec3(" DK_RAND_NOISE ", " DK_RAND_NOISE ", " DK_RAND_NOISE ")";
            case SHADER_LOD_FRAC:
                return hint_single_element ? "lodFrac"
                                           : (with_alpha ? "vec4(lodFrac, lodFrac, lodFrac, lodFrac)"
                                                         : "vec3(lodFrac, lodFrac, lodFrac)");
        }
    } else {
        switch (item) {
            case SHADER_0:
                return "0.0";
            case SHADER_1:
                return "1.0";
            case SHADER_INPUT_1:
            case SHADER_INPUT_2:
            case SHADER_INPUT_3:
            case SHADER_INPUT_4:
            case SHADER_INPUT_5:
            case SHADER_INPUT_6:
                snprintf(buf, sizeof(buf), "drawU.inputs[%d].a", (int)(item - SHADER_INPUT_1));
                return buf;
            case SHADER_INPUT_7:
                return "vShade.a";
            case SHADER_TEXEL0:
            case SHADER_TEXEL0A:
                return first_cycle ? "texVal0.a" : "texVal1.a";
            case SHADER_TEXEL1A:
            case SHADER_TEXEL1:
                return first_cycle ? "texVal1.a" : "texVal0.a";
            case SHADER_COMBINED:
                return "texel.a";
            case SHADER_NOISE:
                return DK_RAND_NOISE;
            case SHADER_LOD_FRAC:
                return "lodFrac";
        }
    }
    return "";
}

static bool dk_get_bool(prism::ContextTypes* value) {
    if (std::holds_alternative<int>(*value)) {
        return std::get<int>(*value) == 1;
    }
    return false;
}

static prism::ContextTypes* dk_append_formula(prism::ContextTypes* _, prism::ContextTypes* a_arg,
                                              prism::ContextTypes* a_single, prism::ContextTypes* a_mult,
                                              prism::ContextTypes* a_mix, prism::ContextTypes* a_with_alpha,
                                              prism::ContextTypes* a_only_alpha, prism::ContextTypes* a_alpha,
                                              prism::ContextTypes* a_first_cycle) {
    auto c = std::get<prism::MTDArray<int>>(*a_arg);
    bool do_single = dk_get_bool(a_single);
    bool do_multiply = dk_get_bool(a_mult);
    bool do_mix = dk_get_bool(a_mix);
    bool with_alpha = dk_get_bool(a_with_alpha);
    bool only_alpha = dk_get_bool(a_only_alpha);
    bool opt_alpha = dk_get_bool(a_alpha);
    bool first_cycle = dk_get_bool(a_first_cycle);
    std::string out;
    if (do_single) {
        out += dk_shader_item_to_str(c.at(only_alpha, 3), with_alpha, only_alpha, opt_alpha, first_cycle, false);
    } else if (do_multiply) {
        out += dk_shader_item_to_str(c.at(only_alpha, 0), with_alpha, only_alpha, opt_alpha, first_cycle, false);
        out += " * ";
        out += dk_shader_item_to_str(c.at(only_alpha, 2), with_alpha, only_alpha, opt_alpha, first_cycle, true);
    } else if (do_mix) {
        out += "mix(";
        out += dk_shader_item_to_str(c.at(only_alpha, 1), with_alpha, only_alpha, opt_alpha, first_cycle, false);
        out += ", ";
        out += dk_shader_item_to_str(c.at(only_alpha, 0), with_alpha, only_alpha, opt_alpha, first_cycle, false);
        out += ", ";
        out += dk_shader_item_to_str(c.at(only_alpha, 2), with_alpha, only_alpha, opt_alpha, first_cycle, true);
        out += ")";
    } else {
        out += "(";
        out += dk_shader_item_to_str(c.at(only_alpha, 0), with_alpha, only_alpha, opt_alpha, first_cycle, false);
        out += " - ";
        out += dk_shader_item_to_str(c.at(only_alpha, 1), with_alpha, only_alpha, opt_alpha, first_cycle, false);
        out += ") * ";
        out += dk_shader_item_to_str(c.at(only_alpha, 2), with_alpha, only_alpha, opt_alpha, first_cycle, true);
        out += " + ";
        out += dk_shader_item_to_str(c.at(only_alpha, 3), with_alpha, only_alpha, opt_alpha, first_cycle, false);
    }
    return new prism::ContextTypes{ out };
}


// ---------------------------------------------------------------------------------------------
// 1. Utilities
// ---------------------------------------------------------------------------------------------

constexpr uint32_t kDefaultFrameSlots = 2;
constexpr uint32_t kMaxFrameSlots = 3;
constexpr uint32_t kCmdMemSize = 4 * 1024 * 1024;
constexpr uint32_t kCmdMemExtraChunk = 1 * 1024 * 1024;
constexpr uint32_t kUploadRingSize = 48 * 1024 * 1024;
constexpr uint32_t kFrameWideUploadRingSize = 64 * 1024 * 1024;
constexpr uint32_t kPreparedVertexAtlasSize = 16 * 1024 * 1024;
constexpr uint32_t UploadBackingSize(bool frameWide, bool atlas) {
    if (!frameWide) {
        return kUploadRingSize;
    }
    return kFrameWideUploadRingSize + (atlas ? kPreparedVertexAtlasSize : 0);
}

constexpr size_t kPreparedVertexAtlasEntries = 512;
constexpr size_t kPreparedVertexBoundaryLimit = 1024;
constexpr uint32_t kImageHeapBlockSize = 64 * 1024 * 1024;
constexpr uint32_t kCodeHeapSize = 32 * 1024 * 1024;
constexpr uint32_t kReadbackSize = 8 * 1024 * 1024;
constexpr uint32_t kMaxImageDescriptors = 8192;
constexpr uint32_t kMaxTextureSize = 16384;
// 16 wrap pairs per filter mode, plus a dedicated ImGui sampler.
enum class SamplerFilter : uint8_t { Nearest, Linear, NativeMipNearest, NativeMipMinLinear, NativeMipLinear,
                                    AutoMipNearest, AutoMipLinear, Count };
constexpr uint32_t kImGuiSampler = 16 * static_cast<uint32_t>(SamplerFilter::Count);
constexpr uint32_t kNumSamplers = kImGuiSampler + 1;
constexpr uint32_t kSwapchainImages = 3;
// DKSH cache key: bump when the template conventions, uam or its patches change
constexpr const char* kShaderCacheTag = "ghostship-dk2/uam1.1.0-p7";

#include "fast/deko3d_shaders.inc"
// Temporary: shader debug visualisation for the texture investigation

uint64_t Fnv1a64(const void* data, size_t len, uint64_t h = 0xcbf29ce484222325ULL) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}

uint32_t AlignUp(uint32_t v, uint32_t a) {
    return (v + a - 1) & ~(a - 1);
}

struct HashPairU64 {
    size_t operator()(const std::pair<uint64_t, uint64_t>& p) const {
        return std::hash<uint64_t>{}(p.first * 0x9E3779B97F4A7C15ULL ^ p.second);
    }
};

void DkDebugCallback(void* userData, const char* context, DkResult result, const char* message) {
    // Release libdeko3d aborts on errors before calling us; the debug library calls us first.
    // stderr goes straight to the nxlink host (unbuffered), unlike the async logger
    fprintf(stderr, "[deko3d] %s (result %d): %s\n", context ? context : "?", (int)result, message ? message : "");
    SPDLOG_CRITICAL("deko3d: {} (result {}): {}", context ? context : "?", (int)result, message ? message : "");
    spdlog::default_logger()->flush();
    if (result != DkResult_Success) {
        svcSleepThread(1000000000ULL); // let the log reach the SD card / host before deko3d aborts
    }
}

// deko3d 0.5.0 bug: for an image whose level 0 has 6-8 rows of 8-row GOBs, the layout and the
// descriptor disagree about the tile height. Force the shrunk tile size the hardware will use.
// (Workaround documented by the SwitchWakerHD port.)
void ImageTileSizeFix(DkImageLayoutMaker& m, uint32_t rows) {
    if (m.flags & (DkImageFlags_PitchLinear | DkImageFlags_CustomTileSize | DkImageFlags_UsageVideo)) {
        return;
    }
    if (m.type != DkImageType_2D) {
        return;
    }
    const uint32_t gobs = (rows + rows / 2 + 7) / 8;
    uint32_t tile = gobs >= 16 ? 4 : gobs >= 8 ? 3 : gobs >= 4 ? 2 : gobs >= 2 ? 1 : 0;
    uint32_t shrunk = tile;
    while (shrunk && (8u << (shrunk - 1)) >= rows) {
        shrunk--;
    }
    if (shrunk == tile) {
        return;
    }
    m.flags |= DkImageFlags_CustomTileSize;
    m.tileSize = (DkTileSize)shrunk;
}

// ---------------------------------------------------------------------------------------------
// 2. GPU memory
// ---------------------------------------------------------------------------------------------

struct MemRing {
    DkMemBlock block = nullptr;
    uint8_t* cpu = nullptr;
    DkGpuAddr gpu = 0;
    uint32_t size = 0;
    uint32_t offset = 0;

    void Create(DkDevice dev, uint32_t sz, uint32_t flags) {
        DkMemBlockMaker m;
        dkMemBlockMakerDefaults(&m, dev, AlignUp(sz, DK_MEMBLOCK_ALIGNMENT));
        m.flags = flags;
        block = dkMemBlockCreate(&m);
        cpu = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(block));
        gpu = dkMemBlockGetGpuAddr(block);
        size = sz;
        offset = 0;
    }
    void Destroy() {
        if (block) {
            dkMemBlockDestroy(block);
            block = nullptr;
        }
    }
    // Returns the offset, or UINT32_MAX when full
    uint32_t Alloc(uint32_t sz, uint32_t align) {
        uint32_t off = AlignUp(offset, align);
        if (off + sz > size) {
            return UINT32_MAX;
        }
        offset = off + sz;
        return off;
    }
};

struct ImageAlloc {
    int32_t block = -1;
    uint32_t offset = 0;
    uint32_t size = 0;
    bool Valid() const {
        return block >= 0;
    }
};

// First-fit sub-allocator over big image memory blocks.
struct ImageHeap {
    struct Block {
        DkMemBlock mem;
        std::vector<std::pair<uint32_t, uint32_t>> freeList; // offset, size (sorted by offset)
    };
    DkDevice dev = nullptr;
    std::vector<Block> blocks;

    ImageAlloc Alloc(uint32_t size, uint32_t align) {
        size = AlignUp(size, align);
        for (int32_t bi = 0; bi < (int32_t)blocks.size(); bi++) {
            auto& fl = blocks[bi].freeList;
            for (size_t i = 0; i < fl.size(); i++) {
                uint32_t start = AlignUp(fl[i].first, align);
                uint32_t pad = start - fl[i].first;
                if (fl[i].second >= pad + size) {
                    uint32_t end = start + size;
                    uint32_t freeEnd = fl[i].first + fl[i].second;
                    std::vector<std::pair<uint32_t, uint32_t>> repl;
                    if (pad) {
                        repl.push_back({ fl[i].first, pad });
                    }
                    if (freeEnd > end) {
                        repl.push_back({ end, freeEnd - end });
                    }
                    fl.erase(fl.begin() + i);
                    fl.insert(fl.begin() + i, repl.begin(), repl.end());
                    return { bi, start, size };
                }
            }
        }
        uint32_t blockSize = std::max(kImageHeapBlockSize, AlignUp(size, DK_MEMBLOCK_ALIGNMENT));
        DkMemBlockMaker m;
        dkMemBlockMakerDefaults(&m, dev, blockSize);
        m.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        Block b;
        b.mem = dkMemBlockCreate(&m);
        b.freeList.push_back({ size, blockSize - size });
        blocks.push_back(std::move(b));
        SPDLOG_INFO("deko3d: image heap grew to {} blocks", blocks.size());
        return { (int32_t)blocks.size() - 1, 0, size };
    }

    void Free(const ImageAlloc& a) {
        if (!a.Valid()) {
            return;
        }
        auto& fl = blocks[a.block].freeList;
        auto it = std::lower_bound(fl.begin(), fl.end(), std::make_pair(a.offset, 0u));
        it = fl.insert(it, { a.offset, a.size });
        // merge with next
        auto next = it + 1;
        if (next != fl.end() && it->first + it->second == next->first) {
            it->second += next->second;
            fl.erase(next);
        }
        // merge with previous
        if (it != fl.begin()) {
            auto prev = it - 1;
            if (prev->first + prev->second == it->first) {
                prev->second += it->second;
                fl.erase(it);
            }
        }
    }

    DkMemBlock Mem(const ImageAlloc& a) const {
        return blocks[a.block].mem;
    }
};

// ---------------------------------------------------------------------------------------------
// 3. Shader compiler service
// ---------------------------------------------------------------------------------------------

enum ShaderCacheFlags : uint32_t {
    ShaderCacheOpened = 1,
    ShaderCacheBulkSized = 2,
    ShaderCacheHit = 4,
    ShaderCacheBulkRead = 8,
    ShaderCacheFallback = 16,
    ShaderCacheCompiled = 32,
    ShaderCachePrepared = 64,
};

struct ShaderCacheStageSample {
    uint64_t key;
    uint64_t getTicks;
    uint64_t hashPathTicks;
    uint64_t diskTicks;
    uint64_t compileTicks;
    uint32_t bytes;
    uint32_t flags;
};

constexpr size_t kShaderCacheMinBytes = 25;
constexpr std::streamoff kShaderCacheBulkMaxBytes = 1024 * 1024;

struct DkshHeader {
    uint32_t magic;
    uint32_t headerSize;
    uint32_t controlSize;
    uint32_t codeSize;
    uint32_t programOffset;
    uint32_t programCount;
};

struct DkshProgramPrefix {
    uint32_t type;
    uint32_t entryPoint;
    uint32_t registerCount;
    uint32_t constBufferOffset;
    uint32_t constBufferSize;
};

constexpr uint32_t kDkshMagic = 0x48534B44;
constexpr uint32_t kDkshProgramSize = 64;
constexpr uint32_t kDkshMaxCodeSize = kCodeHeapSize - DK_SHADER_CODE_UNUSABLE_SIZE;
constexpr uint32_t kDkshMaxFileSize = kDkshMaxCodeSize + DK_SHADER_CODE_ALIGNMENT;
static_assert(sizeof(DkshHeader) == 24 && sizeof(DkshProgramPrefix) == 20);

std::optional<DkshHeader> ParseDksh(std::span<const uint8_t> data, uam::Stage stage) {
    if (data.size() < sizeof(DkshHeader) || data.size() > kDkshMaxFileSize) {
        return std::nullopt;
    }
    DkshHeader header;
    memcpy(&header, data.data(), sizeof(header));
    if (header.magic != kDkshMagic || header.headerSize != sizeof(header) ||
        header.controlSize != DK_SHADER_CODE_ALIGNMENT || header.controlSize > data.size() || header.codeSize == 0 ||
        header.codeSize > kDkshMaxCodeSize || header.codeSize % DK_SHADER_CODE_ALIGNMENT != 0 ||
        header.codeSize != data.size() - header.controlSize || header.programCount != 1 ||
        header.programOffset < header.headerSize || header.programOffset % alignof(uint32_t) != 0 ||
        header.programOffset > header.controlSize - kDkshProgramSize) {
        return std::nullopt;
    }

    DkshProgramPrefix program;
    memcpy(&program, data.data() + header.programOffset, sizeof(program));
    const uint32_t expectedType = stage == uam::Stage::Vertex ? 0 : 1;
    constexpr uint32_t minProgramSize = 80 + sizeof(uint64_t);
    if (program.type != expectedType || program.entryPoint >= header.codeSize || program.entryPoint % 16 != 0 ||
        minProgramSize > header.codeSize - program.entryPoint || program.registerCount < 4 ||
        program.registerCount > 255 || program.constBufferOffset > header.codeSize ||
        program.constBufferOffset % DK_SHADER_CODE_ALIGNMENT != 0 ||
        program.constBufferSize > header.codeSize - program.constBufferOffset) {
        return std::nullopt;
    }
    return header;
}

// An empty value is a positively rejected file. No value means the file could
// not be read and must not be removed merely to make room for a replacement.
std::optional<std::vector<uint8_t>> ReadCachedDksh(const std::string& path, uam::Stage stage) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    const auto size = static_cast<std::streamoff>(stream.tellg());
    if (size < 0) {
        return std::nullopt;
    }
    if (size < static_cast<std::streamoff>(sizeof(DkshHeader)) || size > kDkshMaxFileSize) {
        return std::vector<uint8_t>{};
    }
    std::vector<uint8_t> data(static_cast<size_t>(size));
    stream.seekg(0);
    if (!stream.read(reinterpret_cast<char*>(data.data()), size)) {
        return std::nullopt;
    }
    if (!ParseDksh(data, stage)) {
        return std::vector<uint8_t>{};
    }
    return data;
}

std::optional<std::vector<uint8_t>> TryReadShaderCacheBulk(std::istream& stream, uint32_t& flags) {
    // The seek returns the size on the same open handle. A rejected initial
    // seek leaves the unread stream at its original position (e.g. a pipe).
    const std::streamoff size = stream.rdbuf()->pubseekoff(0, std::ios::end, std::ios::in);
    if (size < 0) {
        return std::nullopt;
    }

    stream.seekg(0, std::ios::beg);
    if (stream && size >= static_cast<std::streamoff>(kShaderCacheMinBytes) && size <= kShaderCacheBulkMaxBytes) {
        flags |= ShaderCacheBulkSized;
        std::vector<uint8_t> data(static_cast<size_t>(size));
        if (stream.read(reinterpret_cast<char*>(data.data()), size) &&
            stream.peek() == std::char_traits<char>::eof() && stream.eof() && !stream.bad()) {
            flags |= ShaderCacheBulkRead;
            return data;
        }

        stream.clear();
        stream.seekg(0, std::ios::beg);
    }
    return std::nullopt;
}

std::vector<uint8_t> ReadShaderCache(const std::string& path, bool bulk, uint32_t& flags) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        return {};
    }
    flags |= ShaderCacheOpened;
    if (bulk) {
        if (auto data = TryReadShaderCacheBulk(stream, flags)) {
            return std::move(*data);
        }
        flags |= ShaderCacheFallback;
        if (!stream) {
            stream.close();
            stream.open(path, std::ios::binary);
            if (!stream) {
                return {};
            }
        }
    }
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
}

bool InstallCachedDksh(const std::string& path, std::span<const uint8_t> data, uam::Stage stage) {
    if (!ParseDksh(data, stage)) {
        return false;
    }
    std::string temporary = path + ".tmp.XXXXXX";
    const int fd = mkstemp(temporary.data());
    if (fd < 0) {
        return false;
    }

    bool written = false;
    if (auto* stream = fdopen(fd, "wb")) {
        const bool complete = fwrite(data.data(), 1, data.size(), stream) == data.size();
        const bool closed = fclose(stream) == 0;
        written = complete && closed;
    } else {
        close(fd);
    }
    if (written && rename(temporary.c_str(), path.c_str()) == 0) {
        return true;
    }

    if (written && errno == EEXIST) {
        auto existing = ReadCachedDksh(path, stage);
        if (existing && !existing->empty()) {
            unlink(temporary.c_str());
            return true;
        }
        if (existing && unlink(path.c_str()) == 0 && rename(temporary.c_str(), path.c_str()) == 0) {
            return true;
        }
    }

    unlink(temporary.c_str());
    return false;
}

struct ShaderCacheSample {
    uint64_t id0;
    uint64_t id1;
    uint64_t startTick;
    uint64_t totalTicks;
    uint64_t vertexBuildTicks;
    uint64_t fragmentBuildTicks;
    uint64_t loadTicks;
    uint32_t push;
    uint16_t slot;
    uint8_t cacheCase;
    uint8_t valid;
    ShaderCacheStageSample vertex;
    ShaderCacheStageSample fragment;
};

#ifndef GHOSTSHIP_SWITCH_TRACE
struct ShaderCacheWitnessHeader {
    char magic[8];
    uint32_t version;
    uint32_t recordBytes;
    uint64_t frequency;
};

static_assert(sizeof(ShaderCacheWitnessHeader) == 24);
static_assert(sizeof(ShaderCacheSample) == 160);

constexpr size_t kShaderCacheWitnessLimit = 1024;
std::array<ShaderCacheSample, 256> shaderCacheSamples;
size_t shaderCachePending = 0;
size_t shaderCacheCount = 0;
bool shaderCacheOverflow = false;
int shaderCacheOutput = -1;
off_t shaderCacheCommitted = 0;

ShaderCacheSample* BeginShaderCacheSample(uint64_t id0, uint64_t id1, bool bulk) {
    if (shaderCacheOutput < 0 || shaderCacheOverflow || !gPhaseWitnessEnabled || gPhaseWitnessSlot == PhaseNoSlot) {
        return nullptr;
    }

    auto& sample = shaderCacheSamples[shaderCachePending++];
    sample = {};
    sample.push = gPhaseWitnessPush;
    sample.slot = gPhaseWitnessSlot;
    sample.startTick = armGetSystemTick();
    if (shaderCachePending == shaderCacheSamples.size() || shaderCacheCount == kShaderCacheWitnessLimit) {
        sample.cacheCase = UINT8_MAX;
        shaderCacheOverflow = true;
        return nullptr;
    }

    ++shaderCacheCount;
    sample.id0 = id0;
    sample.id1 = id1;
    sample.cacheCase = bulk;
    return &sample;
}

bool WriteShaderCacheBytes(const void* data, size_t size) {
    // Keep each FS transfer below the observed 1 KiB cutoff. Alignment
    // keeps retries and full transfers on the same guest memory page.
    alignas(512) uint8_t scratch[512];
    const auto* source = static_cast<const uint8_t*>(data);
    while (size > 0) {
        const size_t chunk = std::min(size, sizeof(scratch));
        memcpy(scratch, source, chunk);
        size_t sent = 0;
        unsigned interrupted = 0;
        while (sent < chunk) {
            const auto written = ::write(shaderCacheOutput, scratch + sent, chunk - sent);
            if (written < 0 && errno == EINTR && ++interrupted < 8) {
                continue;
            }
            if (written <= 0) {
                if (!written) {
                    errno = EIO;
                }
                return false;
            }
            interrupted = 0;
            sent += static_cast<size_t>(written);
        }
        source += chunk;
        size -= chunk;
    }
    return true;
}

void CommitShaderCacheBytes(const void* data, size_t size) {
    if (!size) {
        return;
    }
    if (WriteShaderCacheBytes(data, size) && ::fsync(shaderCacheOutput) == 0) {
        shaderCacheCommitted += static_cast<off_t>(size);
        return;
    }

    const int error = errno;
    const bool restored = ::ftruncate(shaderCacheOutput, shaderCacheCommitted) == 0 &&
                          ::fsync(shaderCacheOutput) == 0;
    ::close(shaderCacheOutput);
    shaderCacheOutput = -1;
    SPDLOG_WARN("deko3d: shader stage witness stopped at {} bytes (errno {}, prefix restored {})",
                shaderCacheCommitted, error, restored);
}

void WriteShaderCacheSamples() {
    const size_t count = shaderCachePending;
    shaderCachePending = 0;
    CommitShaderCacheBytes(shaderCacheSamples.data(), count * sizeof(ShaderCacheSample));
}
#endif

// uam is not reentrant and recurses deeply (Mesa's GLSL front end, nv50_ir): it runs on one
// thread with an 8 MB stack. Callers block until their shader is ready; compiled shaders are
// cached on the SD card so each combiner is compiled once per install.
class ShaderCompiler {
  public:
    void Start() {
        auto* marker = std::fopen("./render96-shader-cache-bulk.on", "rb");
        mBulkRead = marker != nullptr;
        if (marker) {
            std::fclose(marker);
        }
#ifdef GHOSTSHIP_BUILTIN_SHADER_READY
        marker = std::fopen("./render96-builtin-shader-ready.on", "rb");
        mPreparedEnabled = marker != nullptr;
        if (marker) {
            std::fclose(marker);
        }
#endif
        mCacheDir = Ship::Context::GetPathRelativeToAppDirectory("cache/dksh");
        std::error_code ec;
        std::filesystem::create_directories(mCacheDir, ec);
        Result rc = threadCreate(&mThread, &ShaderCompiler::ThreadEntry, this, nullptr, 8 * 1024 * 1024, 0x3B, -2);
        if (R_FAILED(rc)) {
            SPDLOG_CRITICAL("deko3d: cannot create the shader compiler thread (0x{:x})", rc);
            return;
        }
        rc = threadStart(&mThread);
        if (R_FAILED(rc)) {
            threadClose(&mThread);
            SPDLOG_CRITICAL("deko3d: cannot start the shader compiler thread (0x{:x})", rc);
            return;
        }
        mStarted = true;
    }

    void Stop() {
        if (!mStarted) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mJob = Job::Stopping;
        }
        mCv.notify_all();
        threadWaitForExit(&mThread);
        threadClose(&mThread);
        mStarted = false;
    }

    // Returns the DKSH bytes for this stage and source, or an empty vector on failure.
    bool BulkReadEnabled() const { return mBulkRead; }

    std::vector<uint8_t> Get(uam::Stage stage, const std::string& glsl, ShaderCacheStageSample* sample = nullptr) {
        const uint64_t startTick = sample ? armGetSystemTick() : 0;
        const char stageTag = stage == uam::Stage::Vertex ? 'v' : 'f';
        uint64_t key = Fnv1a64(kShaderCacheTag, strlen(kShaderCacheTag));
        key = Fnv1a64(&stageTag, 1, key);
        key = Fnv1a64(glsl.data(), glsl.size(), key);
        const std::string path = CachePath(key);
        const uint64_t diskStart = sample ? armGetSystemTick() : 0;
        if (sample) {
            sample->key = key;
            sample->hashPathTicks = diskStart - startTick;
        }

#ifdef GHOSTSHIP_SWITCH_TRACE
        const uint64_t traceStage = stage == uam::Stage::Vertex ? 1 : 2;
        SwitchTraceEvent("shader_cache_begin", key, traceStage, 0);
#endif
        {
            uint32_t flags = 0;
            auto data = ReadShaderCache(path, mBulkRead, flags);
            const bool hit = ParseDksh(data, stage).has_value();
            if (sample) {
                sample->diskTicks = armGetSystemTick() - diskStart;
                sample->flags = flags;
            }
            if (hit) {
#ifdef GHOSTSHIP_SWITCH_TRACE
                SwitchTraceEvent("shader_cache_end", key, traceStage, 1);
                SwitchTraceEvent("shader_hit", key, traceStage, data.size());
#endif
                if (sample) {
                    sample->flags |= ShaderCacheHit;
                }
                return data;
            }
        }

#ifdef GHOSTSHIP_SWITCH_TRACE
        SwitchTraceEvent("shader_cache_end", key, traceStage, 0);
        SwitchTraceEvent("shader_miss", key, traceStage, 0);
#endif
        if (!mStarted) {
            return {};
        }
        std::unique_lock<std::mutex> lock(mMutex);
        mJobStage = stage;
        mJobSource = &glsl;
        mJob = Job::Queued;
#ifdef GHOSTSHIP_SWITCH_TRACE
        SwitchTraceEvent("shader_wait_begin", key, traceStage, 0);
#endif
        mCv.notify_all();
        mCv.wait(lock, [this] { return mJob == Job::Done; });
        std::vector<uint8_t> result = std::move(mJobResult);
#ifdef GHOSTSHIP_SWITCH_TRACE
        if (SwitchTraceEnabled()) {
            SwitchTraceEventAt("shader_compile_begin", SwitchTraceNsFromTick(mJobStart), key, traceStage, 0);
            SwitchTraceEventAt("shader_compile_end", SwitchTraceNsFromTick(mJobEnd), key, traceStage, !result.empty());
            SwitchTraceEvent("shader_wait_end", key, traceStage, 0);
        }
#endif
        if (sample) {
            sample->compileTicks = mJobCompileTicks;
            sample->flags |= ShaderCacheCompiled;
        }
        mJob = Job::Idle;
        lock.unlock();

        if (result.empty()) {
            return {};
        }
        if (!ParseDksh(result, stage)) {
            SPDLOG_ERROR("deko3d: compiler returned malformed DKSH for {}", path);
            return {};
        }
        {
#ifdef GHOSTSHIP_SWITCH_TRACE
            const SwitchTraceSpan store("shader_store_begin", "shader_store_end", key, traceStage);
#endif
            if (!InstallCachedDksh(path, result, stage)) {
                SPDLOG_WARN("deko3d: failed to install shader cache entry {}", path);
            }
        }
        return result;
    }

#ifdef GHOSTSHIP_BUILTIN_SHADER_READY
    bool PreparedEnabled() const { return mPreparedEnabled; }

    std::vector<uint8_t> GetPrepared(uint64_t key, std::span<const char> expected,
                                     ShaderCacheStageSample* sample) const {
        const uint64_t start = sample ? armGetSystemTick() : 0;
        const std::string path = CachePath(key);
        const uint64_t diskStart = sample ? armGetSystemTick() : 0;
        uint32_t flags = 0;
        auto bytes = ReadShaderCache(path, mBulkRead, flags);
        if (bytes.size() != expected.size() || memcmp(bytes.data(), expected.data(), expected.size()) != 0) {
            return {};
        }
        if (sample) {
            const uint64_t finish = armGetSystemTick();
            *sample = { key, finish - start, diskStart - start, finish - diskStart, 0,
                        static_cast<uint32_t>(bytes.size()), flags | ShaderCacheHit | ShaderCachePrepared };
        }
        return bytes;
    }
#endif

  private:
    std::string CachePath(uint64_t key) const {
        char name[32];
        snprintf(name, sizeof(name), "%016llx.dksh", (unsigned long long)key);
        return mCacheDir + "/" + name;
    }

    static void ThreadEntry(void* arg) {
        static_cast<ShaderCompiler*>(arg)->Run();
    }

    void Run() {
        uam::init(true);
        SPDLOG_INFO("deko3d: uam ready");
        while (true) {
            std::unique_lock<std::mutex> lock(mMutex);
            mCv.wait(lock, [this] { return mJob == Job::Queued || mJob == Job::Stopping; });
            if (mJob == Job::Stopping) {
                uam::shutdown();
                return;
            }
            mJob = Job::Compiling;
            const uam::Stage stage = mJobStage;
            const std::string* src = mJobSource;
            lock.unlock();

            const uint64_t t0 = armGetSystemTick();
            uam::Result r = uam::compile(stage, src->c_str());
            const uint64_t t1 = armGetSystemTick();
            const double ms = armTicksToNs(t1 - t0) / 1e6;
            if (!r.ok) {
                SPDLOG_ERROR("deko3d: shader compile failed ({} ms):\n{}\n--- source ---\n{}", ms, r.log, *src);
            } else {
                SPDLOG_INFO("deko3d: compiled {} shader in {:.1f} ms ({} bytes)",
                            stage == uam::Stage::Vertex ? "vertex" : "fragment", ms, r.dksh.size());
                if (!r.log.empty()) {
                    SPDLOG_WARN("deko3d: uam: {}", r.log);
                }
            }

            lock.lock();
            mJobCompileTicks = t1 - t0;
#ifdef GHOSTSHIP_SWITCH_TRACE
            mJobStart = t0;
            mJobEnd = t1;
#endif
            mJobResult = r.ok ? std::move(r.dksh) : std::vector<uint8_t>();
            mJob = Job::Done;
            mCv.notify_all();
        }
    }

    Thread mThread{};
    bool mStarted = false;
    bool mBulkRead = false;
#ifdef GHOSTSHIP_BUILTIN_SHADER_READY
    bool mPreparedEnabled = false;
#endif
    std::string mCacheDir;
    std::mutex mMutex;
    std::condition_variable mCv;
    // The single job slot (one caller at a time: the render thread).
    //   Idle -> Queued (Get) -> Compiling (worker) -> Done (worker) -> Idle (Get takes the result)
    enum class Job : uint8_t { Idle, Queued, Compiling, Done, Stopping };
    Job mJob = Job::Idle;
    uam::Stage mJobStage = uam::Stage::Vertex;
    const std::string* mJobSource = nullptr;
    std::vector<uint8_t> mJobResult;
    uint64_t mJobCompileTicks = 0;
#ifdef GHOSTSHIP_SWITCH_TRACE
    uint64_t mJobStart = 0;
    uint64_t mJobEnd = 0;
#endif
};

#ifdef GHOSTSHIP_BUILTIN_SHADER_READY
struct PreparedShaderStage {
    uint64_t key;
    uint32_t offset;
    uint32_t bytes;
};

struct PreparedShaderProgram {
    uint64_t id0;
    uint64_t id1;
    uint16_t vertex;
    uint16_t fragment;
};

#include "fast/backends/deko3d_builtin_ready_data.inc"

struct PreparedShaderBinaries {
    std::vector<uint8_t> vertex;
    std::vector<uint8_t> fragment;
};

std::optional<PreparedShaderBinaries> ReadPreparedBuiltinProgram(
    const ShaderCompiler& compiler, const std::pair<uint64_t, uint64_t>& key, bool stale,
    ShaderCacheStageSample* vertexSample, ShaderCacheStageSample* fragmentSample) {
    if (!compiler.PreparedEnabled() || stale || ShaderIdUnmask(key.second) != -1) {
        return std::nullopt;
    }
    const auto it = std::lower_bound(
        std::begin(kPreparedPrograms), std::end(kPreparedPrograms), key,
        [](const PreparedShaderProgram& program, const auto& target) {
            return std::pair(program.id0, program.id1) < target;
        });
    if (it == std::end(kPreparedPrograms) || std::pair(it->id0, it->id1) != key || gfx_get_shader(-1)) {
        return std::nullopt;
    }

    const auto read = [&](uint16_t index, ShaderCacheStageSample* sample) {
        const auto& stage = kPreparedStages[index];
        return compiler.GetPrepared(stage.key, { kPreparedDksh + stage.offset, stage.bytes }, sample);
    };
    ShaderCacheStageSample vertex{};
    ShaderCacheStageSample fragment{};
    auto vs = read(it->vertex, vertexSample ? &vertex : nullptr);
    if (vs.empty()) {
        return std::nullopt;
    }
    auto fs = read(it->fragment, fragmentSample ? &fragment : nullptr);
    if (fs.empty()) {
        return std::nullopt;
    }
    if (vertexSample) {
        *vertexSample = vertex;
    }
    if (fragmentSample) {
        *fragmentSample = fragment;
    }
    return PreparedShaderBinaries{ std::move(vs), std::move(fs) };
}
#endif

// ---------------------------------------------------------------------------------------------
// Resource records
// ---------------------------------------------------------------------------------------------

struct ShaderProgramDk {
    uint64_t id0 = 0, id1 = 0;
    uint8_t numInputs = 0;
    bool usedTextures[SHADER_MAX_TEXTURES] = {};
    DkShader vs{}, fs{};
    bool valid = false;
    bool stale = false;
    DkVtxAttribState attribs[16] = {};
    uint32_t numAttribs = 0;
    uint32_t stride = 0;
};

// A texture slot (index = texture id = image descriptor slot) goes through:
//   free (!allocated) -> allocated, no image -> hasImage (re-uploaded any number of times)
//   -> DeleteTexture: reset to free at once, but the id and the image memory only return to their
//      pools when the frame slot that may still use them comes round again (DeferredFree).
// isFramebuffer slots belong to a FramebufferDk and are never deleted through DeleteTexture.
struct TextureDk {
    bool allocated = false;
    bool hasImage = false;
    DkImage image{};
    ImageAlloc mem;
    uint32_t width = 0, height = 0;
    uint8_t sampler = 0;
    uint8_t mipLevels = 1;
    bool autoMipmap = false;
    int filtering = FILTER_NONE;
    bool isFramebuffer = false;
    uint64_t lastUseSerial = 0; // barrier epoch in which a draw last sampled it
};

struct FramebufferDk {
    uint32_t width = 0, height = 0;
    bool invertY = false;
    bool hasDepth = false;
    DkImage color{};
    ImageAlloc colorMem;
    bool hasColor = false;
    DkImage depth{};
    ImageAlloc depthMem;
    bool hasDepthImage = false;
    uint32_t texId = 0; // texture slot that samples this framebuffer's colour
};

// std140 layout shared with shaders/deko3d/include/common.glsli.
// The host and GLSL structs are sized so one uploaded block can be bound
// to both stages and kept GPU-visible until the frame slot's fence signals.
struct alignas(16) FrameUniforms {
    int32_t frameCount = 0;
    float noiseScale = 1.0f;
    float unused[2]{};
};

struct alignas(16) DrawUniforms {
    int32_t textureFiltering[8]{};
    float misc[4]{};
    CombinerUniforms combiner{};
    CustomUniforms custom{};
};

static_assert(sizeof(FrameUniforms) == 16);
static_assert(sizeof(DrawUniforms) == 16 * 52);
static_assert(sizeof(LightingUniforms) == 16 * 108);
static_assert(sizeof(TransformUniforms) == 16 * 33);

struct DeferredFree {
    ImageAlloc mem;
    uint32_t texId = 0; // texture slot to return to the free list (0 = none)
};

struct FrameSlot {
    DkMemBlock cmdMem = nullptr;
    std::vector<DkMemBlock> extraCmdMem;
    std::vector<uint32_t> extraCmdSizes;
    uint32_t extraCmdUsed = 0;
    MemRing upload;
    DkFence fence{};
    bool submitted = false;
    std::vector<DeferredFree> deferred;
};

// Where the renderer is in its frame cycle; decides where commands may go.
//   Idle:      between EndFrame and StartFrame. No command list is open and the previous frame
//              may still be running on the GPU: nothing may be recorded, texture uploads are
//              queued (pendingUploads) and descriptors are written straight to memory.
//   Recording: StartFrame..EndFrame, commands go to the frame slot's list.
//   Immediate: a read-back asked for while Idle, on its own small command list.
//   Idle -> Recording -> Idle;  Idle -> Immediate -> Idle
enum class FramePhase : uint8_t { Idle, Recording, Immediate };

// Barrier owed before the next draw. Ordered: a stronger request replaces a weaker one.
enum class Barrier : uint8_t { None, Fragments, Full };

// ImGui renderer resources. Failed is final: the shaders did not compile and will not next
// frame either, so the UI is skipped instead of retrying every frame.
enum class ImGuiState : uint8_t { Uninitialized, Ready, Failed };

// deko3d texture slots use only the low 32 bits of ImTextureID. Tag the
// main game quad alone so UI and previews of any texture use the stock shader.
constexpr uintptr_t kCrtGameImageBit = uintptr_t{1} << 32;
constexpr uint8_t kCrtFragmentDksh[] = {
#include "shaders/deko3d_crt.inc"
};

constexpr const char* kImGuiVs = R"(#version 460
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aUv;
layout(location = 2) in vec4 aColor;
layout(location = 0) out vec2 vUv;
layout(location = 1) out vec4 vColor;
layout(std140, binding = 0) uniform ImGuiParams { vec4 uScaleTranslate; };
void main() {
    vUv = aUv;
    vColor = aColor;
    gl_Position = vec4(aPos * uScaleTranslate.xy + uScaleTranslate.zw, 0.0, 1.0);
}
)";

constexpr const char* kImGuiFs = R"(#version 460
layout(location = 0) in vec2 vUv;
layout(location = 1) in vec4 vColor;
layout(location = 0) out vec4 outColor;
layout(binding = 0) uniform sampler2D uTex;
void main() {
    outColor = vColor * texture(uTex, vUv);
}
)";

} // namespace

#ifndef GHOSTSHIP_SWITCH_TRACE
void ShaderCacheWitnessStart() {
    auto* marker = std::fopen("./render96-shader-cache-stages.on", "rb");
    if (!marker) {
        return;
    }
    std::fclose(marker);
    shaderCacheOutput = ::open("./render96-shader-cache-stages.bin", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (shaderCacheOutput < 0) {
        return;
    }

    shaderCacheCommitted = 0;
    shaderCacheCount = 0;
    shaderCacheOverflow = false;
    const ShaderCacheWitnessHeader header{
        {'G', 'S', 'D', 'S', 'H', 'A', 'D', '\0'}, 1, sizeof(ShaderCacheSample), armGetSystemTickFreq()};
    CommitShaderCacheBytes(&header, sizeof(header));
}

void ShaderCacheWitnessFlush() {
    if (shaderCacheOutput < 0) {
        return;
    }
    WriteShaderCacheSamples();
    if (shaderCacheOverflow) {
        ShaderCacheWitnessStop();
    }
}

void ShaderCacheWitnessStop() {
    if (shaderCacheOutput < 0) {
        return;
    }
    WriteShaderCacheSamples();
    if (shaderCacheOutput >= 0) {
        ::close(shaderCacheOutput);
        shaderCacheOutput = -1;
    }
}
#endif

// ---------------------------------------------------------------------------------------------
// 4. Impl
// ---------------------------------------------------------------------------------------------

struct GfxRenderingAPIDeko3d::Impl {
    DkDevice device = nullptr;
    DkQueue queue = nullptr;
    DkCmdBuf cmdbuf = nullptr;
    FrameSlot slots[kMaxFrameSlots];
    uint32_t frameSlotCount = kDefaultFrameSlots;
#ifdef GHOSTSHIP_SWITCH_TRACE
    uint64_t deferredBytes = 0;
    uint64_t deferredDraws = 0;
    uint64_t geometryBytes = 0;
#endif
    uint32_t frameIndex = 0; // monotonic
    FrameSlot* cur = nullptr;
    FramePhase phase = FramePhase::Idle;
    bool Recording() const {
        return phase == FramePhase::Recording;
    }

    // Uploads asked for between frames (ImGui windows load their images while building the UI,
    // before the renderer opens a frame): kept here and done at the start of the next frame.
    struct PendingUpload {
        uint32_t texId;
        uint32_t width, height;
        uint32_t level, totalLevels;
        bool autoMipmap;
        std::vector<uint8_t> rgba;
    };
    std::vector<PendingUpload> pendingUploads;

    ImageHeap images;
    struct PreparedVertexPacket {
        std::shared_ptr<const std::vector<float>> payload;
        std::vector<uint8_t> boundaries;
        uint32_t offset = 0;
        uint32_t bytes = 0;
        uint32_t prefix = 0;
        uint32_t stride = 0;
    };
    MemRing preparedVertexAtlas;
    std::unordered_map<const std::vector<float>*, std::array<PreparedVertexPacket, 2>> preparedVertexPackets;
    size_t preparedVertexPacketCount = 0;
    uint64_t preparedVertexHits = 0;
    uint64_t preparedVertexBytes = 0;
    uint64_t preparedVertexAudits = 0;
    uint64_t preparedVertexInserts = 0;
    bool stagingPrefixEnabled = false;
    bool frameFenceBeforePresent = false;
    bool stagingPrefixSubmitted = false;
    bool preparedVertexEnabled = false;
    bool preparedVertexVerify = false;
    uint32_t firstRingHighWater = 0;

    MemRing codeHeap;
    MemRing descMem; // image descriptors, then sampler descriptors
    DkGpuAddr imageDescAddr = 0;
    DkGpuAddr samplerDescAddr = 0;
    MemRing readback;
    DkMemBlock immCmdMem = nullptr; // command memory for read-backs outside a frame

    explicit Impl(std::shared_ptr<Ship::ConsoleVariable> consoleVariable,
                  std::shared_ptr<Ship::ResourceManager> resources)
        : cvars(std::move(consoleVariable)), resourceManager(std::move(resources)) {
    }

    std::shared_ptr<Ship::ConsoleVariable> cvars;
    std::shared_ptr<Ship::ResourceManager> resourceManager;
    ShaderCompiler compiler;

    // swapchain / framebuffer 0
    DkSwapchain swapchain = nullptr;
    DkImage swapImages[kSwapchainImages]{};
    ImageAlloc swapMem[kSwapchainImages];
    int swapSlot = -1;
    uint32_t swapWidth = 0, swapHeight = 0;
    bool vsync = true;

    std::vector<FramebufferDk> fbs;
    int curFb = 0;

    std::vector<TextureDk> textures; // index = texture id = image descriptor slot
    std::vector<uint32_t> freeTexIds;
    int curTile = 0;
    uint32_t curTexIds[SHADER_MAX_TEXTURES] = {};

    std::unordered_map<std::pair<uint64_t, uint64_t>, ShaderProgramDk, HashPairU64> programs;
    ShaderProgramDk* curProg = nullptr;
    ShaderProgramDk* boundProg = nullptr;

    // Per-draw UBOs come from the same fence-owned upload ring as vertices.
    // The graphics API signals dirty state; a new command list or ImGui pass
    // invalidates the bound state independently of the incoming uniforms.
    FrameUniforms frameUniforms{};
    DrawUniforms drawUniforms{};
    uint32_t uniformBindMask = 0;
    bool frameUniformsDirty = true;
    bool drawUniformsDirty = true;

    // pipeline-ish state
    bool depthTest = false, depthMask = false, decal = false, strictDecal = false, useAlpha = false;
    int8_t boundDepthState = -1, boundBlend = -1;
    int boundRasterKey = -1;
    float boundSlopeBias = 0.0f;
    DkFace cullFace = DkFace_None;
    int vpX = 0, vpY = 0, vpW = 0, vpH = 0;
    int scX = 0, scY = 0, scW = 0, scH = 0;
    bool viewportDirty = true, scissorDirty = true;
    bool shadersDirty = true, texturesDirty = true;
    DkResHandle boundHandles[SHADER_MAX_TEXTURES] = {};
    bool shaderCodeDirty = false;
    // Copies (texture uploads) run on the copy engine and blits on the 2D engine: a Fragments
    // barrier only waits for 3D work, so their results need a Full barrier before sampling.
    Barrier pendingBarrier = Barrier::None;
    uint64_t barrierEpoch = 1;

    FilteringMode filterMode = FILTER_THREE_POINT;
    int frameCount = 0;

    // ImGui
    ImGuiState imguiState = ImGuiState::Uninitialized;
    ShaderProgramDk imguiProg;
    DkShader crtFragment{};
    bool crtShaderChecked = false;
    bool crtShaderReady = false;
    bool crtFilterEnabled = false;
    uint32_t imguiFontTex = 0;

    // ------------------------------------------------------------------ setup

    void Init() {
        DkDeviceMaker dm;
        dkDeviceMakerDefaults(&dm);
        dm.cbDebug = DkDebugCallback;
        // OpenGL conventions for depth (clip z in -1..1). Window origin upper-left: see the header.
        dm.flags = DkDeviceFlags_DepthMinusOneToOne | DkDeviceFlags_OriginUpperLeft;
        device = dkDeviceCreate(&dm);

        DkQueueMaker qm;
        dkQueueMakerDefaults(&qm, device);
        qm.flags = DkQueueFlags_Graphics | DkQueueFlags_DisableZcull;
        queue = dkQueueCreate(&qm);

        DkCmdBufMaker cm;
        dkCmdBufMakerDefaults(&cm, device);
        cm.userData = this;
        cm.cbAddMem = &Impl::AddCmdMem;
        cmdbuf = dkCmdBufCreate(&cm);

        // Select upload depth at startup. Swapchain images and presentation
        // order are independent of the command and upload slot count.
        frameSlotCount = kDefaultFrameSlots;
        if (FILE* flag = fopen("./three-upload-slots.on", "r")) {
            fclose(flag);
            frameSlotCount = kMaxFrameSlots;
        }
        if (FILE* flag = fopen("./deko3d-frame-fence-before-present.on", "r")) {
            fclose(flag);
            frameFenceBeforePresent = true;
            SPDLOG_INFO("deko3d frame-slot fence before present: enabled");
        }
        bool frameWideStaging = false;
        if (FILE* flag = fopen("./deko3d-frame-wide-staging.on", "r")) {
            fclose(flag);
            frameWideStaging = true;
            if (FILE* prefix = fopen("./deko3d-staging-prefix.on", "r")) {
                fclose(prefix);
                stagingPrefixEnabled = true;
            }
        }
        if (FILE* flag = fopen("./fast3d-prepared-vertex-atlas.on", "r")) {
            fclose(flag);
            preparedVertexEnabled = true;
        }
        for (uint32_t index = 0; index < frameSlotCount; ++index) {
            auto& s = slots[index];
            DkMemBlockMaker m;
            dkMemBlockMakerDefaults(&m, device, kCmdMemSize);
            m.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
            s.cmdMem = dkMemBlockCreate(&m);
            const uint32_t backingSize = UploadBackingSize(frameWideStaging, index == 0 && preparedVertexEnabled);
            s.upload.Create(device, backingSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        }

        if (preparedVertexEnabled) {
            auto& upload = slots[0].upload;
            upload.size -= kPreparedVertexAtlasSize;
            preparedVertexAtlas.cpu = upload.cpu + upload.size;
            preparedVertexAtlas.gpu = upload.gpu + upload.size;
            preparedVertexAtlas.size = kPreparedVertexAtlasSize;
            if (FILE* verify = fopen("./fast3d-prepared-vertex-atlas-verify.on", "r")) {
                fclose(verify);
                preparedVertexVerify = true;
            }
        }

        if (frameWideStaging) {
            const auto atlasBytes = preparedVertexAtlas.size;
            SPDLOG_INFO("deko3d frame staging: wide={} slots={} slot0={} other={} atlas={} backing_total={}",
                        frameWideStaging, frameSlotCount, slots[0].upload.size, slots[1].upload.size, atlasBytes,
                        slots[0].upload.size + atlasBytes + (frameSlotCount - 1) * slots[1].upload.size);
            SPDLOG_INFO("deko3d staging prefix: enabled={}", stagingPrefixEnabled);
        }

        images.dev = device;
        codeHeap.Create(device, kCodeHeapSize,
                        DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code);
        const uint32_t imgDescBytes = kMaxImageDescriptors * sizeof(DkImageDescriptor);
        const uint32_t smpDescBytes = kNumSamplers * sizeof(DkSamplerDescriptor);
        descMem.Create(device, imgDescBytes + smpDescBytes, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        imageDescAddr = descMem.gpu;
        samplerDescAddr = descMem.gpu + imgDescBytes;
        memset(descMem.cpu, 0, imgDescBytes + smpDescBytes);
        readback.Create(device, kReadbackSize, DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuUncached);
        {
            DkMemBlockMaker m;
            dkMemBlockMakerDefaults(&m, device, 256 * 1024);
            m.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
            immCmdMem = dkMemBlockCreate(&m);
        }

        // All sampler states Fast3D can ask for, written once
        auto* smp = reinterpret_cast<DkSamplerDescriptor*>(descMem.cpu + imgDescBytes);
        static const DkWrapMode wraps[4] = { DkWrapMode_Repeat, DkWrapMode_MirroredRepeat, DkWrapMode_ClampToEdge,
                                             DkWrapMode_MirrorClampToEdge };
        for (uint32_t i = 0; i < kImGuiSampler; i++) {
            DkSampler s;
            dkSamplerDefaults(&s);
            const auto filter = static_cast<SamplerFilter>(i / 16);
            const bool linear = filter == SamplerFilter::Linear || filter == SamplerFilter::NativeMipLinear ||
                                filter == SamplerFilter::AutoMipLinear;
            s.magFilter = linear ? DkFilter_Linear : DkFilter_Nearest;
            s.minFilter = filter == SamplerFilter::NativeMipMinLinear ? DkFilter_Linear : s.magFilter;
            if (filter == SamplerFilter::AutoMipNearest || filter == SamplerFilter::AutoMipLinear) {
                s.mipFilter = DkMipFilter_Linear;
                s.maxAnisotropy = 8.0f;
                s.lodBias = -0.5f;
            } else if (filter >= SamplerFilter::NativeMipNearest) {
                s.mipFilter = DkMipFilter_Nearest;
            } else {
                s.mipFilter = DkMipFilter_None;
            }
            s.wrapMode[0] = wraps[(i >> 2) & 3];
            s.wrapMode[1] = wraps[i & 3];
            s.wrapMode[2] = DkWrapMode_ClampToEdge;
            dkSamplerDescriptorInitialize(&smp[i], &s);
        }
        {
            DkSampler s;
            dkSamplerDefaults(&s);
            s.minFilter = s.magFilter = DkFilter_Linear;
            s.mipFilter = DkMipFilter_None;
            s.wrapMode[0] = s.wrapMode[1] = s.wrapMode[2] = DkWrapMode_ClampToEdge;
            dkSamplerDescriptorInitialize(&smp[kImGuiSampler], &s);
        }

        // id 0 is "no texture": a real (1x1) image so that a stray binding never reads a garbage
        // descriptor
        textures.resize(1);
        {
            DkImageLayoutMaker lm;
            dkImageLayoutMakerDefaults(&lm, device);
            lm.format = DkImageFormat_RGBA8_Unorm;
            lm.dimensions[0] = 1;
            lm.dimensions[1] = 1;
            DkImageLayout layout;
            dkImageLayoutInitialize(&layout, &lm);
            TextureDk& t0 = textures[0];
            t0.mem = images.Alloc((uint32_t)dkImageLayoutGetSize(&layout), dkImageLayoutGetAlignment(&layout));
            dkImageInitialize(&t0.image, &layout, images.Mem(t0.mem), t0.mem.offset);
            t0.width = t0.height = 1;
            WriteImageDescriptor(0, t0.image);
            pendingBarrier = Barrier::None;
        }
        fbs.resize(1); // framebuffer 0 = swapchain
        compiler.Start();
        SPDLOG_INFO("deko3d: renderer initialized");
    }

    void Shutdown() {
        if (!device) {
            return;
        }
        compiler.Stop();
        if (queue) {
            dkQueueWaitIdle(queue);
            DestroySwapchain();
        }
        if (cmdbuf) {
            dkCmdBufDestroy(cmdbuf);
        }
        if (queue) {
            dkQueueDestroy(queue);
        }
        for (auto& slot : slots) {
            for (auto block : slot.extraCmdMem) {
                dkMemBlockDestroy(block);
            }
            if (slot.cmdMem) {
                dkMemBlockDestroy(slot.cmdMem);
            }
            slot.upload.Destroy();
        }
        if (immCmdMem) {
            dkMemBlockDestroy(immCmdMem);
        }
        for (const auto& block : images.blocks) {
            dkMemBlockDestroy(block.mem);
        }
        preparedVertexPackets.clear();
        codeHeap.Destroy();
        descMem.Destroy();
        readback.Destroy();
        dkDeviceDestroy(device);
        device = nullptr;
    }

    static void AddCmdMem(void* userData, DkCmdBuf cb, size_t minReqSize) {
        auto* self = static_cast<Impl*>(userData);
        FrameSlot* s = self->cur;
        const uint32_t need = AlignUp(std::max<uint32_t>(kCmdMemExtraChunk, (uint32_t)minReqSize), DK_MEMBLOCK_ALIGNMENT);
        const size_t index = s->extraCmdUsed++;
        if (index == s->extraCmdMem.size() || s->extraCmdSizes[index] < need) {
            DkMemBlockMaker m;
            dkMemBlockMakerDefaults(&m, self->device, need);
            m.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
            DkMemBlock block = dkMemBlockCreate(&m);
            if (index == s->extraCmdMem.size()) {
                s->extraCmdMem.push_back(block);
                s->extraCmdSizes.push_back(need);
            } else {
                dkMemBlockDestroy(s->extraCmdMem[index]);
                s->extraCmdMem[index] = block;
                s->extraCmdSizes[index] = need;
            }
        }
        dkCmdBufAddMemory(cb, s->extraCmdMem[index], 0, s->extraCmdSizes[index]);
    }

    void CheckQueue(const char* where) {
        if (dkQueueIsInErrorState(queue)) {
            SPDLOG_CRITICAL("deko3d: queue in error state before {}", where);
            spdlog::default_logger()->flush();
            Ship::Switch::ShowErrorApplet("\x1b[2;2Hdeko3d: GPU fault (queue in error state)\x1b[4;2Hbefore %s",
                                                    where);
        }
    }

    // ------------------------------------------------------------------ swapchain

    void DestroySwapchain() {
        if (!swapchain) {
            return;
        }
        WaitQueueIdle(1);
        dkSwapchainDestroy(swapchain);
        swapchain = nullptr;
        for (uint32_t i = 0; i < kSwapchainImages; i++) {
            images.Free(swapMem[i]);
            swapMem[i] = {};
        }
    }

    void CreateSwapchain(uint32_t w, uint32_t h) {
        DKTRACE("CreateSwapchain %ux%u", w, h);
        DestroySwapchain();
        NWindow* win = nwindowGetDefault();
        // SDL's Switch video driver attaches an EGL surface to the default NWindow when it creates
        // the window, which configures its buffers; the swapchain can only connect once those are
        // released. (The EGL surface is never used with deko3d.)
        Result rel = nwindowReleaseBuffers(win);
        DKTRACE("nwindowReleaseBuffers 0x%x", rel);
        nwindowSetDimensions(win, w, h);

        DkImageLayoutMaker lm;
        dkImageLayoutMakerDefaults(&lm, device);
        // No HwCompression: framebuffer 0 can be a blit source (CopyFramebuffer) for the 2D engine
        lm.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_Usage2DEngine;
        lm.format = DkImageFormat_RGBA8_Unorm;
        lm.dimensions[0] = w;
        lm.dimensions[1] = h;
        DkImageLayout layout;
        dkImageLayoutInitialize(&layout, &lm);
        const uint32_t size = (uint32_t)dkImageLayoutGetSize(&layout);
        const uint32_t align = dkImageLayoutGetAlignment(&layout);
        DkImage const* ptrs[kSwapchainImages];
        for (uint32_t i = 0; i < kSwapchainImages; i++) {
            swapMem[i] = images.Alloc(size, align);
            dkImageInitialize(&swapImages[i], &layout, images.Mem(swapMem[i]), swapMem[i].offset);
            ptrs[i] = &swapImages[i];
        }
        DkSwapchainMaker sm;
        dkSwapchainMakerDefaults(&sm, device, win, ptrs, kSwapchainImages);
        DKTRACE("dkSwapchainCreate");
        swapchain = dkSwapchainCreate(&sm);
        DKTRACE("swapchain created");
        dkSwapchainSetSwapInterval(swapchain, vsync ? 1 : 0);
        swapWidth = w;
        swapHeight = h;

        FramebufferDk& fb0 = fbs[0];
        fb0.width = w;
        fb0.height = h;
        fb0.invertY = false;
        if (fb0.hasDepthImage) {
            DeferFree({ fb0.depthMem, 0 });
            fb0.hasDepthImage = false;
        }
        CreateDepthImage(fb0, w, h);
        SPDLOG_INFO("deko3d: swapchain {}x{}", w, h);
    }

    // ------------------------------------------------------------------ frames

    void BeginCommands() {
        FrameSlot& s = *cur;
        dkCmdBufClear(cmdbuf);
        s.extraCmdUsed = 0;
        dkCmdBufAddMemory(cmdbuf, s.cmdMem, 0, kCmdMemSize);

        dkCmdBufBindImageDescriptorSet(cmdbuf, imageDescAddr, kMaxImageDescriptors);
        dkCmdBufBindSamplerDescriptorSet(cmdbuf, samplerDescAddr, kNumSamplers);

        DkRasterizerState rs;
        dkRasterizerStateDefaults(&rs);
        rs.depthClampEnable = 1;
        rs.cullMode = DkFace_None;
        dkCmdBufBindRasterizerState(cmdbuf, &rs);
        DkColorWriteState cws;
        dkColorWriteStateDefaults(&cws);
        dkCmdBufBindColorWriteState(cmdbuf, &cws);
        DkBlendState bs;
        dkBlendStateDefaults(&bs);
        dkBlendStateSetFactors(&bs, DkBlendFactor_SrcAlpha, DkBlendFactor_InvSrcAlpha, DkBlendFactor_SrcAlpha,
                               DkBlendFactor_InvSrcAlpha);
        dkCmdBufBindBlendState(cmdbuf, 0, &bs);
        dkCmdBufTiledCacheOp(cmdbuf, DkTiledCacheOp_Disable);

        MarkAllDirty();
        BindFramebufferTargets(curFb);
    }

    void MarkAllDirty() {
        shadersDirty = texturesDirty = viewportDirty = scissorDirty = true;
        uniformBindMask = 0;
        boundProg = nullptr;
        boundDepthState = boundBlend = -1;
        boundRasterKey = -1;
        memset(boundHandles, 0xFF, sizeof(boundHandles));
    }

    void StartFrame() {
        const uint32_t slotIdx = frameIndex % frameSlotCount;
        cur = &slots[slotIdx];
#ifdef GHOSTSHIP_SWITCH_TRACE
        deferredBytes = deferredDraws = geometryBytes = 0;
#endif
        if (cur->submitted) {
#ifdef GHOSTSHIP_SWITCH_TRACE
            const SwitchTraceSpan fence("fence_begin", "fence_end", slotIdx, 0);
#endif
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
            PhaseWitnessMarkSlot(PhaseFenceBegin, slotIdx, 0);
#endif
            dkFenceWait(&cur->fence, -1);
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
            PhaseWitnessMarkSlot(PhaseFenceEnd, slotIdx, 0);
#endif
            cur->submitted = false;
        }
        ProcessDeferred(*cur);
        cur->upload.offset = 0;
        stagingPrefixSubmitted = false;

        const bool wantVsync =
            cvars->GetInteger(CVAR_VSYNC_ENABLED, 1) != 0;
        if (wantVsync != vsync && swapchain) {
            vsync = wantVsync;
            dkSwapchainSetSwapInterval(swapchain, vsync ? 1 : 0);
        }

        CheckQueue("acquire");
        DKTRACE("acquire (frame %u)", frameIndex);
#ifdef GHOSTSHIP_SWITCH_TRACE
        SwitchTraceEvent("acquire_begin", 0, 0, 0);
#endif
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
        PhaseWitnessMarkSlot(PhaseAcquireBegin, 0, 0);
#endif
        swapSlot = dkQueueAcquireImage(queue, swapchain);
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
        PhaseWitnessMarkSlot(PhaseAcquireEnd, swapSlot, 0);
#endif
#ifdef GHOSTSHIP_SWITCH_TRACE
        SwitchTraceEvent("acquire_end", swapSlot, 0, 0);
        SwitchTraceOutput(swapWidth, swapHeight);
#endif
        DKTRACE("acquired slot %d", swapSlot);
        fbs[0].color = swapImages[swapSlot];
        fbs[0].hasColor = true;

        frameCount++;
        frameUniforms.frameCount = frameCount;
        frameUniformsDirty = true;
        phase = FramePhase::Recording;
        curFb = 0;
        BeginCommands();

        if (!pendingUploads.empty()) {
            const uint32_t savedTile = curTile;
            const uint32_t savedTex = curTexIds[0];
            std::vector<PendingUpload> uploads;
            uploads.swap(pendingUploads);
            for (auto& u : uploads) {
                if (u.texId >= textures.size() || !textures[u.texId].allocated) {
                    continue; // deleted while its upload was waiting for a frame
                }
                curTile = 0;
                curTexIds[0] = u.texId;
                UploadTexture(u.rgba.data(), u.width, u.height, u.level, u.totalLevels, u.autoMipmap);
            }
            curTile = savedTile;
            curTexIds[0] = savedTex;
        }
    }

    void EndFrame() {
        if (!Recording()) {
            return;
        }
        CheckQueue("submit");
        DKTRACE("submit + present");
        DkCmdList list = dkCmdBufFinishList(cmdbuf);
#ifdef GHOSTSHIP_SWITCH_TRACE
        SwitchTraceEvent("deferred_geometry", deferredBytes, deferredDraws, geometryBytes);
        SwitchTraceEvent("submit_begin", 0, 0, 0);
#endif
        dkQueueSubmitCommands(queue, list);
#ifdef GHOSTSHIP_SWITCH_TRACE
        SwitchTraceEvent("submit_end", 0, 0, 0);
#endif
        // The frame slot's last graphics work is submitted above. Deko3D
        // uses its own fence to hand the swapchain image to presentation.
        if (frameFenceBeforePresent) {
            dkQueueSignalFence(queue, &cur->fence, true);
        }
#ifdef GHOSTSHIP_SWITCH_TRACE
        SwitchTraceEvent("present_begin", swapSlot, 0, 0);
#endif
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
        PhaseWitnessMarkSlot(PhasePresentBegin, swapSlot, 0);
#endif
        dkQueuePresentImage(queue, swapchain, swapSlot);
#if defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(GHOSTSHIP_SWITCH_TRACE)
        PhaseWitnessMarkSlot(PhasePresentEnd, swapSlot, 0);
#endif
#ifdef GHOSTSHIP_SWITCH_TRACE
        SwitchTraceEvent("present_end", swapSlot, 0, 0);
        const SwitchTraceSpan flush("queue_flush_begin", "queue_flush_end");
#endif
        if (!frameFenceBeforePresent) {
            dkQueueSignalFence(queue, &cur->fence, true);
        }
        dkQueueFlush(queue);
        cur->submitted = true;
        RecordFirstRingHighWater();
        phase = FramePhase::Idle;
        DKTRACE("frame %u done", frameIndex);
        if (gDkTraceFrames > 0) {
            gDkTraceFrames--;
        }
        frameIndex++;
    }

    // Submits what was recorded, waits for the GPU and starts a new command list on the same
    // slot (used for read-backs and when a ring runs out of space).
    void RecordFirstRingHighWater() {
        if (cur == &slots[0]) {
            firstRingHighWater = std::max(firstRingHighWater, cur->upload.offset);
        }
    }

    void FlushAndWait() {
        if (!Recording()) {
            return;
        }
        RecordFirstRingHighWater();
        CheckQueue("flush");
        DkCmdList list = dkCmdBufFinishList(cmdbuf);
        dkQueueSubmitCommands(queue, list);
        dkQueueFlush(queue);
        WaitQueueIdle(2);
        cur->upload.offset = 0;
        BeginCommands();
    }

    // Read-backs: inside a frame they are recorded into the frame's commands (then flushed and
    // waited for); between frames (the game asks for pixel depth from its update) they get a
    // small command list of their own, after everything already submitted.
    void BeginReadback() {
        if (Recording()) {
            RequestBarrier();
            EmitPendingBarrier();
            return;
        }
        FrameSlot* s = cur ? cur : &slots[frameIndex % frameSlotCount];
        if (s->submitted) {
            // Immediate readback can borrow this slot's overflow command blocks.
#ifdef GHOSTSHIP_SWITCH_TRACE
            const SwitchTraceSpan fence("fence_begin", "fence_end", s - slots, 1);
#endif
            dkFenceWait(&s->fence, -1);
            s->submitted = false;
        }
        cur = s;
        dkCmdBufClear(cmdbuf);
        s->extraCmdUsed = 0;
        dkCmdBufAddMemory(cmdbuf, immCmdMem, 0, 256 * 1024);
        phase = FramePhase::Immediate;
        dkCmdBufBarrier(cmdbuf, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    }

    void EndReadback() {
        if (Recording()) {
            FlushAndWait();
            return;
        }
        CheckQueue("readback");
        DkCmdList list = dkCmdBufFinishList(cmdbuf);
        dkQueueSubmitCommands(queue, list);
        dkQueueFlush(queue);
        WaitQueueIdle(3);
        phase = FramePhase::Idle;
    }

    void WaitQueueIdle([[maybe_unused]] uint64_t reason) {
#ifdef GHOSTSHIP_SWITCH_TRACE
        const SwitchTraceSpan idle("queue_idle_begin", "queue_idle_end", reason);
#endif
        dkQueueWaitIdle(queue);
    }

    void RestoreFullUploadRingIfNeeded(size_t bytes) {
        if (cur != &slots[0] || !preparedVertexAtlas.size || bytes <= cur->upload.size ||
            bytes > kUploadRingSize) {
            return;
        }
        // The atlas occupies otherwise unused space in slot 0. Stock-sized
        // large requests may reclaim it only once all its draws have retired.
        FlushAndWait();
        preparedVertexPackets.clear();
        cur->upload.size += preparedVertexAtlas.size;
        preparedVertexAtlas = {};
        SPDLOG_WARN("deko3d prepared vertex atlas released for a large upload");
    }

    void MaybeSubmitStagingPrefix(uint32_t bytes, uint32_t alignment) {
        if (!stagingPrefixEnabled || !Recording() || stagingPrefixSubmitted) {
            return;
        }
        const auto& upload = cur->upload;
        const uint32_t stockCapacity = kUploadRingSize -
            (cur == &slots[0] ? preparedVertexAtlas.size : 0);
        const size_t end = size_t(AlignUp(upload.offset, alignment)) + bytes;
        if (end <= stockCapacity || end > upload.size) {
            return;
        }

        CheckQueue("staging prefix");
        // FinishList advances the recording cursor. Leave command chunks,
        // staging pointers and draw state live for the rest of this frame.
        const DkCmdList list = dkCmdBufFinishList(cmdbuf);
        if (!list) {
            return;
        }
        stagingPrefixSubmitted = true;
        dkQueueSubmitCommands(queue, list);
        dkQueueFlush(queue);
    }

    uint32_t UploadAlloc(uint32_t size, uint32_t align, uint8_t** cpuOut, DkGpuAddr* gpuOut) {
        RestoreFullUploadRingIfNeeded(size);
        MaybeSubmitStagingPrefix(size, align);
        uint32_t off = cur->upload.Alloc(size, align);
        if (off == UINT32_MAX) {
            SPDLOG_WARN("deko3d: upload ring full ({} MB), flushing", cur->upload.size >> 20);
            FlushAndWait();
            off = cur->upload.Alloc(size, align);
            if (off == UINT32_MAX) {
                SPDLOG_CRITICAL("deko3d: upload of {} bytes does not fit the ring", size);
                return UINT32_MAX;
            }
        }
        *cpuOut = cur->upload.cpu + off;
        *gpuOut = cur->upload.gpu + off;
        return off;
    }

    void DeferFree(const DeferredFree& d) {
        FrameSlot& s = cur ? *cur : slots[frameIndex % frameSlotCount];
        s.deferred.push_back(d);
    }

    void ProcessDeferred(FrameSlot& s) {
        for (auto& d : s.deferred) {
            images.Free(d.mem);
            if (d.texId) {
                freeTexIds.push_back(d.texId);
            }
        }
        s.deferred.clear();
    }

    // A barrier before the next draw: makes uploads/copies/descriptor writes and render-target
    // writes visible to texture sampling.
    void RequestBarrier() {
        pendingBarrier = std::max(pendingBarrier, Barrier::Fragments);
    }

    void RequestFullBarrier() {
        pendingBarrier = Barrier::Full;
    }

    // Outside a frame there is no command list to put the barrier in: it stays owed and goes
    // out before the first draw of the next frame.
    void EmitPendingBarrier() {
        if (pendingBarrier == Barrier::None || !Recording()) {
            return;
        }
        dkCmdBufBarrier(cmdbuf, pendingBarrier == Barrier::Full ? DkBarrier_Full : DkBarrier_Fragments,
                        DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors | DkInvalidateFlags_L2Cache);
        pendingBarrier = Barrier::None;
        barrierEpoch++;
    }

    // ------------------------------------------------------------------ textures

    uint32_t AllocTexId() {
        uint32_t id;
        if (!freeTexIds.empty()) {
            id = freeTexIds.back();
            freeTexIds.pop_back();
        } else {
            id = (uint32_t)textures.size();
            if (id >= kMaxImageDescriptors) {
                SPDLOG_CRITICAL("deko3d: out of texture slots ({})", kMaxImageDescriptors);
                return 0;
            }
            textures.emplace_back();
        }
        textures[id] = TextureDk{};
        textures[id].allocated = true;
        return id;
    }

    void WriteImageDescriptor(uint32_t id, const DkImage& image) {
        DkImageView view;
        dkImageViewDefaults(&view, &image);
        DkImageDescriptor desc;
        dkImageDescriptorInitialize(&desc, &view, false, false);
        if (Recording()) {
            dkCmdBufPushData(cmdbuf, imageDescAddr + id * sizeof(DkImageDescriptor), &desc, sizeof(desc));
        } else {
            memcpy(descMem.cpu + id * sizeof(DkImageDescriptor), &desc, sizeof(desc));
        }
        RequestBarrier();
    }

    // Protect the descriptor and image before overwriting them. Epochs describe
    // recorded GPU ordering, not completion on the CPU.
    void GuardTextureWrite(TextureDk& texture) {
        if (!Recording()) {
            if (texture.hasImage) {
                dkQueueWaitIdle(queue);
                ++barrierEpoch;
            }
            return;
        }
        if (texture.lastUseSerial == barrierEpoch) {
            RequestBarrier();
            EmitPendingBarrier();
        }
    }

    void UploadTexture(const uint8_t* rgba, uint32_t w, uint32_t h, uint32_t level = 0,
                       uint32_t totalLevels = 1, bool autoMipmap = false) {
        if (w == 0 || h == 0 || w > kMaxTextureSize || h > kMaxTextureSize || totalLevels == 0 ||
            totalLevels > 15 || level >= totalLevels) {
            return;
        }
#ifdef GHOSTSHIP_SWITCH_TRACE
        SwitchTraceSpan traceUpload("tex_upload_begin", "tex_upload_end", w, h);
#endif
        const uint32_t id = curTexIds[curTile];
        if (id == 0 || id >= textures.size()) {
            return;
        }
        constexpr uint32_t alignment = 256;
        const uint32_t stride = w * 4;
        const size_t bytes = static_cast<size_t>(stride) * h;
        if (!Recording()) {
            pendingUploads.push_back({ id, w, h, level, totalLevels, autoMipmap,
                                       std::vector<uint8_t>(rgba, rgba + bytes) });
            return;
        }

        TextureDk& t = textures[id];
        if (level != 0 && (!t.hasImage || t.mipLevels != totalLevels ||
                           w != std::max(t.width >> level, 1u) || h != std::max(t.height >> level, 1u))) {
            SPDLOG_ERROR("deko3d: invalid mip upload (texture {}, level {})", id, level);
            return;
        }
        GuardTextureWrite(t);

        ImageAlloc newMemory{};
        DkImage image = t.image;
        if (level == 0) {
            DkImageLayoutMaker maker;
            dkImageLayoutMakerDefaults(&maker, device);
            maker.format = DkImageFormat_RGBA8_Unorm;
            maker.dimensions[0] = w;
            maker.dimensions[1] = h;
            maker.mipLevels = totalLevels;
            ImageTileSizeFix(maker, h);
            DkImageLayout layout;
            dkImageLayoutInitialize(&layout, &maker);
            newMemory = images.Alloc((uint32_t)dkImageLayoutGetSize(&layout), dkImageLayoutGetAlignment(&layout));
            dkImageInitialize(&image, &layout, images.Mem(newMemory), newMemory.offset);
        }

        DkImageView view;
        dkImageViewDefaults(&view, &image);
        view.mipLevelOffset = (uint8_t)level;
        view.mipLevelCount = 1;

        const uint32_t uploadCapacity = cur->upload.size;
        for (uint32_t y = 0; y < h;) {
            const uint32_t alignedOffset = AlignUp(cur->upload.offset, alignment);
            const uint32_t available = alignedOffset < cur->upload.size ? cur->upload.size - alignedOffset : 0;
            uint32_t rows = available / stride;
            if (rows == 0) {
                rows = uploadCapacity / stride;
            }
            rows = std::min(rows, h - y);
            if (rows == 0) {
                if (level == 0) {
                    DeferFree({ newMemory, 0 });
                }
                SPDLOG_ERROR("deko3d: texture row does not fit the upload ring ({}x{})", w, h);
                return;
            }

            uint8_t* cpu;
            DkGpuAddr gpu;
            const uint32_t bandBytes = rows * stride;
            if (UploadAlloc(bandBytes, alignment, &cpu, &gpu) == UINT32_MAX) {
                if (level == 0) {
                    DeferFree({ newMemory, 0 });
                }
                return;
            }
            memcpy(cpu, rgba + static_cast<size_t>(y) * stride, bandBytes);
            const DkCopyBuf src = { gpu, 0, 0 };
            const DkImageRect rect = { 0, y, 0, w, rows, 1 };
            dkCmdBufCopyBufferToImage(cmdbuf, &src, &view, &rect, 0);
            y += rows;
        }

        if (level == 0) {
            if (t.hasImage) {
                DeferFree({ t.mem, 0 });
            }
            t.mem = newMemory;
            t.image = image;
            t.hasImage = true;
            t.width = w;
            t.height = h;
            t.mipLevels = (uint8_t)totalLevels;
            t.autoMipmap = totalLevels > 1 && autoMipmap;
            UpdateTextureSampler(t);
            WriteImageDescriptor(id, t.image);
        }
        RequestFullBarrier();
        texturesDirty = true;
    }

    static uint8_t WrapIndex(uint32_t cm) {
        switch (cm & 3) {
            case G_TX_NOMIRROR | G_TX_WRAP:
                return 0;
            case G_TX_MIRROR | G_TX_WRAP:
                return 1;
            case G_TX_NOMIRROR | G_TX_CLAMP:
                return 2;
            default:
                return 3; // mirror + clamp
        }
    }

    static void UpdateTextureSampler(TextureDk& texture) {
        const bool linear = texture.filtering == FILTER_LINEAR;
        SamplerFilter filter;
        if (texture.autoMipmap) {
            filter = linear ? SamplerFilter::AutoMipLinear : SamplerFilter::AutoMipNearest;
        } else if (texture.mipLevels > 1) {
            filter = linear ? SamplerFilter::NativeMipLinear :
                     texture.filtering == FILTER_THREE_POINT ? SamplerFilter::NativeMipMinLinear :
                                                              SamplerFilter::NativeMipNearest;
        } else {
            filter = linear ? SamplerFilter::Linear : SamplerFilter::Nearest;
        }
        texture.sampler = (texture.sampler & 15) | (static_cast<uint8_t>(filter) << 4);
    }

    void SetSamplerParameters(int tile, bool linear, uint32_t cms, uint32_t cmt) {
        const uint32_t id = curTexIds[tile];
        if (id == 0 || id >= textures.size()) {
            return;
        }
        TextureDk& t = textures[id];
        t.sampler = (WrapIndex(cms) << 2) | WrapIndex(cmt);
        t.filtering = linear ? filterMode : FILTER_NONE;
        UpdateTextureSampler(t);
        texturesDirty = true;
        drawUniformsDirty = true;
    }

    // ------------------------------------------------------------------ framebuffers

    void CreateDepthImage(FramebufferDk& fb, uint32_t w, uint32_t h) {
        DkImageLayoutMaker lm;
        dkImageLayoutMakerDefaults(&lm, device);
        lm.flags = DkImageFlags_UsageRender;
        lm.format = DkImageFormat_Z24S8;
        lm.dimensions[0] = w;
        lm.dimensions[1] = h;
        DkImageLayout layout;
        dkImageLayoutInitialize(&layout, &lm);
        fb.depthMem = images.Alloc((uint32_t)dkImageLayoutGetSize(&layout), dkImageLayoutGetAlignment(&layout));
        dkImageInitialize(&fb.depth, &layout, images.Mem(fb.depthMem), fb.depthMem.offset);
        fb.hasDepthImage = true;
    }

    int CreateFramebuffer() {
        DKTRACE("CreateFramebuffer");
        FramebufferDk fb;
        fb.texId = AllocTexId();
        textures[fb.texId].isFramebuffer = true;
        fbs.push_back(fb);
        return (int)fbs.size() - 1;
    }

    void UpdateFramebufferParameters(int id, uint32_t w, uint32_t h, bool invertY, bool hasDepth) {
        w = std::max(w, 1u);
        h = std::max(h, 1u);
        if (id == 0) {
            // Initialization passes the configured window dimensions before the
            // first frame. Subsequent frames use the size sampled by the window.
            if (!swapchain) {
                int dw, dh;
                Ship::Switch::GetDisplaySize(&dw, &dh);
                w = dw;
                h = dh;
            }
            if (!swapchain || w != swapWidth || h != swapHeight) {
                if (Recording()) {
                    SPDLOG_WARN("deko3d: swapchain resize requested mid-frame; deferred");
                } else {
                    CreateSwapchain(w, h);
                }
            }
            fbs[0].invertY = invertY;
            return;
        }
        FramebufferDk& fb = fbs[id];
        const bool sizeChanged = fb.width != w || fb.height != h;
        if (sizeChanged || !fb.hasColor) {
            TextureDk& t = textures[fb.texId];
            GuardTextureWrite(t);
            if (fb.hasColor) {
                DeferFree({ fb.colorMem, 0 });
            }
            DkImageLayoutMaker lm;
            dkImageLayoutMakerDefaults(&lm, device);
            lm.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
            lm.format = DkImageFormat_RGBX8_Unorm; // like OpenGL's GL_RGB8: alpha reads as 1
            lm.dimensions[0] = w;
            lm.dimensions[1] = h;
            DkImageLayout layout;
            dkImageLayoutInitialize(&layout, &lm);
            fb.colorMem = images.Alloc((uint32_t)dkImageLayoutGetSize(&layout), dkImageLayoutGetAlignment(&layout));
            dkImageInitialize(&fb.color, &layout, images.Mem(fb.colorMem), fb.colorMem.offset);
            fb.hasColor = true;
            t.image = fb.color;
            t.hasImage = true;
            t.width = w;
            t.height = h;
            t.sampler = 16 | (2 << 2) | 2; // linear, clamp
            WriteImageDescriptor(fb.texId, fb.color);
        }
        if (hasDepth && (sizeChanged || !fb.hasDepthImage)) {
            if (fb.hasDepthImage) {
                DeferFree({ fb.depthMem, 0 });
                fb.hasDepthImage = false;
            }
            CreateDepthImage(fb, w, h);
        }
        fb.width = w;
        fb.height = h;
        fb.invertY = invertY;
        fb.hasDepth = hasDepth;
        if (id == curFb && Recording()) {
            BindFramebufferTargets(id);
        }
    }

    void BindFramebufferTargets(int id) {
        FramebufferDk& fb = fbs[id];
        if (!fb.hasColor) {
            return;
        }
        DkImageView colorView, depthView;
        dkImageViewDefaults(&colorView, &fb.color);
        const bool depth = fb.hasDepthImage && (id == 0 || fb.hasDepth);
        if (depth) {
            dkImageViewDefaults(&depthView, &fb.depth);
        }
        dkCmdBufBindRenderTarget(cmdbuf, &colorView, depth ? &depthView : nullptr);
        viewportDirty = scissorDirty = true;
        boundRasterKey = -1;
    }

    void StartDrawToFramebuffer(int id, float noise) {
        if (noise != 0.0f && frameUniforms.noiseScale != 1.0f / noise) {
            frameUniforms.noiseScale = 1.0f / noise;
            frameUniformsDirty = true;
        }
        if (id != curFb) {
            // Render-target writes must land before anything samples or copies them
            RequestBarrier();
            EmitPendingBarrier();
        }
        curFb = id;
        if (Recording()) {
            BindFramebufferTargets(id);
        }
    }

    // OpenGL rectangle (origin bottom-left) -> deko3d rectangle (origin top-left) for the current
    // target. Offscreen targets keep OpenGL rows, so only framebuffer 0 needs flipping.
    void ToTargetRect(int fbId, int& x, int& y, int w, int h) const {
        if (fbId == 0) {
            y = (int)fbs[0].height - y - h;
        }
        (void)x;
        (void)w;
    }

    void ClearFramebuffer(bool color, bool depth) {
        if (!Recording()) {
            return;
        }
        const FramebufferDk& fb = fbs[curFb];
        DkScissor full = { 0, 0, fb.width, fb.height };
        dkCmdBufSetScissors(cmdbuf, 0, &full, 1);
        if (color) {
            dkCmdBufClearColorFloat(cmdbuf, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);
        }
        if (depth && fb.hasDepthImage) {
            dkCmdBufClearDepthStencil(cmdbuf, true, 1.0f, 0, 0);
        }
        scissorDirty = true;
    }

    void ClearDepthRegion(int x, int y, int w, int h) {
        const FramebufferDk& fb = fbs[curFb];
        if (!Recording() || !fb.hasDepthImage) {
            return;
        }
        ToTargetRect(curFb, x, y, w, h);
        DkScissor sc = ClampScissor(fb, x, y, w, h);
        dkCmdBufSetScissors(cmdbuf, 0, &sc, 1);
        dkCmdBufClearDepthStencil(cmdbuf, true, 1.0f, 0, 0);
        scissorDirty = true;
    }

    static DkScissor ClampScissor(const FramebufferDk& fb, int x, int y, int w, int h) {
        int x0 = std::clamp(x, 0, (int)fb.width), y0 = std::clamp(y, 0, (int)fb.height);
        int x1 = std::clamp(x + w, 0, (int)fb.width), y1 = std::clamp(y + h, 0, (int)fb.height);
        return { (uint32_t)x0, (uint32_t)y0, (uint32_t)std::max(0, x1 - x0), (uint32_t)std::max(0, y1 - y0) };
    }

    // OpenGL window y (bottom-up) -> image row, for a framebuffer
    int GlYToRow(int fbId, int y) const {
        return fbId == 0 ? (int)fbs[0].height - y : y;
    }

    void CopyFramebuffer(int dstId, int srcId, int srcX0, int srcY0, int srcX1, int srcY1, int dstX0, int dstY0,
                         int dstX1, int dstY1) {
        if (!Recording() || dstId >= (int)fbs.size() || srcId >= (int)fbs.size()) {
            return;
        }
        const FramebufferDk& src = fbs[srcId];
        const FramebufferDk& dst = fbs[dstId];
        if (!src.hasColor || !dst.hasColor) {
            return;
        }
        // Same coordinate adjustments as the OpenGL backend, which works in OpenGL window space
        if (!src.invertY) {
            int temp = srcY1 - srcY0;
            srcY1 = src.height - srcY0;
            srcY0 = srcY1 - temp;
        }
        if (src.invertY != dst.invertY) {
            std::swap(srcY0, srcY1);
        }
        // OpenGL window space -> image rows
        srcY0 = GlYToRow(srcId, srcY0);
        srcY1 = GlYToRow(srcId, srcY1);
        dstY0 = GlYToRow(dstId, dstY0);
        dstY1 = GlYToRow(dstId, dstY1);

        uint32_t flags = DkBlitFlag_FilterNearest;
        const bool srcFlipX = srcX0 > srcX1, srcFlipY = srcY0 > srcY1;
        const bool dstFlipX = dstX0 > dstX1, dstFlipY = dstY0 > dstY1;
        if (srcFlipX != dstFlipX) {
            flags |= DkBlitFlag_FlipX;
        }
        if (srcFlipY != dstFlipY) {
            flags |= DkBlitFlag_FlipY;
        }
        auto norm = [](int a, int b, int limit, uint32_t& start, uint32_t& len) {
            int lo = std::clamp(std::min(a, b), 0, limit), hi = std::clamp(std::max(a, b), 0, limit);
            start = lo;
            len = hi - lo;
        };
        DkImageRect sr = { 0, 0, 0, 0, 0, 1 }, dr = { 0, 0, 0, 0, 0, 1 };
        norm(srcX0, srcX1, src.width, sr.x, sr.width);
        norm(srcY0, srcY1, src.height, sr.y, sr.height);
        norm(dstX0, dstX1, dst.width, dr.x, dr.width);
        norm(dstY0, dstY1, dst.height, dr.y, dr.height);
        if (!sr.width || !sr.height || !dr.width || !dr.height) {
            return;
        }
        RequestBarrier();
        EmitPendingBarrier();
        DkImageView sv, dv;
        dkImageViewDefaults(&sv, &src.color);
        dkImageViewDefaults(&dv, &dst.color);
        dkCmdBufBlitImage(cmdbuf, &sv, &sr, &dv, &dr, flags, 0);
        RequestFullBarrier();
    }

    void ReadFramebufferToCPU(int id, uint32_t w, uint32_t h, uint16_t* out) {
        if (id >= (int)fbs.size() || !fbs[id].hasColor) {
            return;
        }
        const FramebufferDk& fb = fbs[id];
        w = std::min(w, fb.width);
        h = std::min(h, fb.height);
        if (w * h * 4 > kReadbackSize) {
            return;
        }
        BeginReadback();
        DkImageView v;
        dkImageViewDefaults(&v, &fb.color);
        // OpenGL rows start at the bottom; offscreen images already use that order
        DkImageRect r = { 0, id == 0 ? fb.height - h : 0, 0, w, h, 1 };
        DkCopyBuf dst = { readback.gpu, 0, 0 };
        dkMemBlockFlushCpuCache(readback.block, 0, w * h * 4);
        dkCmdBufCopyImageToBuffer(cmdbuf, &v, &r, &dst, id == 0 ? DkBlitFlag_FlipY : 0);
        EndReadback();
        dkMemBlockFlushCpuCache(readback.block, 0, w * h * 4);
        const uint8_t* px = readback.cpu;
        for (uint32_t i = 0; i < w * h; i++) {
            uint8_t r8 = (px[i * 4 + 0] >> 3) & 0x1F;
            uint8_t g8 = (px[i * 4 + 1] >> 3) & 0x1F;
            uint8_t b8 = (px[i * 4 + 2] >> 3) & 0x1F;
            uint8_t a = px[i * 4 + 3] ? 1 : 0;
            out[i] = (r8 << 11) | (g8 << 6) | (b8 << 1) | a;
        }
    }

    std::unordered_map<std::pair<float, float>, uint16_t, hash_pair_ff>
    GetPixelDepth(int id, const std::set<std::pair<float, float>>& coords) {
        std::unordered_map<std::pair<float, float>, uint16_t, hash_pair_ff> res;
        if (id >= (int)fbs.size() || coords.empty()) {
            return res;
        }
        const FramebufferDk& fb = fbs[id];
        if (!fb.hasDepthImage) {
            // Nothing to read: answer "far" for every point, never an empty map (callers index it)
            for (const auto& c : coords) {
                res.emplace(c, (uint16_t)0xFFFC);
            }
            return res;
        }
        BeginReadback();
        DkImageView v;
        dkImageViewDefaults(&v, &fb.depth);
        size_t i = 0;
        for (const auto& c : coords) {
            if ((i + 1) * 4 > kReadbackSize) {
                break;
            }
            int x = (int)c.first;
            int y = (int)c.second;
            int glY = fb.invertY ? (int)fb.height - y : y; // as the OpenGL backend reads it
            int row = id == 0 ? (int)fb.height - 1 - glY : glY;
            x = std::clamp(x, 0, (int)fb.width - 1);
            row = std::clamp(row, 0, (int)fb.height - 1);
            DkImageRect r = { (uint32_t)x, (uint32_t)row, 0, 1, 1, 1 };
            DkCopyBuf dst = { readback.gpu + i * 4, 0, 0 };
            dkCmdBufCopyImageToBuffer(cmdbuf, &v, &r, &dst, 0);
            i++;
        }
        EndReadback();
        dkMemBlockFlushCpuCache(readback.block, 0, (uint32_t)(i * 4));
        const uint32_t* vals = reinterpret_cast<const uint32_t*>(readback.cpu);
        i = 0;
        for (const auto& c : coords) {
            if ((i + 1) * 4 > kReadbackSize) {
                break;
            }
            // Z24S8 is stored as depth << 8 | stencil, like GL_UNSIGNED_INT_24_8
            res.emplace(c, (uint16_t)((vals[i] >> 18) << 2));
            i++;
        }
        return res;
    }

    // ------------------------------------------------------------------ shaders

    // Prism's callback is a raw function pointer. The render thread supplies
    // the resource owner for its synchronous processor invocation.
    static thread_local Ship::ResourceManager* shaderResources;

    static std::optional<std::string> IncludeLoader(const std::string& path) {
        // Embedded copies provide a version-matched set even if a preexisting
        // ghostship.o2r has no native shaders.
        if (path == "shaders/deko3d/include/common.glsli") {
            return kDefaultShaderCommon;
        }
        if (path == "shaders/deko3d/include/fast3d_vs.glsli") {
            return kDefaultShaderVertex;
        }
        if (path == "shaders/deko3d/include/palette.glsli") {
            return kDefaultShaderPalette;
        }
        if (!shaderResources) {
            return std::nullopt;
        }
        auto init = std::make_shared<Ship::ResourceInitData>();
        init->Type = (uint32_t)Ship::ResourceType::Shader;
        init->ByteOrder = Ship::Endianness::Native;
        init->Format = RESOURCE_FORMAT_BINARY;
        auto res = std::static_pointer_cast<Ship::Shader>(
            shaderResources->LoadResource(path, false, init));
        if (res == nullptr) {
            return std::nullopt;
        }
        return *static_cast<std::string*>(res->GetRawPointer());
    }

    std::string LoadTemplate(const CCFeatures& cc) {
        if (const char* custom = gfx_get_shader(cc.shader_id)) {
            std::string path = std::string(custom) + ".deko3d.glsl";
            if (auto src = IncludeLoader(path)) {
                return *src;
            }
            SPDLOG_WARN("deko3d: {} missing, using the default Fast3D combiner", path);
        }
        return kDefaultShader;
    }

    std::string BuildShader(const CCFeatures& cc, bool vertex) {
        prism::Processor processor;
        prism::ContextItems context = {
            { "BACKEND", "deko3d" },
            { "BACKEND_DEKO3D", true },
            { "BACKEND_OPENGL", false },
            { "BACKEND_VULKAN", false },
            { "BACKEND_METAL", false },
            { "BACKEND_DIRECTX", false },
            { "VERTEX_SHADER", vertex ? 1 : 0 },
            { "o_c", M_ARRAY(cc.c, int, 2, 2, 4) },
            { "o_alpha", cc.opt_alpha },
            { "o_inputs", cc.numInputs },
            { "o_fog", cc.opt_fog },
            { "o_texture_edge", cc.opt_texture_edge },
            { "o_noise", cc.opt_noise },
            { "o_2cyc", cc.opt_2cyc },
            { "o_alpha_threshold", cc.opt_alpha_threshold },
            { "o_invisible", cc.opt_invisible },
            { "o_grayscale", cc.opt_grayscale },
            { "o_prim_depth", cc.opt_prim_depth },
            { "o_mip_lod", cc.opt_mip_lod },
            { "o_uses_lod", cc.opt_mip_lod || cc.uses_lod_frac ||
                                (cc.opt_tex_lod && cc.usedTextures[0] && cc.usedTextures[1]) },
            { "o_two_tile_lod", cc.opt_tex_lod && !cc.opt_mip_lod && cc.usedTextures[0] &&
                                    cc.usedTextures[1] },
            { "o_shade", cc.opt_shade },
            { "o_lighting", cc.opt_lighting },
            { "o_point_lighting", cc.opt_point_lighting },
            { "o_texgen", cc.opt_texgen },
            { "o_texgen_linear", cc.opt_texgen_linear },
            { "o_textures", M_ARRAY(cc.usedTextures, bool, 2) },
            { "o_palette", M_ARRAY(cc.used_palette, bool, 2) },
            { "o_masks", M_ARRAY(cc.used_masks, bool, 2) },
            { "o_blend", M_ARRAY(cc.used_blend, bool, 2) },
            { "o_clamp", M_ARRAY(cc.clamp, bool, 2, 2) },
            { "o_do_mix", M_ARRAY(cc.do_mix, bool, 2, 2) },
            { "o_do_single", M_ARRAY(cc.do_single, bool, 2, 2) },
            { "o_do_multiply", M_ARRAY(cc.do_multiply, bool, 2, 2) },
            { "o_color_alpha_same", M_ARRAY(cc.color_alpha_same, bool, 2) },
            { "o_three_point_filtering", true },
            { "FILTER_THREE_POINT", FILTER_THREE_POINT },
            { "FILTER_LINEAR", FILTER_LINEAR },
            { "FILTER_NONE", FILTER_NONE },
            { "SHADER_0", SHADER_0 },
            { "SHADER_INPUT_1", SHADER_INPUT_1 },
            { "SHADER_INPUT_2", SHADER_INPUT_2 },
            { "SHADER_INPUT_3", SHADER_INPUT_3 },
            { "SHADER_INPUT_4", SHADER_INPUT_4 },
            { "SHADER_INPUT_5", SHADER_INPUT_5 },
            { "SHADER_INPUT_6", SHADER_INPUT_6 },
            { "SHADER_INPUT_7", SHADER_INPUT_7 },
            { "SHADER_TEXEL0", SHADER_TEXEL0 },
            { "SHADER_TEXEL0A", SHADER_TEXEL0A },
            { "SHADER_TEXEL1", SHADER_TEXEL1 },
            { "SHADER_TEXEL1A", SHADER_TEXEL1A },
            { "SHADER_1", SHADER_1 },
            { "SHADER_COMBINED", SHADER_COMBINED },
            { "SHADER_NOISE", SHADER_NOISE },
            { "append_formula", (InvokeFunc)dk_append_formula },
        };
        // Inject current values for @setting-declared tweakables (compile-time)
        for (const auto& [var, value] : Fast::gfx_get_shader_setting_values(cc.shader_id)) {
            context[var] = value;
        }
        processor.populate(context);

        struct ResourceScope {
            Ship::ResourceManager*& slot;
            Ship::ResourceManager* previous;
            ~ResourceScope() { slot = previous; }
        } resources{ shaderResources, shaderResources };
        shaderResources = resourceManager.get();
        processor.load(LoadTemplate(cc));
        processor.bind_include_loader(IncludeLoader);
        auto result = processor.process();
        gfx_register_shader_settings(cc.shader_id, processor.settings());
        return result;
    }

    bool LoadDksh(std::span<const uint8_t> dksh, uam::Stage stage, DkShader& out) {
        const auto header = ParseDksh(dksh, stage);
        if (!header) {
            SPDLOG_ERROR("deko3d: bad DKSH");
            return false;
        }
        const uint32_t off = AlignUp(codeHeap.offset, DK_SHADER_CODE_ALIGNMENT);
        if (off > kDkshMaxCodeSize || header->codeSize > kDkshMaxCodeSize - off) {
            SPDLOG_CRITICAL("deko3d: shader code heap full");
            return false;
        }
        codeHeap.offset = off + header->codeSize;
        memcpy(codeHeap.cpu + off, dksh.data() + header->controlSize, header->codeSize);
        DkShaderMaker sm;
        dkShaderMakerDefaults(&sm, codeHeap.block, off);
        sm.control = dksh.data();
        dkShaderInitialize(&out, &sm);
        shaderCodeDirty = true;
        return true;
    }

    ShaderProgramDk* CreateProgram(uint64_t id0, uint64_t id1) {
#ifdef GHOSTSHIP_SWITCH_TRACE
        ShaderCacheSample* const sample = nullptr;
#else
        auto* const sample = BeginShaderCacheSample(id0, id1, compiler.BulkReadEnabled());
#endif
        CCFeatures cc;
        gfx_cc_get_features(id0, id1, &cc);
        DKTRACE("CreateProgram %016llx/%016llx", (unsigned long long)id0, (unsigned long long)id1);
        const auto key = std::make_pair(id0, id1);
        bool prepared = false;
        std::vector<uint8_t> vsBin;
        std::vector<uint8_t> fsBin;
#ifdef GHOSTSHIP_BUILTIN_SHADER_READY
        if (compiler.PreparedEnabled()) {
            const auto prior = programs.find(key);
            const bool stale = prior != programs.end() && prior->second.stale;
            if (auto binaries = ReadPreparedBuiltinProgram(compiler, key, stale, sample ? &sample->vertex : nullptr,
                                                           sample ? &sample->fragment : nullptr)) {
                prepared = true;
                vsBin = std::move(binaries->vertex);
                fsBin = std::move(binaries->fragment);
            }
        }
#endif
        std::string vsSrc;
        std::string fsSrc;
        if (!prepared) {
            const uint64_t buildStart = sample ? armGetSystemTick() : 0;
            vsSrc = BuildShader(cc, true);
            const uint64_t fragmentBuildStart = sample ? armGetSystemTick() : 0;
            fsSrc = BuildShader(cc, false);
            if (sample) {
                sample->fragmentBuildTicks = armGetSystemTick() - fragmentBuildStart;
                sample->vertexBuildTicks = fragmentBuildStart - buildStart;
            }
        }
        ShaderProgramDk& prg = programs[key];
        prg.stale = false;
        prg.id0 = id0;
        prg.id1 = id1;
        prg.numInputs = cc.numInputs;
        prg.usedTextures[0] = cc.usedTextures[0];
        prg.usedTextures[1] = cc.usedTextures[1];
        prg.usedTextures[2] = cc.used_masks[0];
        prg.usedTextures[3] = cc.used_masks[1];
        prg.usedTextures[4] = cc.used_blend[0];
        prg.usedTextures[5] = cc.used_blend[1];

        prg.usedTextures[SHADER_PALETTE_TEXTURE] = cc.used_palette[0] || cc.used_palette[1];

        // Mirrors the interpreter's GPU transform vertex order.
        uint32_t offset = 0;
        prg.numAttribs = 5;
        auto addAttribute = [&](unsigned location, DkVtxAttribSize size, uint32_t bytes) {
            DkVtxAttribState& a = prg.attribs[location];
            a.bufferId = 0;
            a.isFixed = 0;
            a.offset = offset;
            a.size = size;
            a.type = DkVtxAttribType_Float;
            offset += bytes;
        };
        for (uint32_t location = 0; location < prg.numAttribs; ++location) {
            prg.attribs[location] = {};
            prg.attribs[location].isFixed = 1;
            prg.attribs[location].size = DkVtxAttribSize_4x32;
            prg.attribs[location].type = DkVtxAttribType_Float;
        }
        addAttribute(0, DkVtxAttribSize_4x32, 16);
        addAttribute(1, DkVtxAttribSize_1x32, 4);
        if (cc.usedTextures[0]) {
            addAttribute(2, DkVtxAttribSize_2x32, 8);
        }
        if (cc.usedTextures[1]) {
            addAttribute(3, DkVtxAttribSize_2x32, 8);
        }
        if (cc.opt_shade || cc.opt_lighting) {
            addAttribute(4, cc.opt_alpha ? DkVtxAttribSize_4x32 : DkVtxAttribSize_3x32, cc.opt_alpha ? 16 : 12);
        }
        prg.stride = offset;

        if (!prepared) {
            const uint64_t getStart = sample ? armGetSystemTick() : 0;
            vsBin = compiler.Get(uam::Stage::Vertex, vsSrc, sample ? &sample->vertex : nullptr);
            const uint64_t fragmentGetStart = sample ? armGetSystemTick() : 0;
            fsBin = compiler.Get(uam::Stage::Fragment, fsSrc, sample ? &sample->fragment : nullptr);
            if (sample) {
                sample->fragment.getTicks = armGetSystemTick() - fragmentGetStart;
                sample->vertex.getTicks = fragmentGetStart - getStart;
                sample->vertex.bytes = std::min(vsBin.size(), static_cast<size_t>(UINT32_MAX));
                sample->fragment.bytes = std::min(fsBin.size(), static_cast<size_t>(UINT32_MAX));
            }
        }
        DKTRACE("dksh vs %zu fs %zu", vsBin.size(), fsBin.size());
        const uint64_t loadStart = sample ? armGetSystemTick() : 0;
        prg.valid = !vsBin.empty() && !fsBin.empty() && LoadDksh(vsBin, uam::Stage::Vertex, prg.vs) &&
                    LoadDksh(fsBin, uam::Stage::Fragment, prg.fs);
        if (sample) {
            const uint64_t finish = armGetSystemTick();
            sample->loadTicks = finish - loadStart;
            sample->totalTicks = finish - sample->startTick;
            sample->valid = prg.valid;
        }
        DKTRACE("program valid %d", prg.valid ? 1 : 0);
        if (!prg.valid) {
            SPDLOG_ERROR("deko3d: shader {:016x}/{:016x} unavailable; its draws are skipped", id0, id1);
        }
        return &prg;
    }

    // ------------------------------------------------------------------ draws

    void FlushState() {
        if (shaderCodeDirty) {
            dkCmdBufBarrier(cmdbuf, DkBarrier_None, DkInvalidateFlags_Shader);
            shaderCodeDirty = false;
        }
        EmitPendingBarrier();

        if (shadersDirty || boundProg != curProg) {
            DkShader const* shaders[2] = { &curProg->vs, &curProg->fs };
            dkCmdBufBindShaders(cmdbuf, DkStageFlag_Vertex | DkStageFlag_Fragment, shaders, 2);
            dkCmdBufBindVtxAttribState(cmdbuf, curProg->attribs, curProg->numAttribs);
            DkVtxBufferState vbs = { curProg->stride, 0 };
            dkCmdBufBindVtxBufferState(cmdbuf, &vbs, 1);
            boundProg = curProg;
            shadersDirty = false;
            texturesDirty = true;
        }

        DkResHandle handles[SHADER_MAX_TEXTURES];
        for (int i = 0; i < SHADER_MAX_TEXTURES; i++) {
            uint32_t id = curTexIds[i];
            if (id >= textures.size() || !textures[id].hasImage) {
                id = 0;
            }
            const TextureDk& t = textures[id];
            handles[i] = dkMakeTextureHandle(id, t.sampler);
            if (drawUniforms.textureFiltering[i] != t.filtering) {
                drawUniforms.textureFiltering[i] = t.filtering;
                drawUniformsDirty = true;
            }
            if (curProg->usedTextures[i] && id) {
                textures[id].lastUseSerial = barrierEpoch;
            }
        }
        if (texturesDirty || memcmp(handles, boundHandles, sizeof(handles)) != 0) {
            dkCmdBufBindTextures(cmdbuf, DkStage_Fragment, 0, handles, SHADER_MAX_TEXTURES);
            memcpy(boundHandles, handles, sizeof(handles));
            texturesDirty = false;
        }
        const FramebufferDk& fb = fbs[curFb];
        if (viewportDirty) {
            int x = vpX, y = vpY;
            ToTargetRect(curFb, x, y, vpW, vpH);
            DkViewport vp = { (float)x, (float)y, (float)vpW, (float)vpH, 0.0f, 1.0f };
            dkCmdBufSetViewports(cmdbuf, 0, &vp, 1);
            viewportDirty = false;
        }
        if (scissorDirty) {
            int x = scX, y = scY;
            ToTargetRect(curFb, x, y, scW, scH);
            DkScissor sc = ClampScissor(fb, x, y, scW, scH);
            dkCmdBufSetScissors(cmdbuf, 0, &sc, 1);
            scissorDirty = false;
        }

        const bool equal = decal && strictDecal;
        const int8_t depthState = (int8_t)((depthTest ? 1 : 0) | (depthMask ? 2 : 0) | (equal ? 4 : 0));
        if (depthState != boundDepthState) {
            DkDepthStencilState ds;
            dkDepthStencilStateDefaults(&ds);
            if (depthTest || depthMask) {
                ds.depthTestEnable = 1;
                ds.depthWriteEnable = depthMask ? 1 : 0;
                ds.depthCompareOp =
                    depthTest ? (equal ? DkCompareOp_Equal : DkCompareOp_Lequal) : DkCompareOp_Always;
            } else {
                ds.depthTestEnable = 0;
                ds.depthWriteEnable = 0;
            }
            dkCmdBufBindDepthStencilState(cmdbuf, &ds);
            boundDepthState = depthState;
        }
        const bool depthBias = decal && !strictDecal;
        float slopeBias = 0.0f;
        if (depthBias) {
            switch (cvars->GetInteger(CVAR_Z_FIGHTING_MODE, 0)) {
                case 1:
                    slopeBias = -static_cast<float>(fb.height) / 120.0f;
                    break;
                case 2:
                    slopeBias = -static_cast<float>(fb.height) / 100.0f;
                    break;
                default:
                    slopeBias = -2.0f;
                    break;
            }
        }
        const int rasterKey = static_cast<int>(cullFace) * 2 + depthBias;
        if (rasterKey != boundRasterKey || slopeBias != boundSlopeBias) {
            DkRasterizerState rs;
            dkRasterizerStateDefaults(&rs);
            rs.depthClampEnable = 1;
            rs.frontFace = DkFrontFace_CCW;
            rs.cullMode = cullFace;
            if (depthBias) {
                rs.depthBiasEnableMask = DkPolygonFlag_Fill;
                // glPolygonOffset(slopeBias, -2); Mesa's nvc0 doubles the units for the hardware
                dkCmdBufSetDepthBias(cmdbuf, -4.0f, 0.0f, slopeBias);
            }
            dkCmdBufBindRasterizerState(cmdbuf, &rs);
            boundRasterKey = rasterKey;
            boundSlopeBias = slopeBias;
        }
        if ((int8_t)useAlpha != boundBlend) {
            DkColorState cs;
            dkColorStateDefaults(&cs);
            dkColorStateSetBlendEnable(&cs, 0, useAlpha);
            dkCmdBufBindColorState(cmdbuf, &cs);
            boundBlend = useAlpha;
        }
    }

    void BindUniform(unsigned binding, const void* data, uint32_t size) {
        const uint32_t padded = AlignUp(size, DK_UNIFORM_BUF_ALIGNMENT);
        const uint32_t offset = cur->upload.Alloc(padded, DK_UNIFORM_BUF_ALIGNMENT);
        memcpy(cur->upload.cpu + offset, data, size);
        const DkGpuAddr gpu = cur->upload.gpu + offset;
        dkCmdBufBindUniformBuffer(cmdbuf, DkStage_Vertex, binding, gpu, padded);
        dkCmdBufBindUniformBuffer(cmdbuf, DkStage_Fragment, binding, gpu, padded);
        uniformBindMask |= 1u << binding;
    }

    bool UsePreparedVertexPacket(const float* vbo, uint32_t bytes,
                                 std::span<const Interpreter::DeferredVertexSpan> spans, DkGpuAddr& gpu) {
        if (!preparedVertexAtlas.size || spans.size() != 1 || !spans.front().prepared) {
            return false;
        }

        const auto& span = spans.front();
        const auto middle = span.payload->size() * sizeof(float);
        const auto prefix = span.wordOffset * sizeof(float);
        if (prefix > bytes || middle > bytes - prefix || middle < bytes / 2 ||
            bytes - middle > kPreparedVertexBoundaryLimit) {
            return false;
        }
        const auto end = prefix + middle;
        const auto suffix = bytes - end;
        const auto* source = reinterpret_cast<const uint8_t*>(vbo);
        const auto existing = preparedVertexPackets.find(span.payload.get());
        PreparedVertexPacket* newPacket = nullptr;
        if (existing != preparedVertexPackets.end()) {
            for (auto& packet : existing->second) {
                if (!packet.payload) {
                    newPacket = &packet;
                    continue;
                }
                if (packet.bytes != bytes || packet.prefix != prefix || packet.stride != curProg->stride ||
                    (prefix && memcmp(packet.boundaries.data(), source, prefix) != 0) ||
                    (suffix && memcmp(packet.boundaries.data() + prefix, source + end, suffix) != 0)) {
                    continue;
                }
                gpu = preparedVertexAtlas.gpu + packet.offset;
                ++preparedVertexHits;
                preparedVertexBytes += bytes;

                // Sample complete GPU-backed packets without charging uncached
                // readback to the benchmark mode. The normal hit still verifies
                // the current boundary bytes using the cached CPU copies above.
                if (preparedVertexVerify && ((preparedVertexHits * 17 + frameIndex) & 63) == 0) {
                    const auto* resident = preparedVertexAtlas.cpu + packet.offset;
                    if (memcmp(resident, source, prefix) != 0 ||
                        memcmp(resident + prefix, span.payload->data(), middle) != 0 ||
                        memcmp(resident + end, source + end, suffix) != 0) {
                        fputs("deko3d prepared vertex packet disagreed with live bytes\n", stderr);
                        abort();
                    }
                    ++preparedVertexAudits;
                }
                return true;
            }
            if (!newPacket) {
                return false;
            }
        }

        if (preparedVertexPacketCount >= kPreparedVertexAtlasEntries) {
            return false;
        }
        // Never recycle a packet while the device is live. Separate appends
        // by page alignment so existing packets remain read-only.
        const uint32_t offset = preparedVertexAtlas.Alloc(bytes, DK_MEMBLOCK_ALIGNMENT);
        if (offset == UINT32_MAX) {
            return false;
        }
        if (!newPacket) {
            newPacket = &preparedVertexPackets[span.payload.get()].front();
        }

        newPacket->payload = span.payload;
        newPacket->offset = offset;
        newPacket->bytes = bytes;
        newPacket->prefix = prefix;
        newPacket->stride = curProg->stride;
        newPacket->boundaries.reserve(prefix + suffix);
        newPacket->boundaries.insert(newPacket->boundaries.end(), source, source + prefix);
        newPacket->boundaries.insert(newPacket->boundaries.end(), source + end, source + bytes);
        auto* resident = preparedVertexAtlas.cpu + offset;
        memcpy(resident, source, prefix);
        memcpy(resident + prefix, span.payload->data(), middle);
        memcpy(resident + end, source + end, suffix);
        gpu = preparedVertexAtlas.gpu + offset;
        ++preparedVertexPacketCount;
        ++preparedVertexInserts;
        return true;
    }

    void DrawTriangles(float* vbo, size_t lenFloats, size_t numTris,
                       const LightingUniforms& lighting, bool lightingDirty,
                       const TransformUniforms& transform, bool transformDirty,
                       std::span<const Interpreter::DeferredVertexSpan> deferred) {
        if (!Recording() || !curProg || !curProg->valid || numTris == 0) {
            return;
        }
        const uint32_t bytes = (uint32_t)(lenFloats * sizeof(float));
        if (bytes != numTris * 3 * curProg->stride) {
            SPDLOG_ERROR("deko3d: mismatched Fast3D vertex layout");
            return;
        }
        // Make room before emitting any commands for this draw. Allocating UBOs
        // after an upload-ring reset must never invalidate this draw's vertices.
        constexpr uint32_t uniformBudget = sizeof(FrameUniforms) + sizeof(DrawUniforms) +
                                          sizeof(LightingUniforms) + sizeof(TransformUniforms) +
                                          8 * DK_UNIFORM_BUF_ALIGNMENT;
        RestoreFullUploadRingIfNeeded(size_t(bytes) + uniformBudget);
        if (bytes > std::min(cur->upload.size, kUploadRingSize) - uniformBudget) {
            SPDLOG_ERROR("deko3d: Fast3D draw exceeds the upload ring");
            return;
        }
        DkGpuAddr gpu;
        const bool resident = UsePreparedVertexPacket(vbo, bytes, deferred, gpu);
        const uint32_t ringBytes = resident ? 0 : bytes;
        const uint32_t needed = ringBytes + uniformBudget;
        MaybeSubmitStagingPrefix(needed, 1);
        if (cur->upload.size - cur->upload.offset < needed) {
            FlushAndWait();
        }
        uint8_t* cpu = nullptr;
        if (!resident && UploadAlloc(bytes, 16, &cpu, &gpu) == UINT32_MAX) {
            return;
        }
        if (!resident && deferred.empty()) {
            memcpy(cpu, vbo, bytes);
        } else if (!resident) {
            // Complement spans are fully written by the ordinary packers.
            // The cache entries stay owned until the synchronous copies return.
            const auto* source = reinterpret_cast<const uint8_t*>(vbo);
            size_t filled = 0;
            for (const auto& span : deferred) {
                const size_t start = span.wordOffset * sizeof(float);
                const size_t size = span.payload->size() * sizeof(float);
                assert(filled <= start && start + size <= bytes);
                memcpy(cpu + filled, source + filled, start - filled);
                memcpy(cpu + start, span.payload->data(), size);
                filled = start + size;
#ifdef GHOSTSHIP_SWITCH_TRACE
                deferredBytes += size;
#endif
            }
            memcpy(cpu + filled, source + filled, bytes - filled);
#ifdef GHOSTSHIP_SWITCH_TRACE
            ++deferredDraws;
#endif
        }
#ifdef GHOSTSHIP_SWITCH_TRACE
        geometryBytes += bytes;
#endif
        FlushState();

        if (frameUniformsDirty || (uniformBindMask & 1) == 0) {
            BindUniform(0, &frameUniforms, sizeof(frameUniforms));
            frameUniformsDirty = false;
        }
        if (drawUniformsDirty || (uniformBindMask & 2) == 0) {
            BindUniform(1, &drawUniforms, sizeof(drawUniforms));
            drawUniformsDirty = false;
        }
        if (lightingDirty || (uniformBindMask & 4) == 0) {
            BindUniform(2, &lighting, sizeof(lighting));
        }
        if (transformDirty || (uniformBindMask & 8) == 0) {
            BindUniform(3, &transform, sizeof(transform));
        }
        dkCmdBufBindVtxBuffer(cmdbuf, 0, gpu, bytes);
        dkCmdBufDraw(cmdbuf, DkPrimitive_Triangles, (uint32_t)numTris * 3, 1, 0, 0);
    }

    // ------------------------------------------------------------------ ImGui

    void ImGuiSetup() {
        DKTRACE("ImGuiSetup");
        auto vsBin = compiler.Get(uam::Stage::Vertex, kImGuiVs);
        auto fsBin = compiler.Get(uam::Stage::Fragment, kImGuiFs);
        imguiProg.valid = !vsBin.empty() && !fsBin.empty() && LoadDksh(vsBin, uam::Stage::Vertex, imguiProg.vs) &&
                          LoadDksh(fsBin, uam::Stage::Fragment, imguiProg.fs);
        imguiProg.numAttribs = 3;
        imguiProg.attribs[0] = DkVtxAttribState{ 0, 0, offsetof(ImDrawVert, pos), DkVtxAttribSize_2x32,
                                                 DkVtxAttribType_Float, 0 };
        imguiProg.attribs[1] =
            DkVtxAttribState{ 0, 0, offsetof(ImDrawVert, uv), DkVtxAttribSize_2x32, DkVtxAttribType_Float, 0 };
        imguiProg.attribs[2] =
            DkVtxAttribState{ 0, 0, offsetof(ImDrawVert, col), DkVtxAttribSize_4x8, DkVtxAttribType_Unorm, 0 };
        imguiProg.stride = sizeof(ImDrawVert);

        // Font atlas
        ImGuiIO& io = ImGui::GetIO();
        unsigned char* pixels;
        int w, h;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
        imguiFontTex = AllocTexId();
        uint32_t savedTile = curTile, savedTex = curTexIds[0];
        curTile = 0;
        curTexIds[0] = imguiFontTex;
        UploadTexture(pixels, w, h);
        curTile = savedTile;
        curTexIds[0] = savedTex;
        io.Fonts->SetTexID(reinterpret_cast<ImTextureID>((uintptr_t)imguiFontTex));
        imguiState = imguiProg.valid ? ImGuiState::Ready : ImGuiState::Failed;
        if (imguiState == ImGuiState::Failed) {
            SPDLOG_CRITICAL("deko3d: ImGui shaders failed to compile; menus and popups will not be drawn");
        }
    }

    void ImGuiRender(ImDrawData* dd) {
        if (!Recording()) {
            return;
        }
        if (imguiState == ImGuiState::Uninitialized) {
            ImGuiSetup();
        }
        if (imguiState != ImGuiState::Ready) {
            return;
        }
        if (ImGui::GetIO().Fonts->TexID == (ImTextureID)0) {
            // The font atlas was rebuilt (e.g. a font size change): upload it again
            ImGuiIO& io = ImGui::GetIO();
            unsigned char* pixels;
            int w, h;
            io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
            uint32_t savedTile = curTile, savedTex = curTexIds[0];
            curTile = 0;
            curTexIds[0] = imguiFontTex;
            UploadTexture(pixels, w, h);
            curTile = savedTile;
            curTexIds[0] = savedTex;
            io.Fonts->SetTexID(reinterpret_cast<ImTextureID>((uintptr_t)imguiFontTex));
        }
        const int fbW = (int)(dd->DisplaySize.x * dd->FramebufferScale.x);
        const int fbH = (int)(dd->DisplaySize.y * dd->FramebufferScale.y);
        if (fbW <= 0 || fbH <= 0 || dd->CmdListsCount == 0) {
            return;
        }
        if (curFb != 0) {
            StartDrawToFramebuffer(0, 0.0f);
        }
        // Reserve the whole UI draw before allocating any slice of the ring.
        // A reset between allocations would reuse vertex or index memory before
        // the GPU could read it.
        const size_t vtxBytes = (size_t)dd->TotalVtxCount * sizeof(ImDrawVert);
        const size_t idxBytes = (size_t)dd->TotalIdxCount * sizeof(ImDrawIdx);
        const size_t needed = vtxBytes + idxBytes + 2 * DK_UNIFORM_BUF_ALIGNMENT + 32;
        RestoreFullUploadRingIfNeeded(needed);
        if (vtxBytes == 0 || idxBytes == 0 || needed > std::min(cur->upload.size, kUploadRingSize)) {
            return;
        }
        MaybeSubmitStagingPrefix(static_cast<uint32_t>(needed), 1);
        if (needed > cur->upload.size - cur->upload.offset) {
            FlushAndWait();
        }
        EmitPendingBarrier();
        if (shaderCodeDirty) {
            dkCmdBufBarrier(cmdbuf, DkBarrier_None, DkInvalidateFlags_Shader);
            shaderCodeDirty = false;
        }

        uint8_t *vcpu, *icpu;
        DkGpuAddr vgpu, igpu;
        if (UploadAlloc(vtxBytes, 16, &vcpu, &vgpu) == UINT32_MAX ||
            UploadAlloc(idxBytes, 16, &icpu, &igpu) == UINT32_MAX) {
            return;
        }
        {
            uint8_t* v = vcpu;
            uint8_t* i = icpu;
            for (int n = 0; n < dd->CmdListsCount; n++) {
                const ImDrawList* cl = dd->CmdLists[n];
                memcpy(v, cl->VtxBuffer.Data, cl->VtxBuffer.Size * sizeof(ImDrawVert));
                memcpy(i, cl->IdxBuffer.Data, cl->IdxBuffer.Size * sizeof(ImDrawIdx));
                v += cl->VtxBuffer.Size * sizeof(ImDrawVert);
                i += cl->IdxBuffer.Size * sizeof(ImDrawIdx);
            }
        }

        // ImGui state
        uint8_t* ucpu;
        DkGpuAddr ugpu;
        if (UploadAlloc(DK_UNIFORM_BUF_ALIGNMENT, DK_UNIFORM_BUF_ALIGNMENT, &ucpu, &ugpu) == UINT32_MAX) {
            return;
        }
        // ImGui pixels (y down) -> clip space (y up on deko3d)
        const float L = dd->DisplayPos.x, T = dd->DisplayPos.y;
        const float R = L + dd->DisplaySize.x, B = T + dd->DisplaySize.y;
        float st[4] = { 2.0f / (R - L), -2.0f / (B - T), -(R + L) / (R - L), (B + T) / (B - T) };
        memcpy(ucpu, st, sizeof(st));
        dkCmdBufBindUniformBuffer(cmdbuf, DkStage_Vertex, 0, ugpu, DK_UNIFORM_BUF_ALIGNMENT);

        DkShader const* shaders[2] = { &imguiProg.vs, &imguiProg.fs };
        dkCmdBufBindShaders(cmdbuf, DkStageFlag_Vertex | DkStageFlag_Fragment, shaders, 2);
        dkCmdBufBindVtxAttribState(cmdbuf, imguiProg.attribs, imguiProg.numAttribs);
        DkVtxBufferState vbs = { imguiProg.stride, 0 };
        dkCmdBufBindVtxBufferState(cmdbuf, &vbs, 1);
        dkCmdBufBindVtxBuffer(cmdbuf, 0, vgpu, vtxBytes);
        dkCmdBufBindIdxBuffer(cmdbuf, sizeof(ImDrawIdx) == 2 ? DkIdxFormat_Uint16 : DkIdxFormat_Uint32, igpu);

        DkRasterizerState rs;
        dkRasterizerStateDefaults(&rs);
        rs.cullMode = DkFace_None;
        dkCmdBufBindRasterizerState(cmdbuf, &rs);
        DkDepthStencilState ds;
        dkDepthStencilStateDefaults(&ds);
        ds.depthTestEnable = 0;
        ds.depthWriteEnable = 0;
        dkCmdBufBindDepthStencilState(cmdbuf, &ds);
        DkColorState cs;
        dkColorStateDefaults(&cs);
        dkColorStateSetBlendEnable(&cs, 0, true);
        dkCmdBufBindColorState(cmdbuf, &cs);
        DkViewport vp = { 0.0f, 0.0f, (float)fbs[0].width, (float)fbs[0].height, 0.0f, 1.0f };
        dkCmdBufSetViewports(cmdbuf, 0, &vp, 1);

        const ImVec2 clipOff = dd->DisplayPos;
        const ImVec2 clipScale = dd->FramebufferScale;
        uint32_t vtxBase = 0, idxBase = 0;
        DkResHandle lastHandle = 0xFFFFFFFF;
        for (int n = 0; n < dd->CmdListsCount; n++) {
            const ImDrawList* cl = dd->CmdLists[n];
            for (int c = 0; c < cl->CmdBuffer.Size; c++) {
                const ImDrawCmd* cmd = &cl->CmdBuffer[c];
                if (cmd->UserCallback != nullptr) {
                    if (cmd->UserCallback != ImDrawCallback_ResetRenderState) {
                        cmd->UserCallback(cl, cmd);
                    }
                    continue;
                }
                ImVec2 cmin((cmd->ClipRect.x - clipOff.x) * clipScale.x, (cmd->ClipRect.y - clipOff.y) * clipScale.y);
                ImVec2 cmax((cmd->ClipRect.z - clipOff.x) * clipScale.x, (cmd->ClipRect.w - clipOff.y) * clipScale.y);
                cmin.x = std::max(cmin.x, 0.0f);
                cmin.y = std::max(cmin.y, 0.0f);
                cmax.x = std::min(cmax.x, (float)fbs[0].width);
                cmax.y = std::min(cmax.y, (float)fbs[0].height);
                if (cmax.x <= cmin.x || cmax.y <= cmin.y) {
                    continue;
                }
                DkScissor sc = { (uint32_t)cmin.x, (uint32_t)cmin.y, (uint32_t)(cmax.x - cmin.x),
                                 (uint32_t)(cmax.y - cmin.y) };
                dkCmdBufSetScissors(cmdbuf, 0, &sc, 1);

                const auto drawTexture = reinterpret_cast<uintptr_t>(cmd->GetTexID());
                uint32_t texId = static_cast<uint32_t>(drawTexture);
                const bool validTexture = texId < textures.size() && textures[texId].hasImage;
                const bool useCrt = crtFilterEnabled && (drawTexture & kCrtGameImageBit) && validTexture;
                if (!validTexture) {
                    texId = imguiFontTex;
                }
                const DkResHandle h = dkMakeTextureHandle(texId, kImGuiSampler);
                if (h != lastHandle) {
                    dkCmdBufBindTexture(cmdbuf, DkStage_Fragment, 0, h);
                    lastHandle = h;
                }
                textures[texId].lastUseSerial = barrierEpoch;
                if (useCrt) {
                    DkShader const* fragment = &crtFragment;
                    dkCmdBufBindShaders(cmdbuf, DkStageFlag_Fragment, &fragment, 1);
                }
                dkCmdBufDrawIndexed(cmdbuf, DkPrimitive_Triangles, cmd->ElemCount, 1, idxBase + cmd->IdxOffset,
                                    (int32_t)(vtxBase + cmd->VtxOffset), 0);
                if (useCrt) {
                    dkCmdBufBindShaders(cmdbuf, DkStageFlag_Fragment, &shaders[1], 1);
                }
            }
            vtxBase += cl->VtxBuffer.Size;
            idxBase += cl->IdxBuffer.Size;
        }
        // Fast3D draws after this rebind everything
        MarkAllDirty();
    }
};

// ---------------------------------------------------------------------------------------------
// 6. Entry points
// ---------------------------------------------------------------------------------------------

thread_local Ship::ResourceManager* GfxRenderingAPIDeko3d::Impl::shaderResources = nullptr;

GfxRenderingAPIDeko3d::GfxRenderingAPIDeko3d(std::shared_ptr<Ship::ConsoleVariable> consoleVariable,
                                             std::shared_ptr<Ship::ResourceManager> resources)
    : mImpl(std::make_unique<Impl>(std::move(consoleVariable), std::move(resources))) {
}

GfxRenderingAPIDeko3d::~GfxRenderingAPIDeko3d() {
    Shutdown();
}

void GfxRenderingAPIDeko3d::Shutdown() {
    mImpl->Shutdown();
}

const char* GfxRenderingAPIDeko3d::GetName() {
    return "deko3d";
}

int GfxRenderingAPIDeko3d::GetMaxTextureSize() {
    return kMaxTextureSize;
}

GfxClipParameters GfxRenderingAPIDeko3d::GetClipParameters() {
    return { false, mImpl->fbs[mImpl->curFb].invertY };
}

void GfxRenderingAPIDeko3d::UnloadShader(ShaderProgram* oldPrg) {
}

void GfxRenderingAPIDeko3d::LoadShader(ShaderProgram* newPrg) {
    mImpl->curProg = reinterpret_cast<ShaderProgramDk*>(newPrg);
}

void GfxRenderingAPIDeko3d::ClearShaderCache() {
    // Already-recorded draws retain their code in the GPU heap. Subsequent
    // lookups regenerate programs against the current template and settings.
    for (auto& entry : mImpl->programs) {
        entry.second.stale = true;
    }
}

ShaderProgram* GfxRenderingAPIDeko3d::CreateAndLoadNewShader(uint64_t shaderId0, uint64_t shaderId1) {
    auto* prg = mImpl->CreateProgram(shaderId0, shaderId1);
    mImpl->curProg = prg;
    mImpl->shadersDirty = true;
    return reinterpret_cast<ShaderProgram*>(prg);
}

ShaderProgram* GfxRenderingAPIDeko3d::LookupShader(uint64_t shaderId0, uint64_t shaderId1) {
    auto it = mImpl->programs.find(std::make_pair(shaderId0, shaderId1));
    return it == mImpl->programs.end() || it->second.stale ? nullptr : reinterpret_cast<ShaderProgram*>(&it->second);
}

void GfxRenderingAPIDeko3d::ShaderGetInfo(ShaderProgram* prg, uint8_t* numInputs, bool usedTextures[2]) {
    auto* p = reinterpret_cast<ShaderProgramDk*>(prg);
    *numInputs = p->numInputs;
    usedTextures[0] = p->usedTextures[0];
    usedTextures[1] = p->usedTextures[1];
}

uint32_t GfxRenderingAPIDeko3d::NewTexture() {
    return mImpl->AllocTexId();
}

void GfxRenderingAPIDeko3d::SelectTexture(int tile, uint32_t textureId) {
    mImpl->curTexIds[tile] = textureId;
    mImpl->curTile = tile;
}

void GfxRenderingAPIDeko3d::UploadTexture(const uint8_t* rgba32Buf, uint32_t width, uint32_t height) {
    mImpl->UploadTexture(rgba32Buf, width, height);
}

void GfxRenderingAPIDeko3d::UploadTextureMip(const uint8_t* rgba32Buf, uint32_t width, uint32_t height,
                                          uint32_t level, uint32_t totalLevels) {
    mImpl->UploadTexture(rgba32Buf, width, height, level, totalLevels, mNextTextureAutoMipmap);
}

void GfxRenderingAPIDeko3d::SetSamplerParameters(int sampler, bool linear_filter, uint32_t cms, uint32_t cmt) {
    mImpl->SetSamplerParameters(sampler, linear_filter, cms, cmt);
}

void GfxRenderingAPIDeko3d::SetDepthTestAndMask(bool depth_test, bool z_upd) {
    mImpl->depthTest = depth_test;
    mImpl->depthMask = z_upd;
}

void GfxRenderingAPIDeko3d::SetZmodeDecal(bool decal) {
    mImpl->decal = decal;
}

void GfxRenderingAPIDeko3d::SetStrictDecal(bool on) {
    mImpl->strictDecal = on;
}

void GfxRenderingAPIDeko3d::SetViewport(int x, int y, int width, int height) {
    auto& i = *mImpl;
    if (i.vpX != x || i.vpY != y || i.vpW != width || i.vpH != height) {
        i.vpX = x;
        i.vpY = y;
        i.vpW = width;
        i.vpH = height;
        i.viewportDirty = true;
    }
}

void GfxRenderingAPIDeko3d::SetScissor(int x, int y, int width, int height) {
    auto& i = *mImpl;
    if (i.scX != x || i.scY != y || i.scW != width || i.scH != height) {
        i.scX = x;
        i.scY = y;
        i.scW = width;
        i.scH = height;
        i.scissorDirty = true;
    }
}

void GfxRenderingAPIDeko3d::SetUseAlpha(bool useAlpha) {
    mImpl->useAlpha = useAlpha;
}

void GfxRenderingAPIDeko3d::ReportPreparedVertexAtlas(uint64_t frames) {
    auto& i = *mImpl;
    if (!i.preparedVertexEnabled) {
        return;
    }
    SPDLOG_WARN("deko3d prepared vertex atlas: {} hits and {} bytes reused in {} frames, {} inserted, {} audited, {} resident bytes, {} first ring peak",
                i.preparedVertexHits, i.preparedVertexBytes, frames, i.preparedVertexInserts, i.preparedVertexAudits,
                i.preparedVertexAtlas.offset, i.firstRingHighWater);
    i.preparedVertexHits = i.preparedVertexBytes = i.preparedVertexInserts = i.preparedVertexAudits = 0;
    i.firstRingHighWater = 0;
}

void GfxRenderingAPIDeko3d::DrawTriangles(float buf_vbo[], size_t buf_vbo_len, size_t buf_vbo_num_tris) {
    DrawTrianglesWithDeferred(buf_vbo, buf_vbo_len, buf_vbo_num_tris, {});
}

void GfxRenderingAPIDeko3d::DrawTrianglesWithDeferred(float buf_vbo[], size_t buf_vbo_len, size_t buf_vbo_num_tris,
                                                      std::span<const Interpreter::DeferredVertexSpan> deferred) {
    auto& draw = mImpl->drawUniforms;
    if (draw.misc[0] != mCurrentPrimDepth || draw.misc[1] != mCurrentMaxLod ||
        mCombinerUniformsDirty || mCustomUniformsDirty) {
        draw.misc[0] = mCurrentPrimDepth;
        draw.misc[1] = mCurrentMaxLod;
        draw.combiner = mCombinerUniforms;
        draw.custom = mCustomUniforms;
        mImpl->drawUniformsDirty = true;
        mCombinerUniformsDirty = mCustomUniformsDirty = false;
    }
    const bool yFlipped = mTransformUniforms.y_scale[0] < 0.0f;
    const bool keepCCW = (mCurrentCullKeepSign > 0) == yFlipped;
    mImpl->cullFace = mCurrentCullKeepSign == 0 ? DkFace_None : (keepCCW ? DkFace_Back : DkFace_Front);
    mImpl->DrawTriangles(buf_vbo, buf_vbo_len, buf_vbo_num_tris, mLightingUniforms, mLightingUniformsDirty,
                         mTransformUniforms, mTransformUniformsDirty, deferred);
    mLightingUniformsDirty = mTransformUniformsDirty = false;
}

void GfxRenderingAPIDeko3d::Init() {
    mImpl->Init();
}

void GfxRenderingAPIDeko3d::OnResize() {
}

void GfxRenderingAPIDeko3d::StartFrame() {
    mImpl->StartFrame();
}

void GfxRenderingAPIDeko3d::EndFrame() {
    mImpl->EndFrame();
}

void GfxRenderingAPIDeko3d::FinishRender() {
}

int GfxRenderingAPIDeko3d::CreateFramebuffer() {
    return mImpl->CreateFramebuffer();
}

void GfxRenderingAPIDeko3d::UpdateFramebufferParameters(int fb_id, uint32_t width, uint32_t height,
                                                        uint32_t msaa_level, bool opengl_invertY, bool render_target,
                                                        bool has_depth_buffer, bool can_extract_depth) {
    // MSAA is not implemented: framebuffers are single-sampled and "resolves" are copies
    mImpl->UpdateFramebufferParameters(fb_id, width, height, opengl_invertY, has_depth_buffer);
}

void GfxRenderingAPIDeko3d::StartDrawToFramebuffer(int fbId, float noiseScale) {
    mImpl->StartDrawToFramebuffer(fbId, noiseScale);
}

void GfxRenderingAPIDeko3d::CopyFramebuffer(int fbDstId, int fbSrcId, int srcX0, int srcY0, int srcX1, int srcY1,
                                            int dstX0, int dstY0, int dstX1, int dstY1) {
    mImpl->CopyFramebuffer(fbDstId, fbSrcId, srcX0, srcY0, srcX1, srcY1, dstX0, dstY0, dstX1, dstY1);
}

void GfxRenderingAPIDeko3d::ClearFramebuffer(bool color, bool depth) {
    mImpl->ClearFramebuffer(color, depth);
}

void GfxRenderingAPIDeko3d::ClearDepthRegion(int x, int y, int w, int h) {
    mImpl->ClearDepthRegion(x, y, w, h);
}

void GfxRenderingAPIDeko3d::ReadFramebufferToCPU(int fbId, uint32_t width, uint32_t height, uint16_t* rgba16Buf) {
    mImpl->ReadFramebufferToCPU(fbId, width, height, rgba16Buf);
}

void GfxRenderingAPIDeko3d::ResolveMSAAColorBuffer(int fbIdTarget, int fbIdSrc) {
    auto& src = mImpl->fbs[fbIdSrc];
    auto& dst = mImpl->fbs[fbIdTarget];
    mImpl->CopyFramebuffer(fbIdTarget, fbIdSrc, 0, 0, src.width, src.height, 0, 0, dst.width, dst.height);
}

std::unordered_map<std::pair<float, float>, uint16_t, hash_pair_ff>
GfxRenderingAPIDeko3d::GetPixelDepth(int fb_id, const std::set<std::pair<float, float>>& coordinates) {
    return mImpl->GetPixelDepth(fb_id, coordinates);
}

void* GfxRenderingAPIDeko3d::GetFramebufferTextureId(int fbId) {
    return (void*)(uintptr_t)mImpl->fbs[fbId].texId;
}

bool GfxRenderingAPIDeko3d::IsFramebufferTextureFlipped(uintptr_t textureId) const {
    const auto& fbs = mImpl->fbs;
    const auto fb = std::find_if(fbs.begin(), fbs.end(), [textureId](const FramebufferDk& framebuffer) {
        return framebuffer.texId == textureId;
    });
    return fb != fbs.end() && fb->invertY;
}

bool GfxRenderingAPIDeko3d::SetCrtFilterEnabled(bool enabled) {
    if (enabled && !mImpl->crtShaderChecked) {
        mImpl->crtShaderReady =
            mImpl->LoadDksh(kCrtFragmentDksh, uam::Stage::Fragment, mImpl->crtFragment);
        mImpl->crtShaderChecked = true;
        if (!mImpl->crtShaderReady) {
            SPDLOG_WARN("deko3d: CRT filter shader unavailable; using standard game output");
        }
    }
    mImpl->crtFilterEnabled = enabled && mImpl->crtShaderReady;
    return mImpl->crtFilterEnabled;
}

uintptr_t GfxRenderingAPIDeko3d::GetGameImageTextureId(uintptr_t textureId) const {
    return mImpl->crtFilterEnabled ? textureId | kCrtGameImageBit : textureId;
}

void GfxRenderingAPIDeko3d::SelectTextureFb(int fbId, int tile) {
    SelectTexture(tile, mImpl->fbs[fbId].texId);
}

void GfxRenderingAPIDeko3d::DeleteTexture(uint32_t texId) {
    auto& i = *mImpl;
    if (texId == 0 || texId >= i.textures.size() || !i.textures[texId].allocated || i.textures[texId].isFramebuffer) {
        return;
    }
    TextureDk& t = i.textures[texId];
    DeferredFree d;
    if (t.hasImage) {
        d.mem = t.mem;
    }
    d.texId = texId;
    i.DeferFree(d);
    t = TextureDk{};
}

void GfxRenderingAPIDeko3d::SetTextureFilter(FilteringMode mode) {
    gfx_texture_cache_clear();
    mImpl->filterMode = mode;
}

FilteringMode GfxRenderingAPIDeko3d::GetTextureFilter() {
    return mImpl->filterMode;
}

ImTextureID GfxRenderingAPIDeko3d::GetTextureById(int id) {
    return reinterpret_cast<ImTextureID>((uintptr_t)id);
}

void GfxRenderingAPIDeko3d::SetCurrentPrimDepth(float depth) {
    mCurrentPrimDepth = depth;
}

void GfxRenderingAPIDeko3d::ImGuiInit() {
    // Resources are created on the first ImGui draw: the window and GUI start before Init()
}

void GfxRenderingAPIDeko3d::ImGuiShutdown() {
}

void GfxRenderingAPIDeko3d::ImGuiNewFrame() {
    // ImGui::NewFrame needs a built font atlas; the texture itself is uploaded on the first draw
    ImGuiIO& io = ImGui::GetIO();
    if (!io.Fonts->IsBuilt()) {
        io.Fonts->Build();
    }
}

void GfxRenderingAPIDeko3d::ImGuiRenderDrawData(ImDrawData* drawData) {
    mImpl->ImGuiRender(drawData);
}

void GfxRenderingAPIDeko3d::SetVsync(bool enabled) {
    mImpl->vsync = enabled;
}

} // namespace Fast
#endif
