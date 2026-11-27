// Writes crash.json for fatal faults CallGuard cannot catch (hook callbacks inside
// engine calls, other threads, abort(), faults before the sweep). Contents: signal,
// si_code, fault address, pc, phase (SetPhase), call in flight, and a backtrace with
// frames resolved to module + offset.
// It does not survive the fault: after writing, the signal goes to the previous
// handler (usually the engine's breakpad) and then the default action.
// Linux handler runs in signal context: fixed buffers, open/read/write, and a
// /proc/self/maps walk instead of dladdr (loader lock).
// Windows: written from a vectored exception handler (fatal-class exceptions outside
// a CallGuard scope only) and an unhandled-exception filter; "unhandled" in the file
// says which. Fast fails (abort(), failed security check, __fastfail) terminate
// without running any handler, so they produce no crash.json.

#ifndef CS2SDKTEST_TESTKIT_CRASHRECORDER_H_
#define CS2SDKTEST_TESTKIT_CRASHRECORDER_H_

namespace cs2st
{

class CrashRecorder
{
public:
	// crash.json goes to CST_RESULT_DIR when set, <home>/logs otherwise; a stale one
	// from an earlier run is removed. Safe to call twice.
	static bool Install();

	static void Uninstall();

	// `phase` must outlive the process (string literal): the handler reads the pointer.
	static void SetPhase(const char* phase);

	// Copied; truncated if long.
	static void SetCall(const char* suite, const char* call);
	static void ClearCall();
};

} // namespace cs2st

#endif /* CS2SDKTEST_TESTKIT_CRASHRECORDER_H_ */
