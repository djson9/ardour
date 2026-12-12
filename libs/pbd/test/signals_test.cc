#include "signals_test.h"
#include "pbd/signals.h"

using namespace std;

CPPUNIT_TEST_SUITE_REGISTRATION (SignalsTest);

void
SignalsTest::setUp ()
{
}

class Emitter {
public:
	void emit () {
		Fred ();
	}

	PBD::Signal<void()> Fred;
};

static int N = 0;

void
receiver ()
{
	++N;
}

void
SignalsTest::testEmission ()
{
	Emitter* e = new Emitter;
	PBD::ScopedConnection c;
	e->Fred.connect_same_thread (c, std::bind (&receiver));

	N = 0;
	e->emit ();
	e->emit ();
	CPPUNIT_ASSERT_EQUAL (2, N);

	PBD::ScopedConnection d;
	e->Fred.connect_same_thread (d, std::bind (&receiver));
	N = 0;
	e->emit ();
	CPPUNIT_ASSERT_EQUAL (2, N);
}

void
SignalsTest::testDestruction ()
{
	Emitter* e = new Emitter;
	PBD::ScopedConnection c;
	e->Fred.connect_same_thread (c, std::bind (&receiver));
	e->emit ();
	delete e;
	c.disconnect ();

	CPPUNIT_ASSERT (true);
}

class AReceiver : public PBD::ScopedConnectionList
{
public:
	AReceiver (Emitter* e) {
		e->Fred.connect_same_thread (*this, std::bind (&AReceiver::receiver, this));
	}

	void receiver () {
		++N;
	}
};

void
SignalsTest::testScopedConnectionList ()
{
	Emitter* e = new Emitter;
	AReceiver* r = new AReceiver (e);

	N = 0;
	e->emit ();
	delete r;
	e->emit ();

	CPPUNIT_ASSERT_EQUAL (1, N);
}

void
SignalsTest::testDisconnectDuringEmission ()
{
	PBD::Signal<void()> signal;
	PBD::ScopedConnection first, second;
	unsigned calls = 0;
	/* Whichever slot is visited first removes the other from the snapshot. */
	signal.connect_same_thread (first, [&] {
		++calls;
		second.disconnect ();
	});
	signal.connect_same_thread (second, [&] {
		++calls;
		first.disconnect ();
	});
	signal ();
	CPPUNIT_ASSERT_EQUAL (1u, calls);
	signal ();
	CPPUNIT_ASSERT_EQUAL (2u, calls);
}

void
SignalsTest::testDisconnectDuringNonVoidEmission ()
{
	PBD::Signal<int()> signal;
	PBD::ScopedConnection first, second;
	unsigned calls = 0;
	int winner = 0;
	signal.connect_same_thread (first, [&] {
		++calls;
		second.disconnect ();
		winner = 1;
		return winner;
	});
	signal.connect_same_thread (second, [&] {
		++calls;
		first.disconnect ();
		winner = 2;
		return winner;
	});
	auto result = signal ();
	CPPUNIT_ASSERT_EQUAL (1u, calls);
	CPPUNIT_ASSERT (result);
	CPPUNIT_ASSERT_EQUAL (winner, *result);
}
