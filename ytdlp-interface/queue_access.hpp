#pragma once

#include <mutex>
#include <shared_mutex>

namespace queue_access
{
	inline std::shared_mutex mutex;
	inline thread_local std::shared_lock<std::shared_mutex> *current_worker = nullptr;

	// Workers can share the queue. The UI needs exclusive access to erase rows.
	class worker
	{
		std::shared_lock<std::shared_mutex> lock {mutex};
	public:
		worker() { current_worker = &lock; }
		~worker() { current_worker = nullptr; }
	};

	// Only release queue access around a wait that cannot call back into the GUI.
	class idle_wait
	{
		std::shared_lock<std::shared_mutex> *lock = current_worker;
	public:
		idle_wait() { if(lock) lock->unlock(); }
		~idle_wait() { if(lock) lock->lock(); }
		idle_wait(const idle_wait &) = delete;
		idle_wait &operator=(const idle_wait &) = delete;
	};
}
