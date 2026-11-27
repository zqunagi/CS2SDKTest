#include "suites/GamedataSuite.h"

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <vector>

#include <engine2/igameresourceservice.h>
#include <engine2/ivengineserver2.h>
#include <engine2/isource2server.h>
#include <entity2/entityclass.h>
#include <entity2/entityinstance.h>
#include <entity2/entitysystem.h>
#include <gameentitysystem.h>
#include <interfaces/interfaces.h>
#include <recipientfilter.h>
#include <schemasystem/schemasystem.h>
#include <tier0/convar.h>

#include "core/FileSystemUtil.h"
#include "core/Log.h"
#include "core/Platform.h"
#include "core/SignatureScan.h"
#include "core/VtableIndex.h"
#include "hook/HookArg.h"

#if !CS2ST_WINDOWS
#include <elf.h>
#include <link.h>
#endif

namespace cs2st
{
namespace
{

constexpr const char* kHostSay = "Host_Say";
constexpr const char* kAcceptInput = "CEntityInstance_AcceptInput";

constexpr const char* kSignaturesPrefix = "signatures.";
constexpr const char* kVtablesPrefix = "vtables.";

constexpr const char* kCheckTransmitTable = "vtables.ISource2GameEntities_CheckTransmit";
constexpr const char* kAddResourceTable = "vtables.CEntityResourceManifest_AddResource";

using HostSay_t = void (*)(CEntityInstance*, CCommand&, bool, int, const char*);
using CreateEntityByName_t = void* (*)(const char*, int);
using DispatchSpawn_t = void (*)(void*, void*);
using UtilRemove_t = void (*)(void*);
using WeaponDataFromKey_t = void* (*)(int, const char*);
using NavMeshBool_t = bool (*)();

// Scan-only signature types: from the ecosystem's declarations where it has one, otherwise
// from build 25947352's prologue register saves (pointer-width counts read off the binary).

// UTIL_ClientPrintAll(dest, msg_name, param1..param4): rdi..r9 spilled by the prologue; msg_name lands in strlen.
using ClientPrintAll_t = void (*)(int, const char*, const char*, const char*,
                                  const char*, const char*);
using SwitchTeam_t = void (*)(void*, int);
using SetPawn_t = void (*)(void*, void*, bool, bool, bool, bool);
using PostThink_t = void (*)(void*);
// GiveNamedItem(services, name, subType, pInfo, bool, ptr, double, float): the prologue saves
// esi, rcx, r8d, r9 and rdi before the first test; the two floats ride xmm.
using GiveNamedItem_t = void* (*)(void*, const char*, int, void*, bool, void*,
                                  double, float);
using SetModel_t = void (*)(void*);
using CanUse_t = int (*)(void*, void*);
using CanAcquire_t = int (*)(void*, void*, int, int*);
// TerminateRound(gamerules, delay, reason, unk1, unk2): under SysV the float rides xmm0 whatever
// its position; Win64 assigns by position, so the delay must sit second (xmm1) with the reason in r8d.
using TerminateRound_t = void (*)(void*, float, int, long long, unsigned);
// ClientPrint is the player-addressed one on both platforms: the Windows pattern opens with
// `test rcx,rcx; jz`; a null player is a no-op and a non-null one is walked as a controller.
using ClientPrintPlayer_t = void (*)(void*, int, const char*, const char*, const char*,
                                     const char*, const char*);
// EmitSoundFilter(out, filter, entindex, params): returns its sound-event guid through the hidden
// first argument (32 bytes at the callers, seeded with 0xFFFFFFFF00000000) and hands that pointer
// back. The filter's virtuals are called, so it needs a real vtable.
using EmitSoundFilter_t = void* (*)(void*, const void*, unsigned, const void*);
using AddEntityIOEvent_t = void (*)(void*, void*, const char*, void*, void*,
                                    void*, float, void*, void*);
using LegacyListener_t = void* (*)(int);
using RemovePlayerItem_t = void (*)(void*, void*);
// The decompiler shows two trailing float arguments that CSS's 3-argument typedef misses.
using TakeDamageOld_t = long long (*)(void*, void*, void*, double, float);
using EndTouch_t = void (*)(void*, void*);
// Returns its first argument untouched when the output has no connections.
using FireOutputInternal_t = void* (*)(void*, void*, void*, const void*, float,
                                       void*, void*);
// AcceptInput(self, input, activator, caller, value, output_id, unk): the engine's input pump entry,
// the same call the AddEntityIOEvent row queues for the next frame.
using AcceptInput_t = long long (*)(void*, const char*, void*, void*, void*, int, void*);
using HostSayDirect_t = void (*)(void*, CCommand&, bool, int, const char*);
// Appends `other` to the trigger's touch list; EndTouch removes it.
using StartTouch_t = void (*)(void*, void*);

bool ReadTextFile(const std::string& path, std::string& out)
{
	std::FILE* file = std::fopen(path.c_str(), "rb");
	if (file == nullptr)
	{
		return false;
	}

	char buffer[4096];
	std::size_t got = 0;
	while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
	{
		out.append(buffer, got);
	}
	const bool ok = (std::ferror(file) == 0);
	std::fclose(file);
	return ok;
}

std::string ConfigsGamedataPath()
{
	return fs::Join(fs::ConfigDirectory(), "gamedata.toml");
}

void* SlotAt(const void* object, std::size_t offset)
{
	void* value = nullptr;
	// memcpy: nothing guarantees alignment on the offset hypothesis being checked.
	std::memcpy(&value, static_cast<const unsigned char*>(object) + offset, sizeof(value));
	return value;
}

bool InModule(const Module& module, const void* address)
{
	const auto* base = static_cast<const unsigned char*>(module.base());
	const auto* at = static_cast<const unsigned char*>(address);
	return base != nullptr && at >= base && at < base + module.size();
}

// Most derived first; a field is declared once, in its declaring class.
constexpr const char* kItemServicesClasses[] = {"CCSPlayerPawn", "CCSPlayerPawnBase",
                                                "CBasePlayerPawn", nullptr};

// The current binary carries m_LastHitBox (CCSPlayerPawnBase, 0x17bc); the ecosystem's dump names
// m_LastHitGroup on CBaseCombatCharacter (older build). Both are tried through the same chain.
constexpr const char* kLastHitGroupClasses[] = {"CCSPlayerPawn", "CCSPlayerPawnBase",
                                                "CBasePlayerPawn", "CBaseCombatCharacter",
                                                "CBaseModelEntity", "CBaseEntity", nullptr};

// Item definition index as decimal text. The game's own callers (build 25947352, sub_1456760)
// format m_iItemDefinitionIndex with "%d" and pass category 1; 7 is the AK-47.
constexpr const char* kAk47Key = "7";

// -1 disables the category check in GetCSWeaponDataFromKey.
constexpr int kAnyWeaponCategory = -1;

// CBaseTrigger touch list (CUtlVector: count at +0, element pointer at +8), read off build
// 25947352's Linux binary; fallback for a build without schema m_hTouchingEntities.
constexpr std::size_t kTouchListOffset = 3176;

constexpr unsigned kNeedsNothing = 0;
constexpr unsigned kNeedsCreate = 1u << 0;       // UTIL_CreateEntityByName resolved
constexpr unsigned kNeedsBot = 1u << 1;          // a bot is in the server
constexpr unsigned kNeedsItemServices = 1u << 2; // the bot pawn's m_pItemServices
constexpr unsigned kNeedsWeapon = 1u << 3;       // the GiveNamedItem row's AK
constexpr unsigned kNeedsWeaponData = 1u << 4;   // GetCSWeaponDataFromKey resolved

// A dead pawn's empty arsenal, zero health and set life state would pass live-pawn rows for any slot.
constexpr const char* kBotPawnDeadReason =
	"the bot pawn is dead (an earlier row killed it and it did not come back); "
	"a dead pawn's state proves nothing about this slot";

// Trace filter for FindPickerEntity. The body (build 25947352, server+0x19a37e0) passes every
// candidate it is about to return to the filter's slot 0, `bool ShouldHitEntity(this, entity)`,
// and drops it on false. Slot 0 is the only one either path calls, so a one-slot vtable suffices.
struct PickerProbe
{
	const void* const* vtable;
};

constexpr int kPickerSeenMax = 8192;
bool g_picker_answer = false;
int g_picker_calls = 0;
int g_picker_seen_count = 0;
void* g_picker_seen[kPickerSeenMax];

bool PickerProbeShouldHit(void* self, void* entity)
{
	(void)self;
	if (g_picker_seen_count < kPickerSeenMax)
	{
		g_picker_seen[g_picker_seen_count++] = entity;
	}
	++g_picker_calls;
	return g_picker_answer;
}

const void* const kPickerProbeVtable[] = {reinterpret_cast<const void*>(&PickerProbeShouldHit)};

struct ByteRange
{
	const unsigned char* begin;
	std::size_t size;
};

// On Linux the module span covers gaps between PT_LOAD segments that may be PROT_NONE, so reads
// go segment by segment, using the program headers at the load bias. A PE image is mapped whole.
std::vector<ByteRange> ReadableRanges(const Module& module)
{
	std::vector<ByteRange> ranges;
	const auto* base = static_cast<const unsigned char*>(module.base());
	if (base == nullptr || module.size() == 0)
	{
		return ranges;
	}
#if !CS2ST_WINDOWS
	ElfW(Ehdr) header;
	std::memcpy(&header, base, sizeof(header));
	if (std::memcmp(header.e_ident, ELFMAG, SELFMAG) == 0
	    && header.e_phentsize == sizeof(ElfW(Phdr)))
	{
		for (int i = 0; i < header.e_phnum; ++i)
		{
			ElfW(Phdr) phdr;
			std::memcpy(&phdr, base + header.e_phoff + i * sizeof(phdr), sizeof(phdr));
			if (phdr.p_type == PT_LOAD && (phdr.p_flags & PF_R) != 0
			    && phdr.p_vaddr + phdr.p_memsz <= module.size())
			{
				ranges.push_back({base + phdr.p_vaddr, static_cast<std::size_t>(phdr.p_memsz)});
			}
		}
	}
#endif
	if (ranges.empty())
	{
		ranges.push_back({base, module.size()});
	}
	return ranges;
}

std::vector<const unsigned char*> FindStrings(const std::vector<ByteRange>& ranges,
                                              const char* text)
{
	std::vector<const unsigned char*> hits;
	const std::size_t length = std::strlen(text) + 1;
	for (const ByteRange& range : ranges)
	{
		for (std::size_t i = 0; i + length <= range.size; ++i)
		{
			if (range.begin[i] == static_cast<unsigned char>(text[0])
			    && std::memcmp(range.begin + i, text, length) == 0)
			{
				hits.push_back(range.begin + i);
			}
		}
	}
	return hits;
}

std::vector<const unsigned char*> FindPointerRefs(const std::vector<ByteRange>& ranges,
                                                  const void* value)
{
	std::vector<const unsigned char*> hits;
	for (const ByteRange& range : ranges)
	{
		const std::uintptr_t start = reinterpret_cast<std::uintptr_t>(range.begin);
		std::size_t i = static_cast<std::size_t>((8 - (start % 8)) % 8);
		for (; i + sizeof(void*) <= range.size; i += sizeof(void*))
		{
			if (SlotAt(range.begin, i) == value)
			{
				hits.push_back(range.begin + i);
			}
		}
	}
	return hits;
}

} // namespace

bool GamedataSuite::Acquire(TestContext& context)
{
	// Also runs on the hooks-install path, which has no fault guard: file reads and interface
	// queries only. Scans and engine calls live in ExerciseCalls, inside CS2ST_CALL. The file is
	// re-read on every run so a pattern can be edited without reloading the plugin.
	const std::string path = ConfigsGamedataPath();
	std::string text;
	if (!ReadTextFile(path, text))
	{
		data_loaded_ = false;
		context.UnavailableCall("configs/gamedata.toml", "cannot open %s", path.c_str());
		return false;
	}

	data_ = TomlData::Parse(text);
	if (!data_.ok())
	{
		data_loaded_ = false;
		context.UnavailableCall("configs/gamedata.toml",
			"parse error at line %d: %s",
			data_.error_line(), data_.error().c_str());
		return false;
	}

	data_loaded_ = true;
	context.Note("gamedata file: %s (%zu key(s))", path.c_str(), data_.tables().size());

	// Not fatal: every oracle except the GameEntitySystem offset works from the file alone.
	resource_service_ = context.QueryInterface(
		"engine2", GAMERESOURCESERVICESERVER_INTERFACE_VERSION);
	if (resource_service_ == nullptr)
	{
		context.Note("engine2 does not answer %s; the GameEntitySystem offset will be "
		             "compared as numbers only",
			GAMERESOURCESERVICESERVER_INTERFACE_VERSION);
	}
	else
	{
		// The SDK's GameEntitySystem() reads this global, which only GameEntitySystemSuite's
		// Acquire fills; without it a standalone run saw a null entity system.
		g_pGameResourceServiceServer = static_cast<IGameResourceService*>(resource_service_);
	}

	// Not fatal: bot-dependent checks skip with their own line.
	engine_ = static_cast<IVEngineServer2*>(context.QueryInterface(
		"engine2", INTERFACEVERSION_VENGINESERVER));

	// Not fatal: checks that need a schema offset skip.
	schema_ = static_cast<ISchemaSystem*>(context.QueryInterface(
		"schemasystem", SCHEMASYSTEM_INTERFACE_VERSION));
	server_scope_ = nullptr;
	server_scope_key_.clear();
	if (schema_ != nullptr)
	{
		// The scope key is undocumented (SchemaSystemSuite enumerates m_TypeScopes): "server" finds
		// nothing on Linux, where the scope is the module's file name. FindTypeScopeForModule only looks.
		const Module& server_module = context.GetModule("server");
		const std::string module_name = server_module.IsValid() ? server_module.name()
		                                                        : std::string();
		const char* const candidates[] = {module_name.c_str(), "libserver.so",
		                                  "server.dll", "server", nullptr};
		for (const char* const* key = candidates; *key != nullptr && server_scope_ == nullptr;
		     ++key)
		{
			if (**key != '\0')
			{
				server_scope_ = schema_->FindTypeScopeForModule(*key);
				if (server_scope_ != nullptr)
				{
					server_scope_key_ = *key;
				}
			}
		}
		if (server_scope_ == nullptr)
		{
			context.Note("schema: no type scope under any of the known server names; rows "
			             "that read an offset through the schema will fail at setup");
		}
	}

	return true;
}

void GamedataSuite::ExerciseCalls(TestContext& context)
{
	scans_.clear();
	bot_controller_ = nullptr;
	bot_pawn_ = nullptr;
	bot_name_.clear();
	bot_skip_reason_.clear();
	item_services_ = nullptr;
	weapon_ = nullptr;
	bot_pawn_dead_ = false;
	signatures_verified_ = false;

	// Scanned up front: a row's check may call another key's function (entity rows create through UTIL_CreateEntityByName).
	for (const std::string& table : data_.tables())
	{
		if (table.rfind(kSignaturesPrefix, 0) == 0)
		{
			scans_[table.substr(std::strlen(kSignaturesPrefix))] = ScanSignature(context, table);
		}
	}

	// Hooks need exactly two of these addresses, each landed on by one match.
	signatures_verified_ =
		(Address(kHostSay) != nullptr && Address(kAcceptInput) != nullptr);

	PrepareBot(context);

	context.Note("[signatures] one row per key: pattern scan, then a behaviour check "
	             "where a safe call exists");

	int resolved = 0;
	int total = 0;
	for (const std::string& table : data_.tables())
	{
		if (table.rfind(kSignaturesPrefix, 0) != 0)
		{
			continue;
		}
		++total;
		if (scans_[table.substr(std::strlen(kSignaturesPrefix))].error.empty())
		{
			++resolved;
		}
		ExerciseSignatureRow(context, table);
	}

	// Offsets before vtables: the HitGroup row needs the bot pawn alive, and the vtable rows are
	// destructive (CommitSuicide kills the pawn, RemoveWeapons strips the arsenal).
	ExerciseStructOffsets(context);
	ExerciseVtableSlots(context);

	context.Note("gamedata sweep: %d of %d signature(s) resolved to one address; "
	             "hooks are %seligible",
		resolved, total, signatures_verified_ ? "" : "NOT ");
}

GamedataSuite::ScanHit GamedataSuite::ScanSignature(TestContext& context,
                                                    const std::string& table)
{
	ScanHit hit;

	// Guarded: the scan reads the whole mapped image.
	FaultInfo fault;
	const CallOutcome outcome = InvokeGuarded([&]() {
		const Module& server = context.GetModule("server");
		if (!server.IsValid())
		{
			hit.error = "scan: the server module is not loaded";
			return;
		}

		const TomlData::Entry* library = data_.Find(table + ".library");
		if (library == nullptr || library->text != "server")
		{
			hit.error = "scan: no library = \"server\" key; this suite only scans the server module";
			return;
		}

		const TomlData::Entry* pattern_entry = data_.FindPlatform(table, CS2ST_WINDOWS != 0);
		if (pattern_entry == nullptr || pattern_entry->is_number)
		{
			hit.error = std::string("scan: no ") + (CS2ST_WINDOWS ? "windows" : "linux")
				+ " pattern in the file";
			return;
		}

		BytePattern pattern;
		const char* parse_error = ParseBytePattern(pattern_entry->text, pattern);
		if (parse_error != nullptr)
		{
			hit.error = std::string("scan: pattern does not parse: ") + parse_error;
			return;
		}
		hit.pattern_bytes = pattern.size();

		const PatternScanResult result = ScanModule(server, pattern);
		char text[160];
		if (result.matches == 0)
		{
			std::snprintf(text, sizeof(text), "scan: %zu-byte pattern matches nothing in %s",
				pattern.size(), server.name().c_str());
			hit.error = text;
			return;
		}
		if (result.matches > 1)
		{
			// Two hits means the pattern is too short; neither is kept.
			std::snprintf(text, sizeof(text),
				"scan: pattern matches more than once (%p and %p); it does not name one function",
				result.first, result.second);
			hit.error = text;
			return;
		}

		hit.address = result.first;
		hit.rva = static_cast<std::size_t>(static_cast<const unsigned char*>(result.first)
			- static_cast<const unsigned char*>(server.base()));
	}, &fault);

	if (outcome == CallOutcome::kCrashed)
	{
		hit = ScanHit{};
		hit.error = "scan: faulted - " + fault.description;
	}
	return hit;
}

const GamedataSuite::SignatureCheck* GamedataSuite::FindCheck(const std::string& name)
{
	// Rows follow the file order, so a row needing kNeedsWeapon only runs after the GiveNamedItem row, which the file puts first.
	static const SignatureCheck kChecks[] = {
		{"UTIL_ClientPrintAll", kNeedsNothing, &GamedataSuite::VerifyClientPrintAll, nullptr},
		{"ClientPrint", kNeedsNothing, &GamedataSuite::VerifyClientPrint, nullptr},
		{"CCSPlayerController_SwitchTeam", kNeedsBot, &GamedataSuite::VerifySwitchTeam, nullptr},
		{"CBasePlayerController_SetPawn", kNeedsBot, &GamedataSuite::VerifySetPawn, nullptr},
		{"CCSPlayerPawnBase_PostThink", kNeedsBot, &GamedataSuite::VerifyPostThink, nullptr},
		{"CGameEventManager_Init", kNeedsNothing, &GamedataSuite::VerifyEventManagerInit, nullptr},
		{"GiveNamedItem", kNeedsBot | kNeedsItemServices, &GamedataSuite::VerifyGiveNamedItem,
			nullptr},
		{"UTIL_Remove", kNeedsCreate, &GamedataSuite::VerifyUtilRemove, nullptr},
		{"CBaseModelEntity_SetModel", kNeedsNothing, &GamedataSuite::VerifySetModel, nullptr},
		{"CCSPlayer_WeaponServices_CanUse", kNeedsBot | kNeedsWeapon,
			&GamedataSuite::VerifyCanUse, nullptr},
		{"CCSPlayer_ItemServices_CanAcquire", kNeedsBot | kNeedsItemServices | kNeedsWeaponData,
			&GamedataSuite::VerifyCanAcquire, nullptr},
		{"GetCSWeaponDataFromKey", kNeedsNothing, &GamedataSuite::VerifyWeaponData, nullptr},
		{"CCSGameRules_TerminateRound", kNeedsNothing, &GamedataSuite::VerifyTerminateRound,
			nullptr},
		{"UTIL_CreateEntityByName", kNeedsNothing, &GamedataSuite::VerifyCreateEntityByName,
			nullptr},
		{"CBaseEntity_DispatchSpawn", kNeedsCreate, &GamedataSuite::VerifyDispatchSpawn, nullptr},
		{"CBaseEntity_EmitSoundFilter", kNeedsNothing, &GamedataSuite::VerifyEmitSoundFilter,
			nullptr},
		{"CEntityInstance_AcceptInput", kNeedsCreate, &GamedataSuite::VerifyAcceptInput,
			nullptr},
		{"CEntitySystem_AddEntityIOEvent", kNeedsCreate, &GamedataSuite::VerifyAddEntityIOEvent,
			nullptr},
		{"LegacyGameEventListener", kNeedsNothing, &GamedataSuite::VerifyLegacyListener, nullptr},
		{"CBasePlayerPawn_RemovePlayerItem", kNeedsBot | kNeedsWeapon,
			&GamedataSuite::VerifyRemovePlayerItem, nullptr},
		{"CBaseEntity_TakeDamageOld", kNeedsBot, &GamedataSuite::VerifyTakeDamageOld, nullptr},
		{"CTakeDamageInfo_Constructor", kNeedsNothing,
			&GamedataSuite::VerifyTakeDamageInfoConstructor, nullptr},
		{"CBaseTrigger_StartTouch", kNeedsCreate, &GamedataSuite::VerifyStartTouch,
			nullptr},
		{"CBaseTrigger_EndTouch", kNeedsNothing, &GamedataSuite::VerifyEndTouch, nullptr},
		{"CEntityIOOutput_FireOutputInternal", kNeedsNothing,
			&GamedataSuite::VerifyFireOutputInternal, nullptr},
		{"IGameSystem_InitAllSystems_pFirst", kNeedsNothing,
			&GamedataSuite::VerifyGameSystemList, nullptr},
		{"NetworkStateChanged", kNeedsNothing, &GamedataSuite::VerifyNetworkStateChanged,
			nullptr},
		{"Host_Say", kNeedsNothing, &GamedataSuite::VerifyHostSay,
			nullptr},
		{"CCSNavArea_IsValidNavMesh", kNeedsNothing, &GamedataSuite::VerifyNavMesh, nullptr},
	};

	for (const SignatureCheck& check : kChecks)
	{
		if (name == check.name)
		{
			return &check;
		}
	}
	return nullptr;
}

void GamedataSuite::ExerciseSignatureRow(TestContext& context, const std::string& table)
{
	const std::string name = table.substr(std::strlen(kSignaturesPrefix));
	const ScanHit& hit = scans_[name];

	if (!hit.error.empty())
	{
		CS2ST_CALL(context, table, {
			context.Fail("%s", hit.error.c_str());
		});
		return;
	}

	char location[64];
	std::snprintf(location, sizeof(location), "server+0x%zx", hit.rva);
	row_location_ = location;

	const SignatureCheck* check = FindCheck(name);
	if (check == nullptr || check->verify == nullptr)
	{
		CS2ST_CALL(context, table, {
			RowDetail(context, "scan only (%s)",
				check != nullptr ? check->scan_only_reason
				                 : "no behaviour check is written for this key");
		});
		return;
	}

	const char* missing = MissingPrerequisite(check->needs);
	if (missing != nullptr)
	{
		context.SkipCall(table, "%s | scan ok, behaviour not run: %s",
			row_location_.c_str(), missing);
		return;
	}

	const Verifier verify = check->verify;
	CS2ST_CALL(context, table, {
		(this->*verify)(context);
	});
}

const char* GamedataSuite::MissingPrerequisite(unsigned needs) const
{
	if ((needs & kNeedsCreate) != 0 && Address("UTIL_CreateEntityByName") == nullptr)
	{
		return "needs UTIL_CreateEntityByName, which did not resolve";
	}
	if ((needs & kNeedsWeaponData) != 0 && Address("GetCSWeaponDataFromKey") == nullptr)
	{
		return "needs GetCSWeaponDataFromKey, which did not resolve";
	}
	if ((needs & kNeedsBot) != 0 && bot_pawn_ == nullptr)
	{
		return bot_skip_reason_.empty() ? "needs a bot, and none is in the server"
		                                : bot_skip_reason_.c_str();
	}
	if ((needs & kNeedsItemServices) != 0 && item_services_ == nullptr)
	{
		return "needs the bot pawn's m_pItemServices, which did not resolve";
	}
	if ((needs & kNeedsWeapon) != 0 && weapon_ == nullptr)
	{
		return "needs the AK the GiveNamedItem row gives; that row produced none";
	}
	return nullptr;
}

void* GamedataSuite::Address(const char* name) const
{
	const auto it = scans_.find(name);
	return it != scans_.end() ? const_cast<void*>(it->second.address) : nullptr;
}

void GamedataSuite::RowDetail(TestContext& context, const char* format, ...)
{
	char text[1024];
	va_list args;
	va_start(args, format);
	std::vsnprintf(text, sizeof(text), format, args);
	va_end(args);
	context.Detail("%s | %s", row_location_.c_str(), text);
}

void* GamedataSuite::CreateScratchEntity(bool spawn, const char* classname)
{
	// The second argument is the entity index to force; -1 means any free slot (Linux build
	// 25815307 forwards it as-is to the entity system's create call), 0 would ask for worldspawn's.
	void* entity = reinterpret_cast<CreateEntityByName_t>(
		Address("UTIL_CreateEntityByName"))(classname, -1);
	if (entity == nullptr || !LooksLikeObjectPointer(entity))
	{
		return nullptr;
	}
	void* dispatch = Address("CBaseEntity_DispatchSpawn");
	if (spawn && dispatch != nullptr)
	{
		// Null CEntityKeyValues*, as CSS calls it. A spawned entity is one UTIL_Remove marks rather
		// than frees, which keeps its identity readable after the removal.
		reinterpret_cast<DispatchSpawn_t>(dispatch)(entity, nullptr);
	}
	return entity;
}

void GamedataSuite::RemoveScratchEntity(void* entity)
{
	void* remove = Address("UTIL_Remove");
	if (entity != nullptr && remove != nullptr)
	{
		reinterpret_cast<UtilRemove_t>(remove)(entity);
	}
}

void* GamedataSuite::LookupAk47VData()
{
	return reinterpret_cast<WeaponDataFromKey_t>(Address("GetCSWeaponDataFromKey"))(
		kAnyWeaponCategory, kAk47Key);
}

void GamedataSuite::PrepareBot(TestContext& context)
{
	const auto none = [&](const std::string& reason) {
		bot_skip_reason_ = reason;
		context.Note("bot: %s; the player-shaped rows skip", reason.c_str());
	};

	if (engine_ == nullptr)
	{
		none(std::string("engine2 does not answer ") + INTERFACEVERSION_VENGINESERVER);
		return;
	}

	// Without these offsets FindBotPair finds nothing, and a bot would be added every run.
	std::size_t unused = 0;
	if (!SchemaOffset("CBasePlayerController", "m_steamID", unused)
		|| !SchemaOffset("CBasePlayerController", "m_hPawn", unused)
		|| !SchemaOffset("CBasePlayerController", "m_iszPlayerName", unused))
	{
		none(server_scope_ == nullptr
			? "no server type scope in the schema system, so a bot cannot be told from "
			  "any other controller"
			: "CBasePlayerController.m_steamID/m_hPawn/m_iszPlayerName did not resolve "
			  "through the schema");
		return;
	}

	CEntityInstance* controller = nullptr;
	CEntityInstance* pawn = nullptr;
	std::string name;
	if (!FindBotPair(controller, pawn, name))
	{
		// The pawn is made a frame after the controller, so it cannot be used in this call. No
		// profile name: an unknown one ("cs_bot") adds no bot at all.
		engine_->ServerCommand("bot_add t\n");
		none("no bot in the server - 'bot_add t' queued and left in place, so the next run "
		     "has one (start the server with +bot_quota 1 to have it from the first)");
		return;
	}
	if (pawn == nullptr)
	{
		none("bot '" + name + "' has a controller but no pawn (dead, or still spawning)");
		return;
	}

	bot_controller_ = controller;
	bot_pawn_ = pawn;
	bot_name_ = name;

	std::size_t itemservices_offset = 0;
	if (SchemaOffsetAny(kItemServicesClasses, "m_pItemServices", itemservices_offset))
	{
		void* services = SlotAt(pawn, itemservices_offset);
		item_services_ = LooksLikeObjectPointer(services) ? services : nullptr;
	}

	context.Note("bot: '%s' (controller %p, pawn %p, item services %p)",
		bot_name_.c_str(), static_cast<void*>(controller), static_cast<void*>(pawn),
		item_services_);
}

void GamedataSuite::VerifyClientPrintAll(TestContext& context)
{
	// A TextMsg to everyone; with no human client it is still routed, so the call must survive it.
	reinterpret_cast<ClientPrintAll_t>(Address("UTIL_ClientPrintAll"))(
		4, "cs2sdktest gamedata behaviour sweep", nullptr, nullptr, nullptr, nullptr);
	RowDetail(context, "HUD_PRINTTALK line sent to all clients, call returned");
}

void GamedataSuite::VerifyClientPrint(TestContext& context)
{
	// CSS's declaration (player, dest, msg, p1..p4). The null player is the oracle: a quiet no-op.
	// The message-builder a stale Linux pattern can land on writes through its first argument
	// unconditionally, so null faults there. The second call needs a real controller.
	const auto print = reinterpret_cast<ClientPrintPlayer_t>(Address("ClientPrint"));
	print(nullptr, 4, "cs2sdktest gamedata behaviour sweep", nullptr, nullptr, nullptr,
		nullptr);
	if (bot_controller_ == nullptr)
	{
		context.SkipCall("signatures.ClientPrint",
			"%s | null player was a no-op; controller call not run: %s",
			row_location_.c_str(), BotMissingReason());
		return;
	}
	print(bot_controller_, 4, "cs2sdktest gamedata behaviour sweep", nullptr, nullptr,
		nullptr, nullptr);
	RowDetail(context, "null player no-op; HUD_PRINTTALK line sent to bot '%s' (controller %p), "
	                   "call returned", bot_name_.c_str(), static_cast<void*>(bot_controller_));
}

void GamedataSuite::VerifySwitchTeam(TestContext& context)
{
	// The body compares the requested team with the byte at this+m_iTeamNum before switching, so
	// that byte is both input and assertion. CBaseEntity declares the field.
	std::size_t team_offset = 0;
	if (!SchemaOffset("CBaseEntity", "m_iTeamNum", team_offset))
	{
		context.Fail("setup: CBaseEntity.m_iTeamNum did not resolve through the schema");
		return;
	}
	auto* bytes = reinterpret_cast<unsigned char*>(bot_controller_);
	const auto switch_team = reinterpret_cast<SwitchTeam_t>(Address(
		"CCSPlayerController_SwitchTeam"));

	const std::uint8_t before = bytes[team_offset];
	const std::uint8_t target = (before == 3) ? 2 : 3;
	switch_team(bot_controller_, target);
	const std::uint8_t after = bytes[team_offset];

	if (after != before && (before == 2 || before == 3))
	{
		switch_team(bot_controller_, before);
	}
	const std::uint8_t restored = bytes[team_offset];

	RowDetail(context, "controller team %u -> %u (asked %u) -> restored %u",
		before, after, target, restored);
	if (after != target)
	{
		context.Fail("behaviour: m_iTeamNum did not follow the call; the address is not "
		             "SwitchTeam");
	}
}

void GamedataSuite::VerifySetPawn(TestContext& context)
{
	// SetPawn(controller, null) is the engine's own pawn-drop path; handing the old pawn back must restore the handle.
	std::size_t hpawn_offset = 0;
	if (!SchemaOffset("CBasePlayerController", "m_hPawn", hpawn_offset))
	{
		context.Fail("setup: CBasePlayerController.m_hPawn did not resolve through the schema");
		return;
	}
	const auto read_handle = [&]() {
		std::uint32_t bits = 0;
		std::memcpy(&bits, reinterpret_cast<const unsigned char*>(bot_controller_)
			+ hpawn_offset, sizeof(bits));
		return bits;
	};
	const auto set_pawn = reinterpret_cast<SetPawn_t>(Address("CBasePlayerController_SetPawn"));

	const std::uint32_t original = read_handle();
	set_pawn(bot_controller_, nullptr, false, false, false, false);
	const std::uint32_t cleared = read_handle();
	set_pawn(bot_controller_, bot_pawn_, false, false, false, false);
	const std::uint32_t restored = read_handle();

	RowDetail(context, "m_hPawn 0x%08x -> null call 0x%08x -> restored 0x%08x",
		original, cleared, restored);
	if (restored != original)
	{
		context.Fail("behaviour: handing the pawn back did not restore m_hPawn");
	}
	else if (cleared == original)
	{
		context.Suspect("behaviour: m_hPawn did not change on the null call");
	}
}

void GamedataSuite::VerifyPostThink(TestContext& context)
{
	// Per-tick bookkeeping including buy-zone events (the signature's anchor); the call must complete.
	// The game event fires only on a zone transition, which this call does not cause.
	reinterpret_cast<PostThink_t>(Address("CCSPlayerPawnBase_PostThink"))(bot_pawn_);
	RowDetail(context, "ran once on the bot pawn %p, returned", static_cast<void*>(bot_pawn_));
}

void GamedataSuite::VerifyEventManagerInit(TestContext& context)
{
	// Not called: Init first calls the manager's Reset, which drops every event descriptor and
	// listener, so later tests listening for events would hear nothing. Instead the decoded
	// address must reference the first file Init loads.
	constexpr std::size_t kDecodeWindow = 0x80;
	static const char kExpected[] = "resource/core.gameevents";

	const Module& server = context.GetModule("server");
	const auto* fn = static_cast<const unsigned char*>(Address("CGameEventManager_Init"));

	for (std::size_t i = 0; i + 7 <= kDecodeWindow; ++i)
	{
		if ((fn[i] != 0x48 && fn[i] != 0x4C) || fn[i + 1] != 0x8D
			|| (fn[i + 2] & 0xC7) != 0x05)
		{
			continue;
		}
		std::int32_t disp = 0;
		std::memcpy(&disp, fn + i + 3, sizeof(disp));
		const char* text = reinterpret_cast<const char*>(fn + i + 7 + disp);
		if (!InModule(server, text) || !InModule(server, text + sizeof(kExpected) - 1))
		{
			continue;
		}
		if (std::memcmp(text, kExpected, sizeof(kExpected)) == 0)
		{
			RowDetail(context, "decode: +0x%zx loads \"%s\" (not called: Init resets every "
			                   "listener)", i, kExpected);
			return;
		}
	}
	RowDetail(context, "decode: no match in the first 0x%zx bytes", kDecodeWindow);
	context.Fail("decode: no rip-relative lea names \"%s\"; the address is not "
	             "CGameEventManager::Init", kExpected);
}

void GamedataSuite::VerifyGiveNamedItem(TestContext& context)
{
	// The ecosystem's call shape: subType 0, no info pointer, no default attributes, no script scope.
	// The CanUse and RemovePlayerItem rows use the returned entity.
	void* weapon = reinterpret_cast<GiveNamedItem_t>(Address("GiveNamedItem"))(
		item_services_, "weapon_ak47", 0, nullptr, false, nullptr, 0.0, 0.0f);
	if (weapon == nullptr)
	{
		RowDetail(context, "weapon_ak47 -> (nil)");
		// Not Fail: live-game rules (freezetime, buy restrictions) can refuse the give.
		context.Suspect("behaviour: no entity came back; live-game rules may have refused "
		                "the give");
		return;
	}
	if (!LooksLikeObjectPointer(weapon))
	{
		RowDetail(context, "weapon_ak47 -> %p", weapon);
		context.Fail("behaviour: the call returned something that is not a pointer");
		return;
	}

	CEntityIdentity* identity = static_cast<CEntityInstance*>(weapon)->m_pEntity;
	const char* designer = LooksLikeObjectPointer(identity) ? identity->GetClassname() : nullptr;
	RowDetail(context, "weapon_ak47 -> entity %p (%s)", weapon,
		designer != nullptr ? designer : "no identity");
	if (designer == nullptr || std::strcmp(designer, "weapon_ak47") != 0)
	{
		context.Fail("behaviour: the entity that came back is not a weapon_ak47");
		return;
	}
	weapon_ = weapon;
}

void GamedataSuite::VerifyUtilRemove(TestContext& context)
{
	void* entity = CreateScratchEntity(true);
	if (entity == nullptr)
	{
		context.Fail("setup: UTIL_CreateEntityByName(info_target) returned no entity to remove");
		return;
	}
	reinterpret_cast<UtilRemove_t>(Address("UTIL_Remove"))(entity);

	// UTIL_Remove marks for deletion rather than freeing; the flag is the evidence the call reached the entity system.
	CEntityInstance* instance = static_cast<CEntityInstance*>(entity);
	if (!LooksLikeObjectPointer(instance->m_pEntity))
	{
		RowDetail(context, "info_target %p removed; its identity is already gone", entity);
		return;
	}
	const bool marked = (instance->m_pEntity->m_flags & EF_MARKED_FOR_DELETE) != 0;
	RowDetail(context, "info_target %p, EF_MARKED_FOR_DELETE %s", entity,
		marked ? "set" : "not set");
	if (!marked)
	{
		// Suspect: the deletion pass may not have run yet.
		context.Suspect("behaviour: the entity is not marked for deletion");
	}
}

void GamedataSuite::VerifySetModel(TestContext& context)
{
	// Not called: SetModel(this) is a one-argument thunk that reads a default model from a global
	// object (build 25947352: lea rax,[global]; mov rdi,[rax]; mov rax,[rdi]; call [rax+0x68]) and
	// tail-calls the two-argument SetModel. That object does not exist on a server in this state
	// (calling faulted reading address 0), so the thunk is decoded and the global reported.
	constexpr std::size_t kDecodeWindow = 0x20;
	const auto* fn = static_cast<const unsigned char*>(Address("CBaseModelEntity_SetModel"));
	for (std::size_t i = 0; i + 7 <= kDecodeWindow; ++i)
	{
		const bool is_lea = fn[i] == 0x48 && fn[i + 1] == 0x8D && fn[i + 2] == 0x05;
		const bool is_mov = fn[i] == 0x48 && fn[i + 1] == 0x8B && (fn[i + 2] & 0xC7) == 0x05;
		if (!is_lea && !is_mov)
		{
			continue;
		}
		std::int32_t disp = 0;
		std::memcpy(&disp, fn + i + 3, sizeof(disp));
		const unsigned char* global = fn + i + 7 + disp;
		void* object = SlotAt(global, 0);
		RowDetail(context, "decode: +0x%zx reads global %p, which holds %p%s; not called "
		                   "(the thunk dereferences it)",
			i, static_cast<const void*>(global), object,
			object == nullptr ? " (null on this server)" : "");
		return;
	}
	RowDetail(context, "decode: no rip-relative load in the first 0x%zx bytes", kDecodeWindow);
	context.Fail("decode: the thunk does not read a global; the address is not "
	             "CBaseModelEntity::SetModel(this)");
}

void GamedataSuite::VerifyCanUse(TestContext& context)
{
	// CanUse takes the weapon services, not the item services. Body (build 25947352): a null weapon
	// is rejected first (`if (!a2) return 0`), so null must answer 0. A spawned-but-never-held AK
	// crashed the first live run at 0x728: the body walks the weapon's item components (the +1536
	// pointer, reads at +2184 off it, virtual slot 341), which exist only on an equipped weapon.
	// The held AK's answer is reported, not asserted: 0 if already in the holder's list (early exit
	// in the handle-array walk), otherwise the general path, depending on rule state.
	std::size_t weaponservices_offset = 0;
	if (!SchemaOffsetAny(kItemServicesClasses, "m_pWeaponServices", weaponservices_offset))
	{
		context.Fail("setup: m_pWeaponServices did not resolve through the schema");
		return;
	}
	void* weapon_services = SlotAt(bot_pawn_, weaponservices_offset);
	if (!LooksLikeObjectPointer(weapon_services))
	{
		context.Fail("setup: the pawn's m_pWeaponServices is not a pointer");
		return;
	}
	const auto can_use = reinterpret_cast<CanUse_t>(Address("CCSPlayer_WeaponServices_CanUse"));

	const int null_answer = can_use(weapon_services, nullptr);
	const int held_answer = can_use(weapon_services, weapon_); // kNeedsWeapon guarantees it
	RowDetail(context, "null weapon -> %d (0 expected); held AK -> %d (0 when it is already in "
	                   "the arsenal; the general path otherwise)", null_answer, held_answer);
	if (null_answer != 0)
	{
		context.Fail("behaviour: a null weapon was usable; the address is not CanUse");
	}
}

void GamedataSuite::VerifyCanAcquire(TestContext& context)
{
	// CanAcquire(services, vdata, method, out): method 2 is BUY VIA PICKUP (the permissive one); `out` receives the refusal reason.
	void* vdata = LookupAk47VData();
	if (vdata == nullptr)
	{
		context.Fail("setup: GetCSWeaponDataFromKey(-1, \"%s\") returned no vdata", kAk47Key);
		return;
	}
	int reason = -1;
	const int answer = reinterpret_cast<CanAcquire_t>(
		Address("CCSPlayer_ItemServices_CanAcquire"))(item_services_, vdata, 2, &reason);
	RowDetail(context, "AK vdata %p -> %d (reason %d)", vdata, answer, reason);

	// The real function clears the out parameter at its top (build 25947352: `*a4 = 0` before any
	// branch), so a surviving -1 means the address never wrote it.
	if (reason == -1)
	{
		context.Fail("behaviour: the out parameter was never written; the address is not "
		             "CanAcquire");
	}
}

void GamedataSuite::VerifyWeaponData(TestContext& context)
{
	// Build 25947352: the key is hashed into the item table and the category is compared with
	// vdata+8 unless it is -1. The ecosystem's old (0, "weapon_ak47") call fails both ways.
	const auto lookup = reinterpret_cast<WeaponDataFromKey_t>(Address("GetCSWeaponDataFromKey"));

	void* vdata = lookup(kAnyWeaponCategory, kAk47Key);
	if (vdata == nullptr)
	{
		RowDetail(context, "(-1, \"%s\") -> (nil)", kAk47Key);
		context.Fail("behaviour: (-1, \"%s\") did not resolve the AK-47's vdata; every "
		             "GiveNamedItem goes through this table", kAk47Key);
		return;
	}
	if (!LooksLikeObjectPointer(vdata))
	{
		RowDetail(context, "(-1, \"%s\") -> %p", kAk47Key, vdata);
		context.Fail("behaviour: the table returned something that is not a pointer");
		return;
	}

	std::int32_t category = 0;
	std::memcpy(&category, static_cast<const unsigned char*>(vdata) + 8, sizeof(category));
	void* same = lookup(category, kAk47Key);
	void* other = lookup(category + 1, kAk47Key);
	void* absent = lookup(kAnyWeaponCategory, "cs2sdktest_no_such_weapon");

	RowDetail(context, "(-1, \"%s\") -> %p; (%d) -> %p; (%d) -> %p; unknown key -> %p",
		kAk47Key, vdata, category, same, category + 1, other, absent);
	if (same != vdata)
	{
		context.Fail("behaviour: the vdata's own category %d did not resolve it again", category);
	}
	else if (other != nullptr)
	{
		context.Fail("behaviour: category %d resolved an item of category %d; the filter "
		             "does not filter", category + 1, category);
	}
	else if (absent != nullptr)
	{
		context.Fail("behaviour: a key no build contains resolved to vdata");
	}
}

void GamedataSuite::VerifyTerminateRound(TestContext& context)
{
	// TerminateRound(gamerules, reason, _, delay) writes the round-end state synchronously. The
	// gamerules object has no SDK accessor; it is reached through the CCSGameRulesProxy entity's m_pGameRules.
	std::size_t gamerules_offset = 0;
	if (!SchemaOffset("CCSGameRulesProxy", "m_pGameRules", gamerules_offset))
	{
		context.Fail("setup: CCSGameRulesProxy.m_pGameRules did not resolve - %s",
			server_scope_ == nullptr
				? "the schema system has no server type scope"
				: "the class or field is not in the server scope");
		return;
	}
	// EntityInstanceByClassIter_t matches designer names ("cs_gamerules"), not C++ class names.
	CEntityInstance* proxy = FindEntityByCppClassname("CCSGameRulesProxy");
	if (proxy == nullptr)
	{
		context.Fail("setup: no CCSGameRulesProxy entity in the list");
		return;
	}
	void* gamerules = SlotAt(proxy, gamerules_offset);
	if (!LooksLikeObjectPointer(gamerules))
	{
		context.Fail("setup: the proxy's m_pGameRules is not a pointer");
		return;
	}
	// Reason 10 is RoundDraw: no team is credited.
	reinterpret_cast<TerminateRound_t>(Address("CCSGameRules_TerminateRound"))(
		gamerules, 0.0f, 10, 0, 0);
	RowDetail(context, "gamerules %p (via proxy %p), round terminated as a draw, returned",
		gamerules, static_cast<void*>(proxy));
}

void GamedataSuite::VerifyCreateEntityByName(TestContext& context)
{
	// Spawned so the removal marks rather than frees.
	void* entity = CreateScratchEntity(true);
	if (entity == nullptr)
	{
		RowDetail(context, "info_target -> (nil)");
		context.Fail("behaviour: no entity came back for info_target");
		return;
	}
	CEntityIdentity* identity = static_cast<CEntityInstance*>(entity)->m_pEntity;
	const char* designer = LooksLikeObjectPointer(identity) ? identity->GetClassname() : nullptr;
	RowDetail(context, "info_target -> entity %p (%s)", entity,
		designer != nullptr ? designer : "no identity");
	RemoveScratchEntity(entity);
	if (designer == nullptr || std::strcmp(designer, "info_target") != 0)
	{
		context.Fail("behaviour: the entity that came back is not an info_target");
	}
}

void GamedataSuite::VerifyDispatchSpawn(TestContext& context)
{
	void* entity = CreateScratchEntity(false);
	if (entity == nullptr)
	{
		context.Fail("setup: UTIL_CreateEntityByName(info_target) returned no entity to spawn");
		return;
	}
	reinterpret_cast<DispatchSpawn_t>(Address("CBaseEntity_DispatchSpawn"))(entity, nullptr);

	// A spawned entity carries an identity with an index into the fixed table.
	CEntityIdentity* identity = static_cast<CEntityInstance*>(entity)->m_pEntity;
	if (!LooksLikeObjectPointer(identity))
	{
		RowDetail(context, "info_target %p spawned", entity);
		context.Fail("behaviour: the spawned object carries no identity");
		return;
	}
	const int index = identity->GetEntityIndex().Get();
	RowDetail(context, "info_target %p spawned at entity index %d", entity, index);
	RemoveScratchEntity(entity);
	if (index < 0 || index >= MAX_TOTAL_ENTITIES)
	{
		context.Fail("behaviour: index %d is outside the fixed identity table", index);
	}
}

void GamedataSuite::VerifyEmitSoundFilter(TestContext& context)
{
	// EmitSoundFilter(out, filter, entindex, params): the guid comes back through `out` (seeded with
	// 0xFFFFFFFF00000000 first), and `out` is returned. The body calls the filter's virtuals, so it
	// must be a real CRecipientFilter; the SDK's own, with no recipients, plays to nobody.
	void* scratch = CreateScratchEntity(true);
	if (scratch == nullptr)
	{
		context.Fail("setup: UTIL_CreateEntityByName(info_target) returned no entity to "
		             "emit from");
		return;
	}
	CEntityIdentity* identity = static_cast<CEntityInstance*>(scratch)->m_pEntity;
	if (!LooksLikeObjectPointer(identity))
	{
		context.Fail("setup: the scratch entity carries no identity, so it has no index");
		return;
	}
	const unsigned entity_index = static_cast<unsigned>(identity->GetEntityIndex().Get());

	CRecipientFilter filter;

	// EmitSound_t as the SDK lays it out (shareddefs.h); defaults: pitch 100, volume 1, no forced guid.
	struct EmitParams
	{
		const char* name;
		float origin[3];
		float volume;
		float sound_time;
		int speaker_entity;
		unsigned int force_guid;
		int source_soundscape;
		short pitch;
		unsigned char flags;
	};
	EmitParams params{};
	params.name = "UI.ButtonRollout";
	params.volume = 1.0f;
	params.speaker_entity = -1;
	params.pitch = 100;
	params.flags = 1;

	unsigned char out[64] = {0};
	void* returned = reinterpret_cast<EmitSoundFilter_t>(Address("CBaseEntity_EmitSoundFilter"))(
		out, &filter, entity_index, &params);
	RemoveScratchEntity(scratch);

	std::uint64_t guid = 0;
	std::memcpy(&guid, out, sizeof(guid));
	RowDetail(context, "from info_target #%u: returned %p (out %p), guid 0x%016llx",
		entity_index, returned, static_cast<void*>(out),
		static_cast<unsigned long long>(guid));
	if (returned != out)
	{
		context.Fail("behaviour: the output buffer did not come back; the address is not "
		             "CBaseEntity_EmitSoundFilter");
	}
	else if (guid == 0)
	{
		context.Fail("behaviour: the guid slot is still zero; the body seeds it before "
		             "anything else, so it never ran");
	}
}

void GamedataSuite::VerifyAddEntityIOEvent(TestContext& context)
{
	// The queued input fires on the next frame's pump, so the assert is only that the call
	// survives; the queued Kill is the scratch entity's own cleanup.
	CGameEntitySystem* entity_system = GameEntitySystem();
	if (entity_system == nullptr)
	{
		context.Fail("setup: GameEntitySystem() is null (IGameResourceService did not "
		             "answer); no entity system to queue through");
		return;
	}
	void* target = CreateScratchEntity(true);
	if (target == nullptr)
	{
		context.Fail("setup: UTIL_CreateEntityByName(info_target) returned no entity");
		return;
	}
	// (entitySystem, target, input, activator, caller, value, delay, unk1, unk2). `value` is never
	// null: with unk1 null the body reads *(value+8) unconditionally, which faulted at 0x8. A zeroed
	// variant is the void one (no payload, no type).
	unsigned char void_variant[64] = {0};
	reinterpret_cast<AddEntityIOEvent_t>(Address("CEntitySystem_AddEntityIOEvent"))(
		entity_system, target, "Kill", nullptr, nullptr, void_variant, 0.0f, nullptr, nullptr);
	RowDetail(context, "Kill queued on info_target %p through entity system %p; the next "
	                   "frame's pump fires it", target, static_cast<void*>(entity_system));
}

void GamedataSuite::VerifyLegacyListener(TestContext& context)
{
	// A pure function of one global: slot <= 0x3F and a non-null table -> table+16*slot+64, else null.
	void* fn_address = Address("LegacyGameEventListener");
	const auto listener = reinterpret_cast<LegacyListener_t>(fn_address);

	// mov rax,[rip+d]; test rax,rax; jz: the global is at +7 past the function start.
	const auto* fn = static_cast<const unsigned char*>(fn_address);
	std::int32_t disp = 0;
	std::memcpy(&disp, fn + 3, sizeof(disp));
	void* table = SlotAt(fn + 7 + disp, 0);
	if (table != nullptr && !LooksLikeObjectPointer(table))
	{
		RowDetail(context, "decode: global %p holds %p",
			static_cast<const void*>(fn + 7 + disp), table);
		context.Fail("decode: the listener table global holds something that is not a pointer");
		return;
	}

	void* at_zero = listener(0);
	void* past_end = listener(0x40);
	const void* expected = (table != nullptr)
		? static_cast<const void*>(static_cast<const unsigned char*>(table) + 64) : nullptr;

	RowDetail(context, "table %p; slot 0 -> %p (expected %p); slot 0x40 -> %p (expected nil)",
		table, at_zero, expected, past_end);
	if (at_zero != expected)
	{
		context.Fail("behaviour: slot 0 did not answer table+64; the address is not "
		             "LegacyGameEventListener");
	}
	else if (past_end != nullptr)
	{
		// `ja` out: no table arithmetic past the end.
		context.Fail("behaviour: slot 0x40 did not answer null; the bounds check is not there");
	}
}

void GamedataSuite::VerifyRemovePlayerItem(TestContext& context)
{
	// Compares against the active weapon and ends in UTIL_Remove(item), the same flag the UTIL_Remove row asserts.
	reinterpret_cast<RemovePlayerItem_t>(Address("CBasePlayerPawn_RemovePlayerItem"))(
		bot_pawn_, weapon_);
	CEntityInstance* item = static_cast<CEntityInstance*>(weapon_);
	bool marked = false;
	if (LooksLikeObjectPointer(item->m_pEntity))
	{
		marked = (item->m_pEntity->m_flags & EF_MARKED_FOR_DELETE) != 0;
	}
	RowDetail(context, "AK %p, EF_MARKED_FOR_DELETE %s", weapon_, marked ? "set" : "not set");
	weapon_ = nullptr;
	if (!marked)
	{
		context.Suspect("behaviour: the item is not marked for deletion");
	}
}

void GamedataSuite::VerifyTakeDamageOld(TestContext& context)
{
	// TakeDamageOld(pawn, info, result, double, float). The observable is the pawn's health.
	std::size_t health_offset = 0;
	if (!SchemaOffset("CBaseEntity", "m_iHealth", health_offset))
	{
		context.Fail("setup: CBaseEntity.m_iHealth did not resolve through the schema");
		return;
	}
	// CTakeDamageInfo as the body reads it (build 25947352): damage float at +68, damage type at +76
	// (0 is generic), inflictor/attacker/ability handles at +56..64 (0xFFFFFFFF is none), damage
	// position at +44, flags at +112. +104 (the HitGroup row's chain) is padding, not a schema field.
	// The info must come from the real constructor, not a zeroed block: the constructor writes a
	// vtable pointer at +0, FLT_MAX pairs at +32/+40, 1.0f at +128 and -1 handles at +232..248, and
	// the body walks them (both earlier crash runs died on this difference). The block is 0x200; the
	// body writes as far as +272.
	// Flags must carry DFLAG_SUPPRESS_DAMAGE_MODIFICATION (0x100): without it the modification chain's
	// filter checks can block the damage outright (first live run: health 100 -> 100).
	// `result` is null, as the game's radius-damage caller passes it; the body uses a static empty singleton.
	// The inflictor at +56 must resolve to a live entity: the pawn's OnTakeDamage_Alive path
	// (server+0x1538920 on build 25947352) resolves it unconditionally and hits a BUG() trap
	// (mov rax,[0], "SIGSEGV at (nil)") when it is -1. The bot pawn is inflictor and attacker
	// (self-damage, like fall damage).
	void* constructor = Address("CTakeDamageInfo_Constructor");
	if (constructor == nullptr)
	{
		context.SkipCall("signatures.CBaseEntity_TakeDamageOld",
			"needs CTakeDamageInfo_Constructor, which did not resolve");
		return;
	}
	unsigned char info[0x200];
	std::memset(info, 0, sizeof(info));
	reinterpret_cast<void (*)(void*)>(constructor)(info);
	const float damage = 25.0f;
	const float position[3] = {1.0f, 1.0f, 1.0f};
	const std::uint32_t self = bot_pawn_->GetRefEHandle().ToInt();
	const std::uint32_t none = 0xFFFFFFFFu;
	const std::uint32_t flags = 0x100; // DFLAG_SUPPRESS_DAMAGE_MODIFICATION
	std::memcpy(info + 68, &damage, sizeof(damage));
	std::memcpy(info + 44, position, sizeof(position));
	std::memcpy(info + 112, &flags, sizeof(flags));
	std::memcpy(info + 56, &self, sizeof(self)); // inflictor
	std::memcpy(info + 60, &self, sizeof(self)); // attacker
	std::memcpy(info + 64, &none, sizeof(none)); // ability

	const auto* bytes = reinterpret_cast<const unsigned char*>(bot_pawn_);
	std::int32_t before = 0;
	std::memcpy(&before, bytes + health_offset, sizeof(before));
	reinterpret_cast<TakeDamageOld_t>(Address("CBaseEntity_TakeDamageOld"))(
		bot_pawn_, info, nullptr, 0.0, 0.0f);
	std::int32_t after = 0;
	std::memcpy(&after, bytes + health_offset, sizeof(after));

	RowDetail(context, "bot health %d -> %d (25 points, constructor-built info, null result "
	                   "as the game passes it)", before, after);
	if (after >= before)
	{
		context.Fail("behaviour: the pawn's health did not move; the address is not "
		             "TakeDamageOld");
	}
}

void GamedataSuite::VerifyTakeDamageInfoConstructor(TestContext& context)
{
	// Runs on a stack block and reads back the template TakeDamageOld walks: the vtable pointer at
	// +0 (must point into the server module), the 0xFF byte at +84, the FLT_MAX pair at +32, 1.0f at
	// +128, and -1 handles at +232/+240/+248.
	unsigned char info[0x200];
	std::memset(info, 0, sizeof(info));
	reinterpret_cast<void (*)(void*)>(Address("CTakeDamageInfo_Constructor"))(info);

	const Module& server = context.GetModule("server");
	const void* vtable = SlotAt(info, 0);
	const std::uint32_t flt_max_pair_lo = *reinterpret_cast<const std::uint32_t*>(info + 32);
	const std::uint32_t flt_max = 0x7F7FFFFFu;
	const std::uint32_t one_f = *reinterpret_cast<const std::uint32_t*>(info + 128);
	std::uint32_t handle_248 = 0;
	std::memcpy(&handle_248, info + 248, sizeof(handle_248));

	RowDetail(context, "vtable %p (in server: %s), +32 %s, +128 %s, +84 0x%02x, +248 0x%08x",
		vtable, InModule(server, vtable) ? "yes" : "no",
		flt_max_pair_lo == flt_max ? "FLT_MAX" : "other",
		one_f == 0x3F800000u ? "1.0f" : "other", info[84], handle_248);
	if (!InModule(server, vtable) || flt_max_pair_lo != flt_max || one_f != 0x3F800000u
	    || info[84] != 0xFF || handle_248 != 0xFFFFFFFFu)
	{
		context.Fail("behaviour: the template the call wrote is not CTakeDamageInfo's");
	}
}

void GamedataSuite::VerifyEndTouch(TestContext& context)
{
	// The binary decrements the touch-list count at trigger+3176 when `other` is on the list. A
	// hand-built trigger with an empty list takes the no-op path (count stays zero); the zeroed buffer
	// is safe only here: EndTouch makes no virtual calls before the count check, whereas StartTouch
	// fires an entity I/O output and needs a real vtable. CBaseTrigger: count at +3176, list pointer
	// at +3184 (build 25947352). The body reads other's identity at +0x10 before the count check.
	// CEntityInstance is abstract in the SDK, so `other` is a raw buffer.
	std::size_t touch_offset = kTouchListOffset;
	SchemaOffset("CBaseTrigger", "m_hTouchingEntities", touch_offset);
	std::vector<unsigned char> trigger(touch_offset + 0x100, 0);
	unsigned char other_bytes[0x100] = {0};
	reinterpret_cast<EndTouch_t>(Address("CBaseTrigger_EndTouch"))(trigger.data(), other_bytes);
	std::int32_t count = 0;
	std::memcpy(&count, trigger.data() + touch_offset, sizeof(count));
	RowDetail(context, "empty touch list, count after the call %d (expected 0)", count);
	if (count != 0)
	{
		context.Fail("behaviour: the touch count moved on an empty list; the address is not "
		             "EndTouch");
	}
}

void GamedataSuite::VerifyStartTouch(TestContext& context)
{
	// Needs a constructed trigger: StartTouch fires m_OnStartTouch, and firing an entity I/O output
	// walks virtual calls on the object's vtable. A zeroed buffer has none (first live run: SIGSEGV at
	// 0x888, slot 273 off a null vtable). UTIL_CreateEntityByName runs the real constructor; it is
	// deliberately not DispatchSpawned (model and collision setup are not needed).
	// The count is read as a delta, since a real constructor may leave the list non-empty. StartTouch
	// adds a touch (+1), EndTouch takes it back off. CBaseTrigger: count at +3176, list at +3184 (build 25947352).
	void* trigger = CreateScratchEntity(false, "trigger_multiple");
	if (trigger == nullptr)
	{
		context.Fail("setup: UTIL_CreateEntityByName(trigger_multiple) returned no trigger");
		return;
	}
	void* other = CreateScratchEntity(true);
	if (other == nullptr)
	{
		RemoveScratchEntity(trigger);
		context.Fail("setup: UTIL_CreateEntityByName(info_target) returned no entity to touch");
		return;
	}
	// m_hTouchingEntities from the schema; 3176 (the Linux binary's value) is only the fallback.
	std::size_t touch_offset = kTouchListOffset;
	const bool from_schema = SchemaOffset("CBaseTrigger", "m_hTouchingEntities", touch_offset);
	const auto read_count = [&]() {
		std::int32_t count = 0;
		std::memcpy(&count, reinterpret_cast<const unsigned char*>(trigger) + touch_offset,
			sizeof(count));
		return count;
	};
	// StartTouch first calls the trigger's PassesTriggerFilters (vtable slot 271 on Windows): a zero
	// spawnflags word passes nothing and the body returns before touching the list. SF_TRIGGER_ALLOW_ALL
	// (0x40) accepts any entity.
	constexpr std::uint32_t kTriggerAllowAll = 0x40;
	std::size_t spawnflags_offset = 0;
	if (SchemaOffset("CBaseEntity", "m_spawnflags", spawnflags_offset))
	{
		std::uint32_t flags = 0;
		auto* flag_bytes = reinterpret_cast<unsigned char*>(trigger) + spawnflags_offset;
		std::memcpy(&flags, flag_bytes, sizeof(flags));
		flags |= kTriggerAllowAll;
		std::memcpy(flag_bytes, &flags, sizeof(flags));
	}
	const std::int32_t before = read_count();

	// Snapshot around the list, to show where the count really is if it does not move at the offset above.
	constexpr std::size_t kWindow = 0x200;
	const std::size_t window_start = touch_offset > kWindow / 2 ? touch_offset - kWindow / 2 : 0;
	unsigned char snapshot[kWindow];
	std::memcpy(snapshot, reinterpret_cast<const unsigned char*>(trigger) + window_start,
		kWindow);

	reinterpret_cast<StartTouch_t>(Address("CBaseTrigger_StartTouch"))(trigger, other);
	const std::int32_t touched = read_count();
	std::string moved;
	if (touched != before + 1)
	{
		const auto* now = reinterpret_cast<const unsigned char*>(trigger) + window_start;
		int listed = 0;
		for (std::size_t i = 0; i + 4 <= kWindow && listed < 6; i += 4)
		{
			if (std::memcmp(snapshot + i, now + i, 4) != 0)
			{
				char entry[24];
				std::snprintf(entry, sizeof(entry), "%s+%zu", listed == 0 ? "" : " ",
					window_start + i);
				moved += entry;
				++listed;
			}
		}
	}
	void* end_touch = Address("CBaseTrigger_EndTouch");
	if (end_touch != nullptr)
	{
		reinterpret_cast<EndTouch_t>(end_touch)(trigger, other);
	}
	const std::int32_t restored = read_count();
	RemoveScratchEntity(trigger);
	RemoveScratchEntity(other);

	RowDetail(context, "constructed trigger %p, scratch entity %p: count at +%zu (%s) %d -> %d "
	                   "after StartTouch -> %d after EndTouch (expected +1 then back)%s%s",
		trigger, other, touch_offset, from_schema ? "schema" : "fallback", before, touched,
		restored, moved.empty() ? "" : "; dwords that changed in the object: ",
		moved.c_str());
	if (touched != before + 1)
	{
		context.Fail("behaviour: the touch count did not move by 1; the address is not "
		             "StartTouch");
	}
	else if (end_touch != nullptr && restored != before)
	{
		context.Fail("behaviour: EndTouch did not take the touch back off the list");
	}
}

void GamedataSuite::VerifyAcceptInput(TestContext& context)
{
	// The pump the AddEntityIOEvent row queues onto, called directly: same Kill, same void variant,
	// but the mark lands in this call.
	void* target = CreateScratchEntity(true);
	if (target == nullptr)
	{
		context.Fail("setup: UTIL_CreateEntityByName(info_target) returned no entity");
		return;
	}
	CEntityInstance* instance = static_cast<CEntityInstance*>(target);
	if (!LooksLikeObjectPointer(instance->m_pEntity))
	{
		RemoveScratchEntity(target);
		context.Fail("setup: the scratch entity carries no identity to mark");
		return;
	}
	unsigned char void_variant[64] = {0};
	const long long result = reinterpret_cast<AcceptInput_t>(
		Address("CEntityInstance_AcceptInput"))(target, "Kill", nullptr, nullptr,
		                                        void_variant, 0, nullptr);
	const bool marked = (instance->m_pEntity->m_flags & EF_MARKED_FOR_DELETE) != 0;
	RowDetail(context, "Kill on info_target %p -> %lld, EF_MARKED_FOR_DELETE %s", target,
		result, marked ? "set" : "not set");
	if (!marked)
	{
		context.Fail("behaviour: the entity was not marked for deletion; the address is "
		             "not AcceptInput");
	}
}

void GamedataSuite::VerifyHostSay(TestContext& context)
{
	// Needs the controller only; it speaks whatever state the pawn is in.
	if (bot_controller_ == nullptr)
	{
		context.SkipCall("signatures.Host_Say", "%s", BotMissingReason());
		return;
	}
	// Hand-built CCommand, as the engine's command path constructs it (convar.cpp's two-argument
	// constructor). The call returning is the evidence: the body walks argc/argv and the filter chain.
	// The two unknowns stay 0/nullptr, the values the detour records on live traffic.
	const char* argv[2] = {"say_team", "cs2sdktest gamedata sweep"};
	CCommand args(2, argv);
	reinterpret_cast<HostSayDirect_t>(Address("Host_Say"))(
		bot_controller_, args, true, 0, nullptr);
	RowDetail(context, "bot '%s' said \"%.63s\" in team chat (argc %d, arg0 \"%s\"), call "
	                   "returned", bot_name_.c_str(), args.Arg(1), args.ArgC(), args.Arg(0));
}

void GamedataSuite::VerifyFireOutputInternal(TestContext& context)
{
	// Build 25947352: with no connections the body reads output+8, finds null and returns its first
	// argument untouched; a wrong address cannot reproduce that under seven arguments.
	struct ZeroOutput
	{
		void* vtable;
		void* connections;
		void* desc;
	};
	ZeroOutput output{nullptr, nullptr, nullptr};

	// Null activator/caller and a null CVariant (the binary switches on value[8] only when firing,
	// which no connection means it never reads).
	void* returned = reinterpret_cast<FireOutputInternal_t>(
		Address("CEntityIOOutput_FireOutputInternal"))(
		&output, nullptr, nullptr, nullptr, 0.0f, nullptr, nullptr);
	RowDetail(context, "no connections: returned %p, passed %p", returned,
		static_cast<void*>(&output));
	// Returning the first argument is Itanium codegen (rdi still in rax at the early exit); MSVC makes
	// no such promise, so on Windows only the untouched object is evidence.
	if (CS2ST_WINDOWS == 0 && returned != &output)
	{
		context.Fail("behaviour: a zeroed CEntityIOOutput did not come back unchanged; the "
		             "address is not FireOutputInternal");
	}
	else if (output.vtable != nullptr || output.connections != nullptr || output.desc != nullptr)
	{
		context.Fail("behaviour: the call wrote into a zeroed CEntityIOOutput that has no "
		             "connections; the address is not FireOutputInternal");
	}
}

void GamedataSuite::VerifyGameSystemList(TestContext& context)
{
	// Names the instruction that walks the game-system list in InitAllSystems (mov r14,[rip+d];
	// test r14,r14); the global at +7+disp32 must be the list head.
	const auto* fn = static_cast<const unsigned char*>(
		Address("IGameSystem_InitAllSystems_pFirst"));
	std::int32_t disp = 0;
	std::memcpy(&disp, fn + 3, sizeof(disp));
	void* head = SlotAt(fn + 7 + disp, 0);

	RowDetail(context, "decode: global %p holds list head %p",
		static_cast<const void*>(fn + 7 + disp), head);
	if (head == nullptr)
	{
		context.Fail("decode: the game-system list head is null on a running server; the "
		             "decoded address is not the list head");
	}
	else if (!LooksLikeObjectPointer(head))
	{
		context.Fail("decode: the list head global holds something that is not a pointer");
	}
}

void GamedataSuite::VerifyNetworkStateChanged(TestContext& context)
{
	// NetworkStateChanged ends in a call through the entity's vtable slot vtables.SetStateChanged
	// names; the load's displacement is a second, independent statement of that slot number.
	constexpr std::size_t kDecodeWindow = 0x80;

	const TomlData::Entry* entry = data_.FindPlatform("vtables.SetStateChanged",
		CS2ST_WINDOWS != 0);
	if (entry == nullptr || !entry->is_number)
	{
		context.Fail("setup: vtables.SetStateChanged is missing from the file");
		return;
	}
	const auto* fn = static_cast<const unsigned char*>(Address("NetworkStateChanged"));

	// The first mov r64,[r64+disp32] (REX.W 8B, ModRM mod=10): earlier field reads fit a disp8, a
	// vtable slot past 15 does not. MSVC calls the slot directly (`jmp/call [r64+disp32]`, FF /2 or /4,
	// mod=10), so on Windows that form counts too.
	for (std::size_t i = 0; i + 8 <= kDecodeWindow; ++i)
	{
		std::size_t disp_at = 0;
		if ((fn[i] & 0xF8) == 0x48 && fn[i + 1] == 0x8B && (fn[i + 2] & 0xC0) == 0x80
			&& (fn[i + 2] & 0x07) != 0x04)
		{
			disp_at = i + 3;
		}
		else if (CS2ST_WINDOWS != 0)
		{
			const std::size_t op = ((fn[i] & 0xF0) == 0x40) ? i + 1 : i;
			const unsigned modrm = fn[op + 1];
			const unsigned reg = (modrm >> 3) & 0x07;
			if (fn[op] == 0xFF && (modrm & 0xC0) == 0x80 && (modrm & 0x07) != 0x04
				&& (reg == 2 || reg == 4))
			{
				disp_at = op + 2;
			}
		}
		if (disp_at == 0)
		{
			continue;
		}
		std::int32_t disp = 0;
		std::memcpy(&disp, fn + disp_at, sizeof(disp));
		RowDetail(context, "decode: +0x%zx loads vtable +0x%x = slot %d; "
		                   "vtables.SetStateChanged %lld",
			i, static_cast<unsigned>(disp), disp / 8, entry->number);
		if (disp % 8 != 0 || disp / 8 != entry->number)
		{
			context.Fail("decode: the slot the code calls and vtables.SetStateChanged disagree");
		}
		return;
	}
	RowDetail(context, "decode: no match in the first 0x%zx bytes", kDecodeWindow);
	context.Fail("decode: no vtable load found; the address is not NetworkStateChanged");
}

void GamedataSuite::VerifyNavMesh(TestContext& context)
{
	// The body is `cmp qword ptr [rip+disp32], 0 / setne / ret`: three opcode bytes, the disp32, then
	// the rest of the instruction (8 bytes on Windows, 7 on Linux), landing on the navmesh global.
	// This is the ecosystem's decode.
	void* fn_address = Address("CCSNavArea_IsValidNavMesh");
	const auto* fn = static_cast<const unsigned char*>(fn_address);
	std::int32_t disp = 0;
	std::memcpy(&disp, fn + 3, sizeof(disp));
	const unsigned char* slot = fn + disp + (CS2ST_WINDOWS ? 8 : 7);
	void* navmesh = SlotAt(slot, 0);

	if (navmesh != nullptr && !LooksLikeObjectPointer(navmesh))
	{
		RowDetail(context, "decode: global %p holds %p", static_cast<const void*>(slot), navmesh);
		context.Fail("decode: the navmesh global holds something that is not a pointer");
		return;
	}

	// Two independent readings of one fact: executing the stub, and reading the global it compares.
	const bool valid = reinterpret_cast<NavMeshBool_t>(fn_address)();
	RowDetail(context, "returned %s; global %p holds %p",
		valid ? "true" : "false", static_cast<const void*>(slot), navmesh);
	if ((navmesh != nullptr) != valid)
	{
		context.Fail("behaviour: the stub's answer and the global it reads disagree");
	}
}

bool GamedataSuite::SchemaOffset(const char* class_name, const char* field_name,
                                 std::size_t& offset)
{
	if (server_scope_ == nullptr)
	{
		return false;
	}
	SchemaMetaInfoHandle_t<CSchemaClassInfo> handle =
		server_scope_->FindDeclaredClass(class_name);
	CSchemaClassInfo* info = handle.Get();
	if (info == nullptr || info->m_pFields == nullptr)
	{
		return false;
	}
	for (int i = 0; i < static_cast<int>(info->m_nNumFields); ++i)
	{
		const SchemaClassFieldData_t& field = info->m_pFields[i];
		if (field.m_pName != nullptr && std::strcmp(field.m_pName, field_name) == 0)
		{
			offset = static_cast<std::size_t>(field.m_nSingleInheritanceOffset);
			return true;
		}
	}
	return false;
}

bool GamedataSuite::SchemaOffsetAny(const char* const* class_names,
                                    const char* field_name, std::size_t& offset)
{
	for (const char* const* name = class_names; *name != nullptr; ++name)
	{
		if (SchemaOffset(*name, field_name, offset))
		{
			return true;
		}
	}
	return false;
}

void GamedataSuite::VerifyTakeDamageHitGroup(TestContext& context, long long offset)
{
	// CSS's CTakeDamageInfo.GetHitGroup walks *(info+104) -> +16 -> +56. The oracle is TakeDamageOld
	// with that chain hand-built: the call must walk it without faulting and apply the damage (the
	// wound/impact pass reads chains of this shape at 104 -> 16 -> 52/56). The old observable, the
	// pawn's m_LastHitGroup, does not exist on this build (the field table has m_LastHitBox), so the
	// row proves the offset's shape rather than a propagation and reports whether a last-hit field moved.
	if (bot_pawn_ == nullptr)
	{
		context.SkipCall("offsets.CTakeDamageInfo_HitGroup", "%s | not run",
			BotMissingReason());
		return;
	}
	// CTakeDamageInfo is not a server-scope schema class on this build (the first live run failed at
	// this lookup), so m_flDamage is not read through the schema; the layout is documented in the
	// TakeDamageOld row. m_LastHitBox is read through the schema when present.
	std::size_t health_offset = 0;
	if (!SchemaOffset("CBaseEntity", "m_iHealth", health_offset))
	{
		context.Fail("setup: m_iHealth did not resolve through the schema");
		return;
	}
	std::size_t lasthit_offset = 0;
	const bool has_lasthit = SchemaOffsetAny(kLastHitGroupClasses, "m_LastHitBox",
		lasthit_offset);
	void* take_damage = Address("CBaseEntity_TakeDamageOld");
	if (take_damage == nullptr)
	{
		context.SkipCall("offsets.CTakeDamageInfo_HitGroup",
			"needs CBaseEntity_TakeDamageOld, which did not resolve");
		return;
	}

	// Constructor-built like the TakeDamageOld row, plus the hit-group chain at the offset key's
	// address: an end object whose +56 carries the hit group (1 is HEAD), reached through the +16 link.
	void* constructor = Address("CTakeDamageInfo_Constructor");
	if (constructor == nullptr)
	{
		context.SkipCall("offsets.CTakeDamageInfo_HitGroup",
			"needs CTakeDamageInfo_Constructor, which did not resolve");
		return;
	}
	unsigned char head_object[0x80] = {0};
	const std::int32_t head = 1;
	std::memcpy(head_object + 56, &head, sizeof(head));

	unsigned char info[0x200];
	std::memset(info, 0, sizeof(info));
	reinterpret_cast<void (*)(void*)>(constructor)(info);
	// Bot pawn as inflictor and attacker (a -1 inflictor trips the BUG() trap), as in the TakeDamageOld row.
	const float damage = 25.0f;
	const float position[3] = {1.0f, 1.0f, 1.0f};
	const std::uint32_t self = bot_pawn_->GetRefEHandle().ToInt();
	const std::uint32_t none = 0xFFFFFFFFu;
	const std::uint32_t flags = 0x100; // DFLAG_SUPPRESS_DAMAGE_MODIFICATION
	std::memcpy(info + 68, &damage, sizeof(damage));
	std::memcpy(info + 44, position, sizeof(position));
	std::memcpy(info + 112, &flags, sizeof(flags));
	std::memcpy(info + 56, &self, sizeof(self)); // inflictor
	std::memcpy(info + 60, &self, sizeof(self)); // attacker
	std::memcpy(info + 64, &none, sizeof(none)); // ability
	unsigned char chain[0x40] = {0};
	void* link = head_object;
	std::memcpy(chain + 16, &link, sizeof(link));
	void* chain_ptr = chain;
	std::memcpy(info + offset, &chain_ptr, sizeof(chain_ptr));

	const auto* pawn_bytes = reinterpret_cast<const unsigned char*>(bot_pawn_);
	std::int32_t health_before = 0;
	std::memcpy(&health_before, pawn_bytes + health_offset, sizeof(health_before));
	std::int32_t hit_before = 0;
	if (has_lasthit)
	{
		std::memcpy(&hit_before, pawn_bytes + lasthit_offset, sizeof(hit_before));
	}
	reinterpret_cast<TakeDamageOld_t>(take_damage)(bot_pawn_, info, nullptr, 0.0, 0.0f);
	std::int32_t hit_after = 0;
	if (has_lasthit)
	{
		std::memcpy(&hit_after, pawn_bytes + lasthit_offset, sizeof(hit_after));
	}
	std::int32_t health_after = 0;
	std::memcpy(&health_after, pawn_bytes + health_offset, sizeof(health_after));

	std::string lasthit_text = "(not in this build's schema)";
	if (has_lasthit)
	{
		lasthit_text = std::to_string(hit_before) + " -> " + std::to_string(hit_after);
	}
	RowDetail(context, "chain *(info+%lld) -> +16 -> +56 = hitgroup %d; health %d -> %d; "
	                   "m_LastHitBox %s", offset, head, health_before, health_after,
		lasthit_text.c_str());
	// The hard assertion is that the walk survives and the damage applies (a wrong offset faults
	// inside the guard). Whether the hit group propagates into a last-hit field is reported, not
	// asserted: it runs through more state than the offset names.
	if (health_after >= health_before)
	{
		context.Fail("behaviour: the pawn's health did not move; the chain may not have "
		             "been walked");
	}
	if (has_lasthit && hit_after != hit_before)
	{
		context.Detail("a last-hit field moved on the damage");
	}
}

bool GamedataSuite::FindBotPair(CEntityInstance*& controller, CEntityInstance*& pawn,
                                std::string& name)
{
	controller = nullptr;
	pawn = nullptr;
	name.clear();

	CGameEntitySystem* entity_system = GameEntitySystem();
	if (entity_system == nullptr)
	{
		return false;
	}

	// Fields go through the schema first, so a layout change skips the bot rows instead of misreading.
	std::size_t steamid_offset = 0;
	std::size_t hpawn_offset = 0;
	std::size_t name_offset = 0;
	if (!SchemaOffset("CBasePlayerController", "m_steamID", steamid_offset)
		|| !SchemaOffset("CBasePlayerController", "m_hPawn", hpawn_offset)
		|| !SchemaOffset("CBasePlayerController", "m_iszPlayerName", name_offset))
	{
		return false;
	}

	// Walks the active-entity chain by C++ class name (every controller's designer name is
	// cs_player_controller) and keeps the first fake client (m_steamID 0), preferring one with a
	// pawn (SourceTV is a fake client that never gets one).
	CEntityIdentity* scanned = entity_system->m_EntityList.m_pFirstActiveEntity;
	for (int walked = 0; scanned != nullptr && walked < 4096;
	     scanned = scanned->m_pNext, ++walked)
	{
		const char* cpp_name = (scanned->m_pClass != nullptr &&
		                       scanned->m_pClass->m_pClassInfo != nullptr)
			? scanned->m_pClass->m_pClassInfo->m_pszCPPClassname
			: nullptr;
		if (cpp_name == nullptr || std::strcmp(cpp_name, "CCSPlayerController") != 0
			|| (scanned->m_flags & EF_MARKED_FOR_DELETE) != 0)
		{
			continue;
		}
		CEntityInstance* candidate = scanned->m_pInstance;
		if (!LooksLikeObjectPointer(candidate))
		{
			continue;
		}
		const auto* bytes = reinterpret_cast<const unsigned char*>(candidate);

		std::uint64_t steam_id = 0;
		std::memcpy(&steam_id, bytes + steamid_offset, sizeof(steam_id));
		if (steam_id != 0)
		{
			continue;
		}

		std::uint32_t handle_bits = 0;
		std::memcpy(&handle_bits, bytes + hpawn_offset, sizeof(handle_bits));
		// An unspawned bot has an invalid handle: "found, pawn pending", not "no bot".
		CEntityInstance* resolved = (handle_bits == 0xFFFFFFFFu)
			? nullptr
			: entity_system->GetEntityInstance(CEntityHandle{handle_bits});
		if (resolved != nullptr && !LooksLikeObjectPointer(resolved))
		{
			resolved = nullptr;
		}

		// m_iszPlayerName is a fixed char[128]; copied bounded, quotes dropped.
		char player_name[128] = {0};
		std::memcpy(player_name, bytes + name_offset, sizeof(player_name) - 1);
		std::string candidate_name;
		for (const char* c = player_name; *c != '\0'; ++c)
		{
			if (*c != '"')
			{
				candidate_name.push_back(*c);
			}
		}
		if (candidate_name.empty())
		{
			continue;
		}

		if (controller == nullptr || (pawn == nullptr && resolved != nullptr))
		{
			controller = candidate;
			pawn = resolved;
			name = candidate_name;
		}
		if (pawn != nullptr)
		{
			break; // a spawned bot is the best there is
		}
	}
	return controller != nullptr;
}

CEntityInstance* GamedataSuite::FindEntityByCppClassname(const char* cpp_class_name)
{
	CGameEntitySystem* entity_system = GameEntitySystem();
	if (entity_system == nullptr)
	{
		return nullptr;
	}
	CEntityIdentity* scanned = entity_system->m_EntityList.m_pFirstActiveEntity;
	for (int walked = 0; scanned != nullptr && walked < 4096;
	     scanned = scanned->m_pNext, ++walked)
	{
		const char* cpp_name = (scanned->m_pClass != nullptr &&
		                       scanned->m_pClass->m_pClassInfo != nullptr)
			? scanned->m_pClass->m_pClassInfo->m_pszCPPClassname
			: nullptr;
		if (cpp_name != nullptr && std::strcmp(cpp_name, cpp_class_name) == 0
			&& (scanned->m_flags & EF_MARKED_FOR_DELETE) == 0)
		{
			return scanned->m_pInstance;
		}
	}
	return nullptr;
}

void GamedataSuite::ExerciseVtableSlots(TestContext& context)
{
	context.Note("[vtables] slot indexes, one row per key (two compared against "
	             "VtableIndexOf, eleven called for behaviour, one looked up in "
	             "engine2's RTTI, one retired to SKIP)");

	for (const std::string& table : data_.tables())
	{
		if (table.rfind(kVtablesPrefix, 0) != 0)
		{
			continue;
		}
		const std::string name = table.substr(std::strlen(kVtablesPrefix));

		CS2ST_CALL(context, table, {
			const TomlData::Entry* entry = data_.FindPlatform(table, CS2ST_WINDOWS != 0);
			if (entry == nullptr || !entry->is_number)
			{
				context.Fail("the key has no %s number in the file",
					CS2ST_WINDOWS ? "windows" : "linux");
				return;
			}

			// The two keys an SDK declaration can also compute: two independent sources, one number.
			std::int32_t sdk_index = -1;
			bool sdk_declared = false;
			if (table == kCheckTransmitTable)
			{
				sdk_index = VtableIndexOf(&ISource2GameEntities::CheckTransmit);
				sdk_declared = true;
			}
			else if (table == kAddResourceTable)
			{
				// The ecosystem's number is the one-argument AddResource of three overloads: MSVC
				// orders them by name in reverse declaration order (slot 2), Itanium keeps declaration
				// order (slot 0); matching the file's 2/0.
				const auto single_arg =
					static_cast<void (IEntityResourceManifest::*)(const char*)>(
						&IEntityResourceManifest::AddResource);
				sdk_index = VtableIndexOf(single_arg);
				sdk_declared = true;
			}

			if (sdk_declared)
			{
				context.Detail("gamedata %lld, GetVtableIndex %d", entry->number,
					static_cast<int>(sdk_index));
				if (sdk_index < 0)
				{
					context.Fail("the SDK member pointer did not decode to a slot");
				}
				else if (static_cast<long long>(sdk_index) != entry->number)
				{
					context.Fail("the SDK declaration and the gamedata disagree about this slot");
				}
			}
			else if (name == "GameEventManager")
			{
				context.SkipCall(table,
					"slot %lld, the ecosystem's ISource2Server route to "
					"IGameEventManager2 (return value minus 8); nothing consumes that "
					"route anymore, so the number is recorded but not decoded",
					entry->number);
			}
			else if (name == "CServerSideClient")
			{
				VerifyServerSideClientRtti(context, *entry);
			}
			else
			{
				// Slots no SDK declaration can compute are called as CounterStrikeSharp's wrappers call
				// them. VtableSlotInServer bounds-checks first. Each check names its own prerequisites, so
				// a row that needs no bot (Teleport, on a scratch entity) runs without one.
				const VerifierSlot verify_slot = FindSlotCheck(name);
				if (verify_slot == nullptr)
				{
					context.Detail("slot %lld (reported; no behaviour check is written for "
					               "this key)", entry->number);
					return;
				}
				(this->*verify_slot)(context, table, entry->number);
			}
		});
	}
}

// Call shapes are CounterStrikeSharp's, transcribed from its wrappers (CCSPlayerController.cs,
// CBasePlayerPawn.cs, CBaseEntity.cs, CCSPlayer_ItemServices.cs, CGameSceneNode.cs, dump.h).

GamedataSuite::VerifierSlot GamedataSuite::FindSlotCheck(const std::string& name)
{
	static const struct
	{
		const char* name;
		VerifierSlot verify;
	} kSlotChecks[] = {
		{"CCSPlayerController_ChangeTeam", &GamedataSuite::VerifyChangeTeamSlot},
		{"CCSPlayerController_Respawn", &GamedataSuite::VerifyRespawnSlot},
		{"CCSPlayer_ItemServices_GiveNamedItem", &GamedataSuite::VerifyGiveNamedItemSlot},
		{"CCSPlayer_ItemServices_DropActivePlayerWeapon",
		 &GamedataSuite::VerifyDropActiveWeaponSlot},
		{"CCSPlayer_ItemServices_RemoveWeapons", &GamedataSuite::VerifyRemoveWeaponsSlot},
		{"CGameSceneNode_GetSkeletonInstance", &GamedataSuite::VerifyGetSkeletonInstanceSlot},
		{"CCSGameRules_FindPickerEntity", &GamedataSuite::VerifyFindPickerEntitySlot},
		{"CBaseEntity_IsPlayerPawn", &GamedataSuite::VerifyIsPlayerPawnSlot},
		{"CBasePlayerPawn_CommitSuicide", &GamedataSuite::VerifyCommitSuicideSlot},
		{"CBaseEntity_Teleport", &GamedataSuite::VerifyTeleportSlot},
		{"SetStateChanged", &GamedataSuite::VerifySetStateChangedSlot},
	};

	for (const auto& check : kSlotChecks)
	{
		if (name == check.name)
		{
			return check.verify;
		}
	}
	return nullptr;
}

const char* GamedataSuite::BotMissingReason() const
{
	return bot_skip_reason_.empty() ? "needs a bot, and none is in the server"
	                                : bot_skip_reason_.c_str();
}

void* GamedataSuite::VtableSlotInServer(TestContext& context, const void* object,
                                        long long slot)
{
	const Module& server = context.GetModule("server");
	if (slot < 0)
	{
		context.Fail("setup: slot %lld is negative", slot);
		return nullptr;
	}
	const void* vtable = SlotAt(object, 0);
	if (!InModule(server, vtable))
	{
		context.Fail("setup: the object's vtable is not inside %s; it is not a server "
		             "object", server.name().c_str());
		return nullptr;
	}
	void* fn = SlotAt(vtable, static_cast<std::size_t>(slot) * sizeof(void*));
	if (!InModule(server, fn))
	{
		context.Fail("behaviour: slot %lld points outside %s; the slot index is past the "
		             "table", slot, server.name().c_str());
		return nullptr;
	}
	// Names the function the slot landed on, not whatever signature row wrote last.
	char location[64];
	std::snprintf(location, sizeof(location), "server+0x%zx",
		static_cast<std::size_t>(static_cast<const unsigned char*>(fn)
			- static_cast<const unsigned char*>(server.base())));
	row_location_ = location;
	return fn;
}

void GamedataSuite::VerifyChangeTeamSlot(TestContext& context, const std::string& table,
                                         long long slot)
{
	// CSS's ForceChangeTeam (controller, team): "the player will remain alive and keep their weapons".
	// Same oracle as the SwitchTeam row: m_iTeamNum is input and assertion.
	if (bot_controller_ == nullptr)
	{
		context.SkipCall(table, "slot %lld | %s", slot, BotMissingReason());
		return;
	}
	std::size_t team_offset = 0;
	if (!SchemaOffset("CBaseEntity", "m_iTeamNum", team_offset))
	{
		context.Fail("setup: CBaseEntity.m_iTeamNum did not resolve through the schema");
		return;
	}
	void* fn = VtableSlotInServer(context, bot_controller_, slot);
	if (fn == nullptr)
	{
		return;
	}
	const auto change_team = reinterpret_cast<SwitchTeam_t>(fn);

	auto* bytes = reinterpret_cast<unsigned char*>(bot_controller_);
	const std::uint8_t before = bytes[team_offset];
	const std::uint8_t target = (before == 3) ? 2 : 3;
	change_team(bot_controller_, target);
	const std::uint8_t after = bytes[team_offset];
	if (after != before && (before == 2 || before == 3))
	{
		change_team(bot_controller_, before);
	}
	const std::uint8_t restored = bytes[team_offset];

	RowDetail(context, "controller team %u -> %u (asked %u) -> restored %u",
		before, after, target, restored);
	if (after != target)
	{
		context.Fail("behaviour: m_iTeamNum did not follow the call; the slot is not "
		             "ChangeTeam");
	}
}

void GamedataSuite::VerifyRespawnSlot(TestContext& context, const std::string& table,
                                      long long slot)
{
	// CSS calls SetPawn first ("the Call To Arms update appears to have invalidated the need for
	// CCSPlayerPawn_Respawn"), then the slot. Build 25947352: the slot is CCSPlayerController::Respawn
	// (server+0x153d9c0), which resets the death state and ends in the pawn's Respawn (pawn vtable +3272).
	// A live pawn passes any pointer-shaped slot, so the bot is killed first through
	// vtables.CBasePlayerPawn_CommitSuicide ((true, true) as that row), death confirmed via
	// m_lifeState; the oracle is a dead pawn (m_lifeState != 0) reading alive (0, health > 0) after
	// the call. The bot leaves the row alive.
	if (bot_controller_ == nullptr || bot_pawn_ == nullptr)
	{
		context.SkipCall(table, "slot %lld | %s", slot, BotMissingReason());
		return;
	}
	std::size_t health_offset = 0;
	std::size_t life_offset = 0;
	std::size_t pawn_offset = 0;
	if (!SchemaOffset("CBaseEntity", "m_iHealth", health_offset)
	    || !SchemaOffset("CBaseEntity", "m_lifeState", life_offset)
	    || !SchemaOffset("CBasePlayerController", "m_hPawn", pawn_offset))
	{
		context.Fail("setup: m_iHealth, m_lifeState or m_hPawn did not resolve through the "
		             "schema");
		return;
	}
	const auto set_pawn = reinterpret_cast<SetPawn_t>(Address("CBasePlayerController_SetPawn"));
	if (set_pawn == nullptr)
	{
		context.SkipCall(table, "slot %lld | needs CBasePlayerController_SetPawn, which did "
		                        "not resolve", slot);
		return;
	}
	// The kill uses the CommitSuicide slot, bounds-checked by hand: a bad suicide slot is a missing
	// prerequisite of this row, not a finding against it.
	const TomlData::Entry* suicide_entry = data_.FindPlatform(
		"vtables.CBasePlayerPawn_CommitSuicide", CS2ST_WINDOWS != 0);
	const Module& server = context.GetModule("server");
	void* suicide_fn = nullptr;
	if (suicide_entry != nullptr && suicide_entry->is_number && suicide_entry->number >= 0)
	{
		const void* pawn_vtable = SlotAt(bot_pawn_, 0);
		if (InModule(server, pawn_vtable))
		{
			suicide_fn = SlotAt(pawn_vtable,
				static_cast<std::size_t>(suicide_entry->number) * sizeof(void*));
			if (!InModule(server, suicide_fn))
			{
				suicide_fn = nullptr;
			}
		}
	}
	if (suicide_fn == nullptr)
	{
		context.SkipCall(table, "slot %lld | needs vtables.CBasePlayerPawn_CommitSuicide to "
		                        "kill the bot first, and that slot is not usable", slot);
		return;
	}
	void* fn = VtableSlotInServer(context, bot_controller_, slot);
	if (fn == nullptr)
	{
		return;
	}
	const auto respawn = reinterpret_cast<void (*)(void*)>(fn);

	const auto* pawn_bytes = reinterpret_cast<const unsigned char*>(bot_pawn_);
	const auto read_life = [&]() {
		std::uint8_t life = 0;
		std::memcpy(&life, pawn_bytes + life_offset, sizeof(life));
		return life;
	};
	const auto read_health = [&]() {
		std::int32_t health = 0;
		std::memcpy(&health, pawn_bytes + health_offset, sizeof(health));
		return health;
	};

	if (read_life() == 0)
	{
		reinterpret_cast<void (*)(void*, bool, bool)>(suicide_fn)(bot_pawn_, true, true);
	}
	const std::uint8_t dead_life = read_life();
	const std::int32_t dead_health = read_health();
	if (dead_life == 0)
	{
		context.SkipCall(table, "slot %lld | the bot did not die on CommitSuicide (health %d, "
		                        "m_lifeState 0); there is nothing to respawn", slot, dead_health);
		return;
	}

	// CSS's sequence: SetPawn with the controller's own pawn (its Respawn wrapper's first line), then the slot.
	set_pawn(bot_controller_, bot_pawn_, false, false, false, false);
	respawn(bot_controller_);

	const std::uint8_t life = read_life();
	const std::int32_t health = read_health();
	std::uint32_t hpawn = 0;
	std::memcpy(&hpawn, reinterpret_cast<const unsigned char*>(bot_controller_) + pawn_offset,
		sizeof(hpawn));
	RowDetail(context, "killed first: health %d, m_lifeState %u -> after the slot: health %d, "
	                   "m_lifeState %u, m_hPawn 0x%08x", dead_health, dead_life, health, life,
		hpawn);
	if (life != 0 || health <= 0)
	{
		// The bot stays dead: later rows must not treat it as live.
		bot_pawn_dead_ = true;
		context.Fail("behaviour: the dead pawn did not come back alive; the slot is not "
		             "Respawn");
	}
}

void GamedataSuite::VerifyGiveNamedItemSlot(TestContext& context, const std::string& table,
                                            long long slot)
{
	// CSS's GiveNamedItem<T> (itemServices, item): the two-argument shape the signature row's
	// eight-argument call forwards to. The weapon stays in the arsenal for the DropActivePlayerWeapon row.
	if (bot_pawn_dead_)
	{
		context.SkipCall(table, "slot %lld | %s", slot, kBotPawnDeadReason);
		return;
	}
	if (item_services_ == nullptr)
	{
		context.SkipCall(table, "slot %lld | the bot pawn's m_pItemServices did not resolve",
			slot);
		return;
	}
	void* fn = VtableSlotInServer(context, item_services_, slot);
	if (fn == nullptr)
	{
		return;
	}
	void* weapon = reinterpret_cast<void* (*)(void*, const char*)>(fn)(
		item_services_, "weapon_ak47");
	if (weapon == nullptr)
	{
		RowDetail(context, "weapon_ak47 -> (nil); buy or round rules may have refused");
		context.Suspect("behaviour: no entity came back through the slot");
		return;
	}
	CEntityIdentity* identity = static_cast<CEntityInstance*>(weapon)->m_pEntity;
	const char* designer = LooksLikeObjectPointer(identity) ? identity->GetClassname() : nullptr;
	RowDetail(context, "weapon_ak47 -> entity %p (%s)", weapon,
		designer != nullptr ? designer : "no identity");
	if (designer == nullptr || std::strcmp(designer, "weapon_ak47") != 0)
	{
		context.Fail("behaviour: the entity that came back is not a weapon_ak47; the slot "
		             "is not GiveNamedItem");
		return;
	}
}

void GamedataSuite::VerifyDropActiveWeaponSlot(TestContext& context, const std::string& table,
                                               long long slot)
{
	// CSS's DropActivePlayerWeapon (itemServices, activeWeapon, dropMomentum): taken on the item
	// services; the weapon is the pawn's current m_hActiveWeapon, never one chosen out of band (the
	// first run dropped a never-equipped AK and the handle did not move). The third argument was once
	// passed uninitialized (CSS #1407); the fix passes a zeroed Vector, so one is passed here.
	if (bot_pawn_ == nullptr)
	{
		context.SkipCall(table, "slot %lld | %s", slot, BotMissingReason());
		return;
	}
	if (bot_pawn_dead_)
	{
		context.SkipCall(table, "slot %lld | %s", slot, kBotPawnDeadReason);
		return;
	}
	if (item_services_ == nullptr)
	{
		context.SkipCall(table, "slot %lld | the bot pawn's m_pItemServices did not resolve",
			slot);
		return;
	}
	std::size_t weaponservices_offset = 0;
	if (!SchemaOffsetAny(kItemServicesClasses, "m_pWeaponServices", weaponservices_offset))
	{
		context.Fail("setup: m_pWeaponServices did not resolve through the schema");
		return;
	}
	void* weapon_services = SlotAt(bot_pawn_, weaponservices_offset);
	if (!LooksLikeObjectPointer(weapon_services))
	{
		context.Fail("setup: the pawn's m_pWeaponServices is not a pointer");
		return;
	}
	std::size_t active_offset = 0;
	if (!SchemaOffset("CPlayer_WeaponServices", "m_hActiveWeapon", active_offset))
	{
		context.Fail("setup: CPlayer_WeaponServices.m_hActiveWeapon did not resolve through "
		             "the schema");
		return;
	}
	const auto read_active = [&]() {
		std::uint32_t bits = 0;
		std::memcpy(&bits, reinterpret_cast<const unsigned char*>(weapon_services)
			+ active_offset, sizeof(bits));
		return bits;
	};
	const std::uint32_t before = read_active();
	if (before == 0xFFFFFFFFu)
	{
		context.SkipCall(table, "slot %lld | the bot holds no active weapon; nothing to drop",
			slot);
		return;
	}
	CGameEntitySystem* entity_system = GameEntitySystem();
	void* active = (entity_system != nullptr)
		? entity_system->GetEntityInstance(CEntityHandle{before})
		: nullptr;
	if (!LooksLikeObjectPointer(active))
	{
		context.SkipCall(table, "slot %lld | m_hActiveWeapon 0x%08x did not resolve to an "
		                        "entity", slot, before);
		return;
	}
	void* fn = VtableSlotInServer(context, item_services_, slot);
	if (fn == nullptr)
	{
		return;
	}
	// A zeroed Vector as the drop momentum, the #1407 fix's shape.
	const float zero_momentum[3] = {0.0f, 0.0f, 0.0f};
	reinterpret_cast<void (*)(void*, void*, const void*)>(fn)(item_services_, active,
	                                                          zero_momentum);
	const std::uint32_t after = read_active();

	RowDetail(context, "active weapon %p (handle 0x%08x) dropped through the item services, "
	                   "m_hActiveWeapon -> 0x%08x", active, before, after);
	if (after == before)
	{
		context.Suspect("behaviour: the active weapon handle did not move on the drop");
	}
}

void GamedataSuite::VerifyRemoveWeaponsSlot(TestContext& context, const std::string& table,
                                            long long slot)
{
	// CSS's RemoveWeapons (itemServices). The oracle is the active-weapon handle: valid (not
	// 0xFFFFFFFF) while held, invalid after the strip. A bot holding nothing cannot tell the slot
	// apart, so that state is a skip, never a pass.
	if (bot_pawn_ == nullptr)
	{
		context.SkipCall(table, "slot %lld | %s", slot, BotMissingReason());
		return;
	}
	if (bot_pawn_dead_)
	{
		context.SkipCall(table, "slot %lld | %s", slot, kBotPawnDeadReason);
		return;
	}
	if (item_services_ == nullptr)
	{
		context.SkipCall(table, "slot %lld | the bot pawn's m_pItemServices did not resolve",
			slot);
		return;
	}
	std::size_t weaponservices_offset = 0;
	std::size_t active_offset = 0;
	if (!SchemaOffsetAny(kItemServicesClasses, "m_pWeaponServices", weaponservices_offset)
	    || !SchemaOffset("CPlayer_WeaponServices", "m_hActiveWeapon", active_offset))
	{
		context.Fail("setup: m_pWeaponServices or m_hActiveWeapon did not resolve through "
		             "the schema");
		return;
	}
	void* weapon_services = SlotAt(bot_pawn_, weaponservices_offset);
	if (!LooksLikeObjectPointer(weapon_services))
	{
		context.Fail("setup: the pawn's m_pWeaponServices is not a pointer");
		return;
	}
	void* fn = VtableSlotInServer(context, item_services_, slot);
	if (fn == nullptr)
	{
		return;
	}
	const auto read_active = [&]() {
		std::uint32_t bits = 0;
		std::memcpy(&bits, reinterpret_cast<const unsigned char*>(weapon_services)
			+ active_offset, sizeof(bits));
		return bits;
	};

	const std::uint32_t before = read_active();
	if (before == 0xFFFFFFFFu)
	{
		context.SkipCall(table, "%s | slot %lld | the bot holds no active weapon; the strip "
		                        "has nothing to remove, so it proves nothing",
			row_location_.c_str(), slot);
		return;
	}
	reinterpret_cast<void (*)(void*)>(fn)(item_services_);
	const std::uint32_t after = read_active();

	RowDetail(context, "m_hActiveWeapon 0x%08x -> 0x%08x", before, after);
	if (after != 0xFFFFFFFFu)
	{
		context.Fail("behaviour: a held weapon survived the strip; the slot is not "
		             "RemoveWeapons");
	}
}

void GamedataSuite::VerifyGetSkeletonInstanceSlot(TestContext& context, const std::string& table,
                                                  long long slot)
{
	// CSS's CGameSceneNode.SkeletonInstance: a checked downcast (build 25947352): CGameSceneNode's
	// own slot returns null (server+0xa5c590, `xor eax,eax; ret`), CSkeletonInstance's override returns
	// `this` (server+0xa5c5f0). Asked twice: the bot pawn's node (a CSkeletonInstance) must answer
	// itself; a spawned info_target's node (a plain CGameSceneNode) must answer null.
	if (bot_pawn_ == nullptr)
	{
		context.SkipCall(table, "slot %lld | %s", slot, BotMissingReason());
		return;
	}
	std::size_t body_offset = 0;
	std::size_t node_offset = 0;
	if (!SchemaOffset("CBaseEntity", "m_CBodyComponent", body_offset)
	    || !SchemaOffset("CBodyComponent", "m_pSceneNode", node_offset))
	{
		context.Fail("setup: m_CBodyComponent or CBodyComponent.m_pSceneNode did not "
		             "resolve through the schema");
		return;
	}
	const auto scene_node = [&](void* entity) -> void* {
		void* body = SlotAt(entity, body_offset);
		return LooksLikeObjectPointer(body) ? SlotAt(body, node_offset) : nullptr;
	};
	void* pawn_node = scene_node(bot_pawn_);
	if (!LooksLikeObjectPointer(pawn_node))
	{
		context.Fail("setup: the pawn has no scene node (m_CBodyComponent -> m_pSceneNode)");
		return;
	}
	void* scratch = CreateScratchEntity(true);
	if (scratch == nullptr)
	{
		context.Fail("setup: UTIL_CreateEntityByName(info_target) returned no entity");
		return;
	}
	void* point_node = scene_node(scratch);
	if (!LooksLikeObjectPointer(point_node))
	{
		RemoveScratchEntity(scratch);
		context.Fail("setup: the info_target has no scene node (m_CBodyComponent -> "
		             "m_pSceneNode)");
		return;
	}
	void* point_fn = VtableSlotInServer(context, point_node, slot);
	void* pawn_fn = (point_fn != nullptr) ? VtableSlotInServer(context, pawn_node, slot) : nullptr;
	if (pawn_fn == nullptr)
	{
		RemoveScratchEntity(scratch);
		return;
	}
	void* pawn_answer = reinterpret_cast<void* (*)(void*)>(pawn_fn)(pawn_node);
	void* point_answer = reinterpret_cast<void* (*)(void*)>(point_fn)(point_node);
	RemoveScratchEntity(scratch);

	RowDetail(context, "pawn node %p -> %p (itself expected); info_target node %p -> %p "
	                   "(nil expected)", pawn_node, pawn_answer, point_node, point_answer);
	if (pawn_answer != pawn_node)
	{
		context.Fail("behaviour: the pawn's skeleton node did not answer itself; the slot is "
		             "not GetSkeletonInstance");
	}
	else if (point_answer != nullptr)
	{
		context.Fail("behaviour: a point entity's plain scene node answered a skeleton; the "
		             "slot is not GetSkeletonInstance");
	}
}

void GamedataSuite::VerifyFindPickerEntitySlot(TestContext& context, const std::string& table,
                                               long long slot)
{
	// CSS's FindPickerEntity (gamerules, controller, filter, ...). Body (build 25947352,
	// server+0x19a37e0): traces from the pawn's eye, and on a miss walks the entity list around the end
	// point; every candidate goes through the filter's slot 0 and a rejected one is never returned.
	// The PickerProbe filter is the oracle: it answers yes on one call, no on the next. Accepting, the
	// slot must return an entity it was offered; rejecting, null; and it must consult the probe either
	// way. The gamerules object is the TerminateRound row's.
	if (bot_controller_ == nullptr)
	{
		context.SkipCall(table, "slot %lld | %s", slot, BotMissingReason());
		return;
	}
	std::size_t gamerules_offset = 0;
	if (!SchemaOffset("CCSGameRulesProxy", "m_pGameRules", gamerules_offset))
	{
		context.Fail("setup: CCSGameRulesProxy.m_pGameRules did not resolve through the "
		             "schema");
		return;
	}
	CEntityInstance* proxy = FindEntityByCppClassname("CCSGameRulesProxy");
	if (proxy == nullptr)
	{
		context.Fail("setup: no CCSGameRulesProxy entity in the list");
		return;
	}
	void* gamerules = SlotAt(proxy, gamerules_offset);
	if (!LooksLikeObjectPointer(gamerules))
	{
		context.Fail("setup: the proxy's m_pGameRules is not a pointer");
		return;
	}
	void* fn = VtableSlotInServer(context, gamerules, slot);
	if (fn == nullptr)
	{
		return;
	}
	const auto find_picker =
		reinterpret_cast<void* (*)(void*, void*, void*, double, double)>(fn);
	PickerProbe probe{kPickerProbeVtable};
	const auto pick = [&](bool answer, int& calls, bool& overflowed) {
		g_picker_answer = answer;
		g_picker_calls = 0;
		g_picker_seen_count = 0;
		void* picked = find_picker(gamerules, bot_controller_, &probe, 0.0, 0.0);
		calls = g_picker_calls;
		overflowed = g_picker_calls > kPickerSeenMax;
		return picked;
	};

	int accept_calls = 0;
	bool accept_overflowed = false;
	void* accepted = pick(true, accept_calls, accept_overflowed);
	bool offered = false;
	for (int i = 0; i < g_picker_seen_count; ++i)
	{
		offered = offered || g_picker_seen[i] == accepted;
	}
	const char* designer = nullptr;
	if (LooksLikeObjectPointer(accepted))
	{
		CEntityIdentity* identity = static_cast<CEntityInstance*>(accepted)->m_pEntity;
		designer = LooksLikeObjectPointer(identity) ? identity->GetClassname() : nullptr;
	}
	int reject_calls = 0;
	bool reject_overflowed = false;
	void* rejected = pick(false, reject_calls, reject_overflowed);

	RowDetail(context, "probe accepting: %d candidate(s), -> %p (%s, %s); probe rejecting: %d "
	                   "candidate(s), -> %p (nil expected)", accept_calls, accepted,
		designer != nullptr ? designer : "nil", offered ? "one it offered" : "NOT offered",
		reject_calls, rejected);
	if (accept_calls == 0 || reject_calls == 0)
	{
		context.Fail("behaviour: the slot never consulted the filter; the slot is not "
		             "FindPickerEntity");
	}
	else if (accepted == nullptr)
	{
		context.Fail("behaviour: the filter accepted every candidate and nothing came back; "
		             "the slot is not FindPickerEntity");
	}
	else if (!offered && !accept_overflowed)
	{
		context.Fail("behaviour: the slot returned %p, which it never offered the filter; the "
		             "slot is not FindPickerEntity", accepted);
	}
	else if (rejected != nullptr)
	{
		context.Fail("behaviour: the filter rejected every candidate and %p came back anyway; "
		             "the slot is not FindPickerEntity", rejected);
	}
	else if (!offered)
	{
		context.Suspect("behaviour: the returned entity was past the probe's %d-entry record; "
		                "whether it was offered is unknown", kPickerSeenMax);
	}
}

void GamedataSuite::VerifyIsPlayerPawnSlot(TestContext& context, const std::string& table,
                                           long long slot)
{
	// CSS's dump.h CALL_VIRTUAL(bool, offset, this): a bot pawn must answer true and a spawned info_target false.
	if (bot_pawn_ == nullptr)
	{
		context.SkipCall(table, "slot %lld | %s", slot, BotMissingReason());
		return;
	}
	void* scratch = CreateScratchEntity(true);
	if (scratch == nullptr)
	{
		context.Fail("setup: UTIL_CreateEntityByName(info_target) returned no entity");
		return;
	}
	void* pawn_fn = VtableSlotInServer(context, bot_pawn_, slot);
	void* scratch_fn = (pawn_fn != nullptr)
		? VtableSlotInServer(context, scratch, slot) : nullptr;
	const bool pawn_answer = (pawn_fn != nullptr)
		? reinterpret_cast<bool (*)(void*)>(pawn_fn)(bot_pawn_) : false;
	const bool scratch_answer = (scratch_fn != nullptr)
		? reinterpret_cast<bool (*)(void*)>(scratch_fn)(scratch) : false;
	RemoveScratchEntity(scratch);
	RowDetail(context, "bot pawn -> %s, info_target -> %s", pawn_answer ? "true" : "false",
		scratch_answer ? "true" : "false");
	if (!pawn_answer || scratch_answer)
	{
		context.Fail("behaviour: pawn/other answers are wrong; the slot is not IsPlayerPawn");
	}
}

void GamedataSuite::VerifyCommitSuicideSlot(TestContext& context, const std::string& table,
                                            long long slot)
{
	// CSS's CommitSuicide (pawn, explode, force): the TestPlugin passes (true, true); the first live
	// run passed (false, false) and the health did not move. The oracle is health and life state: the
	// bot must end up dead. An already-dead pawn (health 0, non-zero m_lifeState) would pass for any
	// slot, so that state is a skip.
	if (bot_pawn_ == nullptr)
	{
		context.SkipCall(table, "slot %lld | %s", slot, BotMissingReason());
		return;
	}
	if (bot_pawn_dead_)
	{
		context.SkipCall(table, "slot %lld | %s", slot, kBotPawnDeadReason);
		return;
	}
	std::size_t health_offset = 0;
	std::size_t life_offset = 0;
	if (!SchemaOffset("CBaseEntity", "m_iHealth", health_offset)
	    || !SchemaOffset("CBaseEntity", "m_lifeState", life_offset))
	{
		context.Fail("setup: m_iHealth or m_lifeState did not resolve through the schema");
		return;
	}
	void* fn = VtableSlotInServer(context, bot_pawn_, slot);
	if (fn == nullptr)
	{
		return;
	}
	std::int32_t before = 0;
	std::memcpy(&before, reinterpret_cast<const unsigned char*>(bot_pawn_) + health_offset,
		sizeof(before));
	std::uint8_t life_before = 0;
	std::memcpy(&life_before, reinterpret_cast<const unsigned char*>(bot_pawn_) + life_offset,
		sizeof(life_before));
	if (before <= 0 || life_before != 0)
	{
		bot_pawn_dead_ = true;
		context.SkipCall(table, "%s | slot %lld | the pawn is already dead (health %d, "
		                        "m_lifeState %u); a death proves nothing", row_location_.c_str(),
			slot, before, life_before);
		return;
	}
	reinterpret_cast<void (*)(void*, bool, bool)>(fn)(bot_pawn_, true, true);
	std::int32_t after = 0;
	std::memcpy(&after, reinterpret_cast<const unsigned char*>(bot_pawn_) + health_offset,
		sizeof(after));
	std::uint8_t life = 0;
	std::memcpy(&life, reinterpret_cast<const unsigned char*>(bot_pawn_) + life_offset,
		sizeof(life));

	RowDetail(context, "bot health %d -> %d, m_lifeState %u", before, after, life);
	if (after > 0 && life == 0)
	{
		context.Suspect("behaviour: the pawn is still alive after CommitSuicide; round rules "
		                "may defer the death");
	}
	// Dead or dying: no later row may use it as a live bot pawn.
	bot_pawn_dead_ = true;
}

void GamedataSuite::VerifyTeleportSlot(TestContext& context, const std::string& table,
                                       long long slot)
{
	// CSS's Teleport (entity, origin, angle, velocity), on a scratch entity (TestPlugin's css_teleportup
	// moves a pawn 100 units up). The oracle is the scene node's m_vecAbsOrigin: moved, then moved back.
	// Needs no bot.
	(void)table;
	std::size_t body_offset = 0;
	std::size_t node_offset = 0;
	std::size_t origin_offset = 0;
	if (!SchemaOffset("CBaseEntity", "m_CBodyComponent", body_offset)
	    || !SchemaOffset("CBodyComponent", "m_pSceneNode", node_offset)
	    || !SchemaOffset("CGameSceneNode", "m_vecAbsOrigin", origin_offset))
	{
		context.Fail("setup: the scene-node origin chain did not resolve through the schema");
		return;
	}
	void* entity = CreateScratchEntity(true);
	if (entity == nullptr)
	{
		context.Fail("setup: UTIL_CreateEntityByName(info_target) returned no entity");
		return;
	}
	void* body = SlotAt(entity, body_offset);
	void* node = LooksLikeObjectPointer(body) ? SlotAt(body, node_offset) : nullptr;
	if (!LooksLikeObjectPointer(node))
	{
		RemoveScratchEntity(entity);
		context.Fail("setup: the scratch entity has no scene node to read the origin from");
		return;
	}
	void* fn = VtableSlotInServer(context, entity, slot);
	if (fn == nullptr)
	{
		RemoveScratchEntity(entity);
		return;
	}
	const auto teleport = reinterpret_cast<void (*)(void*, const void*, void*, void*)>(fn);
	const auto read_origin = [&](float out[3]) {
		std::memcpy(out, reinterpret_cast<const unsigned char*>(node) + origin_offset,
			3 * sizeof(float));
	};

	float before[3] = {0};
	read_origin(before);
	float moved[3] = {before[0], before[1], before[2] + 100.0f};
	teleport(entity, moved, nullptr, nullptr);
	float after[3] = {0};
	read_origin(after);
	teleport(entity, before, nullptr, nullptr);
	float restored[3] = {0};
	read_origin(restored);
	RemoveScratchEntity(entity);

	RowDetail(context, "origin z %.1f -> %.1f (asked +100) -> restored %.1f", before[2],
		after[2], restored[2]);
	if (std::fabs(after[2] - before[2] - 100.0f) > 0.5f)
	{
		context.Fail("behaviour: the origin did not follow the teleport; the slot is not "
		             "Teleport");
	}
}

void GamedataSuite::VerifySetStateChangedSlot(TestContext& context, const std::string& table,
                                              long long slot)
{
	// CBaseEntity's SetStateChanged(entity, NetworkStateChangedData*), the slot every
	// NetworkStateChanged call ends in (build 25947352: server+0xa3dcf0). Its whole-entity branch (the
	// data's first dword 0, no offset list) ORs 3 into the transmit component's state word, or, while
	// the component is mid-serialisation, sets its deferred byte instead; a component whose disabled
	// byte is set ignores the call. The component is CBaseEntity.m_NetworkTransmitComponent (schema);
	// the member offsets inside it are the binary's.
	// Row: on a spawned info_target both observables are cleared, the slot is called with a zeroed
	// change record, and one must have moved; they are restored afterwards. The NetworkStateChanged
	// signature row decodes the same slot number from its caller: two readings, one number.
	// Offsets inside the component: the Windows body (server+0x1553c0) ORs into entity+440, sets
	// entity+445 and reads entity+448 with the component at entity+56, i.e. 384/389/392; Linux uses
	// 728/733/736. Same 5/3 spacing.
	constexpr std::size_t kStateWord = CS2ST_WINDOWS ? 384 : 728;    // |= 3 on a whole-entity change
	constexpr std::size_t kDeferredByte = CS2ST_WINDOWS ? 389 : 733; // = 1 while the component is busy
	constexpr std::size_t kDisabledByte = CS2ST_WINDOWS ? 392 : 736; // set: the call is a no-op
	std::size_t component_offset = 0;
	if (!SchemaOffset("CBaseEntity", "m_NetworkTransmitComponent", component_offset))
	{
		context.Fail("setup: CBaseEntity.m_NetworkTransmitComponent did not resolve through "
		             "the schema");
		return;
	}
	void* entity = CreateScratchEntity(true);
	if (entity == nullptr)
	{
		context.Fail("setup: UTIL_CreateEntityByName(info_target) returned no entity");
		return;
	}
	auto* component = static_cast<unsigned char*>(entity) + component_offset;
	if (component[kDisabledByte] != 0)
	{
		RemoveScratchEntity(entity);
		context.SkipCall(table, "slot %lld | the scratch entity's transmit component is "
		                        "disabled; the call would be a no-op", slot);
		return;
	}
	void* fn = VtableSlotInServer(context, entity, slot);
	if (fn == nullptr)
	{
		RemoveScratchEntity(entity);
		return;
	}

	std::uint32_t saved_word = 0;
	std::memcpy(&saved_word, component + kStateWord, sizeof(saved_word));
	const unsigned char saved_deferred = component[kDeferredByte];
	const std::uint32_t cleared_word = saved_word & ~3u;
	std::memcpy(component + kStateWord, &cleared_word, sizeof(cleared_word));
	component[kDeferredByte] = 0;

	// As the game's own callers build it on the stack (0x40 bytes); all zero is the whole-entity
	// change with no name, file or line for the debug record.
	unsigned char change[0x40] = {0};
	reinterpret_cast<void (*)(void*, void*)>(fn)(entity, change);

	std::uint32_t word = 0;
	std::memcpy(&word, component + kStateWord, sizeof(word));
	const unsigned char deferred = component[kDeferredByte];
	std::memcpy(component + kStateWord, &saved_word, sizeof(saved_word));
	component[kDeferredByte] = saved_deferred;
	RemoveScratchEntity(entity);

	RowDetail(context, "info_target transmit component (+%zu): state 0x%08x -> 0x%08x after the "
	                   "call (bits 0x3 expected), deferred byte %u", component_offset,
		cleared_word, word, deferred);
	if ((word & 3u) != 3u && deferred != 1)
	{
		context.Fail("behaviour: neither the state word nor the deferred byte moved on a "
		             "whole-entity change; the slot is not SetStateChanged");
	}
}

void GamedataSuite::VerifyServerSideClientRtti(TestContext& context, const TomlData::Entry& entry)
{
	// Not a slot: CSS passes this number to its RTTI FindVirtualTable(engine2, "CServerSideClient",
	// offset) to pick the vtable whose offset-to-top (Itanium) / complete-object-locator offset (MSVC)
	// it names. The row runs that lookup against engine2's RTTI: the typeinfo must exist, exactly one
	// vtable with this offset must hang off it, and its first slot must be engine2 code.
	const Module& engine = context.GetModule("engine2");
	if (!engine.IsValid())
	{
		context.Fail("setup: engine2 is not loaded");
		return;
	}
	const std::vector<ByteRange> ranges = ReadableRanges(engine);

	struct Vtable
	{
		long long offset;
		const void* address_point;
	};
	std::vector<Vtable> vtables;

#if CS2ST_WINDOWS
	// MSVC: the TypeDescriptor carries the decorated name at +16; each vtable is preceded by a pointer
	// to its complete object locator {signature 1, offset, cdOffset, TypeDescriptor rva, ClassHierarchy
	// rva, self rva} (x64).
	static const char kTypeName[] = ".?AVCServerSideClient@@";
	const auto* base = static_cast<const unsigned char*>(engine.base());
	const std::vector<const unsigned char*> names = FindStrings(ranges, kTypeName);
	for (const unsigned char* name : names)
	{
		const std::uint32_t descriptor_rva = static_cast<std::uint32_t>(name - 16 - base);
		for (const ByteRange& range : ranges)
		{
			for (std::size_t i = 0; i + 24 <= range.size; i += 4)
			{
				std::uint32_t col[6];
				std::memcpy(col, range.begin + i, sizeof(col));
				const std::uint32_t self_rva = static_cast<std::uint32_t>(range.begin + i - base);
				if (col[0] != 1 || col[3] != descriptor_rva || col[5] != self_rva)
				{
					continue;
				}
				for (const unsigned char* ref : FindPointerRefs(ranges, range.begin + i))
				{
					if (InModule(engine, SlotAt(ref, 8)))
					{
						vtables.push_back({static_cast<long long>(col[1]), ref + 8});
					}
				}
			}
		}
	}
#else
	// Itanium: the typeinfo's +8 points at the mangled name; each vtable is {offset-to-top, typeinfo*,
	// slot 0, ...}. A derived typeinfo also points at its bases' typeinfo, so a reference counts as a
	// vtable only when the word before is an offset-to-top (zero or small negative) and the word after
	// is code. The name is matched with its terminator ("P16CServerSideClient" may share the bytes but
	// its typeinfo points at its own first byte); the length prefix is the identifier's length (17).
	// Build 25947352: engine2 carries two vtables, offset-to-top 0 (primary) and -48 (base subobject at +48).
	static const char kTypeName[] = "17CServerSideClient";
	const std::vector<const unsigned char*> names = FindStrings(ranges, kTypeName);
	for (const unsigned char* name : names)
	{
		for (const unsigned char* name_ref : FindPointerRefs(ranges, name))
		{
			const unsigned char* typeinfo = name_ref - 8;
			for (const unsigned char* ref : FindPointerRefs(ranges, typeinfo))
			{
				std::intptr_t ott = 0;
				std::memcpy(&ott, ref - 8, sizeof(ott));
				if (ott > 0 || ott < -0x100000 || !InModule(engine, SlotAt(ref, 8)))
				{
					continue;
				}
				vtables.push_back({static_cast<long long>(ott), ref + 8});
			}
		}
	}
#endif

	std::string found;
	int matches = 0;
	const void* matched = nullptr;
	for (const Vtable& vtable : vtables)
	{
		found += (found.empty() ? "" : ", ") + std::to_string(vtable.offset);
		if (vtable.offset == entry.number)
		{
			++matches;
			matched = vtable.address_point;
		}
	}
	if (names.empty() || vtables.empty())
	{
		context.Detail("engine2 RTTI: %zu name string(s), %zu vtable(s) for %s",
			names.size(), vtables.size(), kTypeName);
		context.Fail("decode: engine2 carries no vtable for CServerSideClient; the lookup "
		             "this number feeds finds nothing");
		return;
	}
	context.Detail("engine2 RTTI %s: vtable offsets {%s}; gamedata %lld -> %s%p", kTypeName,
		found.c_str(), entry.number, matches == 1 ? "vtable " : "", matched);
	if (matches == 0)
	{
		context.Fail("decode: no CServerSideClient vtable has offset %lld; the lookup this "
		             "number feeds finds nothing", entry.number);
	}
	else if (matches > 1)
	{
		context.Fail("decode: %d CServerSideClient vtables have offset %lld; the lookup is "
		             "ambiguous", matches, entry.number);
	}
}

void GamedataSuite::ExerciseStructOffsets(TestContext& context)
{
	context.Note("[offsets] byte offsets, one row per key (two against offsetof, one "
	             "behavioural)");

	const std::string entity_system = "offsets.GameEntitySystem";
	CS2ST_CALL(context, entity_system, {
		const TomlData::Entry* entry = data_.FindPlatform("offsets.GameEntitySystem",
			CS2ST_WINDOWS != 0);
		if (entry == nullptr || !entry->is_number)
		{
			context.Fail("the key is missing from the file");
			return;
		}

		// The SDK's GameEntitySystem() accessor reads this member, so offsetof and the ecosystem's
		// number are two descriptions sharing no code.
		const std::size_t sdk_offset =
			offsetof(CGameResourceService, m_pEntityResourceManifestHandler);
		context.Detail("gamedata %lld, offsetof %zu", entry->number, sdk_offset);
		if (static_cast<long long>(sdk_offset) != entry->number)
		{
			context.Fail("the SDK declaration and the gamedata disagree; every plugin "
			             "reading this offset reads the wrong bytes");
			return;
		}

		if (resource_service_ == nullptr)
		{
			context.Detail("gamedata %lld, offsetof %zu; no live service object to read",
				entry->number, sdk_offset);
			return;
		}
		void* at_offset = SlotAt(resource_service_, sdk_offset);
		context.Detail("gamedata %lld, offsetof %zu; live object reads %p", entry->number,
			sdk_offset, at_offset);
		if (!LooksLikeObjectPointer(at_offset))
		{
			context.Fail("the offset reads a non-pointer from the live service object; the "
			             "declaration has drifted from the binary");
		}
	});

	const std::string player_slot = "offsets.CheckTransmitPlayerSlot";
	CS2ST_CALL(context, player_slot, {
		const TomlData::Entry* entry = data_.FindPlatform("offsets.CheckTransmitPlayerSlot",
			CS2ST_WINDOWS != 0);
		if (entry == nullptr || !entry->is_number)
		{
			context.Fail("the key is missing from the file");
			return;
		}
		const std::size_t sdk_offset = offsetof(CCheckTransmitInfo, m_nPlayerSlot);
		context.Detail("gamedata %lld, offsetof %zu", entry->number, sdk_offset);
		if (static_cast<long long>(sdk_offset) != entry->number)
		{
			context.Fail("the SDK declaration and the gamedata disagree; every "
			             "CheckTransmit hook reads the wrong field");
		}
	});

	CS2ST_CALL(context, std::string("offsets.CTakeDamageInfo_HitGroup"), {
		const TomlData::Entry* entry = data_.FindPlatform("offsets.CTakeDamageInfo_HitGroup",
			CS2ST_WINDOWS != 0);
		if (entry == nullptr || !entry->is_number)
		{
			context.Fail("the key is missing from the file");
			return;
		}
		VerifyTakeDamageHitGroup(context, entry->number);
	});
}

} // namespace cs2st
