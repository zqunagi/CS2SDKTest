// Fault guard for probing calls. Windows: __try/__except. Linux: scoped
// SIGSEGV/SIGBUS/SIGILL/SIGFPE handler plus sigsetjmp/siglongjmp.
// Limits:
//  - Nothing is unwound: destructors between fault and guard are skipped, so
//    allocations leak and locks stay held.
//  - Engine state may be inconsistent after a fault; later results of a run with
//    crashes are suspect.
//  - Corruption that does not fault is invisible and returns kOk.
// On Linux the handlers exist only inside a FaultGuardScope (the engine's own are
// restored outside it).

#ifndef CS2SDKTEST_TESTKIT_CALLGUARD_H_
#define CS2SDKTEST_TESTKIT_CALLGUARD_H_

#include <functional>
#include <string>

namespace cs2st
{

enum class CallOutcome
{
	kOk,             ///< returned normally
	kCrashed,        ///< faulted; caught by the guard
	kSkipped,        ///< not attempted (prerequisite missing)
	kUnavailable,    ///< the interface or symbol it needed was not there
	kFailed,         ///< returned, but the result was not what the SDK implies

	// Outside what the SDK implies, but with a known benign explanation (e.g. a field
	// the engine never writes). Kept distinct from kOk: still printed and counted.
	kSuspect,
};

const char* CallOutcomeName(CallOutcome outcome);

struct FaultInfo
{
	bool faulted = false;

	/** POSIX signal number, or the Windows SEH exception code. */
	unsigned long code = 0;

	/** Instruction that faulted, when the platform reports it. */
	const void* instruction = nullptr;

	/** Address that was accessed, for faults that have one. */
	const void* address = nullptr;

	/** Ready-to-log summary, e.g. "SIGSEGV reading 0x0 at 0x7f2a4c001200". */
	std::string description;
};

// True when a fault during a call will be caught. On Linux only inside a FaultGuardScope.
bool IsGuardAvailable();

// One line naming the mechanism, for log headers. Unlike IsGuardAvailable() it does
// not depend on being inside a sweep.
const char* GuardDescription();

// Installs the fault handlers while alive and restores the previous ones.
// Process-wide: wrap one sweep, not one call. Nesting is safe; only the outermost
// scope installs and restores.
class FaultGuardScope
{
public:
	FaultGuardScope();
	~FaultGuardScope();

	FaultGuardScope(const FaultGuardScope&) = delete;
	FaultGuardScope& operator=(const FaultGuardScope&) = delete;

	/** True if this scope (or an enclosing one) actually armed the guard. */
	static bool IsActive();

private:
	bool installed_ = false;
};

// Runs `body`; kOk normally or kCrashed if a fault was caught. `fault` is filled on
// a crash and cleared otherwise.
CallOutcome InvokeGuarded(const std::function<void()>& body, FaultInfo* fault = nullptr);

} // namespace cs2st

#endif /* CS2SDKTEST_TESTKIT_CALLGUARD_H_ */
