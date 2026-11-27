// One suite per engine interface: Acquire resolves it once, then the calls run.
// A "module" in this codebase always means a loaded shared library.
// Lifecycle: Acquire(ctx) -> false: log why, skip the rest; ExerciseCalls(ctx).

#ifndef CS2SDKTEST_TESTKIT_ITESTSUITE_H_
#define CS2SDKTEST_TESTKIT_ITESTSUITE_H_

#include "testkit/TestContext.h"

namespace cs2st
{

class ITestSuite
{
public:
	virtual ~ITestSuite() = default;

	virtual const char* Id() const = 0;

	virtual const char* DisplayName() const = 0;

	virtual const char* Description() const { return ""; }

	// Returning false skips ExerciseCalls; log the reason via the context.
	virtual bool Acquire(TestContext& context) = 0;

	virtual void ExerciseCalls(TestContext& context) = 0;
};

} // namespace cs2st

#endif /* CS2SDKTEST_TESTKIT_ITESTSUITE_H_ */
