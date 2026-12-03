#include "suites/GameEntitySystemSuite.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <appframework/iappsystem.h>
#include <engine2/igameresourceservice.h>
#include <engine2/ivengineserver2.h>
#include <entity2/entityclass.h>
#include <entity2/entitycomponent.h>
#include <entity2/entitykeyvalues.h>
#include <entity2/entityinstance.h>
#include <entity2/ientity2_entityio.h>
#include <gameentitysystem.h>
#include <interfaces/interfaces.h>
#include <schemalib/schemaclassinfo.h>
#include <schemalib/schematype.h>

#include "core/Log.h"
#include "data/GameModules.h"
#include "hook/HookArg.h"
#include "testkit/StructInspector.h"

namespace cs2st
{
namespace
{

// Where CGameEntitySystem* sits inside the GameResourceService object. Not from the SDK:
// the values published CS2 plugins use, treated as a hypothesis to be checked.
#if CS2ST_WINDOWS
constexpr std::size_t kAssumedEntitySystemOffset = 0x58;
#else
constexpr std::size_t kAssumedEntitySystemOffset = 0x50;
#endif

// How far the fallback sweep reads past the start of the service object; an out-of-bounds
// read if the object is smaller, so each candidate is examined in its own guarded call.
constexpr std::size_t kEntitySystemScanLimit = 0x100;

// Every list length is a field at an offset under test; nothing is walked without a cap,
// or a misplaced field turns a probe into a hang.
constexpr int kMaxEntitiesScanned = 512;

constexpr int kMaxEntitiesDetailed = 6;

// Accessor slots CEntitySystem declares, computed from the array: MAX_ACCESSORS is private.
constexpr int kAccessorSlots =
	static_cast<int>(sizeof(CEntitySystem::m_Accessors) / sizeof(IEntityDataInstantiator*));

// Every bit EntityFlags_t names; anything else is unknown, not wrong.
constexpr std::uint32_t kKnownEntityFlags =
	EF_IS_INVALID_EHANDLE | EF_SPAWN_IN_PROGRESS | EF_IN_STAGING_LIST
	| EF_IN_POST_DATA_UPDATE | EF_DELETE_IN_PROGRESS | EF_IN_STASIS
	| EF_IS_ISOLATED_ALLOCATION_NETWORKABLE | EF_IS_DORMANT | EF_IS_PRE_SPAWN
	| EF_MARKED_FOR_DELETE | EF_IS_CONSTRUCTION_IN_PROGRESS
	| EF_IS_ISOLATED_ALLOCATION | EF_HAS_BEEN_UNSERIALIZED | EF_IS_SUSPENDED
	| EF_IS_ANONYMOUS_ALLOCATION | EF_SUSPEND_OUTSIDE_PVS;

// Only one has to hit: which classes exist is game content, not SDK.
const char* const kProbeCppClassNames[] = {
	"CBaseEntity",
	"CWorld",
	"CCSPlayerController",
	"CBaseModelEntity",
	"CLogicRelay",
};

const char* const kProbeDesignerNames[] = {
	"worldent",
	"info_player_terrorist",
	"cs_player_controller",
	"logic_relay",
	"player",
};

// A name no map contains: the only correct answer is "not found".
constexpr const char* kAbsentName = "cs2sdktest_no_such_entity";

const char* ModuleOwning(TestContext& context, const void* address)
{
	if (address == nullptr)
	{
		return nullptr;
	}

	std::size_t count = 0;
	const GameModuleDesc* modules = GetGameModules(count);
	const unsigned char* target = static_cast<const unsigned char*>(address);

	for (std::size_t i = 0; i < count; ++i)
	{
		const Module& module = context.GetModule(modules[i].id);
		if (!module.IsValid() || module.base() == nullptr || module.size() == 0)
		{
			continue;
		}

		const unsigned char* base = static_cast<const unsigned char*>(module.base());
		if (target >= base && target < base + module.size())
		{
			return modules[i].id;
		}
	}

	return nullptr;
}

void* SlotAt(const void* object, std::size_t offset)
{
	const unsigned char* bytes = static_cast<const unsigned char*>(object);
	void* value = nullptr;
	// memcpy, not a dereference: the offset is a hypothesis and may be misaligned.
	std::memcpy(&value, bytes + offset, sizeof(value));
	return value;
}

// Reads engine schema metadata. Call only inside a guarded call.
const SchemaClassFieldData_t* FindInlineOutput(const CSchemaClassInfo* binding, std::size_t& output_offset)
{
	constexpr int kMaxClassDepth = 32;
	constexpr int kMaxClassFields = 4096;
	constexpr int kOutputSize = sizeof(CEntityIOOutput);
	if (binding->m_nSizeOf < kOutputSize)
	{
		return nullptr;
	}
	const std::size_t max_offset = static_cast<std::size_t>(binding->m_nSizeOf - kOutputSize);
	std::size_t base_offset = 0;
	for (int depth = 0; depth < kMaxClassDepth && LooksLikeObjectPointer(binding); ++depth)
	{
		if (binding->m_nSizeOf >= kOutputSize && LooksLikeObjectPointer(binding->m_pFields))
		{
			for (int i = 0; i < binding->m_nNumFields && i < kMaxClassFields; ++i)
			{
				const SchemaClassFieldData_t& field = binding->m_pFields[i];
				const int local_offset = field.m_nSingleInheritanceOffset;
				if (field.m_pName == nullptr || local_offset < 0 || local_offset > binding->m_nSizeOf - kOutputSize
					|| !LooksLikeObjectPointer(field.m_pType))
				{
					continue;
				}
				const std::size_t offset = base_offset + static_cast<std::size_t>(local_offset);
				const char* type_name = field.m_pType->m_sTypeName.Get();
				if (offset >= sizeof(CEntityInstance) && offset <= max_offset && offset % alignof(CEntityIOOutput) == 0
					&& type_name != nullptr && std::strcmp(type_name, "CEntityIOOutput") == 0)
				{
					output_offset = offset;
					return &field;
				}
			}
		}
		// Offsets in this field table are for single inheritance. Walk the base at its schema offset.
		if (binding->m_nNumBaseClasses != 1 || !LooksLikeObjectPointer(binding->m_pBaseClasses))
		{
			break;
		}
		const SchemaBaseClassInfoData_t& base = binding->m_pBaseClasses[0];
		if (base.m_nOffset > max_offset - base_offset)
		{
			break;
		}
		base_offset += base.m_nOffset;
		binding = base.m_pClass;
	}
	return nullptr;
}

// Accepts everything and counts calls, so the filtered walk is comparable with the
// unfiltered one (the counts must match); the only way to exercise ShouldFindEntity.
class AcceptAllFindFilter : public IEntityFindFilter
{
public:
	bool ShouldFindEntity(CEntityInstance* entity) override
	{
		++asked;
		if (!LooksLikeObjectPointer(entity))
		{
			++implausible;
		}
		return true;
	}

	int asked = 0;
	int implausible = 0;
};

// Only counts; nothing is dereferenced beyond checking the entity.
class CountingEntityVisitor : public IEntityVisitor
{
public:
	void Visit(CEntityInstance* entity, void* field) override
	{
		++visited;
		if (entity != expected_entity)
		{
			++foreign_entity;
		}
		if (field == nullptr)
		{
			++null_field;
		}
	}

	CEntityInstance* expected_entity = nullptr;
	int visited = 0;
	int foreign_entity = 0;
	int null_field = 0;
};

} // namespace

bool GameEntitySystemSuite::Acquire(TestContext& context)
{
	// Factory query only: this runs on the hooks install path, which has no FaultGuardScope, so
	// a fault here takes the server down with nothing in the log. The raw memory read that
	// finds the entity system happens in ExerciseCalls.
	resource_service_ = context.QueryInterface(
		"engine2", GAMERESOURCESERVICESERVER_INTERFACE_VERSION);

	if (resource_service_ == nullptr)
	{
		const Module& engine_module = context.GetModule("engine2");
		if (!engine_module.IsValid())
		{
			context.UnavailableCall("IGameResourceService", "engine2 is not loaded");
		}
		else
		{
			context.UnavailableCall("IGameResourceService",
				"engine2 is loaded but does not answer '%s'",
				GAMERESOURCESERVICESERVER_INTERFACE_VERSION);
		}
		return false;
	}

	// The SDK's GameEntitySystem() and the iterator/lookup helpers built on it
	// (entity2/entitysystem.cpp, compiled into this plugin) read this global. Nothing else
	// fills it (Load acquires only ICvar), so without it the suites CRASH instead of reporting.
	g_pGameResourceServiceServer = static_cast<IGameResourceService*>(resource_service_);

	context.Note("service at %p (%s)", resource_service_,
		GAMERESOURCESERVICESERVER_INTERFACE_VERSION);
	return true;
}

void GameEntitySystemSuite::ExerciseCalls(TestContext& context)
{
	entity_system_ = nullptr;
	entity_system_offset_ = static_cast<std::size_t>(-1);
	identity_layout_verified_ = false;
	probe_identity_ = nullptr;
	probe_instance_ = nullptr;
	probe_class_ = nullptr;
	probe_designer_name_ = nullptr;
	probe_cpp_name_ = nullptr;
	probe_entity_index_ = -1;
	named_identity_ = nullptr;
	named_entity_name_ = nullptr;
	active_entity_count_ = 0;

	ExerciseResourceServiceAppSystem(context);
	ResolveEntitySystem(context);

	if (entity_system_ == nullptr)
	{
		context.SkipCall("CGameEntitySystem",
			"the entity system pointer could not be located, so nothing below it can be read");
		NoteSideEffectingCalls(context);
		return;
	}

	// If slot 12 is not GetCurTime the object is not the class the SDK names and every field
	// read below is meaningless.
	ExerciseEntitySystemVirtuals(context);

	InspectEntitySystemLayout(context);
	InspectGameEntitySystemLayout(context);
	InspectEntityListLayout(context);
	InspectEventQueueLayout(context);

	CollectProbeEntities(context);
	ExerciseIdentityLookups(context);
	InspectEntityIdentityLayout(context);

	ExerciseClassLookups(context);
	InspectEntityClassLayout(context);
	InspectEntityClassInfoLayout(context);
	InspectEntityIOOutputLayout(context);

	ExerciseNameLookups(context);
	ExerciseEntityKeyValues(context);
	ExerciseIterators(context);

	ExerciseEntityInstanceVirtuals(context);
	InspectEntityInstanceLayout(context);

	NoteSideEffectingCalls(context);
}

void GameEntitySystemSuite::ExerciseResourceServiceAppSystem(TestContext& context)
{
	context.Note("[IGameResourceService] IAppSystem base slots");
	context.Note("the SDK declares IGameResourceService in engine2/igameresourceservice.h; "
	             "the cast to IAppSystem below is an assumption this section tests");

	// Deliberately not a static_cast: tests the premise that the service, registered through
	// CreateInterface like every app system, has its IAppSystem subobject at offset 0. If wrong,
	// GetTier() below calls something else.
	IAppSystem* app_system = reinterpret_cast<IAppSystem*>(resource_service_);

	CS2ST_CALL(context, "IGameResourceService::GetTier", {
		const int tier = static_cast<int>(app_system->GetTier());
		context.Detail("-> %d", tier);
		if (tier < 0 || tier > static_cast<int>(APP_SYSTEM_TIER_OTHER))
		{
			context.Fail("tier %d is outside AppSystemTier_t; this is not GetTier", tier);
		}
	});

	CS2ST_CALL(context, "IGameResourceService::IsSingleton", {
		const bool singleton = app_system->IsSingleton();
		context.Detail("-> %s", singleton ? "true" : "false");
		if (!singleton)
		{
			context.Fail("the game resource service is a singleton; false suggests a slot shift");
		}
	});

	CS2ST_CALL(context, "IGameResourceService::GetBuildType", {
		const BuildType_t build = app_system->GetBuildType();
		context.Detail("-> %d", static_cast<int>(build));
		if (build != kBuildTypeRelease)
		{
			context.Fail("expected kBuildTypeRelease (%d)",
				static_cast<int>(kBuildTypeRelease));
		}
	});

	CS2ST_CALL(context, "IGameResourceService::GetDependencies", {
		const AppSystemInfo_t* deps = app_system->GetDependencies();
		if (deps == nullptr)
		{
			context.Detail("-> none");
			return;
		}
		int count = 0;
		while (count < 64 && deps[count].m_pModuleName != nullptr)
		{
			++count;
		}
		context.Detail("-> %p, %d entr%s%s", static_cast<const void*>(deps),
			count, count == 1 ? "y" : "ies", count == 64 ? " (capped)" : "");
	});

	// The one query with a known answer and the cheapest test of the cast: an app system asked
	// for its own version returns itself.
	CS2ST_CALL(context, "IGameResourceService::QueryInterface", {
		void* self = app_system->QueryInterface(GAMERESOURCESERVICESERVER_INTERFACE_VERSION);
		context.Detail("-> %p%s", self, (self == resource_service_) ? " (itself)" : "");
		if (self != nullptr && self != resource_service_)
		{
			context.Fail("asked for its own version and got a different object");
		}
	});

	context.SkipCall("IGameResourceService::Connect", "would re-run engine startup");
	context.SkipCall("IGameResourceService::Init", "would re-run engine startup");
	context.SkipCall("IGameResourceService::Reconnect", "would rebind engine interfaces");
	context.SkipCall("IGameResourceService::PreShutdown", "would begin engine shutdown");
	context.SkipCall("IGameResourceService::Shutdown", "would shut the engine down");
	context.SkipCall("IGameResourceService::Disconnect", "would tear down engine interfaces");
}

bool GameEntitySystemSuite::LooksLikeEntitySystem(const void* candidate,
                                                  const char** why) const
{
	*why = "";

	if (!LooksLikeObjectPointer(candidate))
	{
		*why = "not a plausible object pointer";
		return false;
	}

	// A CGameEntitySystem is polymorphic, so byte 0 is a vtable pointer.
	const void* vtable = SlotAt(candidate, 0);
	if (!LooksLikeObjectPointer(vtable))
	{
		*why = "no plausible vtable pointer at +0";
		return false;
	}

	const CGameEntitySystem* system = static_cast<const CGameEntitySystem*>(candidate);
	const CConcreteEntityList& list = system->m_EntityList;

	// The identity table is a fixed 64 x 512 grid, so every count and limit is bounded by the
	// declaration itself, which makes these usable as a filter.
	const int used = list.m_usedList.m_nCount;
	const int dormant = list.m_dormantList.m_nCount;
	if (used < 0 || used > MAX_TOTAL_ENTITIES)
	{
		*why = "used-list count is outside the fixed identity table";
		return false;
	}
	if (dormant < 0 || dormant > MAX_TOTAL_ENTITIES)
	{
		*why = "dormant-list count is outside the fixed identity table";
		return false;
	}
	if (list.m_nNetworkableEntityLimit > static_cast<std::uint32_t>(MAX_TOTAL_ENTITIES)
		|| list.m_nNonNetworkableEntityLimit > static_cast<std::uint32_t>(MAX_TOTAL_ENTITIES))
	{
		*why = "an entity limit exceeds the fixed identity table";
		return false;
	}

	// A count and the pointer it counts cannot disagree.
	if (used > 0 && !LooksLikeObjectPointer(list.m_usedList.m_pHead))
	{
		*why = "used-list has a count but no plausible head";
		return false;
	}
	if (list.m_pFirstActiveEntity != nullptr
		&& !LooksLikeObjectPointer(list.m_pFirstActiveEntity))
	{
		*why = "m_pFirstActiveEntity is neither null nor a plausible pointer";
		return false;
	}

	return true;
}

void GameEntitySystemSuite::ResolveEntitySystem(TestContext& context)
{
	context.Note("[CGameEntitySystem] locating the instance");
	context.Note("the SDK's GameEntitySystem() reads the service's declared members; "
	             "this scan reads raw slots at the offset the plugin ecosystem "
	             "agrees on and nobody verifies");

	// Printed regardless: the raw slot values are what is read when the offset stops working.
	CS2ST_CALL(context, "IGameResourceService raw pointer slots", {
		int plausible = 0;
		for (std::size_t offset = 0; offset < kEntitySystemScanLimit;
		     offset += sizeof(void*))
		{
			if (LooksLikeObjectPointer(SlotAt(resource_service_, offset)))
			{
				++plausible;
			}
		}
		context.Detail("-> %d of %zu slots in the first 0x%zx bytes hold a plausible pointer",
			plausible, kEntitySystemScanLimit / sizeof(void*), kEntitySystemScanLimit);
	});

	CS2ST_CALL(context, "CGameEntitySystem @ the assumed offset", {
		void* candidate = SlotAt(resource_service_, kAssumedEntitySystemOffset);
		const char* why = "";

		if (LooksLikeEntitySystem(candidate, &why))
		{
			context.Detail("+0x%zx -> %p accepted", kAssumedEntitySystemOffset, candidate);
			entity_system_ = static_cast<CGameEntitySystem*>(candidate);
			entity_system_offset_ = kAssumedEntitySystemOffset;
		}
		else
		{
			context.Detail("+0x%zx -> %p rejected: %s",
				kAssumedEntitySystemOffset, candidate, why);
		}
	});

	// Only when the assumption failed; its presence in the log is the headline.
	if (entity_system_ == nullptr)
	{
		context.Note("the assumed offset did not hold - sweeping the neighbouring slots");

		for (std::size_t offset = 0;
		     offset < kEntitySystemScanLimit && entity_system_ == nullptr;
		     offset += sizeof(void*))
		{
			if (offset == kAssumedEntitySystemOffset)
			{
				continue;
			}

			char target[64];
			std::snprintf(target, sizeof(target),
				"CGameEntitySystem candidate @ +0x%zx", offset);

			// One guarded call per candidate: a plausible-looking pointer can fault, which must cost one
			// row, not the sweep.
			CS2ST_CALL(context, target, {
				void* candidate = SlotAt(resource_service_, offset);
				const char* why = "";
				if (LooksLikeEntitySystem(candidate, &why))
				{
					context.Detail("-> %p ACCEPTED", candidate);
					entity_system_ = static_cast<CGameEntitySystem*>(candidate);
					entity_system_offset_ = offset;
				}
				else
				{
					context.Detail("-> %p rejected: %s", candidate, why);
				}
			});
		}
	}

	CS2ST_CALL(context, "CGameEntitySystem offset verdict", {
		if (entity_system_ == nullptr)
		{
			context.Detail("-> not found in the first 0x%zx bytes of the service object",
				kEntitySystemScanLimit);
			context.Fail("no slot in the service object holds anything that behaves like "
			             "an entity system; every CS2 plugin that reads +0x%zx is reading "
			             "the wrong eight bytes",
				kAssumedEntitySystemOffset);
			return;
		}

		const void* vtable = SlotAt(entity_system_, 0);
		const char* owner = ModuleOwning(context, vtable);

		context.Detail("-> %p at +0x%zx, vtable %p in %s",
			static_cast<void*>(entity_system_), entity_system_offset_,
			vtable, owner != nullptr ? owner : "<no mapped module>");

		if (entity_system_offset_ != kAssumedEntitySystemOffset)
		{
			context.Fail("found at +0x%zx, not the assumed +0x%zx - every published CS2 "
			             "plugin reads the assumed one",
				entity_system_offset_, kAssumedEntitySystemOffset);
		}
		else if (owner == nullptr)
		{
			// Advisory: the module table is a list of names; a library it does not name gives this too.
			context.Suspect("its vtable is not inside any module this plugin knows by name");
		}
		else if (std::strcmp(owner, "server") != 0)
		{
			context.Suspect("its vtable lives in %s; the game DLL constructs the entity "
			                "system, so 'server' is what to expect", owner);
		}
	});

	// The SDK's own accessor walks g_pGameResourceServiceServer's declared members, sharing no
	// code with the byte-offset scan: agreement is an oracle for both.
	CS2ST_CALL(context, "CGameEntitySystem vs the SDK's own GameEntitySystem()", {
		CGameEntitySystem* from_sdk = GameEntitySystem();
		context.Detail("-> SDK accessor %p, slot scan %p",
			static_cast<void*>(from_sdk), static_cast<void*>(entity_system_));
		if (from_sdk != entity_system_)
		{
			context.Fail("the SDK's GameEntitySystem() and this suite's scan disagree; "
			             "one of them is reading the wrong member");
		}
	});
}

void GameEntitySystemSuite::ExerciseEntitySystemVirtuals(TestContext& context)
{
	context.Note("[CEntitySystem] virtuals - slots 0-9 belong to "
	             "IEntityResourceManifestBuilder and all ten mutate, so the first "
	             "callable slot is 12 (after the destructor pair at 10-11)");

	CS2ST_CALL(context, "CEntitySystem::GetCurTime", {
		const GameTime_t now = entity_system_->GetCurTime(WorldGroupId_t());
		const float seconds = now.GetTime();
		context.Detail("-> %.4f", static_cast<double>(seconds));
		// Same criterion StructInspector applies to a float field: NaN and infinity are a large
		// part of the encoding, so a finite answer is evidence.
		if (!std::isfinite(seconds))
		{
			context.Fail("a game time cannot be NaN or infinite; slot 12 is not GetCurTime");
		}
	});

	// An independent reading of the clock, not asserted equal (world groups may run their own
	// time); tracking curtime says slot 12 is the time getter.
	CS2ST_CALL(context, "CEntitySystem::GetCurTime vs CGlobalVars::curtime", {
		IVEngineServer2* engine = static_cast<IVEngineServer2*>(
			context.QueryInterface("engine2", INTERFACEVERSION_VENGINESERVER));
		if (engine == nullptr)
		{
			context.Detail("-> engine2 does not answer %s", INTERFACEVERSION_VENGINESERVER);
			return;
		}

		CGlobalVars* globals = engine->GetServerGlobals();
		if (globals == nullptr)
		{
			context.Detail("-> no server globals to compare against");
			return;
		}

		const float from_system = entity_system_->GetCurTime(WorldGroupId_t()).GetTime();
		const float from_globals = globals->curtime;
		context.Detail("entity system %.4f vs globals %.4f (delta %.4f)",
			static_cast<double>(from_system), static_cast<double>(from_globals),
			static_cast<double>(from_system - from_globals));
	});

	CS2ST_CALL(context, "CEntitySystem::FindEntityProcedural", {
		// A procedural name the game cannot resolve. Read-only: the resolver is a comparison chain
		// over "!self", "!activator" and friends; nothing is created when none match.
		CEntityInstance* found = entity_system_->FindEntityProcedural("!cs2sdktest_no_such_procedural");
		context.Detail("-> %p for an unknown procedural name", static_cast<void*>(found));
		if (found != nullptr && !LooksLikeObjectPointer(found))
		{
			context.Fail("returned something that is not a pointer");
		}
	});

	CS2ST_CALL(context, "CEntitySystem::GetSpawnGroupWorldId", {
		// WorldGroupId_t has no GetHashCode()/IsValid(); per the AMNOTE on the class the high bit
		// marks client-side groups and -1 (all bits set) is invalid.
		const WorldGroupId_t world_id = entity_system_->GetSpawnGroupWorldId(0);
		context.Detail("-> id 0x%08x for spawn group 0", world_id.m_nId);
	});

	// The ten IEntityResourceManifestBuilder slots (0-9 of this vtable) each build or retain a
	// resource manifest, so none can run on a live server.
	context.SkipCall("IEntityResourceManifestBuilder::BuildResourceManifest(spawn group, EntitySpawnInfo_t[])",
		"builds a resource manifest and precaches through it");
	context.SkipCall("IEntityResourceManifestBuilder::BuildResourceManifest(spawn group, CEntityKeyValues[])",
		"builds a resource manifest and precaches through it");
	context.SkipCall("IEntityResourceManifestBuilder::BuildResourceManifest(spawn group, keyvalues vector, filter)",
		"builds a resource manifest and precaches through it");
	context.SkipCall("IEntityResourceManifestBuilder::BuildResourceManifest(manifest or group name)",
		"builds a resource manifest and precaches through it");
	context.SkipCall("IEntityResourceManifestBuilder::BuildResourceManifest(callback)",
		"calls back into caller-supplied code with a manifest under construction");
	context.SkipCall("IEntityResourceManifestBuilder::BuildResourceManifestForEntity",
		"allocates entity keyvalues into a caller-supplied CKV3Arena");
	context.SkipCall("IEntityResourceManifestBuilder::InvokePrecacheCallback",
		"invokes a member function pointer on an entity to precache resources");
	context.SkipCall("IEntityResourceManifestBuilder::AddRefKeyValues",
		"takes a reference the engine expects somebody to release");
	context.SkipCall("IEntityResourceManifestBuilder::ReleaseKeyValues",
		"drops a reference this plugin never took");
	context.SkipCall("IEntityResourceManifestBuilder::LockResourceManifest",
		"locks the manifest builder and writes through the context pointer");
}

void GameEntitySystemSuite::CollectProbeEntities(TestContext& context)
{
	context.Note("[CConcreteEntityList] walking the active entity chain");

	CS2ST_CALL(context, "CEntitySystem::m_EntityList.m_pFirstActiveEntity (walk)", {
		CEntityIdentity* current = entity_system_->m_EntityList.m_pFirstActiveEntity;
		if (current == nullptr)
		{
			context.Detail("-> the active chain is empty");
			return;
		}

		int walked = 0;
		int detailed = 0;
		int broken_links = 0;

		while (current != nullptr && walked < kMaxEntitiesScanned)
		{
			++walked;

			const char* designer = current->GetClassname();
			const int index = current->GetEntityIndex().Get();

			if (detailed < kMaxEntitiesDetailed)
			{
				// One at a time so a fault names the entity.
				char scratch[64];
				context.Note("  #%d index %d %p designer \"%.63s\"",
					walked, index, static_cast<void*>(current),
					SafeStringArg(designer, scratch));
				++detailed;
			}

			// The first entity answering everything the suite needs becomes the probe; taken from the
			// live list so it survives content updates.
			if (probe_identity_ == nullptr
				&& LooksLikeObjectPointer(current->m_pInstance)
				&& LooksLikeObjectPointer(current->m_pClass)
				&& index >= 0 && index < MAX_TOTAL_ENTITIES)
			{
				probe_identity_ = current;
				probe_instance_ = current->m_pInstance;
				probe_class_ = current->m_pClass;
				probe_designer_name_ = designer;
				probe_entity_index_ = index;
			}

			// A targetname is what the by-name lookups need; most entities have none.
			if (named_identity_ == nullptr && current->m_name.IsValid()
				&& current->m_name.String()[0] != '\0')
			{
				named_identity_ = current;
				named_entity_name_ = current->m_name.String();
			}

			CEntityIdentity* next = current->m_pNext;
			if (next != nullptr && !LooksLikeObjectPointer(next))
			{
				++broken_links;
				break;
			}
			current = next;
		}

		active_entity_count_ = walked;
		context.Detail("-> %d entit%s%s, probe index %d (\"%s\"), named probe \"%s\"",
			walked, walked == 1 ? "y" : "ies",
			walked == kMaxEntitiesScanned ? " (capped)" : "",
			probe_entity_index_,
			probe_designer_name_ != nullptr ? probe_designer_name_ : "<none>",
			named_entity_name_ != nullptr ? named_entity_name_ : "<none>");

		if (broken_links > 0)
		{
			context.Fail("the chain reached a next pointer that is not a pointer");
		}
	});

	if (probe_identity_ == nullptr)
	{
		context.Note("no usable entity was found; the identity, class and instance "
		             "sections below have nothing to run against");
	}
	else
	{
		// Cached: everything downstream reads it, and one guarded read is cheaper than guarding each use.
		CS2ST_CALL(context, "CEntityClass::m_pClassInfo->m_pszCPPClassname (probe)", {
			CEntityClassInfo* info = probe_class_->m_pClassInfo;
			if (!LooksLikeObjectPointer(info))
			{
				context.Detail("-> the probe class has no plausible class info");
				return;
			}
			probe_cpp_name_ = info->m_pszCPPClassname;
			char scratch[64];
			context.Detail("-> \"%.63s\"", SafeStringArg(probe_cpp_name_, scratch));
		});
	}
}

void GameEntitySystemSuite::ExerciseIdentityLookups(TestContext& context)
{
	context.Note("[CEntitySystem] identity lookups - chunk arithmetic against the chain");

	if (probe_identity_ == nullptr)
	{
		context.SkipCall("CEntitySystem::GetEntityIdentity(CEntityIndex)",
			"no live entity was found to look up");
		context.SkipCall("CEntitySystem::GetEntityIdentity(CEntityHandle)",
			"no live entity was found to look up");
		context.SkipCall("CEntitySystem::GetEntityInstance(CEntityIdentity*)",
			"no live entity was found to look up");
		context.SkipCall("CEntitySystem::GetEntityInstance(CEntityIndex)",
			"no live entity was found to look up");
		context.SkipCall("CEntitySystem::GetEntityInstance(CEntityHandle)",
			"no live entity was found to look up");
		return;
	}

	bool index_ok = false;
	bool handle_ok = false;
	bool instance_ok = false;

	// Two descriptions of one object that share no code: following m_pNext versus indexing
	// m_pIdentityChunks[i / 512][i % 512]. Agreement confirms the chunk array offset, the
	// entity-index bitfield in CEntityHandle and sizeof(CEntityIdentity), since the second route
	// computes an address the first only followed.
	CS2ST_CALL(context, "CEntitySystem::GetEntityIdentity(CEntityIndex)", {
		CEntityIdentity* by_index =
			entity_system_->GetEntityIdentity(CEntityIndex(probe_entity_index_));
		context.Detail("index %d -> %p, chain gave %p",
			probe_entity_index_, static_cast<void*>(by_index),
			static_cast<void*>(probe_identity_));

		if (by_index != probe_identity_)
		{
			context.Fail("the chunk table and the active chain disagree about entity %d; "
			             "either m_pIdentityChunks moved or CEntityIdentity changed size",
				probe_entity_index_);
			return;
		}
		index_ok = true;
	});

	CS2ST_CALL(context, "CEntitySystem::GetEntityIdentity(CEntityHandle)", {
		const CEntityHandle handle = probe_identity_->GetRefEHandle();
		CEntityIdentity* by_handle = entity_system_->GetEntityIdentity(handle);
		context.Detail("handle %d:%d -> %p",
			handle.GetEntryIndex(), handle.GetSerialNumber(),
			static_cast<void*>(by_handle));

		if (by_handle != probe_identity_)
		{
			// The handle overload also compares serials: failing while the index overload passed points
			// at m_EHandle or m_flags, not the chunk table.
			context.Fail("the handle overload found a different object than the index one");
			return;
		}
		handle_ok = true;
	});

	CS2ST_CALL(context, "CEntitySystem::GetEntityInstance(CEntityIdentity*)", {
		CEntityInstance* instance = entity_system_->GetEntityInstance(probe_identity_);
		context.Detail("-> %p, m_pInstance %p", static_cast<void*>(instance),
			static_cast<void*>(probe_instance_));
		if (instance != probe_instance_)
		{
			context.Fail("the accessor and the field it reads disagree");
		}
	});

	CS2ST_CALL(context, "CEntitySystem::GetEntityInstance(CEntityIndex)", {
		CEntityInstance* instance =
			entity_system_->GetEntityInstance(CEntityIndex(probe_entity_index_));
		context.Detail("index %d -> %p", probe_entity_index_,
			static_cast<void*>(instance));
		if (instance != probe_instance_)
		{
			context.Fail("looking the same entity up by index produced a different instance");
		}
	});

	CS2ST_CALL(context, "CEntitySystem::GetEntityInstance(CEntityHandle)", {
		CEntityInstance* instance =
			entity_system_->GetEntityInstance(probe_identity_->GetRefEHandle());
		context.Detail("-> %p", static_cast<void*>(instance));
		if (instance != probe_instance_)
		{
			context.Fail("looking the same entity up by handle produced a different instance");
		}
	});

	// identity -> instance -> identity must return where it started, which tests where
	// CEntityInstance::m_pEntity sits.
	CS2ST_CALL(context, "CEntityInstance::m_pEntity (round trip)", {
		CEntityIdentity* back = probe_instance_->m_pEntity;
		context.Detail("instance %p -> identity %p (expected %p)",
			static_cast<void*>(probe_instance_), static_cast<void*>(back),
			static_cast<void*>(probe_identity_));
		if (back != probe_identity_)
		{
			context.Fail("the instance does not point back at the identity that owns it");
			return;
		}
		instance_ok = true;
	});

	CS2ST_CALL(context, "CEntityInstance::GetRefEHandle vs CEntityIdentity::GetRefEHandle", {
		// GetRefEHandle forwards through m_pEntity, so this pins the forwarding, not the handle.
		const CEntityHandle from_instance = probe_instance_->GetRefEHandle();
		const CEntityHandle from_identity = probe_identity_->GetRefEHandle();
		context.Detail("instance %d:%d vs identity %d:%d",
			from_instance.GetEntryIndex(), from_instance.GetSerialNumber(),
			from_identity.GetEntryIndex(), from_identity.GetSerialNumber());
		if (from_instance != from_identity)
		{
			context.Fail("the two routes to one entity handle disagree");
		}
	});

	CS2ST_CALL(context, "CEntitySystem::GetEntityIdentity (out of range)", {
		// -1 and the last index are rejected by the SDK's own bounds check, so null is the only
		// correct answer; non-null means the bounds test reads something other than the index.
		CEntityIdentity* negative = entity_system_->GetEntityIdentity(CEntityIndex(-1));
		CEntityIdentity* past_end =
			entity_system_->GetEntityIdentity(CEntityIndex(MAX_TOTAL_ENTITIES));
		context.Detail("index -1 -> %p, index %d -> %p",
			static_cast<void*>(negative), MAX_TOTAL_ENTITIES,
			static_cast<void*>(past_end));
		if (negative != nullptr || past_end != nullptr)
		{
			context.Fail("an out-of-range entity index resolved to an identity");
		}
	});

	identity_layout_verified_ = index_ok && handle_ok && instance_ok;
	context.Note("identity layout %s - the hook callbacks read one hop past a handed "
	             "pointer only when it is",
		identity_layout_verified_ ? "verified" : "NOT verified");
}

void GameEntitySystemSuite::ExerciseClassLookups(TestContext& context)
{
	context.Note("[CEntitySystem] entity class maps");

	// Each Count() is a load at a distinct offset nearly 3 KB into CEntitySystem, so a
	// plausible answer pins that span of the declaration.
	CS2ST_CALL(context, "CEntitySystem::m_entClassesByCPPClassname.Count", {
		const int count = static_cast<int>(entity_system_->m_entClassesByCPPClassname.Count());
		context.Detail("@0x%zx -> %d",
			static_cast<std::size_t>(offsetof(CEntitySystem, m_entClassesByCPPClassname)),
			count);
		if (count > 0 && !entity_system_->m_entClassesByCPPClassname.IsValidIndex(0))
		{
			context.Fail("the map reports %d entries and then rejects index 0", count);
		}
	});

	CS2ST_CALL(context, "CEntitySystem::m_entClassesByClassname.Count", {
		const int count = static_cast<int>(entity_system_->m_entClassesByClassname.Count());
		context.Detail("@0x%zx -> %d",
			static_cast<std::size_t>(offsetof(CEntitySystem, m_entClassesByClassname)),
			count);
		if (count > 0 && !entity_system_->m_entClassesByClassname.IsValidIndex(0))
		{
			context.Fail("the map reports %d entries and then rejects index 0", count);
		}
	});

	CS2ST_CALL(context, "CEntitySystem::m_entityComponentHelpers.Count", {
		context.Detail("@0x%zx -> %d",
			static_cast<std::size_t>(offsetof(CEntitySystem, m_entityComponentHelpers)),
			static_cast<int>(entity_system_->m_entityComponentHelpers.Count()));
	});

	CS2ST_CALL(context, "CEntitySystem::m_entityNames.Count", {
		context.Detail("@0x%zx -> %d",
			static_cast<std::size_t>(offsetof(CEntitySystem, m_entityNames)),
			static_cast<int>(entity_system_->m_entityNames.Count()));
	});

	// Probe names first: they exercise the maps without depending on the walk.
	CS2ST_CALL(context, "CEntitySystem::FindClassByName (probe names)", {
		int hits = 0;
		for (const char* name : kProbeCppClassNames)
		{
			CEntityClass* found = entity_system_->FindClassByName(name);
			context.Note("  FindClassByName(\"%s\") -> %p", name,
				static_cast<void*>(found));
			if (found != nullptr)
			{
				++hits;
			}
		}
		context.Detail("-> %d of %zu probe names resolved", hits,
			sizeof(kProbeCppClassNames) / sizeof(kProbeCppClassNames[0]));
		// Which classes exist is content: no single name is required, but a map with none is not a map.
		if (hits == 0)
		{
			context.Fail("not one probe C++ class name resolved; "
			             "m_entClassesByCPPClassname is not being read as a map");
		}
	});

	CS2ST_CALL(context, "CEntitySystem::FindClassByDesignName (probe names)", {
		int hits = 0;
		for (const char* name : kProbeDesignerNames)
		{
			CEntityClass* found = entity_system_->FindClassByDesignName(name);
			context.Note("  FindClassByDesignName(\"%s\") -> %p", name,
				static_cast<void*>(found));
			if (found != nullptr)
			{
				++hits;
			}
		}
		context.Detail("-> %d of %zu probe names resolved", hits,
			sizeof(kProbeDesignerNames) / sizeof(kProbeDesignerNames[0]));
		if (hits == 0)
		{
			context.Fail("not one probe designer name resolved; "
			             "m_entClassesByClassname is not being read as a map");
		}
	});

	CS2ST_CALL(context, "CEntitySystem::FindClassByName (absent name)", {
		// A matcher that only says yes is as broken as one that only says no.
		CEntityClass* found = entity_system_->FindClassByName(kAbsentName);
		context.Detail("-> %p for \"%s\"", static_cast<void*>(found), kAbsentName);
		if (found != nullptr)
		{
			context.Fail("a class name no build contains resolved to a class");
		}
	});

	if (probe_class_ == nullptr)
	{
		context.SkipCall("CEntitySystem::FindClassByDesignName (live entity)",
			"no live entity was found to take a class name from");
		context.SkipCall("CEntitySystem::FindClassByName (live entity)",
			"no live entity was found to take a C++ class name from");
		return;
	}

	// Oracle: the name comes off a live entity and the map must return the very pointer that entity holds.
	CS2ST_CALL(context, "CEntitySystem::FindClassByDesignName (live entity)", {
		CEntityClass* found = entity_system_->FindClassByDesignName(probe_designer_name_);
		char scratch[64];
		context.Detail("\"%.63s\" -> %p, the entity holds %p",
			SafeStringArg(probe_designer_name_, scratch),
			static_cast<void*>(found), static_cast<void*>(probe_class_));
		if (found != probe_class_)
		{
			context.Fail("the designer-name map and CEntityIdentity::m_pClass disagree");
		}
	});

	CS2ST_CALL(context, "CEntitySystem::FindClassByName (live entity)", {
		if (probe_cpp_name_ == nullptr)
		{
			context.Detail("-> the probe class exposed no C++ name");
			return;
		}
		CEntityClass* found = entity_system_->FindClassByName(probe_cpp_name_);
		char scratch[64];
		context.Detail("\"%.63s\" -> %p, the entity holds %p",
			SafeStringArg(probe_cpp_name_, scratch),
			static_cast<void*>(found), static_cast<void*>(probe_class_));
		if (found != probe_class_)
		{
			context.Fail("the C++-name map and CEntityIdentity::m_pClass disagree");
		}
	});

	CS2ST_CALL(context, "CEntityClass::m_designerName vs CEntityIdentity::GetClassname", {
		// Two places store the same designer name; only one is used by lookups.
		const char* from_class = probe_class_->m_designerName.String();
		const char* from_identity = probe_identity_->GetClassname();
		char a[64];
		char b[64];
		context.Detail("class \"%.63s\" vs identity \"%.63s\"",
			SafeStringArg(from_class, a), SafeStringArg(from_identity, b));
		if (from_class != from_identity)
		{
			// Pooled symbols: compare the pointers, which is stricter than the text.
			context.Fail("the class and the identity name the same entity differently");
		}
	});

	CS2ST_CALL(context, "CEntityClass::GetSchemaBinding", {
		CSchemaClassInfo* binding = probe_class_->GetSchemaBinding();
		context.Detail("-> %p", static_cast<void*>(binding));
		if (binding != nullptr && !LooksLikeObjectPointer(binding))
		{
			context.Fail("the schema binding is neither null nor a pointer");
		}
	});

	CS2ST_CALL(context, "CEntityClass::GetDataDescMap", {
		context.Detail("-> %p", static_cast<void*>(probe_class_->GetDataDescMap()));
	});
}

void GameEntitySystemSuite::ExerciseNameLookups(TestContext& context)
{
	context.Note("[CEntitySystem] pooled strings and by-name lookup");

	CS2ST_CALL(context, "CEntitySystem::FindPooledString (absent)", {
		const CUtlSymbolLarge symbol = entity_system_->FindPooledString(kAbsentName);
		context.Detail("-> valid=%s for \"%s\"",
			symbol.IsValid() ? "true" : "false", kAbsentName);
		if (symbol.IsValid())
		{
			context.Fail("a string never pooled came back as a live symbol");
		}
	});

	CS2ST_CALL(context, "CEntitySystem::FindPooledString (empty)", {
		// The SDK's own early-out; its answer does not depend on game state.
		const CUtlSymbolLarge symbol = entity_system_->FindPooledString("");
		context.Detail("-> valid=%s for the empty string",
			symbol.IsValid() ? "true" : "false");
		if (symbol.IsValid())
		{
			context.Fail("the empty string produced a symbol");
		}
	});

	CS2ST_CALL(context, "CEntitySystem::AllocPooledString", {
		// Permanently adds one cstmp_* entry to the entity symbol table. Runs after the absent-name
		// probes so they see a pool without it, under a name kAbsentName is not.
		const char* const scratch_name = "cstmp_pooled_string_probe";
		const bool pooled_before = entity_system_->FindPooledString(scratch_name).IsValid();
		const CUtlSymbolLarge allocated = entity_system_->AllocPooledString(scratch_name);
		const CUtlSymbolLarge found = entity_system_->FindPooledString(scratch_name);
		const CUtlSymbolLarge again = entity_system_->AllocPooledString(scratch_name);
		context.Detail("\"%s\": pooled before=%s, alloc -> %p, find -> %p, alloc again -> %p",
			scratch_name, pooled_before ? "true" : "false",
			static_cast<const void*>(allocated.String()),
			static_cast<const void*>(found.String()),
			static_cast<const void*>(again.String()));
		if (pooled_before)
		{
			context.Suspect("the scratch string was already pooled; a previous run in this "
			                "process may have left it behind");
		}
		if (!allocated.IsValid())
		{
			context.Fail("AllocPooledString returned no symbol");
		}
		else
		{
			char text[64];
			if (strcmp(SafeStringArg(allocated.String(), text), scratch_name) != 0)
			{
				context.Fail("the symbol it returned does not spell the string it was given");
			}
			if (found != allocated)
			{
				context.Fail("FindPooledString does not find what AllocPooledString just pooled");
			}
			if (again != allocated)
			{
				context.Fail("pooling the same string twice produced two different symbols");
			}
		}
	});

	CS2ST_CALL(context, "CEntitySystem::AddEntityKeyValuesAllocatorRef", {
		// Raises the count by one; put back by hand below because
		// ReleaseEntityKeyValuesAllocatorRef is skipped.
		const int before = entity_system_->m_nEntityKeyValuesAllocatorRefCount;
		entity_system_->AddEntityKeyValuesAllocatorRef();
		const int raised = entity_system_->m_nEntityKeyValuesAllocatorRefCount;
		entity_system_->m_nEntityKeyValuesAllocatorRefCount = before;
		context.Detail("count %d -> %d, restored to %d", before, raised,
			entity_system_->m_nEntityKeyValuesAllocatorRefCount);
		if (raised != before + 1)
		{
			context.Fail("AddEntityKeyValuesAllocatorRef did not raise the count by one");
		}
	});

	context.SkipCall("CEntitySystem::ReleaseEntityKeyValuesAllocatorRef",
		"inline, but its body calls CKV3Arena::Clear, which this plugin does not link; "
		"referencing it leaves an undefined symbol and the plugin fails to load");

	if (named_identity_ == nullptr)
	{
		context.SkipCall("CEntitySystem::FindPooledString (live name)",
			"no entity on this map carries a targetname");
		context.SkipCall("CEntitySystem::FindFirstEntityHandleByName",
			"no entity on this map carries a targetname");
		return;
	}

	CS2ST_CALL(context, "CEntitySystem::FindPooledString (live name)", {
		// A name read off a live entity is in the pool and the symbol points into it, so it must
		// come back identical, not merely equal as text.
		const CUtlSymbolLarge symbol = entity_system_->FindPooledString(named_entity_name_);
		char scratch[64];
		context.Detail("\"%.63s\" -> %p, entity holds %p",
			SafeStringArg(named_entity_name_, scratch),
			static_cast<const void*>(symbol.String()),
			static_cast<const void*>(named_identity_->m_name.String()));
		if (!symbol.IsValid())
		{
			context.Fail("a name taken off a live entity is not in the string pool");
		}
		else if (symbol != named_identity_->m_name)
		{
			context.Fail("the pool returned a different symbol than the entity carries");
		}
	});

	CS2ST_CALL(context, "CEntitySystem::FindFirstEntityHandleByName", {
		// Runs EntityInstanceByNameIter_t end to end (pooled-string lookup, m_entityNames map, its
		// handle vector, GetEntityIdentity): several thousand bytes of assumed layout, known answer.
		const CEntityHandle handle =
			entity_system_->FindFirstEntityHandleByName(named_entity_name_);
		char scratch[64];
		context.Detail("\"%.63s\" -> handle %d:%d",
			SafeStringArg(named_entity_name_, scratch),
			handle.GetEntryIndex(), handle.GetSerialNumber());

		if (!handle.IsValid())
		{
			context.Fail("the name of a live entity resolved to no handle");
			return;
		}

		CEntityIdentity* found = entity_system_->GetEntityIdentity(handle);
		if (found == nullptr)
		{
			context.Fail("the handle it returned resolves to no identity");
			return;
		}
		if (found->m_name != named_identity_->m_name)
		{
			context.Fail("the entity it found carries a different name");
		}
	});

	CS2ST_CALL(context, "CEntitySystem::FindFirstEntityHandleByName (absent)", {
		const CEntityHandle handle = entity_system_->FindFirstEntityHandleByName(kAbsentName);
		context.Detail("-> valid=%s for \"%s\"",
			handle.IsValid() ? "true" : "false", kAbsentName);
		if (handle.IsValid())
		{
			context.Fail("a name no map contains resolved to an entity");
		}
	});
}

// CreateEntityKeyValues is the SDK's own code over the key value arena: called for real and
// read back through the getters, then released (which restores the arena's reference count).
// Nothing is spawned: an entity added here would stay in the world and shift the counts later
// suites compare, with no safe way to remove it.

void GameEntitySystemSuite::ExerciseEntityKeyValues(TestContext& context)
{
	context.Note("[CEntitySystem] CreateEntityKeyValues / CGameEntitySystem::SpawnEntities");

	CS2ST_CALL(context, "CEntitySystem::CreateEntityKeyValues (classname, origin, angles)", {
		const int refs_before = entity_system_->m_nEntityKeyValuesAllocatorRefCount;
		const Vector origin(1.0f, -2.0f, 3.5f);
		const QAngle angles(10.0f, 20.0f, 30.0f);

		CEntityKeyValues* values = entity_system_->CreateEntityKeyValues("info_target", &origin, &angles);
		if (values == nullptr)
		{
			context.Fail("CreateEntityKeyValues returned null");
			return;
		}
		const int refs_during = entity_system_->m_nEntityKeyValuesAllocatorRefCount;

		const char* classname = values->GetString(EntityKeyId_t("classname"), "<missing>");
		const Vector got_origin = values->GetVector(EntityKeyId_t("origin"), Vector(0.0f, 0.0f, 0.0f));
		const QAngle got_angles = values->GetQAngle(EntityKeyId_t("angles"), QAngle(0.0f, 0.0f, 0.0f));
		char scratch[64];
		context.Detail("classname \"%.63s\", origin (%g %g %g), angles (%g %g %g), allocator refs %d -> %d",
			SafeStringArg(classname, scratch),
			got_origin.x, got_origin.y, got_origin.z, got_angles.x, got_angles.y, got_angles.z,
			refs_before, refs_during);

		if (std::strcmp(SafeStringArg(classname, scratch), "info_target") != 0)
		{
			context.Fail("the classname key does not read back what CreateEntityKeyValues set");
		}
		if (got_origin.x != origin.x || got_origin.y != origin.y || got_origin.z != origin.z)
		{
			context.Fail("the origin key does not read back what CreateEntityKeyValues set");
		}
		if (got_angles.x != angles.x || got_angles.y != angles.y || got_angles.z != angles.z)
		{
			context.Fail("the angles key does not read back what CreateEntityKeyValues set");
		}
		if (refs_during != refs_before + 1)
		{
			context.Suspect("building key values on the entity system's arena moved its reference count by %d, not 1",
				refs_during - refs_before);
		}

		values->Release();
		const int refs_after = entity_system_->m_nEntityKeyValuesAllocatorRefCount;
		context.Detail("after Release: allocator refs %d", refs_after);
		if (refs_after != refs_before)
		{
			context.Suspect("Release left the arena reference count at %d, expected %d", refs_after, refs_before);
		}
	});

	CS2ST_CALL(context, "CEntitySystem::CreateEntityKeyValues (no arguments)", {
		CEntityKeyValues* values = entity_system_->CreateEntityKeyValues();
		if (values == nullptr)
		{
			context.Fail("CreateEntityKeyValues returned null");
			return;
		}
		// A null class name, origin and angles must set nothing.
		const char* classname = values->GetString(EntityKeyId_t("classname"), "<missing>");
		char scratch[64];
		context.Detail("classname \"%.63s\"", SafeStringArg(classname, scratch));
		if (std::strcmp(SafeStringArg(classname, scratch), "<missing>") != 0)
		{
			context.Fail("a key was set although no class name was given");
		}
		values->Release();
	});

	CS2ST_CALL(context, "CGameEntitySystem::SpawnEntities (zero entities)", {
		// nCount <= 0 returns before the engine is touched. The output array is
		// cleared only for nCount entries, so a sentinel in it must survive.
		CEntityInstance* sentinel = reinterpret_cast<CEntityInstance*>(static_cast<std::uintptr_t>(0x1));
		CEntityInstance* out[1] = { sentinel };
		const int created = entity_system_->SpawnEntities(nullptr, 0, out);
		context.Detail("-> %d, output[0] %p", created, static_cast<const void*>(out[0]));
		if (created != 0)
		{
			context.Fail("spawning zero key values reported %d created", created);
		}
		if (out[0] != sentinel)
		{
			context.Suspect("the output array was written although nCount was zero");
		}
	});

	context.SkipCall("CGameEntitySystem::SpawnEntities (with key values)",
		"creates entities that stay in the world and shift later entity counts; nothing here can remove them");
	context.SkipCall("CGameEntitySystem::SpawnEntity",
		"inline over SpawnEntities; creates a lasting entity");
	context.SkipCall("CGameEntitySystem::SpawnEntityByClassname",
		"inline over SpawnEntities; creates a lasting entity");
}

void GameEntitySystemSuite::ExerciseIterators(TestContext& context)
{
	context.Note("[EntityInstance*Iter_t] the SDK's own traversal code");

	// Negative until the plain walk has actually completed, so a fault in it
	// cannot turn into a bogus failure in the filtered walk below.
	int iterated = -1;

	CS2ST_CALL(context, "EntityInstanceIter_t::First / Next", {
		// The same chain through the SDK iterator: a different count means its filtering
		// (EF_MARKED_FOR_DELETE test, world group compare) reads fields that moved.
		EntityInstanceIter_t iter;
		int count = 0;
		for (CEntityInstance* entity = iter.First();
		     entity != nullptr && count < kMaxEntitiesScanned;
		     entity = iter.Next())
		{
			++count;
		}
		iterated = count;
		context.Detail("-> %d instance(s), the manual walk reached %d",
			count, active_entity_count_);
		if (count > active_entity_count_ && active_entity_count_ < kMaxEntitiesScanned)
		{
			context.Fail("the iterator produced more entities than the chain contains");
		}
	});

	CS2ST_CALL(context, "EntityInstanceIter_t + IEntityFindFilter::ShouldFindEntity", {
		// ShouldFindEntity is reached only by being called back; an accept-all filter must leave the
		// count alone.
		AcceptAllFindFilter filter;
		EntityInstanceIter_t iter(&filter);
		int count = 0;
		for (CEntityInstance* entity = iter.First();
		     entity != nullptr && count < kMaxEntitiesScanned;
		     entity = iter.Next())
		{
			++count;
		}
		context.Detail("-> %d instance(s), filter asked %d time(s), %d implausible",
			count, filter.asked, filter.implausible);
		if (filter.asked == 0 && count > 0)
		{
			context.Fail("the iterator returned entities without consulting the filter");
		}
		if (filter.implausible > 0)
		{
			context.Fail("the iterator handed the filter %d value(s) that are not pointers",
				filter.implausible);
		}
		if (iterated >= 0 && count != iterated)
		{
			context.Fail("an accept-everything filter changed the result from %d to %d",
				iterated, count);
		}
	});

	CS2ST_CALL(context, "EntityInstanceIter_t (dormant)", {
		EntityInstanceIter_t iter(nullptr, ENTITY_ITER_OVER_DORMANT);
		int count = 0;
		for (CEntityInstance* entity = iter.First();
		     entity != nullptr && count < kMaxEntitiesScanned;
		     entity = iter.Next())
		{
			++count;
		}
		// No assertion on the number: the dormant count is a fact about the map.
		context.Detail("-> %d dormant instance(s), m_dormantList.m_nCount says %d",
			count, entity_system_->m_EntityList.m_dormantList.m_nCount);
	});

	if (probe_designer_name_ == nullptr)
	{
		context.SkipCall("EntityInstanceByClassIter_t",
			"no live entity was found to take a class name from");
	}
	else
	{
		CS2ST_CALL(context, "EntityInstanceByClassIter_t::First / Next", {
			// Two different chains: this walks m_pFirstEntity down m_pNextByClass, while the compared
			// count comes from the global chain with designer name comparison.
			EntityInstanceByClassIter_t iter(probe_designer_name_);
			int by_class = 0;
			for (CEntityInstance* entity = iter.First();
			     entity != nullptr && by_class < kMaxEntitiesScanned;
			     entity = iter.Next())
			{
				++by_class;
			}

			int by_scan = 0;
			CEntityIdentity* current = entity_system_->m_EntityList.m_pFirstActiveEntity;
			for (int walked = 0;
			     current != nullptr && walked < kMaxEntitiesScanned;
			     ++walked, current = current->m_pNext)
			{
				if ((current->m_flags & EF_MARKED_FOR_DELETE) != 0)
				{
					continue;
				}
				if (current->m_designerName == CUtlSymbolLarge(probe_designer_name_))
				{
					++by_scan;
				}
			}

			char scratch[64];
			context.Detail("\"%.63s\" -> %d by class chain, %d by scanning the global chain",
				SafeStringArg(probe_designer_name_, scratch), by_class, by_scan);
			if (by_class != by_scan)
			{
				context.Fail("the by-class chain and the global chain disagree about how "
				             "many entities have this class");
			}
		});
	}

	if (named_entity_name_ == nullptr)
	{
		context.SkipCall("EntityInstanceByNameIter_t",
			"no entity on this map carries a targetname");
	}
	else
	{
		CS2ST_CALL(context, "EntityInstanceByNameIter_t::First / Next", {
			EntityInstanceByNameIter_t iter(named_entity_name_);
			CEntityInstance* first = iter.First();
			int count = 0;
			for (CEntityInstance* entity = first;
			     entity != nullptr && count < kMaxEntitiesScanned;
			     entity = iter.Next())
			{
				++count;
			}
			char scratch[64];
			context.Detail("\"%.63s\" -> %d instance(s), first %p",
				SafeStringArg(named_entity_name_, scratch), count,
				static_cast<void*>(first));
			if (count == 0)
			{
				context.Fail("iterating by a name taken off a live entity found nothing");
			}
		});
	}

	CS2ST_CALL(context, "EntityInstanceByNameIter_t (wildcard)", {
		// The '*' branch walks the global chain and calls CEntityIdentity::NameMatches per entity,
		// the only route to V_CompareNameWithWildcards in tier0.
		EntityInstanceByNameIter_t iter("cs2sdktest_no_such_*");
		int count = 0;
		for (CEntityInstance* entity = iter.First();
		     entity != nullptr && count < kMaxEntitiesScanned;
		     entity = iter.Next())
		{
			++count;
		}
		context.Detail("-> %d match(es) for a wildcard nothing can satisfy", count);
		if (count != 0)
		{
			context.Fail("a wildcard no entity matches produced %d entities", count);
		}
	});

	if (named_identity_ == nullptr)
	{
		context.SkipCall("CEntityIdentity::NameMatches",
			"no entity on this map carries a targetname");
		context.SkipCall("CEntityIdentity::ClassMatches",
			"no entity on this map carries a targetname");
	}
	else
	{
		CS2ST_CALL(context, "CEntityIdentity::NameMatches", {
			const bool exact = named_identity_->NameMatches(named_entity_name_);
			const bool absent = named_identity_->NameMatches(kAbsentName);
			char scratch[64];
			context.Detail("\"%.63s\" -> %s, \"%s\" -> %s",
				SafeStringArg(named_entity_name_, scratch), exact ? "true" : "false",
				kAbsentName, absent ? "true" : "false");
			if (!exact)
			{
				context.Fail("an entity does not match its own name");
			}
			if (absent)
			{
				context.Fail("an entity matches a name it does not have");
			}
		});

		CS2ST_CALL(context, "CEntityIdentity::ClassMatches", {
			const char* designer = named_identity_->GetClassname();
			const bool exact = named_identity_->ClassMatches(designer);
			const bool absent = named_identity_->ClassMatches(kAbsentName);
			char scratch[64];
			context.Detail("\"%.63s\" -> %s, \"%s\" -> %s",
				SafeStringArg(designer, scratch), exact ? "true" : "false",
				kAbsentName, absent ? "true" : "false");
			if (!exact)
			{
				context.Fail("an entity does not match its own class name");
			}
			if (absent)
			{
				context.Fail("an entity matches a class name it does not have");
			}
		});
	}

	if (probe_designer_name_ == nullptr || probe_instance_ == nullptr)
	{
		context.SkipCall("EntityInstanceByClassIter_t(CEntityInstance* start, ...)",
			"no live entity was found to start from");
	}
	else
	{
		CS2ST_CALL(context, "EntityInstanceByClassIter_t(CEntityInstance* start, ...)", {
			// Resumes the by-class walk at a live entity of that class; it cannot produce more than the
			// from-scratch walk.
			EntityInstanceByClassIter_t whole(probe_designer_name_);
			int total = 0;
			for (CEntityInstance* entity = whole.First();
			     entity != nullptr && total < kMaxEntitiesScanned;
			     entity = whole.Next())
			{
				++total;
			}

			// First() would reset the stored start entity, so the walk starts with Next().
			EntityInstanceByClassIter_t resumed(probe_instance_, probe_designer_name_);
			int count = 0;
			for (CEntityInstance* entity = resumed.Next();
			     entity != nullptr && count < kMaxEntitiesScanned;
			     entity = resumed.Next())
			{
				++count;
			}

			char scratch[64];
			context.Detail("\"%.63s\" from %p -> %d instance(s), the from-scratch walk has %d",
				SafeStringArg(probe_designer_name_, scratch),
				static_cast<void*>(probe_instance_), count, total);
			if (count > total && total < kMaxEntitiesScanned)
			{
				context.Fail("resuming a by-class walk produced more entities than walking it whole");
			}
		});
	}

	CS2ST_CALL(context, "EntityInstance*Iter_t::SetWorldGroupId", {
		// Setting the group the iterators already use must be a no-op; Suspect only, the default
		// group belongs to the engine.
		EntityInstanceIter_t plain;
		int plain_count = 0;
		for (CEntityInstance* entity = plain.First();
		     entity != nullptr && plain_count < kMaxEntitiesScanned;
		     entity = plain.Next())
		{
			++plain_count;
		}

		EntityInstanceIter_t grouped;
		grouped.SetWorldGroupId(WorldGroupId_t());
		int grouped_count = 0;
		for (CEntityInstance* entity = grouped.First();
		     entity != nullptr && grouped_count < kMaxEntitiesScanned;
		     entity = grouped.Next())
		{
			++grouped_count;
		}

		EntityInstanceByNameIter_t by_name(kAbsentName);
		by_name.SetWorldGroupId(WorldGroupId_t());
		const bool by_name_empty = by_name.First() == nullptr;

		int by_class_count = 0;
		if (probe_designer_name_ != nullptr)
		{
			EntityInstanceByClassIter_t by_class(probe_designer_name_);
			by_class.SetWorldGroupId(WorldGroupId_t());
			for (CEntityInstance* entity = by_class.First();
			     entity != nullptr && by_class_count < kMaxEntitiesScanned;
			     entity = by_class.Next())
			{
				++by_class_count;
			}
		}

		context.Detail("EntityInstanceIter_t: %d without, %d with a default group; "
			"by name (absent) empty=%s; by class -> %d",
			plain_count, grouped_count, by_name_empty ? "true" : "false", by_class_count);
		if (plain_count != grouped_count)
		{
			context.Suspect("setting a default WorldGroupId_t changed what the walk returns");
		}
		if (!by_name_empty)
		{
			context.Fail("a by-name walk for a name nothing has returned an entity");
		}
	});
}

void GameEntitySystemSuite::ExerciseEntityInstanceVirtuals(TestContext& context)
{
	context.Note("[CEntityInstance] virtuals on a live entity");

	if (probe_instance_ == nullptr)
	{
		context.SkipCall("CEntityInstance virtuals", "no live entity was found");
	}
	else
	{
		// Slot 0: everything else is downstream of it, and the SDK declares ~CEntityInstance in the
		// middle of the class, so a destructor elsewhere shifts the whole table.
		CS2ST_CALL(context, "CEntityInstance::GetNetworkSerializerInfo", {
			void* info = probe_instance_->GetNetworkSerializerInfo();
			context.Detail("-> %p", info);
			if (info != nullptr && !LooksLikeObjectPointer(info))
			{
				context.Fail("slot 0 returned something that is not a pointer");
			}
		});

		CS2ST_CALL(context, "CEntityInstance::GetScriptDesc", {
			context.Detail("-> %p",
				static_cast<void*>(probe_instance_->GetScriptDesc()));
		});

		CS2ST_CALL(context, "CEntityInstance::ObjectCaps", {
			context.Detail("-> 0x%08x", static_cast<unsigned>(probe_instance_->ObjectCaps()));
		});

		CS2ST_CALL(context, "CEntityInstance::RequiredEdictIndex", {
			const int required = probe_instance_->RequiredEdictIndex().Get();
			context.Detail("-> %d", required);
			// -1 means no requirement; anything else must be an index into the identity table.
			if (required < -1 || required >= MAX_TOTAL_ENTITIES)
			{
				context.Fail("%d is not an entity index", required);
			}
		});

		CS2ST_CALL(context, "CEntityInstance::FullEdictChanged", {
			context.Detail("-> %s", probe_instance_->FullEdictChanged() ? "true" : "false");
		});

		CS2ST_CALL(context, "CEntityInstance::GetDataDescMap", {
			void* map = probe_instance_->GetDataDescMap();
			context.Detail("-> %p, the class says %p", map,
				static_cast<void*>(probe_class_ != nullptr
					? probe_class_->GetDataDescMap() : nullptr));
			if (map != nullptr && !LooksLikeObjectPointer(map))
			{
				context.Fail("returned something that is not a pointer");
			}
		});

		CS2ST_CALL(context, "CEntityInstance::GetChangeAccessorPathInfo", {
			context.Detail("-> %p",
				static_cast<void*>(probe_instance_->GetChangeAccessorPathInfo()));
		});

		CS2ST_CALL(context, "CEntityInstance::GetChangeAccessorPathInfo (const)", {
			// The const/non-const overload pair shares one address in a call sweep; both rows exist so
			// each vtable slot has a line to diff.
			context.Detail("-> %p",
				static_cast<void*>(probe_instance_->GetChangeAccessorPathInfo()));
		});

		// Oracle across two subsystems: the schema binding from the entity's own virtual must be the
		// one its CEntityClass holds; disagreement means a slot shift.
		CS2ST_CALL(context, "CEntityInstance::Schema_DynamicBinding", {
			CSchemaClassInfo* from_instance = probe_instance_->Schema_DynamicBinding().Get();
			CSchemaClassInfo* from_class =
				probe_class_ != nullptr ? probe_class_->GetSchemaBinding() : nullptr;
			context.Detail("-> %p, the class binding is %p",
				static_cast<void*>(from_instance), static_cast<void*>(from_class));
			if (from_instance != nullptr && !LooksLikeObjectPointer(from_instance))
			{
				context.Fail("returned something that is not a pointer");
			}
			else if (from_class != nullptr && from_instance != from_class)
			{
				context.Fail("the entity and its class name different schema bindings");
			}
		});

		// Inline forwards through m_pEntity: the same fact from the instance and from the identity.
		CS2ST_CALL(context, "CEntityInstance::GetEntityIndex", {
			const int from_instance = probe_instance_->GetEntityIndex().Get();
			const int from_identity = probe_instance_->m_pEntity->GetEntityIndex().Get();
			context.Detail("-> %d, the identity says %d", from_instance, from_identity);
			if (from_instance != from_identity)
			{
				context.Fail("the instance and its identity disagree about the entity index");
			}
		});

		CS2ST_CALL(context, "CEntityInstance::GetClassname", {
			const char* from_instance = probe_instance_->GetClassname();
			const char* from_identity = probe_instance_->m_pEntity->GetClassname();
			char scratch[64];
			context.Detail("-> \"%.63s\", the identity says %p",
				SafeStringArg(from_instance, scratch), static_cast<const void*>(from_identity));
			if (from_instance != from_identity)
			{
				context.Fail("the instance and its identity disagree about the classname");
			}
		});

		// Documented in the SDK as doing nothing in every entity class.
		CS2ST_CALL(context, "CEntityInstance::unk101", {
			probe_instance_->unk101();
			context.Detail("returned");
		});

		// Documented in the SDK as returning false in every entity class.
		CS2ST_CALL(context, "CEntityInstance::GetAlternateBaselineName", {
			const char* name = nullptr;
			const bool result = probe_instance_->GetAlternateBaselineName(&name);
			context.Detail("-> %s", result ? "true" : "false");
			if (result)
			{
				context.Suspect("returned true; the SDK documents false in every entity class");
			}
		});

		CS2ST_CALL(context, "CEntityInstance::NetworkStateChangedLog", {
			probe_instance_->NetworkStateChangedLog("cstmp_field", "cstmp_info");
			context.Detail("returned");
		});

		// Only flags the polymorphic metadata helper for a rebuild.
		CS2ST_CALL(context, "CEntityInstance::InvalidatePolymorphicMetadataHelper", {
			probe_instance_->InvalidatePolymorphicMetadataHelper();
			context.Detail("returned");
		});

		// Copies the entity's own world group id into its nested members, so it
		// writes values the entity already holds.
		CS2ST_CALL(context, "CEntityInstance::UpdateNestedWorldGroupIds", {
			probe_instance_->UpdateNestedWorldGroupIds();
			context.Detail("returned");
		});

		// The class name of the entity is not one of its members, so a lookup
		// by it has to come back empty rather than as a pointer to something.
		CS2ST_CALL(context, "CEntityInstance::FindComponent", {
			void* component = probe_instance_->FindComponent(probe_instance_->m_pEntity->m_designerName);
			context.Detail("-> %p", component);
			if (component != nullptr && !LooksLikeObjectPointer(component))
			{
				context.Fail("returned something that is not a pointer");
			}
		});

		CS2ST_CALL(context, "CEntityInstance::EnumerateVisitor", {
			CountingEntityVisitor visitor;
			visitor.expected_entity = probe_instance_;
			probe_instance_->EnumerateVisitor(&visitor);
			context.Detail("-> %d slot(s) visited, %d for another entity, %d null",
				visitor.visited, visitor.foreign_entity, visitor.null_field);
			if (visitor.foreign_entity > 0)
			{
				context.Fail("the visitor was handed an entity other than the one enumerated");
			}
			if (visitor.null_field > 0)
			{
				context.Fail("the visitor was handed a null field pointer");
			}
		});
	}

	// One line per remaining slot, so considered-and-rejected is visible. Names follow entityinstance.h.
	context.SkipCall("CEntityInstance::KV3TransferSave", "needs a CKV3TransferSaveContext the plugin cannot construct");
	context.SkipCall("CEntityInstance::KV3TransferLoad", "needs a CKV3TransferLoadContext and overwrites the entity");
	context.SkipCall("CEntityInstance::~CEntityInstance", "would destroy a live entity");
	context.SkipCall("CEntityInstance::Connect", "part of entity construction");
	context.SkipCall("CEntityInstance::Disconnect", "part of entity teardown");
	context.SkipCall("CEntityInstance::Precache", "loads resources and needs a live "
		"CEntityPrecacheContext the plugin cannot construct");
	context.SkipCall("CEntityInstance::AddedToEntityDatabase", "a database insertion callback");
	context.SkipCall("CEntityInstance::Spawn", "spawns the entity a second time");
	context.SkipCall("CEntityInstance::DispatchPostDataUpdate", "drives the network update path");
	context.SkipCall("CEntityInstance::PostDataUpdate", "drives the network update path");
	context.SkipCall("CEntityInstance::OnDataUnchangedInPVS", "drives the network update path");
	context.SkipCall("CEntityInstance::Activate", "re-activates a live entity");
	context.SkipCall("CEntityInstance::UpdateOnRemove", "begins removing the entity");
	context.SkipCall("CEntityInstance::OnSetDormant", "changes the entity's dormancy");
	context.SkipCall("CEntityInstance::ScriptEntityIO", "returns a script object whose "
		"ownership and lifetime the SDK does not describe");
	context.SkipCall("CEntityInstance::ScriptAcceptInput", "fires an entity input");
	context.SkipCall("CEntityInstance::PreDataUpdate", "drives the network update path");
	context.SkipCall("CEntityInstance::DrawEntityDebugOverlays", "draws to the world");
	context.SkipCall("CEntityInstance::DrawDebugTextOverlays", "draws to the world");
	context.SkipCall("CEntityInstance::Save", "needs an ISave and writes the entity out");
	context.SkipCall("CEntityInstance::Restore", "needs an IRestore and overwrites the entity");
	context.SkipCall("CEntityInstance::OnSave", "a save-cycle callback");
	context.SkipCall("CEntityInstance::OnRestore", "a restore-cycle callback");
	context.SkipCall("CEntityInstance::NetworkStateChanged", "marks fields dirty for transmission");
	context.SkipCall("CEntityInstance::NetworkStateChangedBranch", "marks a field path dirty for transmission");
	context.SkipCall("CEntityInstance::NetworkStateChangedRemove", "removes pending network changes");
	context.SkipCall("CEntityInstance::NetworkUpdateState", "would stop the entity networking");
	context.SkipCall("CEntityInstance::AddChangeAccessorPath", "allocates a field path id and needs a CFieldPath");
	context.SkipCall("CEntityInstance::AssignChangeAccessorPathIds", "renumbers field paths");
	context.SkipCall("CEntityInstance::GetFieldPathChildIndices", "needs a CFieldPath the plugin cannot construct");
	context.SkipCall("CEntityInstance::Pulse_OnDynamicAttributeChanged", "a Pulse notification callback");
	context.SkipCall("CEntityInstance::ReloadPrivateScripts", "reloads and re-runs vscript");
}

void GameEntitySystemSuite::InspectEntitySystemLayout(TestContext& context)
{
	context.Note("[CEntitySystem] struct layout - %zu bytes as the SDK declares "
	             "it, the base half of the two passes over this object",
		sizeof(CEntitySystem));

	// IEntityResourceManifestBuilder declares no data members; its vtable is covered as calls.
	context.Note("  IEntityResourceManifestBuilder declares no data members; "
	             "nothing to inspect above CEntitySystem");

	// Cast, not entity_system_ directly: stays correct if the chain ever grows a non-primary base.
	StructInspector inspect(context, "CEntitySystem",
		static_cast<const CEntitySystem*>(entity_system_), sizeof(CEntitySystem));

	// m_pCurrentManifest is private; its address is the pointer immediately before m_EntityList,
	// the first thing offsetof reaches.
	inspect.Pointer("m_pCurrentManifest (private)",
		offsetof(CEntitySystem, m_EntityList) - sizeof(void*));

	inspect.Raw("m_EntityList (head)", offsetof(CEntitySystem, m_EntityList), 16);

	inspect.String("m_sEntSystemName", offsetof(CEntitySystem, m_sEntSystemName));

	// The four ordered maps and the event queue are opaque here; their counts are read in
	// ExerciseClassLookups, which pins these offsets.
	inspect.Raw("m_entClassesByCPPClassname",
		offsetof(CEntitySystem, m_entClassesByCPPClassname), 24);
	inspect.Raw("m_entClassesByClassname",
		offsetof(CEntitySystem, m_entClassesByClassname), 24);
	inspect.Raw("m_entityComponentHelpers",
		offsetof(CEntitySystem, m_entityComponentHelpers), 24);
	inspect.Raw("m_entityNames", offsetof(CEntitySystem, m_entityNames), 24);

	inspect.Raw("m_EventQueue (head)", offsetof(CEntitySystem, m_EventQueue), 16);
	inspect.Raw("m_entityIONotifiers", offsetof(CEntitySystem, m_entityIONotifiers), 24);

	// Counts: nesting depths and suppression counters cannot be negative; each probes a distinct
	// offset through the middle of the struct.
	inspect.Int32("m_nSuppressDormancyChangeCount",
		offsetof(CEntitySystem, m_nSuppressDormancyChangeCount), 0, INT32_MAX);
	inspect.Enum("m_eNetworkSerializationMode",
		offsetof(CEntitySystem, m_eNetworkSerializationMode),
		0, NET_SERIALIZATION_MODE_COUNT - 1);
	inspect.Int32("m_nExecuteQueuedCreationDepth",
		offsetof(CEntitySystem, m_nExecuteQueuedCreationDepth), 0, INT32_MAX);
	inspect.Int32("m_nExecuteQueuedDeletionDepth",
		offsetof(CEntitySystem, m_nExecuteQueuedDeletionDepth), 0, INT32_MAX);
	inspect.Int32("m_nSuppressDestroyImmediateCount",
		offsetof(CEntitySystem, m_nSuppressDestroyImmediateCount), 0, INT32_MAX);
	inspect.Int32("m_nSuppressAutoDeletionExecutionCount",
		offsetof(CEntitySystem, m_nSuppressAutoDeletionExecutionCount), 0, INT32_MAX);
	inspect.Int32("m_nEntityKeyValuesAllocatorRefCount",
		offsetof(CEntitySystem, m_nEntityKeyValuesAllocatorRefCount), 0, INT32_MAX);
	inspect.Float("m_flChangeCallbackSpewThreshold",
		offsetof(CEntitySystem, m_flChangeCallbackSpewThreshold));

	// The bool block: random bytes clear a single bool about 127 times in 128, so seven in a row
	// is the sharpest run of probes in the struct.
	inspect.Bool("m_bPerformDeletionPostCreation",
		offsetof(CEntitySystem, m_bPerformDeletionPostCreation));
	inspect.Bool("m_bPerformDeallocationPostCreation",
		offsetof(CEntitySystem, m_bPerformDeallocationPostCreation));
	inspect.Bool("m_bInvokePostDataUpdates",
		offsetof(CEntitySystem, m_bInvokePostDataUpdates));
	inspect.Bool("m_bAutoExecuteQueuedDeletion",
		offsetof(CEntitySystem, m_bAutoExecuteQueuedDeletion));
	inspect.Bool("m_bProfilingResourceSystem",
		offsetof(CEntitySystem, m_bProfilingResourceSystem));
	inspect.Bool("m_bInRestoreActivation",
		offsetof(CEntitySystem, m_bInRestoreActivation));
	inspect.Bool("m_unk101", offsetof(CEntitySystem, m_unk101));
	inspect.Bool("m_bProcessingQueuedActivatesAndPostDataUpdates",
		offsetof(CEntitySystem, m_bProcessingQueuedActivatesAndPostDataUpdates));

	inspect.Raw("m_queuedCreations", offsetof(CEntitySystem, m_queuedCreations), 24);
	inspect.Raw("m_queuedPostDataUpdates",
		offsetof(CEntitySystem, m_queuedPostDataUpdates), 24);
	inspect.Raw("m_queuedDeletions", offsetof(CEntitySystem, m_queuedDeletions), 24);
	inspect.Raw("m_queuedDeferredDeletions",
		offsetof(CEntitySystem, m_queuedDeferredDeletions), 24);
	inspect.Raw("m_queuedDeallocations",
		offsetof(CEntitySystem, m_queuedDeallocations), 24);
	inspect.Raw("m_queuedDormancyChanges",
		offsetof(CEntitySystem, m_queuedDormancyChanges), 24);

	inspect.Raw("m_EntityPostSpawnCallback",
		offsetof(CEntitySystem, m_EntityPostSpawnCallback), 16);

	inspect.Pointer("m_pNetworkFieldChangedEventQueue",
		offsetof(CEntitySystem, m_pNetworkFieldChangedEventQueue));
	inspect.Pointer("m_pNetworkFieldScratchData",
		offsetof(CEntitySystem, m_pNetworkFieldScratchData));
	inspect.Pointer("m_pFieldChangeLimitSpew",
		offsetof(CEntitySystem, m_pFieldChangeLimitSpew));

	inspect.Raw("m_DataDescKeyUnserializers",
		offsetof(CEntitySystem, m_DataDescKeyUnserializers), 32);
	inspect.Raw("m_ComponentUnserializerInfoAllocator",
		offsetof(CEntitySystem, m_ComponentUnserializerInfoAllocator), 32);
	inspect.Raw("m_EntityKeyValuesAllocator",
		offsetof(CEntitySystem, m_EntityKeyValuesAllocator), 32);
	inspect.Raw("m_Symbols", offsetof(CEntitySystem, m_Symbols), 32);

	inspect.UInt32("m_hActiveSpawnGroup", offsetof(CEntitySystem, m_hActiveSpawnGroup));

	// Twelve floats nearly 8 KB into the struct: a transform is finite or not a transform, so
	// these are twelve probes at the far end, where an inserted field would push things out.
	for (int element = 0; element < 12; ++element)
	{
		char field[32];
		std::snprintf(field, sizeof(field), "m_vSpawnOriginOffset[%d][%d]",
			element / 4, element % 4);
		inspect.Float(field,
			offsetof(CEntitySystem, m_vSpawnOriginOffset)
			+ offsetof(matrix3x4_t, m_flMatVal)
			+ static_cast<std::size_t>(element) * sizeof(float));
	}

	// Four of the 32 accessor slots individually; the other 28 are checked in bulk below.
	for (int slot = 0; slot < 4; ++slot)
	{
		char field[32];
		std::snprintf(field, sizeof(field), "m_Accessors[%d]", slot);
		inspect.Pointer(field, offsetof(CEntitySystem, m_Accessors)
			+ static_cast<std::size_t>(slot) * sizeof(void*));
	}

	inspect.Raw("m_EntityMaterialAttributes",
		offsetof(CEntitySystem, m_EntityMaterialAttributes), 32);

	// No HexDump: this object is a CGameEntitySystem and that pass dumps the whole thing.
	inspect.Summarize();

	CS2ST_CALL(context, "CEntitySystem::m_Accessors (all slots)", {
		int populated = 0;
		int implausible = 0;
		for (int slot = 0; slot < kAccessorSlots; ++slot)
		{
			IEntityDataInstantiator* accessor = entity_system_->m_Accessors[slot];
			if (accessor == nullptr)
			{
				continue;
			}
			++populated;
			if (!LooksLikeObjectPointer(accessor))
			{
				++implausible;
			}
		}
		context.Detail("@0x%zx -> %d of %d slots populated, %d implausible",
			static_cast<std::size_t>(offsetof(CEntitySystem, m_Accessors)),
			populated, kAccessorSlots, implausible);
		if (implausible > 0)
		{
			context.Fail("%d accessor slot(s) hold a value that is not a pointer", implausible);
		}
	});

	// Not an oracle (inline accessor, same declaration both sides): records where the SDK
	// believes the key values arena lives.
	CS2ST_CALL(context, "CEntitySystem::GetEntityKeyValuesAllocator", {
		const void* from_call = entity_system_->GetEntityKeyValuesAllocator();
		const void* from_layout = reinterpret_cast<const unsigned char*>(entity_system_)
			+ offsetof(CEntitySystem, m_EntityKeyValuesAllocator);
		context.Detail("-> %p, offsetof says %p (+0x%zx)", from_call, from_layout,
			static_cast<std::size_t>(offsetof(CEntitySystem, m_EntityKeyValuesAllocator)));
		if (from_call != from_layout)
		{
			context.Fail("the accessor and offsetof disagree, which cannot happen unless "
			             "the two were compiled against different declarations");
		}
	});
}

void GameEntitySystemSuite::InspectGameEntitySystemLayout(TestContext& context)
{
	context.Note("[CGameEntitySystem] struct layout - these fields start at 0x%zx, "
	             "so reading them correctly is what proves the %zu-byte base is intact",
		sizeof(CEntitySystem), sizeof(CEntitySystem));

	StructInspector inspect(context, "CGameEntitySystem", entity_system_,
		sizeof(CGameEntitySystem));

	// Entity counts, bounded by the fixed 64 x 512 identity table.
	inspect.Int32("m_iNetworkedEntCount",
		offsetof(CGameEntitySystem, m_iNetworkedEntCount), 0, MAX_TOTAL_ENTITIES);
	inspect.Int32("m_iNonNetworkedSavedEntCount",
		offsetof(CGameEntitySystem, m_iNonNetworkedSavedEntCount), 0, MAX_TOTAL_ENTITIES);
	inspect.Raw("m_spawnGroupEntityFilters",
		offsetof(CGameEntitySystem, m_spawnGroupEntityFilters), 32);
	inspect.Raw("m_entityListeners",
		offsetof(CGameEntitySystem, m_entityListeners), 24);
	inspect.Pointer("m_pEntity2SaveRestore",
		offsetof(CGameEntitySystem, m_pEntity2SaveRestore));
	inspect.Pointer("m_pEntity2Networkables",
		offsetof(CGameEntitySystem, m_pEntity2Networkables));

	inspect.Summarize();

	// The most-derived pass owns the dump, so it covers the base half too.
	inspect.HexDump(64, 256);

	CS2ST_CALL(context, "CGameEntitySystem::m_entityListeners (bounds)", {
		// The vector AddListenerEntity would write into; a count and its buffer cannot contradict each other.
		const int count = entity_system_->m_entityListeners.Count();
		const void* base = entity_system_->m_entityListeners.Base();
		context.Detail("@0x%zx -> %d listener(s), base %p",
			static_cast<std::size_t>(offsetof(CGameEntitySystem, m_entityListeners)),
			count, base);

		if (count < 0)
		{
			context.Fail("a listener count cannot be negative");
			return;
		}
		if (count > 0 && !LooksLikeObjectPointer(base))
		{
			context.Fail("%d listeners and no plausible buffer to hold them", count);
			return;
		}
		for (int i = 0; i < count && i < 16; ++i)
		{
			IEntityListener* listener = entity_system_->m_entityListeners[i];
			if (!LooksLikeObjectPointer(listener))
			{
				context.Fail("listener %d is not a pointer", i);
				return;
			}
		}
	});

	CS2ST_CALL(context, "CGameEntitySystem::m_spawnGroupEntityFilters.Count", {
		context.Detail("@0x%zx -> %u",
			static_cast<std::size_t>(offsetof(CGameEntitySystem, m_spawnGroupEntityFilters)),
			entity_system_->m_spawnGroupEntityFilters.Count());
	});
}

void GameEntitySystemSuite::InspectEntityListLayout(TestContext& context)
{
	context.Note("[CConcreteEntityList] struct layout");

	const CConcreteEntityList* list = &entity_system_->m_EntityList;
	StructInspector inspect(context, "CConcreteEntityList", list, sizeof(CConcreteEntityList));

	// The first four chunk pointers individually (a server with any entities has chunk 0), all 64
	// in bulk afterwards.
	for (int chunk = 0; chunk < 4; ++chunk)
	{
		char field[32];
		std::snprintf(field, sizeof(field), "m_pIdentityChunks[%d]", chunk);
		inspect.Pointer(field, offsetof(CConcreteEntityList, m_pIdentityChunks)
			+ static_cast<std::size_t>(chunk) * sizeof(void*));
	}

	inspect.Pointer("m_pFirstActiveEntity",
		offsetof(CConcreteEntityList, m_pFirstActiveEntity));

	// Each CList is two pointers and a count, bounded by the table's fixed size.
	inspect.Pointer("m_usedList.m_pHead", offsetof(CConcreteEntityList, m_usedList));
	inspect.Pointer("m_usedList.m_pTail",
		offsetof(CConcreteEntityList, m_usedList) + sizeof(void*));
	inspect.Int32("m_usedList.m_nCount",
		offsetof(CConcreteEntityList, m_usedList) + 2 * sizeof(void*),
		0, MAX_TOTAL_ENTITIES);

	inspect.Pointer("m_dormantList.m_pHead", offsetof(CConcreteEntityList, m_dormantList));
	inspect.Pointer("m_dormantList.m_pTail",
		offsetof(CConcreteEntityList, m_dormantList) + sizeof(void*));
	inspect.Int32("m_dormantList.m_nCount",
		offsetof(CConcreteEntityList, m_dormantList) + 2 * sizeof(void*),
		0, MAX_TOTAL_ENTITIES);

	inspect.Pointer("m_freeNetworkableList.m_pHead",
		offsetof(CConcreteEntityList, m_freeNetworkableList));
	inspect.Pointer("m_freeNetworkableList.m_pTail",
		offsetof(CConcreteEntityList, m_freeNetworkableList) + sizeof(void*));
	inspect.Int32("m_freeNetworkableList.m_nCount",
		offsetof(CConcreteEntityList, m_freeNetworkableList) + 2 * sizeof(void*),
		0, MAX_TOTAL_ENTITIES);

	inspect.Pointer("m_freeNonNetworkableList.m_pHead",
		offsetof(CConcreteEntityList, m_freeNonNetworkableList));
	inspect.Pointer("m_freeNonNetworkableList.m_pTail",
		offsetof(CConcreteEntityList, m_freeNonNetworkableList) + sizeof(void*));
	inspect.Int32("m_freeNonNetworkableList.m_nCount",
		offsetof(CConcreteEntityList, m_freeNonNetworkableList) + 2 * sizeof(void*),
		0, MAX_TOTAL_ENTITIES);

	inspect.Int32("m_nNetworkableEntityLimit",
		offsetof(CConcreteEntityList, m_nNetworkableEntityLimit), 0, MAX_TOTAL_ENTITIES);
	inspect.Int32("m_nNonNetworkableEntityLimit",
		offsetof(CConcreteEntityList, m_nNonNetworkableEntityLimit), 0, MAX_TOTAL_ENTITIES);
	inspect.Int32("m_nMaxPlayers",
		offsetof(CConcreteEntityList, m_nMaxPlayers), 0, MAX_TOTAL_ENTITIES);
	inspect.Raw("m_PVSBits (head)", offsetof(CConcreteEntityList, m_PVSBits), 32);

	inspect.Summarize();

	CS2ST_CALL(context, "CConcreteEntityList::m_pIdentityChunks (all chunks)", {
		int populated = 0;
		int implausible = 0;
		for (int chunk = 0; chunk < MAX_ENTITY_LISTS; ++chunk)
		{
			CEntityIdentity* head = list->m_pIdentityChunks[chunk];
			if (head == nullptr)
			{
				continue;
			}
			++populated;
			if (!LooksLikeObjectPointer(head))
			{
				++implausible;
			}
		}
		context.Detail("-> %d of %d chunks allocated, %d implausible",
			populated, MAX_ENTITY_LISTS, implausible);
		if (implausible > 0)
		{
			context.Fail("%d chunk pointer(s) are not pointers", implausible);
		}
	});

	// Four count/pointer pairs; a contradiction is a field inserted between them, which a range
	// check cannot see. A function-scope macro, not a braced initializer list: inside a CS2ST_CALL
	// body its commas split the macro arguments.
#define CS2ST_LIST_HEAD_PAIR(member)                                            	CS2ST_CALL(context, "CConcreteEntityList::" #member " count vs head", {      		const int count = list->member.m_nCount;                                		const void* head = list->member.m_pHead;                                		const void* tail = list->member.m_pTail;                                		context.Detail("@0x%zx -> %d entr%s, head %p, tail %p",                 			static_cast<std::size_t>(offsetof(CConcreteEntityList, member)),    			count, count == 1 ? "y" : "ies", head, tail);                       		if ((count > 0) != (head != nullptr))                                   		{                                                                       			context.Fail("the count and the head contradict each other");       		}                                                                       		else if ((head != nullptr) != (tail != nullptr))                        		{                                                                       			context.Fail("the list has one end and not the other");             		}                                                                       	})

	CS2ST_LIST_HEAD_PAIR(m_usedList);
	CS2ST_LIST_HEAD_PAIR(m_dormantList);
	CS2ST_LIST_HEAD_PAIR(m_freeNetworkableList);
	CS2ST_LIST_HEAD_PAIR(m_freeNonNetworkableList);
#undef CS2ST_LIST_HEAD_PAIR
}

void GameEntitySystemSuite::InspectEventQueueLayout(TestContext& context)
{
	context.Note("[CEventQueue] struct layout");

	const CEventQueue* queue = &entity_system_->m_EventQueue;
	StructInspector inspect(context, "CEventQueue", queue, sizeof(CEventQueue));

	inspect.Raw("m_Mutex", offsetof(CEventQueue, m_Mutex), sizeof(CAtomicMutex));

	// m_Events is the sentinel node of the pending-event list, not an event: payload fields are
	// reported, not judged. What is tested is that the fields sit where the SDK puts them; the
	// Pulse argument pack and param map (144 + ~80 opaque bytes) are reported as Raw so an
	// inserted field ahead of them moves a number.
	const std::size_t events = offsetof(CEventQueue, m_Events);

	inspect.Raw("m_Events.m_WorldGroupId (sentinel: unset)",
		events + offsetof(EntityIOQueuePrioritizedEvent_t, m_WorldGroupId),
		sizeof(WorldGroupId_t));
	// -FLT_MAX is the head marker that makes the time-ordered list work (every real event sorts
	// after it); observed live, which pins m_flFireTime to this offset.
	inspect.Raw("m_Events.m_flFireTime (sentinel: -FLT_MAX)",
		events + offsetof(EntityIOQueuePrioritizedEvent_t, m_flFireTime), sizeof(GameTime_t));
	// Never written on the head node, so it holds whatever the allocator left.
	inspect.Raw("m_Events.m_targetType (sentinel: unset)",
		events + offsetof(EntityIOQueuePrioritizedEvent_t, m_targetType),
		sizeof(EntityIOTargetType_t));
	inspect.Raw("m_Events.m_pTarget (sentinel: unset)",
		events + offsetof(EntityIOQueuePrioritizedEvent_t, m_pTarget), sizeof(CUtlSymbolLarge));
	inspect.Raw("m_Events.m_pTargetInput (sentinel: unset)",
		events + offsetof(EntityIOQueuePrioritizedEvent_t, m_pTargetInput),
		sizeof(CUtlSymbolLarge));
	inspect.Raw("m_Events.m_hActivator (sentinel: unset)",
		events + offsetof(EntityIOQueuePrioritizedEvent_t, m_hActivator),
		sizeof(CEntityHandle));
	inspect.Raw("m_Events.m_hCaller (sentinel: unset)",
		events + offsetof(EntityIOQueuePrioritizedEvent_t, m_hCaller),
		sizeof(CEntityHandle));
	inspect.Raw("m_Events.m_hEntTarget (sentinel: unset)",
		events + offsetof(EntityIOQueuePrioritizedEvent_t, m_hEntTarget),
		sizeof(CEntityHandle));
	inspect.Raw("m_Events.m_variantValue (sentinel: unset)",
		events + offsetof(EntityIOQueuePrioritizedEvent_t, m_variantValue),
		sizeof(CVariant));
	inspect.Raw("m_Events.m_PulseArguments (sentinel: uninitialized)",
		events + offsetof(EntityIOQueuePrioritizedEvent_t, m_PulseArguments),
		sizeof(CPulseArgumentPack));
	inspect.Raw("m_Events.m_paramMap (sentinel: uninitialized)",
		events + offsetof(EntityIOQueuePrioritizedEvent_t, m_paramMap),
		sizeof(CPulseInputParamMap));

	// The links are real (the engine splices events into them). m_pNext is judged; m_pPrev is
	// not, since nothing has written it on an empty head sentinel; the neighbouring fields
	// (marker, pointer) license that because misalignment does not repair itself.
	inspect.Pointer("m_Events.m_pNext",
		events + offsetof(EntityIOQueuePrioritizedEvent_t, m_pNext));
	inspect.Pointer("m_Events.m_pPrev",
		events + offsetof(EntityIOQueuePrioritizedEvent_t, m_pPrev), kMayBeUninitialized);

	inspect.Summarize();
}

void GameEntitySystemSuite::InspectEntityIdentityLayout(TestContext& context)
{
	context.Note("[CEntityIdentity] struct layout - the one every CS2 plugin reads");

	if (probe_identity_ == nullptr)
	{
		context.SkipCall("CEntityIdentity", "no live entity was found to inspect");
		return;
	}

	StructInspector inspect(context, "CEntityIdentity", probe_identity_,
		sizeof(CEntityIdentity));

	inspect.Pointer("m_pInstance", offsetof(CEntityIdentity, m_pInstance));
	inspect.Pointer("m_pClass", offsetof(CEntityIdentity, m_pClass));
	inspect.UInt32("m_EHandle", offsetof(CEntityIdentity, m_EHandle));
	inspect.Int32("m_nameStringTableIndex",
		offsetof(CEntityIdentity, m_nameStringTableIndex));

	// Both are CUtlSymbolLarge, which is a bare const char* into the pool.
	inspect.String("m_name", offsetof(CEntityIdentity, m_name));
	inspect.String("m_designerName", offsetof(CEntityIdentity, m_designerName));

	// Private: offsets derived from the public fields that bracket them. m_hPublicScope is the 8
	// bytes before m_flags; m_hSpawnGroup the 4 before m_worldGroupId; m_pAttributes the 8 before
	// m_pPrev.
	inspect.Raw("m_hPublicScope (private)",
		offsetof(CEntityIdentity, m_flags) - sizeof(std::uint64_t),
		sizeof(std::uint64_t));
	inspect.UInt32("m_flags", offsetof(CEntityIdentity, m_flags));
	inspect.UInt32("m_hSpawnGroup (private)",
		offsetof(CEntityIdentity, m_worldGroupId) - sizeof(SpawnGroupHandle_t));
	inspect.UInt32("m_worldGroupId", offsetof(CEntityIdentity, m_worldGroupId));
	inspect.UInt32("m_fDataObjectTypes", offsetof(CEntityIdentity, m_fDataObjectTypes));
	inspect.Int32("m_PathIndex", offsetof(CEntityIdentity, m_PathIndex));
	inspect.Pointer("m_pAttributes (private)",
		offsetof(CEntityIdentity, m_pPrev) - sizeof(void*));

	inspect.Pointer("m_pPrev", offsetof(CEntityIdentity, m_pPrev));
	inspect.Pointer("m_pNext", offsetof(CEntityIdentity, m_pNext));
	inspect.Pointer("m_pPrevByClass", offsetof(CEntityIdentity, m_pPrevByClass));
	inspect.Pointer("m_pNextByClass", offsetof(CEntityIdentity, m_pNextByClass));

	inspect.Summarize();
	inspect.HexDump();

	CS2ST_CALL(context, "CEntityIdentity::m_flags (declared bits)", {
		const std::uint32_t flags = static_cast<std::uint32_t>(probe_identity_->m_flags);
		const std::uint32_t unknown = flags & ~kKnownEntityFlags;
		context.Detail("-> 0x%08x, unknown bits 0x%08x", flags, unknown);
		if (unknown != 0)
		{
			// Suspect: EntityFlags_t names sixteen bits and nothing says Valve stopped there, so an
			// extra bit is as likely a new flag as a misread.
			context.Suspect("bits outside EntityFlags_t are set");
		}
	});

	CS2ST_CALL(context, "CEntityIdentity::GetSpawnGroup vs the private field", {
		// GetSpawnGroup is the only public route to m_hSpawnGroup, whose offset is derived from its
		// neighbours: this confirms the derivation.
		const SpawnGroupHandle_t from_call = probe_identity_->GetSpawnGroup();
		SpawnGroupHandle_t from_layout = 0;
		std::memcpy(&from_layout,
			reinterpret_cast<const unsigned char*>(probe_identity_)
				+ offsetof(CEntityIdentity, m_worldGroupId) - sizeof(SpawnGroupHandle_t),
			sizeof(from_layout));
		context.Detail("call %u vs field %u", from_call, from_layout);
		if (from_call != from_layout)
		{
			context.Fail("the getter and the offset derived from its neighbours disagree");
		}
	});
}

void GameEntitySystemSuite::InspectEntityInstanceLayout(TestContext& context)
{
	context.Note("[CEntityInstance] struct layout");

	if (probe_instance_ == nullptr)
	{
		context.SkipCall("CEntityInstance", "no live entity was found to inspect");
		return;
	}

	StructInspector inspect(context, "CEntityInstance", probe_instance_,
		sizeof(CEntityInstance));

	inspect.String("m_iszPrivateVScripts", offsetof(CEntityInstance, m_iszPrivateVScripts));
	inspect.Pointer("m_pEntity", offsetof(CEntityInstance, m_pEntity));
	// Private; the eight bytes between m_pEntity and m_pKeyValues.
	inspect.Pointer("m_hPrivateScope (private)",
		offsetof(CEntityInstance, m_pKeyValues) - sizeof(void*));
	inspect.Pointer("m_pKeyValues", offsetof(CEntityInstance, m_pKeyValues));
	inspect.Pointer("m_CScriptComponent", offsetof(CEntityInstance, m_CScriptComponent));

	inspect.Summarize();
	inspect.HexDump();
}

void GameEntitySystemSuite::InspectEntityClassLayout(TestContext& context)
{
	context.Note("[CEntityClass] struct layout");

	if (probe_class_ == nullptr)
	{
		context.SkipCall("CEntityClass", "no live entity was found to take a class from");
		return;
	}

	StructInspector inspect(context, "CEntityClass", probe_class_, sizeof(CEntityClass));

	inspect.Pointer("m_pScriptDesc", offsetof(CEntityClass, m_pScriptDesc));
	inspect.Pointer("m_NetworkSerializerInfo",
		offsetof(CEntityClass, m_NetworkSerializerInfo));
	inspect.Pointer("m_pInputs", offsetof(CEntityClass, m_pInputs));
	inspect.Pointer("m_pOutputs", offsetof(CEntityClass, m_pOutputs));
	// Input and output counts index the arrays above; negative is impossible.
	inspect.Int32("m_nInputCount", offsetof(CEntityClass, m_nInputCount), 0, INT32_MAX);
	inspect.Int32("m_nOutputCount", offsetof(CEntityClass, m_nOutputCount), 0, INT32_MAX);
	inspect.Pointer("m_pSharedPulseSignature",
		offsetof(CEntityClass, m_pSharedPulseSignature));
	inspect.Pointer("m_pfnRegisterPulseBindings",
		offsetof(CEntityClass, m_pfnRegisterPulseBindings));
	inspect.Pointer("m_NameToThinkFunc", offsetof(CEntityClass, m_NameToThinkFunc));
	inspect.Pointer("m_ThinkFuncToName", offsetof(CEntityClass, m_ThinkFuncToName));
	inspect.Pointer("m_pfnEnumerateComponents",
		offsetof(CEntityClass, m_pfnEnumerateComponents));
	inspect.Pointer("m_pComponentOverrides", offsetof(CEntityClass, m_pComponentOverrides));
	inspect.Pointer("m_pClassInfo", offsetof(CEntityClass, m_pClassInfo));
	inspect.Pointer("m_pBaseClassInfo", offsetof(CEntityClass, m_pBaseClassInfo));
	inspect.String("m_designerName", offsetof(CEntityClass, m_designerName));
	inspect.UInt32("m_flags", offsetof(CEntityClass, m_flags));
	inspect.Int32("m_SpawnOrder", offsetof(CEntityClass, m_SpawnOrder));
	inspect.UInt32("m_nAllHelpersFlags", offsetof(CEntityClass, m_nAllHelpersFlags));
	inspect.Raw("m_ComponentOffsets", offsetof(CEntityClass, m_ComponentOffsets), 24);
	inspect.Raw("m_AllHelpers", offsetof(CEntityClass, m_AllHelpers), 24);
	inspect.Raw("m_componentUnserializerClassInfo",
		offsetof(CEntityClass, m_componentUnserializerClassInfo),
		sizeof(ComponentUnserializerClassInfo_t));
	inspect.Raw("m_flattenedSerializer",
		offsetof(CEntityClass, m_flattenedSerializer), 16);
	inspect.Raw("m_classOutputInfos", offsetof(CEntityClass, m_classOutputInfos), 24);
	inspect.UInt32("m_requiredEHandle", offsetof(CEntityClass, m_requiredEHandle));
	inspect.Pointer("m_pNext", offsetof(CEntityClass, m_pNext));
	inspect.Pointer("m_pFirstEntity", offsetof(CEntityClass, m_pFirstEntity));
	inspect.Pointer("m_pServerClass", offsetof(CEntityClass, m_pServerClass));
	inspect.Int32("m_nClassIndex", offsetof(CEntityClass, m_nClassIndex), 0, INT32_MAX);

	inspect.Summarize();
	inspect.HexDump();

	CS2ST_CALL(context, "CEntityClass::m_nInputCount vs m_pInputs", {
		// A count and the array it counts. This catches a field inserted
		// between the two, which neither one alone can see.
		const int inputs = probe_class_->m_nInputCount;
		const int outputs = probe_class_->m_nOutputCount;
		context.Detail("%d input(s) at %p, %d output(s) at %p",
			inputs, static_cast<void*>(probe_class_->m_pInputs),
			outputs, static_cast<void*>(probe_class_->m_pOutputs));
		if ((inputs > 0) != (probe_class_->m_pInputs != nullptr))
		{
			context.Fail("the input count and the input array contradict each other");
		}
		if ((outputs > 0) != (probe_class_->m_pOutputs != nullptr))
		{
			context.Fail("the output count and the output array contradict each other");
		}
	});

	CS2ST_CALL(context, "CEntityClass::m_pFirstEntity", {
		// The head of the by-class chain the class iterator walks. If the class
		// has any entity at all, this one's class pointer has to point back.
		CEntityIdentity* first = probe_class_->m_pFirstEntity;
		context.Detail("-> %p", static_cast<void*>(first));
		if (first == nullptr)
		{
			return;
		}
		if (!LooksLikeObjectPointer(first))
		{
			context.Fail("the by-class chain head is not a pointer");
			return;
		}
		if (first->m_pClass != probe_class_)
		{
			context.Fail("the first entity of this class belongs to a different class");
		}
	});
}

void GameEntitySystemSuite::InspectEntityClassInfoLayout(TestContext& context)
{
	context.Note("[CEntityClassInfo] struct layout");

	CEntityClassInfo* info = (probe_class_ != nullptr) ? probe_class_->m_pClassInfo : nullptr;
	if (!LooksLikeObjectPointer(info))
	{
		context.SkipCall("CEntityClassInfo", "the probe class exposed no class info");
		return;
	}

	// Two strings, a flags word, four pointers: the densest run of type-checkable fields in the suite.
	StructInspector inspect(context, "CEntityClassInfo", info, sizeof(CEntityClassInfo));

	inspect.String("m_pszClassname", offsetof(CEntityClassInfo, m_pszClassname));
	inspect.String("m_pszCPPClassname", offsetof(CEntityClassInfo, m_pszCPPClassname));
	inspect.UInt32("m_nFlags", offsetof(CEntityClassInfo, m_nFlags));
	inspect.Pointer("m_pClass", offsetof(CEntityClassInfo, m_pClass));
	inspect.Pointer("m_pBaseClassInfo", offsetof(CEntityClassInfo, m_pBaseClassInfo));
	inspect.Pointer("m_pSchemaBinding", offsetof(CEntityClassInfo, m_pSchemaBinding));
	inspect.Pointer("m_pDataDescMap", offsetof(CEntityClassInfo, m_pDataDescMap));

	inspect.Summarize();
	inspect.HexDump();

	CS2ST_CALL(context, "CEntityClassInfo::m_pClass (round trip)", {
		// class -> class info -> class has to come back to where it started.
		context.Detail("class %p -> info %p -> class %p",
			static_cast<void*>(probe_class_), static_cast<void*>(info),
			static_cast<void*>(info->m_pClass));
		if (info->m_pClass != probe_class_)
		{
			context.Fail("the class info does not point back at the class that owns it");
		}
	});
}

void GameEntitySystemSuite::InspectEntityIOOutputLayout(TestContext& context)
{
	context.Note("[CEntityIOOutput] struct layout on a live entity");
	if (!identity_layout_verified_)
	{
		context.SkipCall("CEntityIOOutput", "live entity identity lookups could not be verified");
		return;
	}

	const CEntityIOOutput* output = nullptr;
	const char* output_name = nullptr;
	std::size_t output_offset = 0;
	const CallOutcome sample = CS2ST_CALL(context, "CEntityIOOutput (find live output)", {
		const CEntityIdentity* identity = entity_system_->m_EntityList.m_pFirstActiveEntity;
		int scanned = 0;
		int bindings = 0;
		for (; scanned < kMaxEntitiesScanned && LooksLikeObjectPointer(identity);
		     ++scanned, identity = identity->m_pNext)
		{
			const CEntityInstance* instance = identity->m_pInstance;
			const CEntityClass* entity_class = identity->m_pClass;
			if (!LooksLikeObjectPointer(instance) || instance->m_pEntity != identity
				|| !LooksLikeObjectPointer(entity_class) || !LooksLikeObjectPointer(entity_class->m_pClassInfo))
			{
				continue;
			}
			const CSchemaClassInfo* binding = entity_class->GetSchemaBinding();
			if (!LooksLikeObjectPointer(binding))
			{
				continue;
			}
			++bindings;
			const SchemaClassFieldData_t* field = FindInlineOutput(binding, output_offset);
			if (field == nullptr)
			{
				continue;
			}
			char classname[64];
			char name[64];
			context.Detail("%.63s.%.63s at +0x%zx", SafeStringArg(identity->GetClassname(), classname),
				SafeStringArg(field->m_pName, name), output_offset);
			output = reinterpret_cast<const CEntityIOOutput*>(
				reinterpret_cast<const unsigned char*>(instance) + output_offset);
			output_name = field->m_pName;
			return;
		}
		context.SkipCall("CEntityIOOutput (find live output)",
			"no inline CEntityIOOutput field in %d scanned live entities (%d with schema bindings)",
			scanned, bindings);
	});
	if (sample != CallOutcome::kOk)
	{
		return;
	}

	StructInspector inspect(context, "CEntityIOOutput", output, sizeof(CEntityIOOutput));
	inspect.Pointer("__vftable", 0);
	inspect.Pointer("m_pConnections", offsetof(CEntityIOOutput, m_pConnections));
	inspect.Pointer("m_pDesc", offsetof(CEntityIOOutput, m_pDesc));
	inspect.Summarize();

	CS2ST_CALL(context, "CEntityIOOutput vtable vs the server module", {
		const void* vtable = SlotAt(output, 0);
		const char* module = ModuleOwning(context, vtable);
		context.Detail("-> %p in %s", vtable, module != nullptr ? module : "<unknown>");
		if (!LooksLikeObjectPointer(vtable))
		{
			context.Fail("an inline output must have a plausible vtable pointer");
		}
		else if (module == nullptr || std::strcmp(module, "server") != 0)
		{
			context.Suspect("the output vtable is outside the server module");
		}
	});

	CS2ST_CALL(context, "CEntityIOOutput::m_pDesc vs the schema field", {
		const EntOutput_t* desc = output->m_pDesc;
		if (desc == nullptr)
		{
			context.SkipCall("CEntityIOOutput::m_pDesc vs the schema field", "the output has no descriptor");
			return;
		}
		if (!LooksLikeObjectPointer(desc))
		{
			context.Fail("the descriptor is not a plausible pointer");
			return;
		}
		char name_buffer[64];
		char field_buffer[64];
		const char* name = SafeStringArg(desc->m_pName, name_buffer);
		const char* field_name = SafeStringArg(output_name, field_buffer);
		context.Detail("descriptor %.63s at +0x%x, schema field %.63s at +0x%zx",
			name, static_cast<unsigned>(desc->m_nOutputOffset), field_name, output_offset);
		if (desc->m_pfnGetOutputOwner == nullptr && desc->m_nOutputOffset != output_offset)
		{
			context.Fail("the descriptor offset differs from the schema field offset");
		}
		const char* expected_name = std::strncmp(field_name, "m_", 2) == 0 ? field_name + 2 : field_name;
		if (std::strcmp(name, expected_name) != 0)
		{
			context.Suspect("the descriptor name differs from the schema field name");
		}
	});

	CS2ST_CALL(context, "CEntityIOOutput::m_pConnections (walk)", {
		constexpr int kMaxConnections = 256;
		const EntityIOConnection_t* connection = output->m_pConnections;
		int count = 0;
		while (connection != nullptr && count < kMaxConnections)
		{
			if (!LooksLikeObjectPointer(connection))
			{
				context.Fail("connection %d is neither null nor a plausible pointer", count);
				return;
			}
			++count;
			connection = connection->m_pNext;
		}
		context.Detail("-> %d connection(s)", count);
		if (connection != nullptr)
		{
			context.Suspect("the connection list did not end within %d entries", kMaxConnections);
		}
	});
}

void GameEntitySystemSuite::NoteSideEffectingCalls(TestContext& context)
{
	context.Note("[CEntitySystem / CGameEntitySystem] not called - would change the game");

	context.SkipCall("CEntitySystem::~CEntitySystem", "would destroy the entity system");
	context.SkipCall("CEntitySystem::ClearEntityDatabase", "deletes every entity on the server");
	context.SkipCall("CEntitySystem::OnEntityParentChanged", "reparents a live entity");
	context.SkipCall("CEntitySystem::OnAddEntity", "registers an entity that was never created");
	context.SkipCall("CEntitySystem::OnRemoveEntity", "unregisters a live entity");
	context.SkipCall("CEntitySystem::SortEntities", "reorders the spawn list mid-frame");
	context.SkipCall("CEntitySystem::Spawn", "spawns entities from a caller-built array");
	context.SkipCall("CEntitySystem::Activate", "activates entities out of the engine's order");
	context.SkipCall("CEntitySystem::PostDataUpdate", "drives the network update path");
	context.SkipCall("CEntitySystem::OnSetDormant", "changes entity dormancy and PVS membership");
	context.SkipCall("CEntitySystem::UpdateOnRemove", "begins deleting entities");

	// AllocPooledString and AddEntityKeyValuesAllocatorRef are called from
	// ExerciseNameLookups; ReleaseEntityKeyValuesAllocatorRef is skipped there.

	context.SkipCall("CGameEntitySystem::~CGameEntitySystem", "would destroy the entity system");
	context.SkipCall("CGameEntitySystem::AddListenerEntity",
		"writes into the game's own listener vector, and nothing here would take the "
		"entry back out before the entity system is replaced on a level change");
	context.SkipCall("CGameEntitySystem::RemoveListenerEntity",
		"the inverse of the above");
}

} // namespace cs2st
