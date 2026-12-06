#pragma once
#include <atomic>

namespace fastsignals::detail
{

class spin_mutex
{
public:
	spin_mutex() = default;
	spin_mutex(const spin_mutex&) = delete;
	spin_mutex& operator=(const spin_mutex&) = delete;
	spin_mutex(spin_mutex&&) = delete;
	spin_mutex& operator=(spin_mutex&&) = delete;

	inline bool try_lock() noexcept
	{
		return !m_busy.exchange(true, std::memory_order_acquire);
	}

	inline void lock() noexcept
	{
		while (!try_lock())
		{
			/* do nothing */;
		}
	}

	inline void unlock() noexcept
	{
		m_busy.store(false, std::memory_order_release);
	}

private:
	// FreeCAD: std::atomic<bool> rather than std::atomic_flag. GCC inlines
	// atomic_flag operations even with -fno-inline-atomics, so the Helgrind
	// gate (ci/woodpecker/valgrind/hgatomic.c) could not see this lock and
	// reported every signal connect and disconnect as a race. exchange and
	// store compile to the same instructions in a normal build.
	std::atomic<bool> m_busy{false};
};

} // namespace fastsignals::detail
