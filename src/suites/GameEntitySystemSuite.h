#ifndef CS2SDKTEST_SUITES_GAMEENTITYSYSTEMSUITE_H_
#define CS2SDKTEST_SUITES_GAMEENTITYSYSTEMSUITE_H_

#include <cstddef>

#include <gameentitysystem.h>

#include "testkit/ITestSuite.h"

class CEntityClass;
class CEntityIdentity;
class CEntityInstance;

namespace cs2st
{

class GameEntitySystemSuite : public ITestSuite
{
public:
	const char* Id() const override { return "entity"; }
	const char* DisplayName() const override { return "CGameEntitySystem / CEntitySystem"; }
	const char* Description() const override
	{
		return "The entity system, reached through IGameResourceService at an assumed offset";
	}

	bool Acquire(TestContext& context) override;
	void ExerciseCalls(TestContext& context) override;

private:

	void ResolveEntitySystem(TestContext& context);

	// Reads through the pointer: call only from inside a guarded call. `why` receives the
	// first reason the candidate was ruled out.
	bool LooksLikeEntitySystem(const void* candidate, const char** why) const;

	void ExerciseResourceServiceAppSystem(TestContext& context);
	void ExerciseEntitySystemVirtuals(TestContext& context);
	void CollectProbeEntities(TestContext& context);
	void ExerciseIdentityLookups(TestContext& context);
	void ExerciseClassLookups(TestContext& context);
	void ExerciseNameLookups(TestContext& context);
	void ExerciseEntityKeyValues(TestContext& context);
	void ExerciseIterators(TestContext& context);
	void ExerciseEntityInstanceVirtuals(TestContext& context);

	void InspectEntitySystemLayout(TestContext& context);
	void InspectGameEntitySystemLayout(TestContext& context);
	void InspectEntityListLayout(TestContext& context);
	void InspectEventQueueLayout(TestContext& context);
	void InspectEntityIdentityLayout(TestContext& context);
	void InspectEntityInstanceLayout(TestContext& context);
	void InspectEntityClassLayout(TestContext& context);
	void InspectEntityClassInfoLayout(TestContext& context);
	void InspectEntityIOOutputLayout(TestContext& context);

	void NoteSideEffectingCalls(TestContext& context);

	// Held as void*: the suite treats it as raw bytes for its slot scan (the typed view is
	// CGameResourceService in engine2/igameresourceservice.h).
	void* resource_service_ = nullptr;

	CGameEntitySystem* entity_system_ = nullptr;

	std::size_t entity_system_offset_ = static_cast<std::size_t>(-1);

	// Set by ExerciseIdentityLookups once the identity round trips agree, which justifies
	// reading one hop past an entity pointer.
	bool identity_layout_verified_ = false;

	CEntityIdentity* probe_identity_ = nullptr;
	CEntityInstance* probe_instance_ = nullptr;
	CEntityClass* probe_class_ = nullptr;
	const char* probe_designer_name_ = nullptr;
	const char* probe_cpp_name_ = nullptr;
	int probe_entity_index_ = -1;

	CEntityIdentity* named_identity_ = nullptr;
	const char* named_entity_name_ = nullptr;

	int active_entity_count_ = 0;
};

} // namespace cs2st

#endif /* CS2SDKTEST_SUITES_GAMEENTITYSYSTEMSUITE_H_ */
