// Per-run context handed to every suite: module/factory cache, the single place a
// probing call is made and recorded, and the running tallies.
//
//     CS2ST_CALL(ctx, "IVEngineServer2::GetServerGlobals", {
//         void* globals = engine->GetServerGlobals();
//         ctx.Detail("-> %p", globals);
//     });

#ifndef CS2SDKTEST_TESTKIT_TESTCONTEXT_H_
#define CS2SDKTEST_TESTKIT_TESTCONTEXT_H_

#include <functional>
#include <map>
#include <string>

#include "core/Module.h"
#include "core/Platform.h"
#include "testkit/CallGuard.h"

namespace cs2st
{

// Call name plus source line, for linking results rows to code. Taking CallSite
// instead of std::string makes the default arguments evaluate at the argument, so
// `line` is the first line of a multi-line call (__LINE__ would report the closing
// parenthesis under Clang for a call written through a macro).
struct CallSite
{
	std::string target;
	const char* file;
	int line;

	CallSite(const char* target_name, const char* source_file = __builtin_FILE(),
		int source_line = __builtin_LINE())
		: target(target_name), file(source_file), line(source_line) {}
	CallSite(const std::string& target_name, const char* source_file = __builtin_FILE(),
		int source_line = __builtin_LINE())
		: target(target_name), file(source_file), line(source_line) {}

	// 0 unless the call was written in a suite source file.
	int SuiteLine() const;
};

struct RunTally
{
	std::size_t ok = 0;
	std::size_t crashed = 0;
	std::size_t skipped = 0;
	std::size_t unavailable = 0;
	std::size_t failed = 0;
	std::size_t suspect = 0;

	std::size_t Total() const
	{
		return ok + crashed + skipped + unavailable + failed + suspect;
	}
	void Count(CallOutcome outcome);
};

class TestContext
{
public:
	TestContext() = default;
	TestContext(const TestContext&) = delete;
	TestContext& operator=(const TestContext&) = delete;

	// Already-loaded game module by undecorated name ("engine2"); cached. Never null,
	// check IsValid(). Never loads a library (that would re-run static initialisers).
	const Module& GetModule(const std::string& stem);

	// nullptr when the module is absent or does not implement the version.
	void* QueryInterface(const std::string& module_stem, const char* version);

	// First module in table order that answers; for interfaces the SDK does not
	// assign to a module.
	void* QueryInterfaceAnywhere(const char* version, std::string* found_in = nullptr);

	void BeginSection(const char* id, const char* display_name);
	void EndSection();

	void Note(const char* format, ...) CS2ST_PRINTF_FMT(2, 3);

	// Prefer CS2ST_CALL.
	CallOutcome RunCall(const CallSite& site, const std::function<void()>& body);

	void SkipCall(const CallSite& site, const char* format, ...) CS2ST_PRINTF_FMT(3, 4);

	void UnavailableCall(const CallSite& site, const char* format, ...) CS2ST_PRINTF_FMT(3, 4);

	// Detail text for the call currently running; call from inside a RunCall body,
	// last call wins.
	void Detail(const char* format, ...) CS2ST_PRINTF_FMT(2, 3);

	// Marks the in-flight call as returning something the SDK's declaration says it
	// should not (null singleton, impossible count).
	void Fail(const char* format, ...) CS2ST_PRINTF_FMT(2, 3);

	// Like Fail, for an out-of-range value with a known benign reason (e.g. a field the
	// engine never initialises). Still recorded and printed. Fail wins if both are set.
	void Suspect(const char* format, ...) CS2ST_PRINTF_FMT(2, 3);

	const RunTally& tally() const { return tally_; }
	const std::map<std::string, Module>& modules() const { return modules_; }

private:
	void Record(const std::string& target, CallOutcome outcome, const std::string& detail, int line = 0);

	std::map<std::string, Module> modules_;
	RunTally tally_;

	std::string section_;
	std::string pending_detail_;
	// Last SkipCall reason set inside a RunCall body, or empty.
	std::string pending_skip_;
	std::string pending_failure_;
	std::string pending_suspect_;
	bool in_call_ = false;
};

} // namespace cs2st

// `body` is a braced block; ctx.Detail(...) inside it supplies the logged text.
#define CS2ST_CALL(context, target, body) \
	(context).RunCall((target), [&]() body)

#endif /* CS2SDKTEST_TESTKIT_TESTCONTEXT_H_ */
