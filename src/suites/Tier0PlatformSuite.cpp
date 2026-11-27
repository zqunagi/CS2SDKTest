#include "suites/Tier0PlatformSuite.h"

#include <cstdint>

#include <tier0/platform.h>
#include <tier0/reliabletimer.h>

namespace cs2st
{
namespace
{

constexpr int kMonotonicReads = 64;

// Ceiling on every spin loop, so a stalled clock ends in a finding instead of
// hanging the server thread. Far above the tens of thousands of reads a 2 ms wait needs.
constexpr int kMaxSpins = 5000000;

constexpr std::uint64_t kWatchMicroSecs = 2000;

constexpr std::uint64_t kShortLimitMicroSecs = 1000;

constexpr std::uint64_t kOneSecond = 1000000;
constexpr std::uint64_t kOneHour = 3600ull * 1000000ull;

constexpr unsigned long long ull(std::uint64_t value)
{
	return static_cast<unsigned long long>(value);
}

} // namespace

bool Tier0PlatformSuite::Acquire(TestContext& context)
{
	const Module& module = context.GetModule("tier0");
	if (!module.IsValid())
	{
		context.UnavailableCall("tier0", "tier0 is not loaded");
		return false;
	}

	context.Note("tier0 loaded; Plat_RelativeTicks and Plat_TicksAfterMicroSecs are "
	             "free exports, so there is no vtable to renumber - a missing export "
	             "fails the plugin load itself");
	return true;
}

void Tier0PlatformSuite::ExerciseCalls(TestContext& context)
{
	ExerciseTicks(context);
	ExerciseDeadlines(context);
	ExerciseLimitTimer(context);
}

// The SDK states only "Clock ticks, never decreasing"; that is the only Fail
// criterion. The tick unit is unstated, so it is measured, not assumed.

void Tier0PlatformSuite::ExerciseTicks(TestContext& context)
{
	context.Note("[Plat_RelativeTicks] the clock itself: it has to never step backwards");

	CS2ST_CALL(context, "Plat_RelativeTicks", {
		const std::uint64_t first = Plat_RelativeTicks();
		const std::uint64_t second = Plat_RelativeTicks();
		context.Detail("-> %llu, then %llu", ull(first), ull(second));
		if (second < first)
		{
			context.Fail("two consecutive reads went backwards, the SDK says the "
			             "ticks never decrease");
		}
	});

	CS2ST_CALL(context, "Plat_RelativeTicks (monotonic over a run of reads)", {
		std::uint64_t previous = Plat_RelativeTicks();
		const std::uint64_t start = previous;
		int backwards = 0;
		int stalled = 0;
		for (int i = 1; i < kMonotonicReads; ++i)
		{
			const std::uint64_t now = Plat_RelativeTicks();
			if (now < previous)
			{
				++backwards;
			}
			else if (now == previous)
			{
				++stalled;
			}
			previous = now;
		}
		context.Detail("-> %d reads, %d backwards, %d equal to the one before, "
		               "advanced %llu in total", kMonotonicReads, backwards, stalled,
			ull(previous >= start ? previous - start : 0));
		if (backwards > 0)
		{
			context.Fail("%d of %d reads were lower than the one before; the SDK "
			             "says the ticks never decrease", backwards, kMonotonicReads);
		}
		if (stalled == kMonotonicReads - 1)
		{
			// Equal reads are legal on a coarse clock, but no movement across the whole loop means a stalled counter.
			context.Suspect("the tick clock did not advance across %d reads",
				kMonotonicReads);
		}
	});
}

// SDK: "Plat_RelativeTicks() nMicroSecs from now". Checked three ways: zero is
// now, it grows with the argument, and growth per second (the tick rate) matches
// the independent clock Plat_USTime.

void Tier0PlatformSuite::ExerciseDeadlines(TestContext& context)
{
	context.Note("[Plat_TicksAfterMicroSecs] a deadline in ticks, checked against the "
	             "clock that defines it and against Plat_USTime");

	CS2ST_CALL(context, "Plat_TicksAfterMicroSecs [0 us is now]", {
		const std::uint64_t before = Plat_RelativeTicks();
		const std::uint64_t deadline = Plat_TicksAfterMicroSecs(0);
		const std::uint64_t after = Plat_RelativeTicks();
		context.Detail("-> %llu, between reads of %llu and %llu", ull(deadline),
			ull(before), ull(after));
		if (deadline < before || deadline > after)
		{
			// Suspect: the SDK does not say both functions read the clock the same way.
			context.Suspect("a deadline of zero microseconds is not between the "
			                "reads taken either side of it");
		}
	});

	// Back-to-back deadlines one second apart: the difference is the tick rate plus read jitter.
	std::uint64_t ticks_per_second = 0;

	CS2ST_CALL(context, "Plat_TicksAfterMicroSecs [grows with the argument]", {
		const std::uint64_t now_deadline = Plat_TicksAfterMicroSecs(0);
		const std::uint64_t one_second = Plat_TicksAfterMicroSecs(kOneSecond);
		const std::uint64_t two_seconds = Plat_TicksAfterMicroSecs(2 * kOneSecond);
		context.Detail("-> 0 us: %llu, 1 s: %llu, 2 s: %llu", ull(now_deadline),
			ull(one_second), ull(two_seconds));
		if (one_second <= now_deadline || two_seconds <= one_second)
		{
			context.Suspect("a later deadline did not come out as a larger tick count");
			return;
		}
		ticks_per_second = one_second - now_deadline;
		context.Detail("   one second is %llu ticks", ull(ticks_per_second));

		// Linearity: the second second adds as many ticks as the first, within read jitter.
		const std::uint64_t first_step = one_second - now_deadline;
		const std::uint64_t second_step = two_seconds - one_second;
		const double ratio = static_cast<double>(second_step) / static_cast<double>(first_step);
		context.Detail("   second step / first step = %.4f", ratio);
		if (ratio < 0.9 || ratio > 1.1)
		{
			context.Suspect("the tick count is not linear in microseconds: the "
			                "second second added %.4f of the first", ratio);
		}
	});

	CS2ST_CALL(context, "Plat_RelativeTicks vs Plat_USTime", {
		if (ticks_per_second == 0)
		{
			context.SkipCall("Plat_RelativeTicks vs Plat_USTime",
				"the tick rate could not be derived from Plat_TicksAfterMicroSecs");
			return;
		}

		// Independent check: Plat_USTime microseconds scaled by the implied tick rate must match Plat_RelativeTicks.
		const std::uint64_t ticks_start = Plat_RelativeTicks();
		const std::uint64_t micro_start = Plat_USTime();
		std::uint64_t micro_now = micro_start;
		int spins = 0;
		while (micro_now - micro_start < kWatchMicroSecs && spins < kMaxSpins)
		{
			micro_now = Plat_USTime();
			++spins;
		}
		const std::uint64_t ticks_end = Plat_RelativeTicks();

		if (micro_now - micro_start < kWatchMicroSecs)
		{
			context.Detail("-> Plat_USTime advanced only %llu us in %d reads",
				ull(micro_now - micro_start), spins);
			context.Suspect("Plat_USTime did not advance %llu us within %d reads",
				ull(kWatchMicroSecs), kMaxSpins);
			return;
		}

		const std::uint64_t elapsed_ticks = ticks_end >= ticks_start ? ticks_end - ticks_start : 0;
		const std::uint64_t elapsed_micro = micro_now - micro_start;
		const double expected = static_cast<double>(elapsed_micro) *
			static_cast<double>(ticks_per_second) / static_cast<double>(kOneSecond);
		const double ratio = static_cast<double>(elapsed_ticks) / expected;
		context.Detail("-> %llu ticks over %llu us; %.0f expected at %llu ticks/s "
		               "(ratio %.4f)", ull(elapsed_ticks), ull(elapsed_micro), expected,
			ull(ticks_per_second), ratio);
		if (ratio < 0.5 || ratio > 2.0)
		{
			// Wide on purpose (reads are not atomic); a factor of two means another unit.
			context.Suspect("the tick clock and Plat_USTime disagree about how much "
			                "time passed by a factor of %.2f", ratio);
		}
	});
}

// CLimitTimer is inline in the SDK header; its two tier0 calls are covered
// above, so this checks only that the header composes them correctly.

void Tier0PlatformSuite::ExerciseLimitTimer(TestContext& context)
{
	context.Note("[CLimitTimer] the inline deadline helper over the two exports");

	CS2ST_CALL(context, "CLimitTimer::BLimitReached [a deadline an hour away]", {
		const CLimitTimer timer(kOneHour);
		const bool reached = timer.BLimitReached();
		context.Detail("-> %s", reached ? "true" : "false");
		if (reached)
		{
			context.Suspect("a deadline an hour away is already reached");
		}
	});

	CS2ST_CALL(context, "CLimitTimer::BLimitReached [a zero-length period]", {
		const CLimitTimer timer(0);
		bool reached = timer.BLimitReached();
		int polls = 1;
		// The first poll can land a tick before the constructor's deadline.
		while (!reached && polls < kMonotonicReads)
		{
			reached = timer.BLimitReached();
			++polls;
		}
		context.Detail("-> %s after %d poll(s)", reached ? "true" : "false", polls);
		if (!reached)
		{
			context.Suspect("a zero-length period was not reached in %d polls",
				kMonotonicReads);
		}
	});

	CS2ST_CALL(context, "CLimitTimer::SetLimit [re-arm]", {
		CLimitTimer timer(0);
		int polls = 0;
		while (!timer.BLimitReached() && polls < kMonotonicReads)
		{
			++polls;
		}
		const bool reached_first = timer.BLimitReached();
		timer.SetLimit(kOneHour);
		const bool reached_after = timer.BLimitReached();
		context.Detail("-> reached %s, then %s after SetLimit(one hour)",
			reached_first ? "true" : "false", reached_after ? "true" : "false");
		if (reached_first && reached_after)
		{
			context.Suspect("SetLimit did not move the deadline: still reached after "
			                "re-arming an hour out");
		}
	});

	CS2ST_CALL(context, "CLimitTimer [a real short deadline]", {
		const CLimitTimer timer(kShortLimitMicroSecs);
		const std::uint64_t micro_start = Plat_USTime();
		int spins = 0;
		while (!timer.BLimitReached() && spins < kMaxSpins)
		{
			++spins;
		}
		const std::uint64_t waited = Plat_USTime() - micro_start;
		const bool reached = timer.BLimitReached();
		context.Detail("-> %s after %llu us of Plat_USTime, %d poll(s) (asked for %llu us)",
			reached ? "reached" : "not reached", ull(waited), spins, ull(kShortLimitMicroSecs));
		if (!reached)
		{
			context.Suspect("a %llu us deadline was not reached within %d polls",
				ull(kShortLimitMicroSecs), kMaxSpins);
		}
		else if (waited < kShortLimitMicroSecs * 9 / 10)
		{
			// Early is the finding. Late is only load, and printed above.
			context.Suspect("the deadline fired after %llu us, before the %llu us "
			                "it was set for", ull(waited), ull(kShortLimitMicroSecs));
		}
	});
}

} // namespace cs2st
