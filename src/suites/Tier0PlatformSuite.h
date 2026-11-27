#ifndef CS2SDKTEST_SUITES_TIER0PLATFORMSUITE_H_
#define CS2SDKTEST_SUITES_TIER0PLATFORMSUITE_H_

#include "testkit/ITestSuite.h"

namespace cs2st
{

// Free functions exported by tier0; Acquire only confirms the module is loaded.
// Oracles: the SDK's own guarantee (ticks never decrease), and cross-checks of
// one clock against another (Plat_USTime, a deadline against its own clock).
class Tier0PlatformSuite : public ITestSuite
{
public:
	const char* Id() const override { return "tier0platform"; }
	const char* DisplayName() const override { return "tier0 platform clock (Plat_RelativeTicks / CLimitTimer)"; }
	const char* Description() const override
	{
		return "The monotonic tick clock, the deadline helper built on it, and "
		       "whether both agree with Plat_USTime";
	}

	bool Acquire(TestContext& context) override;
	void ExerciseCalls(TestContext& context) override;

private:
	void ExerciseTicks(TestContext& context);
	void ExerciseDeadlines(TestContext& context);
	void ExerciseLimitTimer(TestContext& context);
};

} // namespace cs2st

#endif /* CS2SDKTEST_SUITES_TIER0PLATFORMSUITE_H_ */
