#include "gui_bridge.hpp"

namespace crossfeed {

GuiBridge::~GuiBridge() {
    stop();
}

void GuiBridge::post(std::shared_ptr<const std::atomic<bool>> alive,
                     std::function<std::string()> work,
                     std::function<void(const std::string&)> reply) {
    auto request = std::make_unique<Request>();
    request->work = std::move(work);
    request->reply = std::move(reply);
    request->alive = std::move(alive);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) return;
        if (!thread_.joinable())
            thread_ = std::thread([this] { worker_loop(); });
        queue_.push_back(std::move(request));
    }
    // Main thread only: a short drain timer delivers completed work.
    // Cross-thread source attachment is avoided on purpose.
    if (!dispatch_id) dispatch_id = g_timeout_add(20, on_dispatch, this);
    cv_.notify_one();
}

void GuiBridge::worker_loop() {
    for (;;) {
        std::unique_ptr<Request> request;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (queue_.empty()) return; // Stopping; drop nothing further.
            request = std::move(queue_.front());
            queue_.pop_front();
        }
        std::string result;
        if (request->work) result = request->work();
        auto delivery = std::make_unique<Delivery>();
        delivery->alive = request->alive;
        delivery->reply = std::move(request->reply);
        delivery->result = std::move(result);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            done_.push_back(std::move(delivery));
        }
    }
}

void GuiBridge::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        queue_.clear();
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    if (dispatch_id) {
        g_source_remove(dispatch_id);
        dispatch_id = 0;
    }
    done_.clear(); // No replies after destruction.
}

gboolean GuiBridge::on_dispatch(gpointer user_data) {
    auto* bridge = static_cast<GuiBridge*>(user_data);
    std::deque<std::unique_ptr<Delivery>> ready;
    {
        std::lock_guard<std::mutex> lock(bridge->mutex_);
        ready.swap(bridge->done_);
    }
    for (auto& delivery : ready) {
        if (delivery->alive->load(std::memory_order_acquire)) continue; // Caller is gone.
        if (delivery->reply) delivery->reply(delivery->result);
    }
    return TRUE;
}

} // namespace crossfeed
