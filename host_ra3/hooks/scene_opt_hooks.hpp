#pragma once

#include "host_ra3/loader/config.hpp"
#include <cstdint>

namespace corona::host {

struct SceneOptStats {
    uint64_t quad_adds = 0;
    uint64_t quad_add_dup_skips = 0;
    uint64_t quad_rem_o1 = 0;
    uint64_t quad_rem_fallback = 0;
    uint64_t scene_rem_o1 = 0;
    uint64_t scene_rem_fallback = 0;
    bool installed = false;
};

// Pure T_RENDER W3DScene / QuadTree O(N^2) -> O(1) lossless hooks (100% MP-safe):
// 1) 0x009B38C0 QuadNode::addObj   : eliminates O(N) duplicate scan via [obj+0xFC] + hash index
// 2) 0x009A8400 QuadNode::removeObj: eliminates O(N) linear scan via O(1) index swap-remove
// 3) 0x009AD2C0 W3DScene::removeObj: eliminates O(N) scan of m_allObjects via incremental tail index
bool install_scene_opt_hooks(const HostConfig& cfg) noexcept;

SceneOptStats get_scene_opt_stats() noexcept;

} // namespace corona::host
