#pragma once

#include "core.h"
struct Vertex {
    glm::vec3 Position;
    glm::ivec1 faceIndex;
    glm::vec2 TexCoords;
    glm::vec3 Normal;
    glm::vec3 tangent;
    glm::vec3 bitangent;
    int count;
    Vertex() {

    }
    Vertex(const glm::vec3& pos, unsigned int faceIndex_, const glm::vec3& tex, const glm::vec3& nor)
        : Position(pos), faceIndex(faceIndex_), TexCoords(tex), Normal(nor) {
    }
    Vertex(float x, float y, float z, int index, float u, float v, float nx, float ny, float nz) {
        Position = glm::vec3(x, y, z);
        faceIndex = glm::ivec1(index);
        TexCoords = glm::vec2(u, v);
        Normal = glm::vec3(nx, ny, nz);
    }

    Vertex(float x, float y, float z, float index, float u, float v, float nx, float ny, float nz) {
        Position = glm::vec3(x, y, z);
        faceIndex = glm::ivec1((int)index);
        TexCoords = glm::vec2(u, v);
        Normal = glm::vec3(nx, ny, nz);
    }
};


const std::vector<Vertex> vertices = {
    { -0.5f, -0.5f,  0.5f, 0.0f, 0.0f, 1.0f,  0.0f, 0.0f, 1.0f },
    {  0.5f, -0.5f,  0.5f, 0.0f, 1.0f, 1.0f,  0.0f, 0.0f, 1.0f },
    {  0.5f,  0.5f,  0.5f, 0.0f, 1.0f, 0.0f,  0.0f, 0.0f, 1.0f },
    { -0.5f,  0.5f,  0.5f, 0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 1.0f },

    {  0.5f, -0.5f, -0.5f, 1.0f, 0.0f, 1.0f,  0.0f, 0.0f, -1.0f },
    { -0.5f, -0.5f, -0.5f, 1.0f, 1.0f, 1.0f,  0.0f, 0.0f, -1.0f },
    { -0.5f,  0.5f, -0.5f, 1.0f, 1.0f, 0.0f,  0.0f, 0.0f, -1.0f },
    {  0.5f,  0.5f, -0.5f, 1.0f, 0.0f, 0.0f,  0.0f, 0.0f, -1.0f },

    { -0.5f, -0.5f, -0.5f, 2.0f, 0.0f, 1.0f, -1.0f, 0.0f, 0.0f },
    { -0.5f, -0.5f,  0.5f, 2.0f, 1.0f, 1.0f, -1.0f, 0.0f, 0.0f },
    { -0.5f,  0.5f,  0.5f, 2.0f, 1.0f, 0.0f, -1.0f, 0.0f, 0.0f },
    { -0.5f,  0.5f, -0.5f, 2.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f },

    {  0.5f, -0.5f,  0.5f, 3.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f },
    {  0.5f, -0.5f, -0.5f, 3.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f },
    {  0.5f,  0.5f, -0.5f, 3.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f },
    {  0.5f,  0.5f,  0.5f, 3.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f },

    { -0.5f,  0.5f,  0.5f, 4.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f },
    {  0.5f,  0.5f,  0.5f, 4.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f },
    {  0.5f,  0.5f, -0.5f, 4.0f, 1.0f, 1.0f, 0.0f, 1.0f, 0.0f },
    { -0.5f,  0.5f, -0.5f, 4.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f },

    { -0.5f, -0.5f, -0.5f, 5.0f, 0.0f, 1.0f, 0.0f, -1.0f, 0.0f },
    {  0.5f, -0.5f, -0.5f, 5.0f, 1.0f, 1.0f, 0.0f, -1.0f, 0.0f },
    {  0.5f, -0.5f,  0.5f, 5.0f, 1.0f, 0.0f, 0.0f, -1.0f, 0.0f },
    { -0.5f, -0.5f,  0.5f, 5.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f }
};

const std::vector<unsigned int> indices = {
    0, 1, 2,
    0, 2, 3,

    4, 5, 6,
    4, 6, 7,

    8, 9, 10,
    8, 10, 11,

    12, 13, 14,
    12, 14, 15,

    16, 17, 18,
    16, 18, 19,

    20, 21, 22,
    20, 22, 23
};

//const std::vector<glm::vec3> birch_logs_pos_vec = {
//    {1.0 ,0.0 ,1.0},
//    {3.0 ,0.0 ,1.0},
//    {5.0 ,0.0 ,1.0},
//    {7.0 ,0.0 ,1.0},
//    {1.0 ,0.0 ,3.0},
//    {3.0 ,0.0 ,3.0},
//    {5.0 ,0.0 ,3.0},
//    {7.0 ,0.0 ,3.0},
//    {1.0 ,0.0 ,5.0},
//    {3.0 ,0.0 ,5.0},
//    {5.0 ,0.0 ,5.0},
//    {7.0 ,0.0 ,5.0},
//    {1.0 ,0.0 ,7.0},
//    {3.0 ,0.0 ,7.0},
//    {5.0 ,0.0 ,7.0},
//    {7.0 ,0.0 ,7.0},
//    {2.0 ,0.0 ,2.0},
//    {4.0 ,0.0 ,2.0},
//    {6.0 ,0.0 ,2.0},
//    {8.0 ,0.0 ,2.0},
//    {2.0 ,0.0 ,4.0},
//    {4.0 ,0.0 ,4.0},
//    {6.0 ,0.0 ,4.0},
//    {8.0 ,0.0 ,4.0},
//    {2.0 ,0.0 ,6.0},
//    {4.0 ,0.0 ,6.0},
//    {6.0 ,0.0 ,6.0},
//    {8.0 ,0.0 ,6.0},
//    {2.0 ,0.0 ,8.0},
//    {4.0 ,0.0 ,8.0},
//    {6.0 ,0.0 ,8.0},
//    {8.0 ,0.0 ,8.0},
//};

const std::vector<glm::vec3> grass_block_logs_pos_vec = {
    {1.0 ,-1.0 ,1.0},
    {3.0 ,-1.0 ,1.0},
    {5.0 ,-1.0 ,1.0},
    {7.0 ,-1.0 ,1.0},
    {1.0 ,-1.0 ,3.0},
    {3.0 ,-1.0 ,3.0},
    {5.0 ,-1.0 ,3.0},
    {7.0 ,-1.0 ,3.0},
    {1.0 ,-1.0 ,5.0},
    {3.0 ,-1.0 ,5.0},
    {5.0 ,-1.0 ,5.0},
    {7.0 ,-1.0 ,5.0},
    {1.0 ,-1.0 ,7.0},
    {3.0 ,-1.0 ,7.0},
    {5.0 ,-1.0 ,7.0},
    {7.0 ,-1.0 ,7.0},
};

const float skyboxVertices[] = {
    // positions          
    -1.0f,  1.0f, -1.0f,
    -1.0f, -1.0f, -1.0f,
     1.0f, -1.0f, -1.0f,
     1.0f, -1.0f, -1.0f,
     1.0f,  1.0f, -1.0f,
    -1.0f,  1.0f, -1.0f,

    -1.0f, -1.0f,  1.0f,
    -1.0f, -1.0f, -1.0f,
    -1.0f,  1.0f, -1.0f,
    -1.0f,  1.0f, -1.0f,
    -1.0f,  1.0f,  1.0f,
    -1.0f, -1.0f,  1.0f,

     1.0f, -1.0f, -1.0f,
     1.0f, -1.0f,  1.0f,
     1.0f,  1.0f,  1.0f,
     1.0f,  1.0f,  1.0f,
     1.0f,  1.0f, -1.0f,
     1.0f, -1.0f, -1.0f,

    -1.0f, -1.0f,  1.0f,
    -1.0f,  1.0f,  1.0f,
     1.0f,  1.0f,  1.0f,
     1.0f,  1.0f,  1.0f,
     1.0f, -1.0f,  1.0f,
    -1.0f, -1.0f,  1.0f,

    -1.0f,  1.0f, -1.0f,
     1.0f,  1.0f, -1.0f,
     1.0f,  1.0f,  1.0f,
     1.0f,  1.0f,  1.0f,
    -1.0f,  1.0f,  1.0f,
    -1.0f,  1.0f, -1.0f,

    -1.0f, -1.0f, -1.0f,
    -1.0f, -1.0f,  1.0f,
     1.0f, -1.0f, -1.0f,
     1.0f, -1.0f, -1.0f,
    -1.0f, -1.0f,  1.0f,
     1.0f, -1.0f,  1.0f
};

const std::vector<std::string> faces
{
    "resources/textures/skybox/right.png",
    "resources/textures/skybox/left.png",
    "resources/textures/skybox/top.png",
    "resources/textures/skybox/bottom.png",
    "resources/textures/skybox/front.png",
    "resources/textures/skybox/back.png",
};


// 运行时窗口/渲染分辨率（启动时由 VkApp::createGameWindow 按配置/显示器设置，
// 并随 framebuffer resize 更新；全工程 UI/鼠标/相机宽高比统一读取这两个变量）。
inline unsigned int SCR_WIDTH = 1200;
inline unsigned int SCR_HEIGHT = 900;

const unsigned int SHADOW_WIDTH = 4096;
const unsigned int SHADOW_HEIGHT = 4096;

const float MAX_SHADOW_DISTANCE = 180.0f;

// 运行时实际级联数由 RuntimeConfig.csmCascadeCount 决定
// 取 min(配置, CASCADE_COUNT)。
const int CASCADE_COUNT = 4;
// 每级联默认分辨率（可被 RuntimeConfig.csmShadowSize 覆盖）
const int CSM_SHADOW_SIZE = 2048;

// 长按计时阈值，单位秒。低于该值的按下事件视为点击。
const float LONG_PRESS_SEC = 0.10f;