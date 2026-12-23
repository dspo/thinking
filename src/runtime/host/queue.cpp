#include "runtime/host/queue.h"

#include <chrono>
#include <utility>

namespace thinking::runtime {

void EventQueue::push(kernel::Json event) {
    {
        std::scoped_lock lock(m_mutex);
        if (m_closed) return;
        m_events.push_back(std::move(event));
    }
    m_cv.notify_one();
}

void EventQueue::close() {
    {
        std::scoped_lock lock(m_mutex);
        m_closed = true;
    }
    m_cv.notify_all();
}

bool EventQueue::closed() const {
    std::scoped_lock lock(m_mutex);
    return m_closed;
}

std::vector<kernel::Json> EventQueue::pop(int maxEvents, int waitMs) {
    std::unique_lock<std::mutex> lock(m_mutex);
    if (maxEvents <= 0) return {};
    if (m_events.empty() && !m_closed && waitMs > 0) {
        m_cv.wait_for(lock, std::chrono::milliseconds(waitMs),
                      [this] { return !m_events.empty() || m_closed; });
    }
    std::vector<kernel::Json> out;
    while (out.size() < static_cast<std::size_t>(maxEvents) && !m_events.empty()) {
        out.push_back(std::move(m_events.front()));
        m_events.pop_front();
    }
    return out;
}

}  // namespace thinking::runtime
