#ifndef CS2SDKTEST_SUITES_GAMEEVENTSUITE_H_
#define CS2SDKTEST_SUITES_GAMEEVENTSUITE_H_

#include <cstddef>
#include <string>

#include <engine2/igameeventsystem.h>

#include "testkit/ITestSuite.h"

class IGameEventManager2;

namespace cs2st
{

class GameEventSuite : public ITestSuite
{
public:
	const char* Id() const override { return "event"; }
	const char* DisplayName() const override { return "IGameEventSystem / IGameEventManager2"; }
	const char* Description() const override
	{
		return "The engine's event bus, and the legacy manager CS2 stopped exporting";
	}

	bool Acquire(TestContext& context) override;
	void ExerciseCalls(TestContext& context) override;

private:
	void ExerciseAppSystem(TestContext& context);
	void ExerciseEventSystem(TestContext& context);
	void ResolveEventMessages(TestContext& context);
	void InspectNetMessageInfo(TestContext& context);
	void ReportManagerProbe(TestContext& context);
	void ExerciseGameEventManager(TestContext& context);
	void AccountForGameEvent(TestContext& context);

	IGameEventSystem* event_system_ = nullptr;

	// Null on every build seen so far; a real member so that a CS2 update answering one of the probed version strings
	// runs the manager section instead of reporting N/A.
	IGameEventManager2* manager_ = nullptr;

	/** Which version string answered, and from which module. Null/empty if none. */
	const char* manager_version_ = nullptr;
	std::string manager_module_;

	// CMsgSource1LegacyGameEvent registry entry, resolved through INetworkMessages: what every
	// IGameEventManager2::FireEvent travels inside, and the suite's only handle on the descriptor behind a game event.
	// Engine-owned and long-lived, but re-vetted before use.
	NetMessageInfo_t* legacy_event_message_ = nullptr;

};

} // namespace cs2st

#endif /* CS2SDKTEST_SUITES_GAMEEVENTSUITE_H_ */
