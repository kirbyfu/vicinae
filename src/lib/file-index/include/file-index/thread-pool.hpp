#pragma once
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace fidx {

/// Fixed workers plus the calling thread. Items are handed out one at a time, which balances fast and slow
/// cores.
class ThreadPool {
public:
  explicit ThreadPool(std::size_t threads);
  ~ThreadPool();
  ThreadPool(const ThreadPool &) = delete;
  ThreadPool &operator=(const ThreadPool &) = delete;

  std::size_t size() const { return m_workers.size() + 1; }

  /// Runs `fn(worker, item)` for every item in [0, count) and waits. Calls from several threads are
  /// serialized.
  void forEach(std::size_t count, const std::function<void(std::size_t, std::size_t)> &fn);

private:
  void work(std::size_t worker);
  void drain(std::size_t worker);

  std::mutex m_callMutex;
  std::mutex m_mutex;
  std::condition_variable m_wake;
  std::condition_variable m_done;
  const std::function<void(std::size_t, std::size_t)> *m_fn = nullptr;
  std::size_t m_count = 0;
  std::atomic<std::size_t> m_next = 0;
  std::size_t m_busy = 0;
  std::size_t m_generation = 0;
  bool m_stop = false;
  std::vector<std::thread> m_workers;
};

} // namespace fidx
