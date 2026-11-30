#include <cstdlib>
#include <pthread.h>

namespace {
int shared = 0;
pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;

void* worker(void*)
{
    if (std::getenv("DEFECT") == nullptr) {
        pthread_mutex_lock(&mutex);
    }
    shared = 1;
    if (std::getenv("DEFECT") == nullptr) {
        pthread_mutex_unlock(&mutex);
    }
    return nullptr;
}
}  // namespace

// Positive control: both threads take the mutex.
// Negative control: DEFECT=1. Unsynchronized writes of `shared`.
int main()
{
    pthread_t thread {};
    if (std::getenv("DEFECT") == nullptr) {
        pthread_mutex_lock(&mutex);
    }
    pthread_create(&thread, nullptr, worker, nullptr);
    shared = 2;
    if (std::getenv("DEFECT") == nullptr) {
        pthread_mutex_unlock(&mutex);
    }
    pthread_join(thread, nullptr);
    return 0;
}
