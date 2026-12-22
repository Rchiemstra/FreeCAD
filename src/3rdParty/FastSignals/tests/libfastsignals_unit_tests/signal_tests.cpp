#include "catch2/catch.hpp"
#include <fastsignals/signal.h>
#include <memory>
#include <string>

using namespace fastsignals;
using namespace std::literals;

namespace fastsignals::detail
{
struct signal_impl_test_access
{
	static bool mutex_is_available(signal_impl& signal) noexcept
	{
		std::unique_lock lock(signal.m_mutex, std::try_to_lock);
		return lock.owns_lock();
	}

	// Only call while the signal mutex is held by the current thread.
	static size_t id_count_locked(const signal_impl& signal) noexcept
	{
		return signal.m_ids.size();
	}
};
} // namespace fastsignals::detail

namespace
{
template <class T>
class any_of_combiner
{
public:
	static_assert(std::is_same_v<T, bool>);

	using result_type = bool;

	template <class TRef>
	void operator()(TRef&& value)
	{
		m_result = m_result || bool(value);
	}

	result_type get_value() const
	{
		return m_result;
	}

private:
	result_type m_result = {};
};
} // namespace

TEST_CASE("Can connect a few slots and emit", "[signal]")
{
	fastsignals::signal<void(int)> valueChanged;

	int value1 = 0;
	int value2 = 0;
	valueChanged.connect([&value1](int value) {
		value1 = value;
	});
	valueChanged.connect([&value2](int value) {
		value2 = value;
	});
	REQUIRE(value1 == 0);
	REQUIRE(value2 == 0);

	valueChanged(10);
	REQUIRE(value1 == 10);
	REQUIRE(value2 == 10);
}

TEST_CASE("Can safely pass rvalues", "[signal]")
{
	const std::string expected = "If the type T is a reference type, provides the member typedef type which is the type referred to by T. Otherwise type is T.";
	std::string passedValue = expected;
	fastsignals::signal<void(std::string)> valueChanged;

	std::string value1;
	std::string value2;
	valueChanged.connect([&value1](std::string value) {
		value1 = value;
	});
	valueChanged.connect([&value2](std::string value) {
		value2 = value;
	});

	valueChanged(std::move(passedValue));
	REQUIRE(value1 == expected);
	REQUIRE(value2 == expected);
}

TEST_CASE("Can pass mutable ref", "[signal]")
{
	const std::string expected = "If the type T is a reference type, provides the member typedef type which is the type referred to by T. Otherwise type is T.";
	fastsignals::signal<void(std::string&)> valueChanged;

	std::string passedValue;
	valueChanged.connect([expected](std::string& value) {
		value = expected;
	});
	valueChanged(passedValue);

	REQUIRE(passedValue == expected);
}

TEST_CASE("Can disconnect slot with explicit call", "[signal]")
{
	fastsignals::signal<void(int)> valueChanged;

	int value1 = 0;
	int value2 = 0;
	int value3 = 0;
	auto conn1 = valueChanged.connect([&value1](int value) {
		value1 = value;
	});
	auto conn2 = valueChanged.connect([&value2](int value) {
		value2 = value;
	});
	valueChanged.connect([&value3](int value) {
		value3 = value;
	});
	REQUIRE(value1 == 0);
	REQUIRE(value2 == 0);
	REQUIRE(value3 == 0);

	valueChanged(10);
	REQUIRE(value1 == 10);
	REQUIRE(value2 == 10);
	REQUIRE(value3 == 10);

	conn2.disconnect();
	valueChanged(-99);
	REQUIRE(value1 == -99);
	REQUIRE(value2 == 10);
	REQUIRE(value3 == -99);

	conn1.disconnect();
	valueChanged(17);
	REQUIRE(value1 == -99);
	REQUIRE(value2 == 10);
	REQUIRE(value3 == 17);
}

TEST_CASE("Disconnecting a slot releases its capture and retains other slots", "[signal]")
{
	fastsignals::signal<void()> changed;
	auto capture = std::make_shared<int>(0);
	std::weak_ptr<int> observed = capture;
	auto removed = changed.connect([capture] { ++*capture; });
	int remainingCalls = 0;
	changed.connect([&remainingCalls] { ++remainingCalls; });
	capture.reset();

	REQUIRE_FALSE(observed.expired());
	changed();
	REQUIRE(*observed.lock() == 1);
	REQUIRE(remainingCalls == 1);

	removed.disconnect();
	REQUIRE(observed.expired());
	changed();
	REQUIRE(remainingCalls == 2);
}

TEST_CASE("Connect stores its ID before transferring the callable", "[signal]")
{
	detail::signal_impl signal;
	size_t idsWhenTransferred = 0;
	struct ObservedCallable
	{
		detail::signal_impl& signal;
		size_t& idsWhenTransferred;
		std::shared_ptr<int> capture;

		ObservedCallable(detail::signal_impl& s, size_t& ids, std::shared_ptr<int> c)
			: signal(s)
			, idsWhenTransferred(ids)
			, capture(std::move(c))
		{
		}
		ObservedCallable(const ObservedCallable&) = default;
		ObservedCallable(ObservedCallable&& other) noexcept
			: signal(other.signal)
			, idsWhenTransferred(other.idsWhenTransferred)
			, capture(std::move(other.capture))
		{
			if (!detail::signal_impl_test_access::mutex_is_available(signal))
			{
				idsWhenTransferred = detail::signal_impl_test_access::id_count_locked(signal);
			}
		}
		void operator()() const { ++*capture; }
	};
	static_assert(detail::can_use_inplace_buffer<
		detail::function_proxy_impl<ObservedCallable, void>>);

	auto capture = std::make_shared<int>(0);
	std::weak_ptr<int> observed = capture;
	ObservedCallable callback(signal, idsWhenTransferred, capture);
	detail::packed_function function;
	function.init<ObservedCallable, void>(std::move(callback));
	capture.reset();

	const auto id = signal.add(std::move(function));
	REQUIRE(idsWhenTransferred == 1);
	REQUIRE(signal.count() == 1);
	signal.invoke<optional_last_value<void>, void, void()>();
	auto retained = observed.lock();
	REQUIRE(retained);
	REQUIRE(*retained == 1);
	retained.reset();
	signal.remove(id);
	REQUIRE(observed.expired());
	REQUIRE(signal.count() == 0);
}

TEST_CASE("Disconnect releases the final capture after unlocking", "[signal]")
{
	detail::signal_impl signal;
	bool released = false;
	bool mutexWasAvailable = false;
	struct ReleaseProbe
	{
		detail::signal_impl& signal;
		bool& released;
		bool& mutexWasAvailable;
		~ReleaseProbe() noexcept
		{
			mutexWasAvailable = detail::signal_impl_test_access::mutex_is_available(signal);
			released = true;
		}
	};
	auto capture = std::make_shared<ReleaseProbe>(signal, released, mutexWasAvailable);
	auto callback = [capture] {};
	detail::packed_function function;
	function.init<decltype(callback), void>(std::move(callback));
	const auto slotId = signal.add(std::move(function));
	capture.reset();
	REQUIRE_FALSE(released);

	signal.remove(slotId);

	REQUIRE(released);
	REQUIRE(mutexWasAvailable);
	REQUIRE(signal.count() == 0);
}

TEST_CASE("Disconnect all releases captures after unlocking and keeps reconnected slots", "[signal]")
{
	detail::signal_impl signal;
	bool released = false;
	bool mutexWasAvailable = false;
	bool reconnectedCalled = false;
	struct ReleaseProbe
	{
		detail::signal_impl& signal;
		bool& released;
		bool& mutexWasAvailable;
		bool& reconnectedCalled;
		~ReleaseProbe() noexcept
		{
			mutexWasAvailable = detail::signal_impl_test_access::mutex_is_available(signal);
			if (mutexWasAvailable)
			{
				auto callback = [&called = reconnectedCalled] { called = true; };
				detail::packed_function function;
				function.init<decltype(callback), void>(std::move(callback));
				signal.add(std::move(function));
			}
			released = true;
		}
	};
	auto capture = std::make_shared<ReleaseProbe>(signal, released, mutexWasAvailable, reconnectedCalled);
	auto callback = [capture] {};
	detail::packed_function function;
	function.init<decltype(callback), void>(std::move(callback));
	const auto oldId = signal.add(std::move(function));
	capture.reset();
	REQUIRE_FALSE(released);

	signal.remove_all();

	REQUIRE(released);
	REQUIRE(mutexWasAvailable);
	REQUIRE(signal.count() == 1);
	// An old connection must not remove the slot connected by the destructor.
	signal.remove(oldId);
	REQUIRE(signal.count() == 1);
	signal.invoke<void, void, void()>();
	REQUIRE(reconnectedCalled);
}

TEST_CASE("Emission releases disconnected slot capture before locking", "[signal]")
{
	detail::signal_impl signal;
	bool released = false;
	bool mutexWasAvailable = false;
	bool reconnected = false;
	bool reconnectedCalled = false;
	struct ReleaseProbe
	{
		detail::signal_impl& signal;
		bool& released;
		bool& mutexWasAvailable;
		bool& reconnected;
		bool& reconnectedCalled;
		~ReleaseProbe() noexcept
		{
			mutexWasAvailable = detail::signal_impl_test_access::mutex_is_available(signal);
			if (mutexWasAvailable)
			{
				auto callback = [&called = reconnectedCalled] { called = true; };
				detail::packed_function function;
				function.init<decltype(callback), void>(std::move(callback));
				signal.add(std::move(function));
				reconnected = true;
			}
			released = true;
		}
	};
	uint64_t firstId = 0;
	int remainingCalls = 0;
	auto capture = std::make_shared<ReleaseProbe>(
		signal, released, mutexWasAvailable, reconnected, reconnectedCalled);
	auto first = [capture, &signal, &firstId] {
		signal.remove(firstId);
	};
	detail::packed_function firstFunction;
	firstFunction.init<decltype(first), void>(std::move(first));
	firstId = signal.add(std::move(firstFunction));

	auto second = [&remainingCalls] { ++remainingCalls; };
	detail::packed_function secondFunction;
	secondFunction.init<decltype(second), void>(std::move(second));
	signal.add(std::move(secondFunction));

	capture.reset();
	REQUIRE_FALSE(released);

	signal.invoke<optional_last_value<void>, void, void()>();

	REQUIRE(released);
	REQUIRE(mutexWasAvailable);
	REQUIRE(reconnected);
	REQUIRE(reconnectedCalled);
	REQUIRE(remainingCalls == 1);
	REQUIRE(signal.count() == 2);
}

TEST_CASE("Can disconnect slot with scoped_connection", "[signal]")
{
	fastsignals::signal<void(int)> valueChanged;

	int value1 = 0;
	int value2 = 0;
	int value3 = 0;
	{
		scoped_connection conn1 = valueChanged.connect([&value1](int value) {
			value1 = value;
		});
		{
			scoped_connection conn2 = valueChanged.connect([&value2](int value) {
				value2 = value;
			});
			valueChanged.connect([&value3](int value) {
				value3 = value;
			});
			REQUIRE(value1 == 0);
			REQUIRE(value2 == 0);
			REQUIRE(value3 == 0);

			valueChanged(10);
			REQUIRE(value1 == 10);
			REQUIRE(value2 == 10);
			REQUIRE(value3 == 10);
		}

		// conn2 disconnected.
		valueChanged(-99);
		REQUIRE(value1 == -99);
		REQUIRE(value2 == 10);
		REQUIRE(value3 == -99);
	}

	// conn1 disconnected.
	valueChanged(17);
	REQUIRE(value1 == -99);
	REQUIRE(value2 == 10);
	REQUIRE(value3 == 17);
}

TEST_CASE("Can disconnect all", "[signal]")
{
	fastsignals::signal<void(int)> valueChanged;

	int value1 = 0;
	int value2 = 0;
	int value3 = 0;
	valueChanged.connect([&value1](int value) {
		value1 = value;
	});
	valueChanged.connect([&value2](int value) {
		value2 = value;
	});
	valueChanged.connect([&value3](int value) {
		value3 = value;
	});
	REQUIRE(value1 == 0);
	REQUIRE(value2 == 0);
	REQUIRE(value3 == 0);

	valueChanged(63);
	REQUIRE(value1 == 63);
	REQUIRE(value2 == 63);
	REQUIRE(value3 == 63);

	valueChanged.disconnect_all_slots();
	valueChanged(101);
	REQUIRE(value1 == 63);
	REQUIRE(value2 == 63);
	REQUIRE(value3 == 63);
}

TEST_CASE("Can disconnect inside slot", "[signal]")
{
	fastsignals::signal<void(int)> valueChanged;

	int value1 = 0;
	int value2 = 0;
	int value3 = 0;
	connection conn2;
	valueChanged.connect([&value1](int value) {
		value1 = value;
	});
	conn2 = valueChanged.connect([&](int value) {
		value2 = value;
		conn2.disconnect();
	});
	valueChanged.connect([&value3](int value) {
		value3 = value;
	});
	REQUIRE(value1 == 0);
	REQUIRE(value2 == 0);
	REQUIRE(value3 == 0);

	valueChanged(63);
	REQUIRE(value1 == 63);
	REQUIRE(value2 == 63);
	REQUIRE(value3 == 63);

	valueChanged(101);
	REQUIRE(value1 == 101);
	REQUIRE(value2 == 63); // disconnected in slot.
	REQUIRE(value3 == 101);
}

TEST_CASE("Disconnects OK if signal dead first", "[signal]")
{
	connection conn2;
	{
		scoped_connection conn1;
		{
			fastsignals::signal<void(int)> valueChanged;
			conn2 = valueChanged.connect([](int) {
			});
			// Just unused.
			valueChanged.connect([](int) {
			});
			conn1 = valueChanged.connect([](int) {
			});
		}
		REQUIRE(conn2.connected());
		REQUIRE(conn1.connected());
		conn2.disconnect();
		REQUIRE(!conn2.connected());
		REQUIRE(conn1.connected());
	}
	conn2.disconnect();
}

TEST_CASE("Returns last called slot result with default combiner", "[signal]")
{
	connection conn2;
	{
		scoped_connection conn1;
		{
			fastsignals::signal<int(int)> absSignal;
			conn2 = absSignal.connect([](int value) {
				return value * value;
			});
			conn1 = absSignal.connect([](int value) {
				return abs(value);
			});
			absSignal(-1);

			REQUIRE(absSignal(45) == 45);
			REQUIRE(absSignal(-1) == 1);
			REQUIRE(absSignal(-177) == 177);
			REQUIRE(absSignal(0) == 0);
		}
		REQUIRE(conn2.connected());
		conn2.disconnect();
		REQUIRE(!conn2.connected());
	}
	conn2.disconnect();
	REQUIRE(!conn2.connected());
}

TEST_CASE("Works with custom any_of combiner", "[signal]")
{
	using cancellable_signal = fastsignals::signal<bool(std::string), any_of_combiner>;
	cancellable_signal startRequested;
	auto conn1 = startRequested.connect([](std::string op) {
		return op == "1";
	});
	auto conn2 = startRequested.connect([](std::string op) {
		return op == "1" || op == "2";
	});
	REQUIRE(startRequested("0") == false);
	REQUIRE(startRequested("1") == true);
	REQUIRE(startRequested("2") == true);
	REQUIRE(startRequested("3") == false);
	conn1.disconnect();
	conn2.disconnect();
	REQUIRE(startRequested("0") == false);
	REQUIRE(startRequested("1") == false);
	REQUIRE(startRequested("2") == false);
	REQUIRE(startRequested("3") == false);
}

TEST_CASE("Can release scoped connection", "[signal]")
{
	int value2 = 0;
	int value3 = 0;
	fastsignals::signal<void(int)> valueChanged;
	connection conn1;
	{
		scoped_connection conn2;
		scoped_connection conn3;
		conn2 = valueChanged.connect([&value2](int x) {
			value2 = x;
		});
		conn3 = valueChanged.connect([&value3](int x) {
			value3 = x;
		});

		valueChanged(42);
		REQUIRE(value2 == 42);
		REQUIRE(value3 == 42);
		REQUIRE(conn2.connected());
		REQUIRE(conn3.connected());
		REQUIRE(!conn1.connected());

		conn1 = conn3.release();
		REQUIRE(conn2.connected());
		REQUIRE(!conn3.connected());
		REQUIRE(conn1.connected());
		valueChanged(144);
		REQUIRE(value2 == 144);
		REQUIRE(value3 == 144);
	}

	// conn2 disconnected, conn1 connected.
	valueChanged(17);
	REQUIRE(value2 == 144);
	REQUIRE(value3 == 17);
	REQUIRE(conn1.connected());

	conn1.disconnect();
	valueChanged(90);
	REQUIRE(value2 == 144);
	REQUIRE(value3 == 17);
}

TEST_CASE("Can use signal with more than one argument", "[signal]")
{
	fastsignals::signal<void(int, std::string, std::vector<std::string>)> event;

	int value1 = 0;
	std::string value2;
	std::vector<std::string> value3;
	event.connect([&](int v1, const std::string& v2, const std::vector<std::string>& v3) {
		value1 = v1;
		value2 = v2;
		value3 = v3;
	});

	event(9815, "using namespace std::literals!"s, std::vector{ "std::vector"s, "using namespace std::literals"s });
	REQUIRE(value1 == 9815);
	REQUIRE(value2 == "using namespace std::literals!"s);
	REQUIRE(value3 == std::vector{ "std::vector"s, "using namespace std::literals"s });
}

TEST_CASE("Can blocks slots using shared_connection_block", "[signal]")
{
	bool callbackShouldBeCalled = true;
	bool callbackCalled = false;
	const int value = 123;
	fastsignals::signal<void(int)> event;
	auto conn = event.connect([&](int gotValue) {
		CHECK(gotValue == value);
		callbackCalled = true;
		if (!callbackShouldBeCalled)
		{
			FAIL("callback is blocked and should not be called");
		}
	},
		advanced_tag{});
	event(value);
	REQUIRE(callbackCalled);
	shared_connection_block block(conn);
	callbackShouldBeCalled = false;
	callbackCalled = false;
	event(value);
	REQUIRE(!callbackCalled);
	block.unblock();
	callbackShouldBeCalled = true;
	event(value);
	REQUIRE(callbackCalled);
}

TEST_CASE("Other slots are unaffected by the block", "[signal]")
{
	bool callback1Called = false;
	bool callback2Called = false;
	const int value = 123;
	fastsignals::signal<void(int)> event;
	auto conn1 = event.connect([&](int gotValue) {
		CHECK(gotValue == value);
		callback1Called = true;
	},
		advanced_tag{});
	auto conn2 = event.connect([&](int) {
		callback2Called = true;
		FAIL("callback is blocked and should not be called");
	},
		advanced_tag{});
	shared_connection_block block(conn2);
	event(value);
	REQUIRE(callback1Called);
	REQUIRE(!callback2Called);
}

TEST_CASE("Multiple blocks block until last one is unblocked", "[signal]")
{
	bool callbackShouldBeCalled = false;
	bool callbackCalled = false;
	const int value = 123;
	fastsignals::signal<void(int)> event;
	auto conn = event.connect([&](int gotValue) {
		CHECK(gotValue == value);
		callbackCalled = true;
		if (!callbackShouldBeCalled)
		{
			FAIL("callback is blocked and should not be called");
		}
	},
		advanced_tag{});
	shared_connection_block block1(conn);
	shared_connection_block block2(conn);
	event(value);
	REQUIRE(!callbackCalled);
	block1.unblock();
	event(value);
	REQUIRE(!callbackCalled);
	block1.block();
	block2.unblock();
	event(value);
	REQUIRE(!callbackCalled);
	block1.unblock();
	callbackShouldBeCalled = true;
	event(value);
	REQUIRE(callbackCalled);
}

TEST_CASE("Can copy and move shared_connection_block objects", "[signal]")
{
	bool callbackShouldBeCalled = false;
	bool callbackCalled = false;
	const int value = 123;
	fastsignals::signal<void(int)> event;
	auto conn = event.connect([&](int gotValue) {
		CHECK(gotValue == value);
		callbackCalled = true;
		if (!callbackShouldBeCalled)
		{
			FAIL("callback is blocked and should not be called");
		}
	},
		advanced_tag{});
	shared_connection_block block1(conn);

	shared_connection_block block2(block1);
	event(value);
	REQUIRE(block1.blocking());
	REQUIRE(block2.blocking());
	REQUIRE(!callbackCalled);

	shared_connection_block block3(std::move(block2));
	event(value);
	REQUIRE(block1.blocking());
	REQUIRE(!block2.blocking());
	REQUIRE(block3.blocking());
	REQUIRE(!callbackCalled);

	block2 = block3;
	event(value);
	REQUIRE(block1.blocking());
	REQUIRE(block2.blocking());
	REQUIRE(block3.blocking());
	REQUIRE(!callbackCalled);

	block3 = std::move(block2);
	event(value);
	REQUIRE(block1.blocking());
	REQUIRE(!block2.blocking());
	REQUIRE(block3.blocking());
	REQUIRE(!callbackCalled);

	block3 = shared_connection_block(conn, false);
	event(value);
	REQUIRE(block1.blocking());
	REQUIRE(!block2.blocking());
	REQUIRE(!block3.blocking());
	REQUIRE(!callbackCalled);

	block1.unblock();
	callbackShouldBeCalled = true;
	event(value);
	REQUIRE(!block1.blocking());
	REQUIRE(!block2.blocking());
	REQUIRE(!block3.blocking());
	REQUIRE(callbackCalled);
}

TEST_CASE("Unblocks when shared_connection_block goes out of scope")
{
	bool callbackCalled = false;
	const int value = 123;
	fastsignals::signal<void(int)> event;
	auto conn = event.connect([&](int gotValue) {
		CHECK(gotValue == value);
		callbackCalled = true;
	},
		advanced_tag{});

	callbackCalled = false;
	event(value);
	CHECK(callbackCalled);

	{
		callbackCalled = false;
		shared_connection_block block(conn);
		event(value);
		CHECK(!callbackCalled);

		{
			callbackCalled = false;
			shared_connection_block block2(conn);
			event(value);
			CHECK(!callbackCalled);
		}
	}

	callbackCalled = false;
	event(value);
	CHECK(callbackCalled);
}

TEST_CASE("Can disconnect advanced slot using advanced_scoped_connection", "[signal]")
{
	fastsignals::signal<void(int)> valueChanged;

	int value1 = 0;
	int value2 = 0;
	int value3 = 0;
	{
		advanced_scoped_connection conn1 = valueChanged.connect([&value1](int value) {
			value1 = value;
		},
			advanced_tag{});
		{
			advanced_scoped_connection conn2 = valueChanged.connect([&value2](int value) {
				value2 = value;
			},
				advanced_tag{});
			valueChanged.connect([&value3](int value) {
				value3 = value;
			});
			REQUIRE(value1 == 0);
			REQUIRE(value2 == 0);
			REQUIRE(value3 == 0);

			valueChanged(10);
			REQUIRE(value1 == 10);
			REQUIRE(value2 == 10);
			REQUIRE(value3 == 10);
		}

		// conn2 disconnected.
		valueChanged(-99);
		REQUIRE(value1 == -99);
		REQUIRE(value2 == 10);
		REQUIRE(value3 == -99);
	}

	// conn1 disconnected.
	valueChanged(17);
	REQUIRE(value1 == -99);
	REQUIRE(value2 == 10);
	REQUIRE(value3 == 17);
}

TEST_CASE("Can move signal", "[signal]")
{
	fastsignals::signal<void()> src;

	int srcFireCount = 0;
	auto srcConn = src.connect([&srcFireCount] {
		++srcFireCount;
	});

	src();
	REQUIRE(srcFireCount == 1);

	auto dst = std::move(src);

	int dstFireCount = 0;
	auto dstConn = dst.connect([&dstFireCount] {
		++dstFireCount;
	});

	dst();
	REQUIRE(srcFireCount == 2);
	REQUIRE(dstFireCount == 1);

	srcConn.disconnect();
	dstConn.disconnect();
	dst();
	REQUIRE(srcFireCount == 2);
	REQUIRE(dstFireCount == 1);
}

TEST_CASE("Can swap signals", "[signal]")
{
	fastsignals::signal<void()> s1;
	fastsignals::signal<void()> s2;

	int s1FireCount = 0;
	int s2FireCount = 0;

	s1.connect([&s1FireCount] {
		++s1FireCount;
	});

	s2.connect([&s2FireCount] {
		++s2FireCount;
	});

	std::swap(s1, s2);

	s1();
	REQUIRE(s1FireCount == 0);
	REQUIRE(s2FireCount == 1);

	s2();
	REQUIRE(s1FireCount == 1);
	REQUIRE(s2FireCount == 1);
}

TEST_CASE("Signal can be destroyed inside its slot and will call the rest of its slots", "[signal]")
{
	std::optional<fastsignals::signal<void()>> s;
	s.emplace();
	s->connect([&] {
		s.reset();
	});
	bool called = false;
	s->connect([&] {
		called = true;
	});
	(*s)();
	CHECK(called);
}

TEST_CASE("Signal can be used as a slot for another signal", "[signal]")
{
	fastsignals::signal<void()> s1;
	bool called = false;
	s1.connect([&] {
		called = true;
	});

	fastsignals::signal<void()> s2;
	s2.connect(s1);

	s2();

	CHECK(called);
}

// memory leak fix
TEST_CASE("Releases lambda and its captured const data", "[signal]")
{
	struct Captured
	{
		Captured(bool& released)
			: m_released(released)
		{
		}

		~Captured()
		{
			m_released = true;
		}

	private:
		bool& m_released;
	};

	bool released = false;

	{
		const auto captured = std::make_shared<Captured>(released);

		fastsignals::signal<void()> changeSignal;
		changeSignal.connect([captured]{});
	}

	CHECK(released);
}
