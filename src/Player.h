#pragma once
struct GLFWwindow;
#include "Camera.h"
#include "item/Item.h"
#include "item/ItemStack.h"
#include "UI/UIHotbar.h"
#include "UI/UIInventory.h"
#include "UI/UIManager.h"
#include "collision/AABB.h"
#include "collision/PhysicsConstants.h"
#include "Data.h"
#include "model/PlayerModel.h"
#include "model/PlayerAnimator.h"
#include <memory>
#include <vector>
#include <functional>

// 前向声明
class ChunkManager;
class RenderSystem;
class DroppedItemManager;
class PlayerModelRenderer;
struct PlayerSaveData;

// 玩家类 - 集成摄像机、物品栏、输入管理和物理系统
class Player {
public:
    // 构造函数
    Player(std::shared_ptr<Camera> camera, GLFWwindow* window);
    ~Player();

    // 初始化
    void initialize(UIManager& uiManager, const std::string& skinPath = "assets/model/player/wide/steve.png");

    // 更新玩家状态（包括物理更新）
    void update(float deltaTime, ChunkManager& chunkManager, RenderSystem& renderSystem);

    // 物理更新（单独调用，用于精细控制）
    void updatePhysics(float deltaTime, ChunkManager& chunkManager);

    // 输入处理
    void processMouseMovement(float xoffset, float yoffset);
    void processMouseButton(int button, int action);
    void processKey(int key, int action);
    void processMouseScroll(double xoffset, double yoffset);

    // 摄像机访问
    std::shared_ptr<Camera> getCamera() const { return m_camera; }

    // 模型访问（由 RenderSystem 调用进行绘制）
    // 返回 nullptr 表示尚未初始化或加载失败
    PlayerModel* getModel() { return m_model.get(); }
    PlayerModelRenderer* getModelRenderer() { return m_modelRenderer.get(); }
    const std::string& getSkinPath() const { return m_skinPath; }
    const PlayerPose& getPose() const { return m_animator.getPose(); }
    PlayerAnimator& getAnimator() { return m_animator; }

    // 模型脚底中心的世界坐标（供 RenderSystem 绘制时使用）
    glm::vec3 getModelFootPosition() const;

    // 第一/第三人称切换（F3）
    bool isThirdPerson() const { return m_thirdPerson; }
    void toggleThirdPerson() { m_thirdPerson = !m_thirdPerson; updateCameraPosition(); }

    // 是否应渲染自身模型（第一人称下一般不渲染）
    bool shouldRenderOwnModel() const { return m_thirdPerson; }

    // 走路镜头抖动的当前最终幅度 / 相位（供 RenderSystem 让第一人称手持物同步抖动）
    float getViewBobAmp() const { return m_bobAmpFinal; }
    float getViewBobPhase() const { return m_bobPhase; }

    // 左键是否处于按下状态（供第一人称手部挥动：点击一次、长按循环）
    bool isLeftMousePressed() const { return m_leftMousePressed; }

    // 重置鼠标视角首帧标记（背包关闭、光标模式切换后调用，避免视角跳变）
    void resetMouseLook() { m_firstMouse = true; m_leftMousePressed = false; m_rightMousePressed = false; }

    // 清空所有移动/鼠标输入状态（打开背包时调用，避免按住的键在冻结期间持续生效）
    void clearInput() {
        m_moveInput = {};
        m_spectatorInput = {};
        m_leftMousePressed = false;
        m_rightMousePressed = false;
    }

    // 玩家物理属性访问
    glm::vec3 getPosition() const { return m_position; }  // 玩家碰撞箱中心
    glm::vec3 getVelocity() const { return m_velocity; }
    glm::vec3 getAcceleration() const { return m_acceleration; }
    bool isOnGround() const { return m_onGround; }
    bool isCrouching() const { return m_isCrouching; }

    // 设置玩家位置（用于传送等）
    void setPosition(const glm::vec3& position);

    // 自动化测试 / 调试：直接控制视线与眼睛位置（不经过鼠标输入）。
    // eye 为相机眼睛世界坐标；yaw/pitch 单位为度，pitch 会自动夹到 ±89。
    void setLook(float yaw, float pitch);
    glm::vec3 getEyePosition() const;
    void setEyePosition(const glm::vec3& eye);
    // 观察者模式：无重力、无碰撞，位置由测试台直接设置。
    void setSpectatorMode(bool on);

    // 存档数据（定义在 ChunkSaveManager.h）
    PlayerSaveData getSaveData() const;
    void loadSaveData(const PlayerSaveData& data);

    // 将玩家放置在地面上
    void placeOnGround(ChunkManager& chunkManager);

    // 获取玩家AABB碰撞箱
    AABB getAABB() const;

    // 物品栏管理
    // 背包共 36 格：slot 0-8 = hotbar，9-35 = 主背包。
    static constexpr int HOTBAR_SIZE    = 9;
    static constexpr int INVENTORY_SIZE = 36;

    void initHotbarItems();
    int  getSelectedSlot() const;
    void setSelectedSlot(int slot);

    // 背包访问（供背包界面同步 / 掉落物拾取）
    std::vector<ItemStack>& getInventory() { return m_inventory; }
    const std::vector<ItemStack>& getInventory() const { return m_inventory; }

    // 当前 hotbar 选中格的物品栈（可能为空栈）。返回指针便于就地修改 / 判空。
    ItemStack* getSelectedStack();

    // 把 hotbar（slot 0-8）同步到 UIHotbar 显示（图标 / 数量 / 耐久）
    void syncHotbarUI();

    // 背包整理：把 src 格移动 / 合并 / 交换到 dst 格。合并时余量留 src。
    void moveStack(int src, int dst);

    // 尝试把一个物品栈加入背包（先合并同类，再填空格）。stack 会被就地减少，
    // 返回是否被完全吸收（count 归零）。
    bool addToInventory(ItemStack& stack);

    // 掉落物管理器（World 注入），供 F 丢弃 / 破坏方块掉落生成实体
    void setDroppedItemManager(DroppedItemManager* mgr) { m_droppedItems = mgr; }
    // 从指定槽丢出 count 个（沿视线抛出）。slot<0 用当前选中格。
    void dropFromSlot(int slot, int count);

    // ── 光标携带栈（背包拖拽：鼠标本身作为一个物品格）────────────
    // 长按脱离到光标的物品栈。非空时它「不占背包格」，故背包可空出该格继续吸附掉落物。
    ItemStack& getCursorStack() { return m_cursorStack; }
    const ItemStack& getCursorStack() const { return m_cursorStack; }
    bool hasCursorStack() const { return !m_cursorStack.empty(); }
    // 把某格整栈拿到光标（光标须为空、该格须有物品）。源格清空。
    void pickUpToCursor(int slot);
    // 把光标栈落到某格：空格→放下；同类→合并（余量留光标）；异类→交换。
    void placeCursorToSlot(int slot);
    // 把光标栈作为掉落物丢到世界（沿视线抛出），清空光标。
    void dropCursorStack();
    // 关背包时收尾：光标栈尽量塞回背包，塞不下的丢到世界。
    void returnCursorToInventory();

    // 方块交互
    bool tryBreakBlock(ChunkManager& chunkManager);
    bool tryPlaceBlock(ChunkManager& chunkManager);

    // 获取交互距离
    float getInteractionDistance() const { return m_interactionDistance; }

    // 三速系统参数设置（开放参数，方便调整）
    void setAirSpeed(float speed) { m_airSpeed = speed; }
    void setWalkSpeed(float speed) { m_walkSpeed = speed; }
    void setRunSpeed(float speed) { m_runSpeed = speed; }
    void setCrouchSpeed(float speed) { m_crouchSpeed = speed; }
    void setDoubleTapThreshold(float threshold) { m_doubleTapThreshold = threshold; }
    void setGroundAccel(float accel) { m_groundAccel = accel; }
    void setGroundDecel(float decel) { m_groundDecel = decel; }
    void setAirAccel(float accel) { m_airAccel = accel; }
    void setAirDecel(float decel) { m_airDecel = decel; }
    void setGravity(float g) { m_gravity = g; }
    void setJumpVelocity(float v) { m_jumpVelocity = v; }

    // 获取当前速度参数
    float getAirSpeed() const { return m_airSpeed; }
    float getWalkSpeed() const { return m_walkSpeed; }
    float getRunSpeed() const { return m_runSpeed; }
    float getCrouchSpeed() const { return m_crouchSpeed; }
    float getDoubleTapThreshold() const { return m_doubleTapThreshold; }
    float getGroundAccel() const { return m_groundAccel; }
    float getGroundDecel() const { return m_groundDecel; }
    float getAirAccel() const { return m_airAccel; }
    float getAirDecel() const { return m_airDecel; }
    bool isRunning() const { return m_isRunning; }

    // 获取UI热栏
    std::shared_ptr<UIHotbar> getHotbar() const { return m_hotbar; }
    // 获取背包界面（E 键开合，World 驱动可见性 + 拖拽）
    std::shared_ptr<UIInventory> getInventoryUI() const { return m_inventoryUI; }

    // 移动模式
    enum class MoveMode { Normal, Spectator };
    MoveMode getMoveMode() const { return m_moveMode; }
    float getSpectatorSpeedMultiplier() const { return m_spectatorSpeedMul; }
    void setSpectatorBaseSpeed(float s) { m_spectatorBaseSpeed = s; }
    float getSpectatorBaseSpeed() const { return m_spectatorBaseSpeed; }

    // 物理控制
    void jump();
    void setCrouching(bool crouching);
    void applyForce(const glm::vec3& force);
    void setVelocity(const glm::vec3& velocity);

    // 回调函数设置
    void setOnBlockSelectedCallback(std::function<void(const glm::ivec3&)> callback) {
        m_onBlockSelectedCallback = callback;
    }

    void setOnBlockClearedCallback(std::function<void()> callback) {
        m_onBlockClearedCallback = callback;
    }

private:
    // 摄像机
    std::shared_ptr<Camera> m_camera;
    GLFWwindow* m_window;
    UIManager* m_uiManager = nullptr;

    // 模型与动画器
    std::unique_ptr<PlayerModel> m_model;
    std::unique_ptr<PlayerModelRenderer> m_modelRenderer;
    std::string m_skinPath;   // 本地玩家皮肤文件路径（Vulkan/GL 渲染层共用）
    PlayerAnimator m_animator;
    bool m_thirdPerson = false;
    float m_thirdPersonDistance = 4.0f; // 第三人称相机距离玩家的距离（方块）

    // 走路镜头抖动（view bobbing）：仅本地第一人称，只叠加到相机、不改 m_position，
    // 故网络对端看不到。m_bobPhase 按走过距离推进（步频同步），m_bobAmount 平滑强度，
    // m_bobAmpFinal 是叠加了 scale/奔跑倍率后的最终幅度（供第一人称手持物同步抖动）。
    glm::vec3 m_viewBobOffset = glm::vec3(0.0f);
    float m_bobPhase   = 0.0f;
    float m_bobAmount  = 0.0f;
    float m_bobAmpFinal = 0.0f;

    // 玩家物理属性
    glm::vec3 m_position;      // 玩家碰撞箱中心（世界坐标）
    glm::vec3 m_velocity;      // 当前速度
    glm::vec3 m_acceleration;  // 当前加速度
    bool m_onGround = false;   // 是否站在地面上
    bool m_isCrouching = false; // 是否处于蹲伏状态

    // 摄像机偏移（相对于玩家中心）
    glm::vec3 m_cameraOffsetStanding = glm::vec3(0.0f, 0.0f, 0.0f);
    glm::vec3 m_cameraOffsetCrouching = glm::vec3(0.0f, 0.0f, 0.0f);

    // 碰撞箱尺寸（宽×高×深）
    struct {
        float width = PhysicsConstants::PLAYER_WIDTH;          // X轴
        float height = PhysicsConstants::PLAYER_HEIGHT_STANDING; // Y轴（当前高度，初始为站立高度）
        float depth = PhysicsConstants::PLAYER_DEPTH;          // Z轴
        float standingHeight = PhysicsConstants::PLAYER_HEIGHT_STANDING; // 站立高度
        float crouchingHeight = PhysicsConstants::PLAYER_HEIGHT_CROUCHING; // 蹲伏高度
    } m_collisionBox;

    // 物理参数（开放参数，可通过setter调整）
    float m_mass = PhysicsConstants::PLAYER_MASS;
    float m_gravity = PhysicsConstants::GRAVITY;
    float m_jumpVelocity = PhysicsConstants::PLAYER_JUMP_VELOCITY; // 跳跃初速度 (m/s)
    float m_airSpeed = PhysicsConstants::PLAYER_AIR_SPEED;         // 空中水平目标速度 (m/s)
    float m_walkSpeed = PhysicsConstants::PLAYER_WALK_SPEED;       // 行走目标速度 (m/s)
    float m_runSpeed = PhysicsConstants::PLAYER_RUN_SPEED;         // 跑步目标速度 (m/s)
    float m_crouchSpeed = PhysicsConstants::PLAYER_CROUCH_SPEED;   // 蹲伏目标速度 (m/s)
    float m_groundAccel = PhysicsConstants::GROUND_ACCEL;          // 地面加速度 (m/s²)
    float m_groundDecel = PhysicsConstants::GROUND_DECEL;          // 地面减速度 (m/s²)
    float m_airAccel = PhysicsConstants::AIR_ACCEL;                // 空中加速度 (m/s²)
    float m_airDecel = PhysicsConstants::AIR_DECEL;                // 空中减速度 (m/s²)

    // 物品栏（36 格，slot 0-8 = hotbar）
    std::vector<ItemStack> m_inventory;
    ItemStack m_cursorStack;   // 光标携带栈（不占背包格）
    std::shared_ptr<UIHotbar> m_hotbar;
    std::shared_ptr<UIInventory> m_inventoryUI;
    DroppedItemManager* m_droppedItems = nullptr;

    // 输入状态
    bool m_leftMousePressed = false;
    bool m_rightMousePressed = false;
    bool m_firstMouse = true;
    float m_lastX = 0.0f;
    float m_lastY = 0.0f;

    // 移动输入
    struct {
        bool forward = false;
        bool backward = false;
        bool left = false;
        bool right = false;
        bool jump = false;
        bool sprint = false;
        bool crouch = false;
    } m_moveInput;

    // 方块选择
    struct {
        bool hasSelected = false;
        glm::ivec3 blockPos;
        glm::ivec3 adjacentPos;
        BlockFace  hitFace = BlockFace::UP;     // 玩家视线击中目标方块的面
        BlockState blockState;                  // 被选中方块的完整状态
    } m_selection;

    // 交互距离
    float m_interactionDistance = 8.0f;

    // 动作冷却
    float m_lastBreakTime = 0.0f;
    float m_lastPlaceTime = 0.0f;
    const float ACTION_COOLDOWN = 0.25f; // 左键动画挥手间隔（秒）也是最小破坏间隔，右键放置也用同一间隔

    // 速度控制
    // 三速系统相关变量
    bool m_isRunning = false;
    bool m_forwardWasReleased = false;
    float m_lastForwardPressTime = 0.0f;
    float m_doubleTapThreshold = PhysicsConstants::DOUBLE_TAP_THRESHOLD;

    // 移动模式
    MoveMode m_moveMode = MoveMode::Normal;

    // 观察者模式参数
    float m_spectatorBaseSpeed = 10.0f;   // 基础速度 (m/s)
    float m_spectatorSpeedMul = 1.0f;     // 速度倍率（Q/E线性增减，可为负）
    float m_spectatorMulStep = 0.5f;      // 每次Q/E调整的步长
    struct {
        bool up = false;    // 空格
        bool down = false;  // Ctrl
    } m_spectatorInput;

    // 回调函数
    std::function<void(const glm::ivec3&)> m_onBlockSelectedCallback;
    std::function<void()> m_onBlockClearedCallback;

    // 私有方法
    void updateBlockSelection(ChunkManager& chunkManager, RenderSystem& renderSystem);
    void handleMovementInput(float deltaTime);

    // 物理相关方法
    void updateCameraPosition();
    void clampVelocity();
    void updateSpectator(float deltaTime);
    // 走路镜头抖动：每帧推进相位/强度并刷新 m_viewBobOffset（内部会调 updateCameraPosition）
    void updateViewBob(float deltaTime);

    // 碰撞检测 - 分轴移动+碰撞解算
    void getAllCollisions(ChunkManager& chunkManager, std::vector<CollisionResult>& collisions) const;
    void moveAxis(int axis, float displacement, ChunkManager& chunkManager);

    // 方块交互处理
    void handleBlockInteraction(ChunkManager& chunkManager);

    // 初始化默认物品
    void initDefaultItems();
};