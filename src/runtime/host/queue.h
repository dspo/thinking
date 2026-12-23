#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <vector>

#include "kernel/common/json.h"

namespace thinking::runtime {

// 宿主事件队列（MPSC 入、调用方 poll 出）；close 后 pop 立即返回剩余事件。
class EventQueue {
public:
    void push(kernel::Json event);
    void close();
    [[nodiscard]] bool closed() const;
    [[nodiscard]] std::vector<kernel::Json> pop(int maxEvents, int waitMs);

private:
    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<kernel::Json> m_events;
    bool m_closed = false;
};

}  // namespace thinking::runtime
