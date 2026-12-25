#pragma once

// Minimal Catch2-to-GoogleTest adapter for compiling the vendored FastSignals
// unit tests into the FreeCAD test inventory.
#include <gtest/gtest.h>

#ifndef FASTSIGNALS_TEST_SUITE
#define FASTSIGNALS_TEST_SUITE FastSignals
#endif

#define FASTSIGNALS_TEST_CASE_JOIN_IMPL(a, b) a##b
#define FASTSIGNALS_TEST_CASE_JOIN(a, b) FASTSIGNALS_TEST_CASE_JOIN_IMPL(a, b)

#define TEST_CASE(name, ...)                                                                 \
	TEST(FASTSIGNALS_TEST_SUITE, FASTSIGNALS_TEST_CASE_JOIN(FastSignalsLine_, __LINE__))

#define REQUIRE(...) ASSERT_TRUE((__VA_ARGS__))
#define REQUIRE_FALSE(...) ASSERT_FALSE((__VA_ARGS__))
#define CHECK(...) EXPECT_TRUE((__VA_ARGS__))
#define REQUIRE_THROWS(...) ASSERT_ANY_THROW((__VA_ARGS__))
#define REQUIRE_THROWS_AS(expr, exceptionType) ASSERT_THROW(expr, exceptionType)
#define REQUIRE_NOTHROW(...) ASSERT_NO_THROW((__VA_ARGS__))
#define CHECK_THROWS(...) EXPECT_ANY_THROW((__VA_ARGS__))
#undef FAIL
#define FAIL(...) ADD_FAILURE() << __VA_ARGS__
