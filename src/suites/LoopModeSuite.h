#ifndef CS2SDKTEST_SUITES_LOOPMODESUITE_H_
#define CS2SDKTEST_SUITES_LOOPMODESUITE_H_

#include <cstddef>

#include "testkit/ITestSuite.h"

class IEngineServiceMgr;
class ILoopMode;
class ILoopModeFactory;

namespace cs2st
{

/**
 * ILoopMode / ILoopModeFactory are not reachable through QueryInterface: the game DLL hands them to
 * IEngineServiceMgr::RegisterLoopMode once at startup and the registry has no getter. The only surviving copy of the
 * (name, factory, global-pointer) triples is the singly linked list iterated in the server module's
 * CLoopModeRegistry::RegisterLoopModes. The suite scans the server module for that function (Linux only), decodes the
 * list head from the RIP-relative `mov rbx, [rip+disp]` inside it, and walks the nodes (bounded). Node layout:
 * { next, name, factory, ppGlobalPointer }; *ppGlobalPointer is the live ILoopMode while that loop is active.
 *
 * Node layout and signature are reverse-engineered from the 2026-11 Linux libserver.so, not from the SDK; on a
 * mismatch the suite reports it and calls nothing.
 *
 * Oracles:
 *  - without a global pointer, the instance comes from the engine's own loop object, matched by factory;
 *  - the active loop's registered name equals IEngineServiceMgr::GetActiveLoopName, and only that node has a live
 *    ILoopMode (Suspect);
 *  - GetLoopModeType is inside LoopModeType_t (Fail);
 *  - HandleInputEvent ignores an empty event and AddViewsToSceneSystem returns the buffer it was given.
 */
class LoopModeSuite : public ITestSuite
{
public:
	const char* Id() const override { return "loopmode"; }
	const char* DisplayName() const override { return "ILoopMode"; }
	const char* Description() const override
	{
		return "ILoopMode / ILoopModeFactory reached through the server module's "
		       "loop mode registration list";
	}

	bool Acquire(TestContext& context) override;
	void ExerciseCalls(TestContext& context) override;

private:
	// One registration, as the engine side of RegisterLoopMode receives it.
	struct Registration
	{
		const char* name = nullptr;
		ILoopModeFactory* factory = nullptr;
		ILoopMode** global_pointer = nullptr;
	};

	static constexpr int kMaxRegistrations = 16;

	bool FindRegistrations(TestContext& context);
	// Reads the engine's own loop object for `registration`; null when not found.
	ILoopMode* FindEngineInstance(TestContext& context, const Registration& registration);
	void ExerciseFactory(TestContext& context, const Registration& registration);
	void ExerciseLoopMode(TestContext& context, const Registration& registration,
		ILoopMode* loop_mode);

	IEngineServiceMgr* manager_ = nullptr;
	Registration registrations_[kMaxRegistrations];
	int registration_count_ = 0;
};

} // namespace cs2st

#endif /* CS2SDKTEST_SUITES_LOOPMODESUITE_H_ */
