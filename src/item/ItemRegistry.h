#pragma once
#include "ItemDefinition.h"
#include <string>
#include <unordered_map>
#include <functional>
#include <memory>

// ── 物品注册表（单例）────────────────────────────────────────────
// 加载 assets/item_registry.json 里的全部物品数据资产（纯 JSON 解析，不涉及 GPU API）。
// 图标纹理由渲染层（src/render/vk/objects/VkTextureMgr.cpp 的 loadItemIcons）在纹理
// 加载后按 RuntimeConfig::debugMode 过滤加载，并回填 ItemDefinition::iconTexture 句柄。
// 返回的指针在注册表生命周期内稳定。
class ItemRegistry {
public:
    static ItemRegistry& instance();

    // 解析 JSON 并注册全部物品定义（不创建任何 GPU 资源）。
    void load(const std::string& jsonPath = "assets/item_registry.json");
    void setLoadedIconCount(size_t n) { m_loadedIcons = n; }

    // 按 id 取定义；不存在返回 nullptr。
    const ItemDefinition* get(const std::string& id) const;

    // 取第一个 category==BLOCK 且 blockType 匹配的定义（破坏方块掉落用）；无则 nullptr。
    const ItemDefinition* getByBlockType(BlockType type) const;

    // 遍历所有已注册定义
    void forEach(const std::function<void(const ItemDefinition&)>& fn) const;

    // 可变遍历（供 RenderSystem 生成方块立方体 UI 图标后回填 guiIconTexture）
    void forEachMutable(const std::function<void(ItemDefinition&)>& fn);

    size_t count() const { return m_defs.size(); }
    size_t loadedIconCount() const { return m_loadedIcons; }

private:
    ItemRegistry() = default;
    ItemRegistry(const ItemRegistry&) = delete;
    ItemRegistry& operator=(const ItemRegistry&) = delete;

    std::unordered_map<std::string, ItemDefinition> m_defs;
    bool   m_loaded = false;
    size_t m_loadedIcons = 0;
};
