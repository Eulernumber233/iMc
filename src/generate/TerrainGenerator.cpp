// [file name]: TerrainGenerator.cpp
#include "TerrainGenerator.h"
#include "../chunk/ChunkDimensions.h"
#include <cmath>
#include <algorithm>
#include <cstring>
#include <iostream>

struct TerrainGenerator::Impl {
    uint64_t seed = 0;

    float generateTerrainNoise(int worldX, int worldZ) const {
        const float fx = static_cast<float>(worldX);
        const float fz = static_cast<float>(worldZ);

        float baseFbm = Noise::fractalBrownianMotion2D(
            fx * 0.012f, fz * 0.012f,
            5, 0.55f, 2.1f, seed);
        float base = baseFbm * 2.0f - 1.0f;               // [-1, 1]

        float ridgeRaw = Noise::perlin2D(fx * 0.018f, fz * 0.018f, seed + 2027);
        float ridge = 1.0f - std::fabs(ridgeRaw);         // [0, 1]
        ridge = ridge * ridge;
        ridge = ridge * 2.0f - 1.0f;                      // [-1, 1]

        float detailFbm = Noise::fractalBrownianMotion2D(
            fx * 0.06f, fz * 0.06f,
            3, 0.5f, 2.0f, seed + 3041);
        float detail = detailFbm * 2.0f - 1.0f;           // [-1, 1]

        float signed_h = base * 0.55f + ridge * 0.35f + detail * 0.10f;
        signed_h = std::clamp(signed_h, -1.0f, 1.0f);

        const float minY = 30.0f;
        const float maxY = 60.0f;
        float worldY = 0.5f * (minY + maxY) + 0.5f * (maxY - minY) * signed_h;

        float norm = worldY / static_cast<float>(Chunk::HEIGHT);
        return std::clamp(norm, 0.0f, 1.0f);
    }
};

TerrainGenerator::TerrainGenerator()
    : m_impl(std::make_unique<Impl>()) {
    m_impl->seed = m_params.seed;
}

TerrainGenerator::~TerrainGenerator() = default;

void TerrainGenerator::setSeed(uint64_t seed) {
    m_params.seed = seed;
    m_impl->seed = seed;
}

void TerrainGenerator::fillChunkBuffer(BlockState* dst, const glm::ivec2& chunkPos) const {
    if (!dst) return;

    const int W = ChunkConstants::CHUNK_WIDTH;
    const int H = ChunkConstants::CHUNK_HEIGHT;
    const int D = ChunkConstants::CHUNK_DEPTH;

    int startX = chunkPos.x * W;
    int startZ = chunkPos.y * D;

    // 整块先清成空气（O(VOL) memset，比逐格写空气快很多），下面只写 y <= groundHeight 的实体格。
    // 地形生成全部写无轴向。带朝向的方块（橡树原木等）由放置流程负责。
    std::memset(dst, 0, static_cast<size_t>(W) * H * D * sizeof(BlockState));

    for (int localZ = 0; localZ < D; ++localZ) {
        for (int localX = 0; localX < W; ++localX) {
            int worldX = startX + localX;
            int worldZ = startZ + localZ;

            float heightValue = m_impl->generateTerrainNoise(worldX, worldZ);
            int groundHeight = std::clamp(
                static_cast<int>(heightValue * H), 0, H - 1);

            const BlockState stoneState(BLOCK_STONE, ORIENT_NONE);
            const BlockState dirtState(BLOCK_DIRT, ORIENT_NONE);
            const BlockState topState((groundHeight >= 50) ? BLOCK_GRASS : BLOCK_DIRT, ORIENT_NONE);
            const int stoneTop = std::min(groundHeight, 44);   // y < 45 为石头
            for (int y = 0; y <= stoneTop; ++y) {
                dst[(y * D + localZ) * W + localX] = stoneState;
            }
            for (int y = 45; y < groundHeight; ++y) {
                dst[(y * D + localZ) * W + localX] = dirtState;
            }
            dst[(groundHeight * D + localZ) * W + localX] = topState;
        }
    }
}

float TerrainGenerator::getHeightAt(int worldX, int worldZ) const {
    float heightValue = m_impl->generateTerrainNoise(worldX, worldZ);
    return heightValue * Chunk::HEIGHT;
}

BlockType TerrainGenerator::getBlockAt(int worldX, int worldY, int worldZ) const {
    float heightValue = m_impl->generateTerrainNoise(worldX, worldZ);
    int groundHeight = std::clamp(
        static_cast<int>(heightValue * Chunk::HEIGHT),
        0, Chunk::HEIGHT - 1);

    if (worldY > groundHeight) {
        return BLOCK_AIR;
    }
    if (worldY < 45) {
        return BLOCK_STONE;
    }
    if (worldY == groundHeight) {
        return (worldY >= 50) ? BLOCK_GRASS : BLOCK_DIRT;
    }
    return BLOCK_DIRT;
}
