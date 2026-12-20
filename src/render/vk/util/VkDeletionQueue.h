#pragma once
#include <functional>
#include <utility>
#include <vector>

// 延迟销毁队列：把 GPU 资源的析构推迟到确认在途帧不再使用之后执行。
// 典型用法：每个帧槽各持有一个 DeletionQueue，在等待该帧槽的 fence 之后 flush()。
namespace render::vk {

class DeletionQueue {
public:
    void push(std::function<void()>&& fn) {
        if (fn) m_callbacks.push_back(std::move(fn));
    }

    // 按后进先出顺序执行所有回调并清空队列。
    void flush() {
        for (auto it = m_callbacks.rbegin(); it != m_callbacks.rend(); ++it) {
            (*it)();
        }
        m_callbacks.clear();
    }

    bool empty() const { return m_callbacks.empty(); }
    size_t size() const { return m_callbacks.size(); }

private:
    std::vector<std::function<void()>> m_callbacks;
};

} // namespace render::vk
