#include "gui_bridge.hpp"

namespace crossfeed {

GuiBridge::~GuiBridge() {
    stop();
}

void GuiBridge::post(std::shared_ptr<const std::atomic<bool>> alive,
                     std::function<std::string()> work,
                     std::function<void(const std::string&)> reply) {
    if (alive && !alive->load(std::memory_order_acquire)) return;

    auto request = std::make_unique<Request>();
    request->work = std::move(work);
    request->reply = std::move(reply);
    request->alive = std::move(alive);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) return;
        if (!thread_.joinable()) {
            thread_ = std::thread([this] { worker_loop(); });
        }
        queue_.push_back(std::move(request));
        ++pending_;
    }
    // Main thread only: arm the 20 ms drain timer on demand; it removes itself
    // as soon as pending_ drains back to zero.
    if (!dispatch_id_) {
        dispatch_id_ = g_timeout_add(20, on_dispatch, this);
    }
    cv_.notify_one();
}

bool GuiBridge::has_pending() {
    std::lock_guard<std::mutex> lock(mutex_);
    return pending_ > 0;
}

void GuiBridge::worker_loop() {
    for (;;) {
        std::unique_ptr<Request> request;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (stopping_ && queue_.empty()) return;
            if (queue_.empty()) continue;
            request = std::move(queue_.front());
            queue_.pop_front();
        }
        std::string result;
        if (request->work) result = request->work();
        auto delivery = std::make_unique<Delivery>();
        delivery->alive = std::move(request->alive);
        delivery->reply = std::move(request->reply);
        delivery->result = std::move(result);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_) return;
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
    if (dispatch_id_) {
        g_source_remove(dispatch_id_);
        dispatch_id_ = 0;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        done_.clear();
        pending_ = 0;
        stopping_ = false;
    }
}

gboolean GuiBridge::on_dispatch(gpointer user_data) {
    auto* bridge = static_cast<GuiBridge*>(user_data);
    std::deque<std::unique_ptr<Delivery>> ready;
    bool keep_polling = true;
    {
        std::lock_guard<std::mutex> lock(bridge->mutex_);
        ready.swap(bridge->done_);
        if (bridge->pending_ >= ready.size()) {
            bridge->pending_ -= ready.size();
        } else {
            bridge->pending_ = 0;
        }
        keep_polling = (bridge->pending_ > 0);
        if (!keep_polling) {
            // Clear before callbacks run so a reply that calls post() re-arms
            // a fresh timer cleanly without colliding with G_SOURCE_REMOVE.
            bridge->dispatch_id_ = 0;
        }
    }
    for (auto& delivery : ready) {
        if (delivery->alive && !delivery->alive->load(std::memory_order_acquire)) continue;
        if (delivery->reply) delivery->reply(delivery->result);
    }
    return keep_polling ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

} // namespace crossfeed
