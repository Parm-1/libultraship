#pragma once

#include "fast/types.h"
#include <unordered_map>
#if defined(__SWITCH__) && defined(GHOSTSHIP_SWITCH_DEKO3D)
#include <memory_resource>
#endif

union Gfx;

namespace Fast {
#if defined(__SWITCH__) && defined(GHOSTSHIP_SWITCH_DEKO3D)
using MatrixReplacements = std::pmr::unordered_map<Mtx*, MtxF>;
using DisplayListReplacements = std::pmr::unordered_map<Gfx*, Gfx*>;
#else
using MatrixReplacements = std::unordered_map<Mtx*, MtxF>;
using DisplayListReplacements = std::unordered_map<Gfx*, Gfx*>;
#endif
} // namespace Fast
