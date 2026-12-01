#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <stop_token>
#include <thread>

// Positive control: DEFECT unset. Every handoff FreeCAD uses is synchronized:
// a mutex, an atomic release/acquire flag, a condition notified after unlock,
// a shared_ptr whose last owner is another thread, a promise/future, and a
// stop_token. Helgrind must report nothing. The atomic cases pass only with
// hgatomic.so preloaded and the control built like the debug variant
// (-fno-inline-atomics, -latomic).
//
// Negative controls, each must report a Race:
//   DEFECT=lock     unsynchronized writes of `shared`.
//   DEFECT=relaxed  a payload published with a relaxed flag. Proves the atomic
//                   shim adds no edge for relaxed operations.
namespace {
int shared = 0;
pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;

bool defect(const char* name)
{
    const char* value = std::getenv("DEFECT");
    return value != nullptr && std::strcmp(value, name) == 0;
}

void* worker(void*)
{
    const bool locked = !defect("lock");
    if (locked) {
        pthread_mutex_lock(&mutex);
    }
    shared = 1;
    if (locked) {
        pthread_mutex_unlock(&mutex);
    }
    return nullptr;
}

void mutexHandoff()
{
    const bool locked = !defect("lock");
    pthread_t thread {};
    if (locked) {
        pthread_mutex_lock(&mutex);
    }
    pthread_create(&thread, nullptr, worker, nullptr);
    shared = 2;
    if (locked) {
        pthread_mutex_unlock(&mutex);
    }
    pthread_join(thread, nullptr);
}

int atomicHandoff()
{
    const auto publish = defect("relaxed") ? std::memory_order_relaxed : std::memory_order_release;
    const auto observe = defect("relaxed") ? std::memory_order_relaxed : std::memory_order_acquire;
    int payload = 0;
    std::atomic<bool> ready {false};
    std::thread writer([&] {
        payload = 42;
        ready.store(true, publish);
    });
    while (!ready.load(observe)) {
        sched_yield();
    }
    const int seen = payload;
    writer.join();
    return seen;
}

int conditionHandoff()
{
    std::mutex lock;
    std::condition_variable changed;
    bool ready = false;
    int payload = 0;
    std::thread waiter([&] {
        std::unique_lock guard(lock);
        changed.wait(guard, [&] { return ready; });
        payload += 1;
    });
    {
        std::lock_guard guard(lock);
        payload = 41;
        ready = true;
    }
    // Notify after unlock: correct, and reported by Helgrind as Dubious.
    // helgrind.supp suppresses that kind; see the block there.
    changed.notify_all();
    waiter.join();
    return payload;
}

int sharedOwnerHandoff()
{
    struct Box
    {
        int value = 0;
    };
    auto box = std::make_shared<Box>();
    box->value = 7;
    std::thread owner([copy = box]() mutable {
        copy->value += 1;
        copy.reset();
    });
    box.reset();
    owner.join();
    return 0;
}

int futureHandoff()
{
    std::promise<int> promise;
    auto future = promise.get_future();
    int payload = 0;
    std::thread producer([&] {
        payload = 5;
        promise.set_value(payload);
    });
    const int value = future.get();
    const int seen = payload;
    producer.join();
    return value + seen;
}

int stopHandoff()
{
    int payload = 0;
    int seen = 0;
    {
        std::jthread worker([&](std::stop_token token) {
            while (!token.stop_requested()) {
                sched_yield();
            }
            seen = payload;
        });
        payload = 9;
        worker.request_stop();
    }
    return seen;
}
}  // namespace

int main()
{
    mutexHandoff();
    int checks = 0;
    checks += atomicHandoff() == 42 ? 0 : 1;
    checks += conditionHandoff() == 42 ? 0 : 1;
    checks += sharedOwnerHandoff();
    checks += futureHandoff() == 10 ? 0 : 1;
    checks += stopHandoff() == 9 ? 0 : 1;
    return checks;
}
