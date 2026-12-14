/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <array>
#include <limits>

#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include "ardour/silence_cycle.h"

class SilenceCycleTest : public CppUnit::TestFixture
{
	CPPUNIT_TEST_SUITE (SilenceCycleTest);
	CPPUNIT_TEST (all_positions);
	CPPUNIT_TEST (ambiguous_or_unstable);
	CPPUNIT_TEST (invalid_input);
	CPPUNIT_TEST_SUITE_END ();

public:
	void all_positions ();
	void ambiguous_or_unstable ();
	void invalid_input ();
};

CPPUNIT_TEST_SUITE_REGISTRATION (SilenceCycleTest);

using namespace ARDOUR::SilenceCycle;

void
SilenceCycleTest::all_positions ()
{
	for (uint32_t initial = 0; initial < 512; ++initial) {
		std::array<float, 1024> left = {};
		std::array<float, 1024> right = {};
		left[initial] = left[initial + 512] = 1.e-16f;
		right[initial] = right[initial + 512] = -1.e-16f;
		right[(initial + 1) % 512] = right[(initial + 1) % 512 + 512] = 9.e-17f;
		CPPUNIT_ASSERT_EQUAL (static_cast<int> (initial), peak (left.data (), right.data (), 1024));
		for (uint32_t target = 0; target < 512; ++target) {
			uint32_t shift = advance (initial, target);
			CPPUNIT_ASSERT (shift < 512);
			CPPUNIT_ASSERT_EQUAL (target, (initial + 512 - shift) % 512);
		}
	}
}

void
SilenceCycleTest::ambiguous_or_unstable ()
{
	std::array<float, 1024> left = {};
	std::array<float, 1024> right = {};
	auto locate = [&] { return peak (left.data (), right.data (), 1024); };
	CPPUNIT_ASSERT_EQUAL (-1, locate ());
	left[0] = 1.e-16f;
	CPPUNIT_ASSERT_EQUAL (-1, locate ());
	left[512] = 1.e-16f;
	CPPUNIT_ASSERT_EQUAL (0, locate ());
	right[2] = right[514] = -1.e-16f;
	CPPUNIT_ASSERT_EQUAL (-1, locate ());
	right[2] = -1.02e-16f;
	CPPUNIT_ASSERT_EQUAL (-1, locate ());
	right[514] = -1.021e-16f;
	CPPUNIT_ASSERT_EQUAL (2, locate ());
	left[1] = left[513] = 1.e-3f;
	CPPUNIT_ASSERT_EQUAL (-1, locate ());
}

void
SilenceCycleTest::invalid_input ()
{
	std::array<float, 1024> left = {};
	std::array<float, 1024> right = {};
	left[511] = left[1023] = 1.e-16f;
	CPPUNIT_ASSERT_EQUAL (-1, peak (nullptr, right.data (), 1024));
	CPPUNIT_ASSERT_EQUAL (-1, peak (left.data (), nullptr, 1024));
	CPPUNIT_ASSERT_EQUAL (-1, peak (left.data (), right.data (), 512));
	CPPUNIT_ASSERT_EQUAL (-1, peak (left.data (), right.data (), 2048));
	right[250] = std::numeric_limits<float>::quiet_NaN ();
	CPPUNIT_ASSERT_EQUAL (-1, peak (left.data (), right.data (), 1024));
	right[250] = std::numeric_limits<float>::infinity ();
	CPPUNIT_ASSERT_EQUAL (-1, peak (left.data (), right.data (), 1024));
}
