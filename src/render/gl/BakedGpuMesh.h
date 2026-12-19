#pragma once
#include "GLCommon.h"
#include <utility>

// section 烘焙网格的 GPU 句柄（仅 IMC_BAKED_SECTION_MESH 路径使用）。
// move-only + RAII：析构释放 VBO/EBO；worker 线程构造的临时句柄恒为 0，不会调 GL。
struct BakedGpuMesh {
    GLuint   vbo = 0;
    GLuint   ebo = 0;
    uint32_t indexCount = 0;

    BakedGpuMesh() = default;
    BakedGpuMesh(const BakedGpuMesh&) = delete;
    BakedGpuMesh& operator=(const BakedGpuMesh&) = delete;
    BakedGpuMesh(BakedGpuMesh&& o) noexcept { swapWith(o); }
    BakedGpuMesh& operator=(BakedGpuMesh&& o) noexcept {
        if (this != &o) { release(); swapWith(o); }
        return *this;
    }
    ~BakedGpuMesh() { release(); }

    bool valid() const { return vbo != 0 && ebo != 0 && indexCount > 0; }

    void release() {
        if (vbo) { glDeleteBuffers(1, &vbo); vbo = 0; }
        if (ebo) { glDeleteBuffers(1, &ebo); ebo = 0; }
        indexCount = 0;
    }

private:
    void swapWith(BakedGpuMesh& o) noexcept {
        std::swap(vbo, o.vbo);
        std::swap(ebo, o.ebo);
        std::swap(indexCount, o.indexCount);
    }
};
