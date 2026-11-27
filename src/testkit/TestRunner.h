
#ifndef CS2SDKTEST_TESTKIT_TESTRUNNER_H_
#define CS2SDKTEST_TESTKIT_TESTRUNNER_H_

#include <memory>
#include <string>
#include <vector>

#include "testkit/ITestSuite.h"

namespace cs2st
{

class TestRunner
{
public:
	TestRunner() = default;

	static TestRunner CreateDefault();

	void Add(std::unique_ptr<ITestSuite> suite);

	ITestSuite* Find(const std::string& id);
	const ITestSuite* Find(const std::string& id) const;

	std::size_t size() const { return suites_.size(); }
	const std::vector<std::unique_ptr<ITestSuite>>& suites() const { return suites_; }

	// `only` restricts the sweep to one suite id; empty runs all. A suite that fails to
	// acquire is reported and skipped, never fatal. Returns the combined tally.
	RunTally RunCalls(TestContext& context, const std::string& only = std::string());

private:
	std::vector<std::unique_ptr<ITestSuite>> suites_;
};

} // namespace cs2st

#endif /* CS2SDKTEST_TESTKIT_TESTRUNNER_H_ */
