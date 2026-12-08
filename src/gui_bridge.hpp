// Engine bridge worker: socket I/O and subprocess control run on one worker
// thread; replies are marshalled back to the GUI thread by a 20 ms drain
// timer that runs only while work is pending. The mechanism is domain-free —
// it knows nothing about the engine.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <glib.h>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace crossfeed {

class GuiBridge {
public:
    // Joins the worker and drops any replies not yet delivered.
    ~GuiBridge();

    // FIFO queueing keeps SET transactions and the polls that observe them
    // ordered. alive is the caller's liveness flag (true while alive, false
    // once destroyed; nullptr means always deliver): a reply whose caller is
    // gone is dropped instead of touching freed widgets. Main thread only.
    void post(std::shared_ptr<const std::atomic<bool>> alive,
              std::function<std::string()> work,
              std::function<void(const std::string&)> reply);

    // Main thread only: join the worker, cancel the drain timer, and reset
    // queue state so no stale replies fire after shutdown.
    void stop();

    // Main thread only: true while any request is queued, running, or awaiting
    // main-thread reply delivery.
    bool has_pending();

    // Main thread only: active GLib drain source id (0 when idle).
    guint active_timer_id() const { return dispatch_id_; }

private:
    struct Request {
        std::function<std::string()> work;
        std::function<void(const std::string&)> reply;
        std::shared_ptr<const std::atomic<bool>> alive;
    };
    struct Delivery {
        std::shared_ptr<const std::atomic<bool>> alive;
        std::function<void(const std::string&)> reply;
        std::string result;
    };

    static gboolean on_dispatch(gpointer user_data);
    void worker_loop();

    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::unique_ptr<Request>> queue_;
    std::deque<std::unique_ptr<Delivery>> done_;
    size_t pending_ = 0; // Guarded by mutex_: queued + in-worker + in-done_.
    bool stopping_ = false;
    guint dispatch_id_ = 0; // Main-thread drain timer (armed only when pending_ > 0).
};

} // namespace crossfeed
