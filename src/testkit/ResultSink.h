// results.jsonl: append-only, flushed per line. A `begin` line is written before each
// call and a `result` line after, so a `begin` without `result` at the end names the
// call that took the process down.
// results.json: written once when the sweep finishes; "completed": true is the only
// evidence the run reached the end.
// Inactive until Open(), so a TestContext outside a sweep records nothing.

#ifndef CS2SDKTEST_TESTKIT_RESULTSINK_H_
#define CS2SDKTEST_TESTKIT_RESULTSINK_H_

#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include "testkit/CallGuard.h"
#include "testkit/TestContext.h"

namespace cs2st
{

class ResultSink
{
public:
	static ResultSink& Get();

	// Empty restores the default: CST_RESULT_DIR when set, otherwise <home>/logs.
	// Takes effect at the next Open().
	void SetDirectory(const std::string& directory) { directory_override_ = directory; }

	void SetScope(const std::string& scope) { scope_ = scope; }

	// Truncates results.jsonl and writes the header line.
	bool Open();

	bool active() const { return file_ != nullptr; }

	void Begin(const std::string& suite, const std::string& call);

	void Result(const std::string& suite, const std::string& call,
		CallOutcome outcome, const std::string& detail, int source_line = 0);

	// Writes results.json with "completed": true and closes the jsonl.
	void Finish(const RunTally& tally);

	// Closes without a summary.
	void Abort(const std::string& reason);

	const std::string& json_path() const { return json_path_; }

private:
	struct Entry
	{
		std::string suite;
		std::string call;
		std::string outcome;
		std::string detail;
		long long ms = 0;
		// Source line of the CS2ST_CALL; 0 when unknown.
		int line = 0;
	};

	void WriteLine(const std::string& line);
	void Close();
	std::string MetaJson() const;

	std::string directory_override_;
	std::string scope_ = "all";
	std::string jsonl_path_;
	std::string json_path_;
	std::string started_utc_;

	std::FILE* file_ = nullptr;
	std::vector<Entry> entries_;

	std::chrono::steady_clock::time_point run_start_;
	std::chrono::steady_clock::time_point call_start_;
	bool call_open_ = false;
};

} // namespace cs2st

#endif /* CS2SDKTEST_TESTKIT_RESULTSINK_H_ */
