#ifndef CS2SDKTEST_SUITES_SCHEMADIFFSUITE_H_
#define CS2SDKTEST_SUITES_SCHEMADIFFSUITE_H_

#include "testkit/ITestSuite.h"

class CSchemaSystem;

namespace cs2st
{

/**
 * Compares the part of the engine's schema that the SDK also declares by hand.
 *
 * Two independent oracles: the engine's reflection data (Source2SchemaDumper)
 * and the compiler's view of the SDK headers (sizeof / offsetof / enumerator
 * values). A disagreement is the finding, reported as is, never bent to hide it.
 *
 * The full dump goes to schema-dump.json next to results.json and is not part
 * of the published results.
 */
class SchemaDiffSuite : public ITestSuite
{
public:
	const char* Id() const override { return "schemadiff"; }
	const char* DisplayName() const override { return "Schema dump vs SDK declarations"; }
	const char* Description() const override
	{
		return "Reads every declared class and enum from the schema system, writes the "
		       "full dump to schema-dump.json, and diffs the classes and enums the SDK "
		       "also declares (size, field offsets, enumerator values)";
	}

	bool Acquire(TestContext& context) override;
	void ExerciseCalls(TestContext& context) override;

private:
	CSchemaSystem* schema_ = nullptr;
};

} // namespace cs2st

#endif /* CS2SDKTEST_SUITES_SCHEMADIFFSUITE_H_ */
