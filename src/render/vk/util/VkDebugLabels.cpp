#include "VkDebugLabels.h"
#include <cstring>

namespace render::vk {

bool debugUtilsAvailable() {
    return vkCmdBeginDebugUtilsLabelEXT != nullptr &&
           vkSetDebugUtilsObjectNameEXT != nullptr &&
           vkCmdEndDebugUtilsLabelEXT != nullptr;
}

void setObjectName(VkDevice device, VkObjectType objectType, uint64_t handle, const char* name) {
    if (!vkSetDebugUtilsObjectNameEXT || device == VK_NULL_HANDLE || handle == 0 || !name) return;
    VkDebugUtilsObjectNameInfoEXT info{};
    info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
    info.objectType = objectType;
    info.objectHandle = handle;
    info.pObjectName = name;
    vkSetDebugUtilsObjectNameEXT(device, &info);
}

void cmdBeginLabel(VkCommandBuffer cmd, const char* name, const float* color) {
    if (!vkCmdBeginDebugUtilsLabelEXT || !name) return;
    VkDebugUtilsLabelEXT label{};
    label.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
    label.pLabelName = name;
    if (color) {
        for (int i = 0; i < 4; ++i) label.color[i] = color[i];
    }
    vkCmdBeginDebugUtilsLabelEXT(cmd, &label);
}

void cmdEndLabel(VkCommandBuffer cmd) {
    if (!vkCmdEndDebugUtilsLabelEXT) return;
    vkCmdEndDebugUtilsLabelEXT(cmd);
}

void cmdInsertLabel(VkCommandBuffer cmd, const char* name, const float* color) {
    if (!vkCmdInsertDebugUtilsLabelEXT || !name) return;
    VkDebugUtilsLabelEXT label{};
    label.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
    label.pLabelName = name;
    if (color) {
        for (int i = 0; i < 4; ++i) label.color[i] = color[i];
    }
    vkCmdInsertDebugUtilsLabelEXT(cmd, &label);
}

} // namespace render::vk
