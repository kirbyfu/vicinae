#include "file-index/thread-pool.hpp"

namespace fidx {

ThreadPool::ThreadPool(std::size_t threads) {
  const auto extra = threads > 1 ? threads - 1 : 0;
  m_workers.reserve(extra);
  for (std::size_t i = 0; i < extra; ++i) {
    m_workers.emplace_back([this, i] { work(i + 1); });
  }
}

ThreadPool::~ThreadPool() {
  {
    const std::scoped_lock lock(m_mutex);
    m_stop = true;
  }
  m_wake.notify_all();
  for (auto &worker : m_workers) {
    worker.join();
  }
}

void ThreadPool::drain(std::size_t worker) {
  for (auto i = m_next.fetch_add(1); i < m_count; i = m_next.fetch_add(1)) {
    (*m_fn)(worker, i);
  }
}

void ThreadPool::work(std::size_t worker) {
  std::size_t seen = 0;
  while (true) {
    {
      std::unique_lock lock(m_mutex);
      m_wake.wait(lock, [&] { return m_stop || m_generation != seen; });
      if (m_stop) return;
      seen = m_generation;
    }
    drain(worker);
    {
      const std::scoped_lock lock(m_mutex);
      if (--m_busy == 0) m_done.notify_one();
    }
  }
}

void ThreadPool::forEach(std::size_t count, const std::function<void(std::size_t, std::size_t)> &fn) {
  if (count == 0) return;
  const std::scoped_lock call(m_callMutex);
  if (m_workers.empty()) {
    for (std::size_t i = 0; i < count; ++i) {
      fn(0, i);
    }
    return;
  }
  {
    const std::scoped_lock lock(m_mutex);
    m_fn = &fn;
    m_count = count;
    m_next = 0;
    m_busy = m_workers.size();
    ++m_generation;
  }
  m_wake.notify_all();
  drain(0);
  std::unique_lock lock(m_mutex);
  m_done.wait(lock, [&] { return m_busy == 0; });
}

} // namespace fidx
