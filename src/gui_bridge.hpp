// Engine bridge worker: socket I/O and subprocess control run on one worker
// thread; replies are marshalled back to the GUI thread by a 20 ms drain
// timer. The mechanism is domain-free — it knows nothing about the engine.
#pragma once

#include <atomic>
#include <condition_variable>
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
    // ordered. alive is the caller's shutdown flag: a reply whose caller is
    // gone is dropped instead of touching freed widgets. Main thread only.
    void post(std::shared_ptr<const std::atomic<bool>> alive,
              std::function<std::string()> work,
              std::function<void(const std::string&)> reply);
    // Main thread only: join the worker and cancel the drain timer.
    void stop();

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
    std::deque<std::unique_ptr<Delivery>> done_; // Completed work.
    bool stopping_ = false;
    guint dispatch_id = 0; // Main-thread drain timer.
};

} // namespace crossfeed
