#include "BlockType.h"
#include <functional>
#include <unordered_map> 


//// 特化std::hash<BlockFaceType>
//namespace std {
//    template<>
//    struct hash<BlockFaceType> {
//        size_t operator()(const BlockFaceType& bf) const noexcept {
//            // 显式转换枚举为uint8_t，确保哈希函数能处理
//            size_t hash_type = hash<uint8_t>{}(static_cast<uint8_t>(bf.type));
//            size_t hash_face = hash<uint8_t>{}(static_cast<uint8_t>(bf.face_id));
//
//            // 更健壮的哈希组合方式（减少碰撞）
//            return hash_type ^ (hash_face << 1);
//        }
//    };
//}
// 定义BlockFaceType的静态成员变量
namespace { BlockFaceType::TextureLayerLookupFn g_textureLayerLookup = nullptr; }
void BlockFaceType::setTextureLayerLookup(TextureLayerLookupFn fn) { g_textureLayerLookup = fn; }
int BlockFaceType::lookupTextureLayer(const char* name) {
    return g_textureLayerLookup ? g_textureLayerLookup(name) : -1;
}
std::unordered_map<BlockFaceType, int> BlockFaceType::type_to_texture;
int BlockFaceType::side_layer_by_type[BlockFaceType::kLayerLookupSize] = { 0 };
int BlockFaceType::end_layer_by_type [BlockFaceType::kLayerLookupSize] = { 0 };
int BlockFaceType::layer_by_type_face[BlockFaceType::kLayerLookupSize][6];
bool BlockFaceType::occludes_by_type[BlockFaceType::kLayerLookupSize] = { 0 };

int BlockFaceType::getTextureLayer(BlockFaceType key) {
    auto it = type_to_texture.find(key);
    return (it != type_to_texture.end()) ? it->second : -1;
}

void BlockFaceType::init_type_map()
{
    // stone
    type_to_texture[{ BLOCK_STONE, RIGHT }] = lookupTextureLayer("stone");
    type_to_texture[{ BLOCK_STONE, LEFT }] = lookupTextureLayer("stone");
    type_to_texture[{ BLOCK_STONE, UP }] = lookupTextureLayer("stone");
    type_to_texture[{ BLOCK_STONE, DOWN }] = lookupTextureLayer("stone");
    type_to_texture[{ BLOCK_STONE, FRONT }] = lookupTextureLayer("stone");
    type_to_texture[{ BLOCK_STONE, BACK }] = lookupTextureLayer("stone");

    // grass
    type_to_texture[{ BLOCK_GRASS, RIGHT }] = lookupTextureLayer("grass_block_side");
    type_to_texture[{ BLOCK_GRASS, LEFT }] = lookupTextureLayer("grass_block_side");
    type_to_texture[{ BLOCK_GRASS, UP }] = lookupTextureLayer("grass_block_top");
    type_to_texture[{ BLOCK_GRASS, DOWN }] = lookupTextureLayer("dirt");
    type_to_texture[{ BLOCK_GRASS, FRONT }] = lookupTextureLayer("grass_block_side");
    type_to_texture[{ BLOCK_GRASS, BACK }] = lookupTextureLayer("grass_block_side");

    // DIRT
    type_to_texture[{ BLOCK_DIRT, RIGHT }] = lookupTextureLayer("dirt");
    type_to_texture[{ BLOCK_DIRT, LEFT }] = lookupTextureLayer("dirt");
    type_to_texture[{ BLOCK_DIRT, UP }] = lookupTextureLayer("dirt");
    type_to_texture[{ BLOCK_DIRT, DOWN }] = lookupTextureLayer("dirt");
    type_to_texture[{ BLOCK_DIRT, FRONT }] = lookupTextureLayer("dirt");
    type_to_texture[{ BLOCK_DIRT, BACK }] = lookupTextureLayer("dirt");

    // BLOCK_WOOD
    type_to_texture[{ BLOCK_WOOD, RIGHT }] = lookupTextureLayer("oak_log");
    type_to_texture[{ BLOCK_WOOD, LEFT }] = lookupTextureLayer("oak_log");
    type_to_texture[{ BLOCK_WOOD, UP }] = lookupTextureLayer("oak_log_top");
    type_to_texture[{ BLOCK_WOOD, DOWN }] = lookupTextureLayer("oak_log_top");
    type_to_texture[{ BLOCK_WOOD, FRONT }] = lookupTextureLayer("oak_log");
    type_to_texture[{ BLOCK_WOOD, BACK }] = lookupTextureLayer("oak_log");

    // glowstone（萤石：六面同纹理，自发光方块）
    type_to_texture[{ BLOCK_GLOWSTONE, RIGHT }] = lookupTextureLayer("glowstone");
    type_to_texture[{ BLOCK_GLOWSTONE, LEFT }] = lookupTextureLayer("glowstone");
    type_to_texture[{ BLOCK_GLOWSTONE, UP }] = lookupTextureLayer("glowstone");
    type_to_texture[{ BLOCK_GLOWSTONE, DOWN }] = lookupTextureLayer("glowstone");
    type_to_texture[{ BLOCK_GLOWSTONE, FRONT }] = lookupTextureLayer("glowstone");
    type_to_texture[{ BLOCK_GLOWSTONE, BACK }] = lookupTextureLayer("glowstone");

    // 带轴方块的"侧面层 / 端面层"查表。
    //   side_layer_by_type[t] >= 0  → 该方块走"带轴渲染路径"：CPU 端往 InstanceData 写 sideLayer，
    //                                  shader 端按 orient 在 sideLayer / endLayer 间切换。
    //   side_layer_by_type[t] == -1 → 该方块走"老路径"：CPU 端按 face 查 type_to_texture。
    // 目前仅 BLOCK_WOOD 是 hasAxis 方块。
    for (int i = 0; i < kLayerLookupSize; ++i) {
        side_layer_by_type[i] = -1;
        end_layer_by_type[i]  = -1;
    }
    side_layer_by_type[BLOCK_WOOD] = lookupTextureLayer("oak_log");
    end_layer_by_type [BLOCK_WOOD] = lookupTextureLayer("oak_log_top");

    // 逐面纹理层 / 遮挡属性扁平表（建网格热路径 O(1) 数组查表）
    for (int t = 0; t < kLayerLookupSize; ++t) {
        occludes_by_type[t] = BlockOccludesFace(static_cast<BlockType>(t));
        for (int f = 0; f < 6; ++f) {
            auto it = type_to_texture.find({ static_cast<BlockType>(t),
                                             static_cast<BlockFace>(f) });
            layer_by_type_face[t][f] = (it != type_to_texture.end()) ? it->second : -1;
        }
    }
}

