#include "suites/GameEventSuite.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include <appframework/iappsystem.h>
#include <const.h>
#include <engine2/igameeventsystem.h>
#include <igameevents.h>
#include <networksystem/inetworkmessages.h>

#include "core/Log.h"
#include "hook/HookArg.h"
#include "testkit/NetworkMessageLookup.h"
#include "testkit/StructInspector.h"

namespace cs2st
{
namespace
{

// Every version string IGameEventManager2 has answered to, asked of every loaded module. s2sdk's cs2 branch has no
// constant for it; provenance says where each one comes from.
struct ManagerVersionProbe
{
	const char* version;
	const char* provenance;
};

const ManagerVersionProbe kManagerVersions[] = {
	{"GAMEEVENTSMANAGER002", "INTERFACEVERSION_GAMEEVENTSMANAGER2 on the Source 1 SDK"},
	{"GAMEEVENTSMANAGER001", "the revision before it"},
	{"GameEventsManager002",  "the same name in Source 2 casing"},
	{"GameEventManagerServerV001",
	                          "the shape CS2 uses for its sibling, GameEventSystemServerV001"},
};

// One row per IGameEventManager2 method; `reason` is why it is not called even with an instance in hand (null: called).
// Both branches walk this table so no method falls out of the log.
struct MethodAccount
{
	const char* method;
	const char* reason;
};

const MethodAccount kManagerMethods[] = {
	{"IGameEventManager2::~IGameEventManager2",
	 "would destroy the engine's event manager"},
	{"IGameEventManager2::LoadEventsFromFile",
	 "parses a .res file straight into the live event registry; the return value "
	 "is the only readable part and it costs the write"},
	{"IGameEventManager2::Reset",
	 "drops every event descriptor and listener on a running server"},
	{"IGameEventManager2::AddListener",
	 "would register a listener into the engine's own list"},
	{"IGameEventManager2::FindListener",
	 "takes the listener to look for; this suite never registers one, and a "
	 "made-up pointer would only prove the engine did not find it"},
	{"IGameEventManager2::RemoveListener",
	 "the inverse of AddListener; nothing registered to remove"},
	{"IGameEventManager2::CreateEvent",
	 "allocates an engine-owned IGameEvent that FreeEvent has to hand back; a "
	 "diagnostic sweep is the wrong place to take on that pairing"},
	{"IGameEventManager2::FireEvent",
	 "fires a real event at every connected client"},
	{"IGameEventManager2::FireEventClientSide",
	 "client-side path; a dedicated server has no client to fire it at"},
	{"IGameEventManager2::DuplicateEvent",
	 "needs an IGameEvent, and produces one more that must be freed"},
	{"IGameEventManager2::FreeEvent",
	 "the other half of CreateEvent/DuplicateEvent; nothing allocated to free"},
	{"IGameEventManager2::SerializeEvent",
	 "needs a CNetMessagePB<CMsgSource1LegacyGameEvent> to write into, and the "
	 "netmessages protobufs are not among CS2SDKTEST_PROTO_FILES"},
	{"IGameEventManager2::UnserializeEvent",
	 "same protobuf, plus it allocates an event that must be freed"},
	{"IGameEventManager2::LookupEventId", nullptr},
	{"IGameEventManager2::PrintEventToString",
	 "needs an IGameEvent to print"},
	{"IGameEventManager2::HasEventDescriptor", nullptr},
};

// IGameEvent's surface, one row per method: only reachable via IGameEventManager2::CreateEvent, and this build has no
// manager. Overloads carry their distinguishing parameter because they are separate vtable slots.
const char* const kGameEventMethods[] = {
	"IGameEvent::~IGameEvent",
	"IGameEvent::GetName",
	"IGameEvent::GetID",
	"IGameEvent::IsReliable",
	"IGameEvent::IsLocal",
	"IGameEvent::IsEmpty",
	"IGameEvent::GetBool",
	"IGameEvent::GetInt",
	"IGameEvent::GetUint64",
	"IGameEvent::GetFloat",
	"IGameEvent::GetString",
	"IGameEvent::GetPtr",
	"IGameEvent::GetEHandle",
	"IGameEvent::GetEntity",
	"IGameEvent::GetEntityIndex",
	"IGameEvent::GetPlayerSlot",
	"IGameEvent::GetPlayerController",
	"IGameEvent::GetPlayerPawn",
	"IGameEvent::GetPawnEHandle",
	"IGameEvent::GetPawnEntityIndex",
	"IGameEvent::SetBool",
	"IGameEvent::SetInt",
	"IGameEvent::SetUint64",
	"IGameEvent::SetFloat",
	"IGameEvent::SetString",
	"IGameEvent::SetPtr",
	"IGameEvent::SetEntity [CEntityInstance*]",
	"IGameEvent::SetEntity [CEntityIndex]",
	"IGameEvent::SetPlayer [CEntityInstance*]",
	"IGameEvent::SetPlayer [CPlayerSlot]",
	"IGameEvent::SetPlayerRaw",
	"IGameEvent::HasKey",
	"IGameEvent::CreateVMTable",
	"IGameEvent::GetDataKeys",
};

// IGameEventListener2 is two slots and needs the manager to be registered.
const char* const kGameEventListenerMethods[] = {
	"IGameEventListener2::~IGameEventListener2",
	"IGameEventListener2::FireGameEvent",
};

struct EventMessageProbe
{
	const char* name;
	const char* what;

	bool primary;

	// The id libserver registers it under (CS2 b26087496), or -1 when not known.
	int id;
};

const EventMessageProbe kEventMessages[] = {
	{"CMsgSource1LegacyGameEvent",
	 "the wrapper every IGameEventManager2::FireEvent ends up inside", true, 207},
	{"CMsgSource1LegacyGameEventList",
	 "the event descriptor table the server ships to clients", false, 205},
	{"CMsgSource1LegacyListenEvents",
	 "the per-client subscription bitfield", false, -1},
};

// Shared prefix of the three above, a genuine prefix rather than a substring: "partial" is undefined in the SDK.
constexpr const char* kEventMessagePartial = "CMsgSource1Legacy";

// A message name nothing registers, so null is the only right answer.
constexpr const char* kNoSuchMessage = "CMsgCs2SdkTestNoSuchMessage";

constexpr const char* kProbeEventName = "player_death";

const char* TierName(AppSystemTier_t tier)
{
	switch (tier)
	{
		case APP_SYSTEM_TIER0:      return "TIER0";
		case APP_SYSTEM_TIER1:      return "TIER1";
		case APP_SYSTEM_TIER2:      return "TIER2";
		case APP_SYSTEM_TIER3:      return "TIER3";
		case APP_SYSTEM_TIER4:      return "TIER4";
		case APP_SYSTEM_TIER_OTHER: return "TIER_OTHER";
		default:                    return "<out of range>";
	}
}

// NetChannelBufType_t is an int8 enum with four values and the last argument of PostEventAbstract, so it is the first
// to turn to nonsense if an argument is inserted ahead of it.
const char* BufTypeName(NetChannelBufType_t type)
{
	switch (type)
	{
		case BUF_DEFAULT:    return "DEFAULT";
		case BUF_UNRELIABLE: return "UNRELIABLE";
		case BUF_RELIABLE:   return "RELIABLE";
		case BUF_VOICE:      return "VOICE";
		default:             return "NOT-A-BUF-TYPE";
	}
}

// The SDK documents nClientCount == -1 with a null pointer as "everyone", otherwise a real count against a uint64
// bitmask; anything else is a shifted argument list. Nothing unvetted is dereferenced.
void DescribeRecipients(int client_count, const uint64* clients, char* out, std::size_t size)
{
	if (client_count == -1 && clients == nullptr)
	{
		std::snprintf(out, size, "to=all");
		return;
	}
	if (client_count < -1 || client_count > ABSOLUTE_PLAYER_LIMIT)
	{
		std::snprintf(out, size, "to=%d IMPLAUSIBLE-COUNT", client_count);
		return;
	}
	if (!LooksLikeObjectPointer(clients))
	{
		std::snprintf(out, size, "to=%d mask=<bad ptr %p>", client_count,
			static_cast<const void*>(clients));
		return;
	}
	std::snprintf(out, size, "to=%d mask=0x%016llx", client_count,
		static_cast<unsigned long long>(clients[0]));
}

// GetMargin() is an inline load of a float member, not a virtual call. Not judged: CNetMessage's constructor is deleted
// and the SDK calls the declaration a stub, so an unset margin holds whatever was there.
void DescribeNetMessage(const CNetMessage* data, char* out, std::size_t size)
{
	if (data == nullptr)
	{
		std::snprintf(out, size, "data=(null)");
		return;
	}
	if (!LooksLikeObjectPointer(data))
	{
		std::snprintf(out, size, "data=<bad ptr %p>", static_cast<const void*>(data));
		return;
	}
	std::snprintf(out, size, "data=%p margin=%.3f", static_cast<const void*>(data),
		static_cast<double>(data->GetMargin()));
}

} // namespace

bool GameEventSuite::Acquire(TestContext& context)
{
	event_system_ = static_cast<IGameEventSystem*>(
		context.QueryInterface("engine2", GAMEEVENTSYSTEM_INTERFACE_VERSION));

	if (event_system_ == nullptr)
	{
		// Worth distinguishing "engine2 is not loaded" from "engine2 is loaded
		// but no longer answers this version": the second one is the finding.
		const Module& engine_module = context.GetModule("engine2");
		if (!engine_module.IsValid())
		{
			context.UnavailableCall("IGameEventSystem", "engine2 is not loaded");
		}
		else
		{
			context.UnavailableCall("IGameEventSystem",
				"engine2 is loaded but does not answer '%s'",
				GAMEEVENTSYSTEM_INTERFACE_VERSION);
		}
	}
	else
	{
		context.Note("IGameEventSystem at %p (%s @ engine2)",
			static_cast<void*>(event_system_), GAMEEVENTSYSTEM_INTERFACE_VERSION);
	}

	// Silent: ReportManagerProbe prints a row per candidate under the fault guard, so Acquire makes no engine call that
	// needs one.
	manager_ = nullptr;
	manager_version_ = nullptr;
	manager_module_.clear();

	for (const ManagerVersionProbe& probe : kManagerVersions)
	{
		std::string found_in;
		void* iface = context.QueryInterfaceAnywhere(probe.version, &found_in);
		if (iface != nullptr)
		{
			manager_ = static_cast<IGameEventManager2*>(iface);
			manager_version_ = probe.version;
			manager_module_ = found_in;
			break;
		}
	}

	// Either half is enough to run: a suite that vanishes from the log reads like one nobody wrote.
	return event_system_ != nullptr || manager_ != nullptr;
}

void GameEventSuite::ExerciseCalls(TestContext& context)
{
	legacy_event_message_ = nullptr;

	if (event_system_ != nullptr)
	{
		ExerciseAppSystem(context);
		ExerciseEventSystem(context);
	}
	else
	{
		context.Note("[IGameEventSystem] not acquired; its calls are skipped");
	}

	ResolveEventMessages(context);
	InspectNetMessageInfo(context);

	ReportManagerProbe(context);
	ExerciseGameEventManager(context);
	AccountForGameEvent(context);
}

void GameEventSuite::ExerciseAppSystem(TestContext& context)
{
	context.Note("[IAppSystem] base slots - if these are wrong, nothing below means anything");

	CS2ST_CALL(context, "IAppSystem::GetTier", {
		const AppSystemTier_t tier = event_system_->GetTier();
		// Compared as int: the enum's underlying type may be unsigned, which
		// would make a "< 0" check on the enum itself vacuously false.
		const int tier_value = static_cast<int>(tier);
		context.Detail("-> %s (%d)", TierName(tier), tier_value);
		if (tier_value < 0 || tier_value > static_cast<int>(APP_SYSTEM_TIER_OTHER))
		{
			context.Fail("tier %d is outside the enum; slot 7 is probably not GetTier",
				tier_value);
		}
	});

	CS2ST_CALL(context, "IAppSystem::IsSingleton", {
		const bool singleton = event_system_->IsSingleton();
		context.Detail("-> %s", singleton ? "true" : "false");
		if (!singleton)
		{
			context.Fail("the event system is a singleton; false here suggests a slot shift");
		}
	});

	CS2ST_CALL(context, "IAppSystem::GetBuildType", {
		const BuildType_t build = event_system_->GetBuildType();
		context.Detail("-> %d", static_cast<int>(build));
		if (build != kBuildTypeRelease)
		{
			context.Fail("expected kBuildTypeRelease (%d)", static_cast<int>(kBuildTypeRelease));
		}
	});

	CS2ST_CALL(context, "IAppSystem::GetDependencies", {
		const AppSystemInfo_t* deps = event_system_->GetDependencies();
		if (deps == nullptr)
		{
			context.Detail("-> none");
			return;
		}

		// Capped: walking a garbage pointer until it happens to hit a null is
		// how a probe turns into a hang instead of a crash.
		int count = 0;
		while (count < 64 && deps[count].m_pModuleName != nullptr)
		{
			++count;
		}
		context.Detail("-> %p, %d entr%s%s", static_cast<const void*>(deps),
			count, count == 1 ? "y" : "ies", count == 64 ? " (capped)" : "");
	});

	CS2ST_CALL(context, "IAppSystem::QueryInterface", {
		void* self = event_system_->QueryInterface(GAMEEVENTSYSTEM_INTERFACE_VERSION);
		context.Detail("-> %p%s", self,
			(self == static_cast<void*>(event_system_)) ? " (itself)" : "");
	});

	context.SkipCall("IAppSystem::Connect", "would re-run engine startup");
	context.SkipCall("IAppSystem::Init", "would re-run engine startup");
	context.SkipCall("IAppSystem::Reconnect", "would rebind engine interfaces");
	context.SkipCall("IAppSystem::PreShutdown", "would begin engine shutdown");
	context.SkipCall("IAppSystem::Shutdown", "would shut the engine down");
	context.SkipCall("IAppSystem::Disconnect", "would tear down engine interfaces");
}

// Of the ten methods, nine send an event or edit the engine's registry; only the read-only one is called.

void GameEventSuite::ExerciseEventSystem(TestContext& context)
{
	context.Note("[IGameEventSystem] one read-only method out of ten; the rest are listed, not called");

	CS2ST_CALL(context, "IGameEventSystem::GetEventSource", {
		const CEntityIndex source = event_system_->GetEventSource();
		const int index = source.Get();

		// Reported, not judged: CEntityIndex wraps a plain int with no promised range. A sane answer is -1 outside a
		// dispatch, otherwise an entity index below MAX_EDICTS.
		const bool shaped_like_an_index = (index == -1) || (index >= 0 && index < MAX_EDICTS);
		context.Detail("-> %d%s", index,
			shaped_like_an_index ? "" : "  (outside [-1, MAX_EDICTS); not an entity index)");
	});

	context.SkipCall("IGameEventSystem::RegisterGameEvent",
		"adds a message to the engine's event registry");
	context.SkipCall("IGameEventSystem::RegisterGameEventHandlerAbstract",
		"binds a delegate into engine-owned state, and CUtlSlot has no class "
		"body in the SDK to build one against");
	context.SkipCall("IGameEventSystem::UnregisterGameEventHandlerAbstract",
		"the inverse of the above; nothing of ours registered to remove");
	context.SkipCall("IGameEventSystem::PostEventAbstract_Local",
		"injects an event nobody raised");
	context.SkipCall("IGameEventSystem::PostEventAbstract [clients]",
		"broadcasts an event to connected clients");
	context.SkipCall("IGameEventSystem::PostEventAbstract [filter]",
		"same, through a recipient filter");
	context.SkipCall("IGameEventSystem::PostEntityEventAbstract",
		"despite the name it posts to every client");
	context.SkipCall("IGameEventSystem::ProcessQueuedEvents",
		"drains the engine's event queue outside its own frame");
	context.SkipCall("IGameEventSystem::PurgeQueuedEvents",
		"throws away events the engine has not delivered yet");
}

// Every IGameEventSystem argument is a NetMessageInfo_t*, and INetworkMessages is the only read-only way to get one by name.

void GameEventSuite::ResolveEventMessages(TestContext& context)
{
	context.Note("[INetworkMessages] used as a tool, not a subject - it is what turns "
	             "a message pointer into a name, and a name into a descriptor");

	INetworkMessages* messages = static_cast<INetworkMessages*>(
		context.QueryInterface("networksystem", NETWORKMESSAGES_INTERFACE_VERSION));

	if (messages == nullptr)
	{
		context.UnavailableCall("INetworkMessages::FindNetworkMessage",
			"networksystem does not answer '%s'; the descriptor pass below has "
			"nothing to start from", NETWORKMESSAGES_INTERFACE_VERSION);
		return;
	}

	for (const EventMessageProbe& probe : kEventMessages)
	{
		const std::string target =
			std::string("INetworkMessages::FindNetworkMessage(\"") + probe.name + "\")";

		CS2ST_CALL(context, target, {
			// The registry key is "Name [id]" on this build, so the bare name
			// can miss; the helper falls back to the id and the partial lookup.
			const char* how = "";
			NetMessageInfo_t* message =
				FindRegisteredMessage(messages, probe.name, probe.id, &how);
			context.Detail("-> %p  (%s)", static_cast<void*>(message), probe.what);
			if (message != nullptr && std::strcmp(how, "by name") != 0)
			{
				context.Detail("   found %s as \"%s\"", how, message->GetName());
			}
			if (probe.primary)
			{
				legacy_event_message_ = message;
			}
		});
	}

	CS2ST_CALL(context, "INetworkMessages::FindNetworkMessage (nonexistent name)", {
		// A matcher that only ever says yes is as broken as one that only says no.
		NetMessageInfo_t* message = messages->FindNetworkMessage(kNoSuchMessage);
		context.Detail("-> %p for \"%s\"", static_cast<void*>(message), kNoSuchMessage);
		if (message != nullptr)
		{
			context.Fail("a message name nothing registers came back non-null");
		}
	});

	CS2ST_CALL(context, "INetworkMessages::FindNetworkMessagePartial", {
		// May return any of the three Source1Legacy messages; the check is that it returns one of them.
		NetMessageInfo_t* message = messages->FindNetworkMessagePartial(kEventMessagePartial);
		context.Detail("-> %p for \"%s\"", static_cast<void*>(message), kEventMessagePartial);
		if (message == nullptr && legacy_event_message_ != nullptr)
		{
			// Suspect: "partial" is undefined in the SDK, so disagreement may be prefix-vs-substring.
			context.Suspect("the exact-name lookup found a Source1Legacy message "
			                "but the partial lookup found none");
		}
	});

	if (legacy_event_message_ == nullptr)
	{
		context.UnavailableCall("NetMessageInfo_t",
			"no Source1Legacy game event message is registered, so there is no "
			"engine-built descriptor to read");
		return;
	}

	// The registry entry is the descriptor itself; its rows live in InspectNetMessageInfo.
	context.Note("[NetMessageInfo_t] on the CMsgSource1LegacyGameEvent registry entry");

	CS2ST_CALL(context, "NetMessageInfo_t::GetName", {
		const char* name = legacy_event_message_->GetName();
		context.Detail("-> %s", name != nullptr ? name : "(null)");
		if (name == nullptr)
		{
			context.Fail("a registered message with no name cannot be looked up");
		}
	});

	context.SkipCall("NetMessageInfo_t::AllocateMessage",
		"allocates an engine-owned CNetMessage this suite would then have to free; "
		"NetworkMessagesSuite covers the allocate-and-delete pair");
}

// The descriptor the engine consults for a game event's id, group, channel and reliability; the oracles are the
// registry's group table and the buffer-type enum.

void GameEventSuite::InspectNetMessageInfo(TestContext& context)
{
	if (legacy_event_message_ == nullptr)
	{
		context.SkipCall("NetMessageInfo_t",
			"no CMsgSource1LegacyGameEvent registry entry to read it from");
		return;
	}

	NetMessageInfo_t* info = legacy_event_message_;

	context.Note("[NetMessageInfo_t] struct layout - %p, %zu bytes as the SDK declares it",
		static_cast<void*>(info), sizeof(NetMessageInfo_t));

	// offsetof() on purpose: compare the layout the SDK assumes against the memory the engine handed over.
	StructInspector inspect(context, "NetMessageInfo_t", info, sizeof(NetMessageInfo_t));

	// CUtlString is one char*, so the string check applies to the member directly.
	inspect.String ("m_szName",            offsetof(NetMessageInfo_t, m_szName));
	// A function pointer into engine code: Pointer() demands alignment, which code addresses do not promise, so it is
	// recorded as raw bytes; the allocation row in NetworkMessagesSuite calls through it.
	inspect.Raw    ("m_pfnAllocateMessage",
	                                       offsetof(NetMessageInfo_t, m_pfnAllocateMessage),
	                                       sizeof(NetMessageAllocateFn));
	inspect.String ("m_szGroup",           offsetof(NetMessageInfo_t, m_szGroup));
	// Plain integer ids: no judgement, reported as raw bytes at their declared widths.
	inspect.Raw    ("m_MessageId",         offsetof(NetMessageInfo_t, m_MessageId),
	                                       sizeof(NetworkMessageId));
	inspect.Int32  ("m_nCategories",       offsetof(NetMessageInfo_t, m_nCategories));
	inspect.Int32  ("m_nRequiredHandlerCategories",
	                                       offsetof(NetMessageInfo_t, m_nRequiredHandlerCategories));
	inspect.Raw    ("m_GroupId",           offsetof(NetMessageInfo_t, m_GroupId),
	                                       sizeof(NetworkGroupId));
	// m_nBufType:5, m_bCannotBeNetworked:1, m_bOkayToRedispatch:1 and m_bExcludeFromMessageStats:1 share one byte.
	// offsetof() cannot name a bitfield (C2618), so the byte is addressed relative to m_GroupId, the last ordinary
	// member before it; the flags are read through accessors.
	inspect.Raw    ("m_nBufType/m_bCannotBeNetworked/m_bOkayToRedispatch/m_bExcludeFromMessageStats (packed byte)",
	                                       offsetof(NetMessageInfo_t, m_GroupId) + 1,
	                                       sizeof(uint8));

	inspect.Summarize();
	inspect.HexDump();


	INetworkMessages* messages = static_cast<INetworkMessages*>(
		context.QueryInterface("networksystem", NETWORKMESSAGES_INTERFACE_VERSION));

	context.Note("[NetMessageInfo_t] accessors - the descriptor read against the group "
	             "table and the enum, where the two disagree one of them is wrong");

	if (messages == nullptr)
	{
		context.UnavailableCall("NetMessageInfo_t::GetGroupName",
			"networksystem does not answer '%s', so there is no group table to "
			"compare against", NETWORKMESSAGES_INTERFACE_VERSION);
	}
	else
	{
		CS2ST_CALL(context, "NetMessageInfo_t::GetGroupName", {
			// Descriptor's by-value group name against the group table at its own group id: two descriptions of one fact
			// with no shared code. Suspect: the SDK never says the copy comes from the table.
			const char* stored = info->GetGroupName();
			const NetworkGroupId group_id = info->GetGroupId();
			const char* from_table = messages->GetNetworkGroupName(group_id);
			context.Detail("-> \"%s\" (group id %d; the group table names that id \"%s\")",
				stored != nullptr ? stored : "(null)", static_cast<int>(group_id),
				from_table != nullptr ? from_table : "(null)");
			if (stored != nullptr && from_table != nullptr && std::strcmp(stored, from_table) != 0)
			{
				context.Suspect("the descriptor and the group table disagree on the "
				                "name of the descriptor's group");
			}
		});
	}

	CS2ST_CALL(context, "NetMessageInfo_t::GetMessageId", {
		context.Detail("-> %d", static_cast<int>(info->GetMessageId()));
	});

	CS2ST_CALL(context, "NetMessageInfo_t::GetGroupId", {
		context.Detail("-> %d", static_cast<int>(info->GetGroupId()));
	});

	CS2ST_CALL(context, "NetMessageInfo_t::GetCategoryMask", {
		const int categories = info->GetCategoryMask();
		const int required = info->m_nRequiredHandlerCategories;
		context.Detail("-> 0x%x (required-handler categories 0x%x)", categories, required);
		if ((required & ~categories) != 0)
		{
			// SDK note: associating a category with bRequireHandler ORs it into both fields, so the second is a subset.
			context.Suspect("a category requires a handler but is not in the "
			                "message's category mask");
		}
	});

	CS2ST_CALL(context, "NetMessageInfo_t::GetBufType", {
		const NetChannelBufType_t buf_type = info->GetBufType();
		context.Detail("-> %s (%d)", BufTypeName(buf_type), static_cast<int>(buf_type));
		if (buf_type < BUF_DEFAULT || buf_type > BUF_VOICE)
		{
			context.Fail("outside NetChannelBufType_t's four enumerators");
		}
	});

	CS2ST_CALL(context, "NetMessageInfo_t::CannotBeNetworked", {
		const bool cannot = info->CannotBeNetworked();
		context.Detail("-> %s", cannot ? "true" : "false");
		if (cannot)
		{
			// A game event exists to be sent to clients; never-networked means a wrong offset or a moved flag.
			context.Suspect("the game event message is marked as never sent over "
			                "the network");
		}
	});

	CS2ST_CALL(context, "NetMessageInfo_t::OkayToRedispatch", {
		context.Detail("-> %s", info->OkayToRedispatch() ? "true" : "false");
	});

	CS2ST_CALL(context, "NetMessageInfo_t::ExcludeFromMessageStats", {
		// Set when registered without a signon group; either value is legal.
		context.Detail("-> %s", info->ExcludeFromMessageStats() ? "true" : "false");
	});
}

void GameEventSuite::ReportManagerProbe(TestContext& context)
{
	context.Note("[IGameEventManager2] s2sdk's cs2 branch declares the class and no "
	             "version constant, so every name it has ever answered to is asked of "
	             "every loaded module");

	manager_ = nullptr;
	manager_version_ = nullptr;
	manager_module_.clear();

	for (const ManagerVersionProbe& probe : kManagerVersions)
	{
		const std::string target =
			std::string("CreateInterface(\"") + probe.version + "\")";

		CS2ST_CALL(context, target, {
			std::string found_in;
			void* iface = context.QueryInterfaceAnywhere(probe.version, &found_in);
			context.Detail("-> %p%s%s  [%s]", iface,
				iface != nullptr ? " from " : "",
				iface != nullptr ? found_in.c_str() : "no module answers",
				probe.provenance);
			if (iface != nullptr && manager_ == nullptr)
			{
				manager_ = static_cast<IGameEventManager2*>(iface);
				manager_version_ = probe.version;
				manager_module_ = found_in;
			}
		});
	}

	if (manager_ == nullptr)
	{
		context.Note("none answered. CS2 plugins reach this object by calling a virtual "
		             "on ISource2Server at an offset their gamedata supplies and "
		             "subtracting 8 - a moving number this project has no source for, "
		             "and blind-calling server vtable slots to find it would hit things "
		             "like PreFatalShutdown. So the manager stays out of reach on "
		             "purpose, and the row above is the durable record of that.");
	}
}

void GameEventSuite::ExerciseGameEventManager(TestContext& context)
{
	if (manager_ == nullptr)
	{
		// One row per method, so "checked, nothing to do" differs from "nobody looked".
		for (const MethodAccount& entry : kManagerMethods)
		{
			context.UnavailableCall(entry.method,
				"no IGameEventManager2 instance on this build");
		}
		return;
	}

	context.Note("an IGameEventManager2 answered '%s' from %s - that is new, and worth "
	             "writing down before anything else in this log",
		manager_version_ != nullptr ? manager_version_ : "?", manager_module_.c_str());

	int event_id = -1;

	CS2ST_CALL(context, "IGameEventManager2::LookupEventId", {
		event_id = manager_->LookupEventId(kProbeEventName);
		context.Detail("-> %d for \"%s\"", event_id, kProbeEventName);
	});

	CS2ST_CALL(context, "IGameEventManager2::HasEventDescriptor", {
		// The two answers are one fact asked twice: a descriptor must have an id, a resolvable id must have a descriptor.
		const bool has = manager_->HasEventDescriptor(kProbeEventName);
		context.Detail("-> %s for \"%s\" (LookupEventId said %d)",
			has ? "true" : "false", kProbeEventName, event_id);
		if (has != (event_id >= 0))
		{
			// Suspect: the SDK does not say whether LookupEventId returns -1 for "no descriptor" or "no id yet".
			context.Suspect("one route says the descriptor exists and the other does not");
		}
	});

	for (const MethodAccount& entry : kManagerMethods)
	{
		if (entry.reason != nullptr)
		{
			context.SkipCall(entry.method, "%s", entry.reason);
		}
	}
}

void GameEventSuite::AccountForGameEvent(TestContext& context)
{
	context.Note("[IGameEvent / IGameEventListener2] listed one row per method: this is "
	             "the surface every plugin that reads an event field depends on, and a "
	             "silent gap here would be indistinguishable from coverage");

	const char* const reason = (manager_ == nullptr)
		? "IGameEventManager2::CreateEvent is the only source of an IGameEvent, and "
		  "there is no manager on this build"
		: "CreateEvent is not exercised on a live server, so there is no event instance";

	for (const char* method : kGameEventMethods)
	{
		context.UnavailableCall(method, "%s", reason);
	}

	for (const char* method : kGameEventListenerMethods)
	{
		context.UnavailableCall(method,
			"the engine only calls this through IGameEventManager2::AddListener, "
			"which needs the manager");
	}
}

} // namespace cs2st
