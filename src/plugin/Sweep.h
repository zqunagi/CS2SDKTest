#ifndef CS2SDKTEST_PLUGIN_SWEEP_H_
#define CS2SDKTEST_PLUGIN_SWEEP_H_

#include <string>

#include "testkit/TestContext.h"

namespace cs2st
{

class TestRunner;

/** Opens a log for the duration of one sweep when none is already open. */
class ScopedRunLog
{
public:
	explicit ScopedRunLog(const char* prefix);
	~ScopedRunLog();

	ScopedRunLog(const ScopedRunLog&) = delete;
	ScopedRunLog& operator=(const ScopedRunLog&) = delete;

private:
	bool owned_ = false;
};

void WriteLogHeader(const char* what);

// Opens a log unless one is already open, writes its header, runs the suites, prints the tally.
// `only` limits it to one suite id (empty runs everything); the caller has checked the id exists.
RunTally RunCallSweep(TestRunner& runner, const std::string& only, const char* log_prefix);

} // namespace cs2st

#endif /* CS2SDKTEST_PLUGIN_SWEEP_H_ */
