#ifndef CS2SDKTEST_SUITES_GAMEDATASUITE_H_
#define CS2SDKTEST_SUITES_GAMEDATASUITE_H_

#include <cstddef>
#include <map>
#include <string>

#include "core/Platform.h"
#include "core/TomlData.h"
#include "testkit/ITestSuite.h"

class CCommand;
class CEntityInstance;
class CSchemaSystemTypeScope;
class ISchemaSystem;
class IVEngineServer2;

namespace cs2st
{

class GamedataSuite : public ITestSuite
{
public:
	const char* Id() const override { return "gamedata"; }
	const char* DisplayName() const override { return "gamedata / signatures / vtable slots"; }
	const char* Description() const override
	{
		return "The out-of-band data plugins resolve: signature scans, slot indexes, offsets";
	}

	bool Acquire(TestContext& context) override;
	void ExerciseCalls(TestContext& context) override;

private:
	struct ScanHit
	{
		const void* address = nullptr;
		std::size_t rva = 0;
		std::size_t pattern_bytes = 0;
		std::string error; // empty on a single, clean match
	};

	using Verifier = void (GamedataSuite::*)(TestContext&);

	using VerifierSlot = void (GamedataSuite::*)(TestContext&, const std::string&, long long);

	// Either a verifier or, for keys with no safe call, the reason the row is scan-only.
	struct SignatureCheck
	{
		const char* name;
		unsigned needs;
		Verifier verify;
		const char* scan_only_reason;
	};

	// Null for an unknown key.
	static const SignatureCheck* FindCheck(const std::string& name);

	ScanHit ScanSignature(TestContext& context, const std::string& table);

	// A failed scan fails the row, a missing prerequisite skips the behaviour, otherwise the verifier decides.
	void ExerciseSignatureRow(TestContext& context, const std::string& table);

	const char* MissingPrerequisite(unsigned needs) const;

	void* Address(const char* name) const;

	void RowDetail(TestContext& context, const char* format, ...) CS2ST_PRINTF_FMT(3, 4);

	// Spawned only when DispatchSpawn resolved.
	void* CreateScratchEntity(bool spawn, const char* classname = "info_target");
	void RemoveScratchEntity(void* entity);

	void* LookupAk47VData();

	// A bot's pawn is made by the controller's think a frame after bot_add, so a sweep cannot add
	// a bot and use it in the same call. With no bot present this queues one 'bot_add t', left in
	// place, and the bot rows skip; starting the server with `+bot_quota 1` avoids that.
	void PrepareBot(TestContext& context);

	void VerifyClientPrintAll(TestContext& context);
	void VerifyClientPrint(TestContext& context);
	void VerifySwitchTeam(TestContext& context);
	void VerifySetPawn(TestContext& context);
	void VerifyPostThink(TestContext& context);
	void VerifyEventManagerInit(TestContext& context);
	void VerifyGiveNamedItem(TestContext& context);
	void VerifyUtilRemove(TestContext& context);
	void VerifySetModel(TestContext& context);
	void VerifyCanUse(TestContext& context);
	void VerifyCanAcquire(TestContext& context);
	void VerifyWeaponData(TestContext& context);
	void VerifyTerminateRound(TestContext& context);
	void VerifyCreateEntityByName(TestContext& context);
	void VerifyDispatchSpawn(TestContext& context);
	void VerifyEmitSoundFilter(TestContext& context);
	void VerifyAddEntityIOEvent(TestContext& context);
	void VerifyLegacyListener(TestContext& context);
	void VerifyRemovePlayerItem(TestContext& context);
	void VerifyTakeDamageOld(TestContext& context);
	void VerifyTakeDamageInfoConstructor(TestContext& context);
	void VerifyEndTouch(TestContext& context);
	void VerifyStartTouch(TestContext& context);
	void VerifyAcceptInput(TestContext& context);
	void VerifyHostSay(TestContext& context);
	void VerifyFireOutputInternal(TestContext& context);
	void VerifyGameSystemList(TestContext& context);
	void VerifyNetworkStateChanged(TestContext& context);
	void VerifyNavMesh(TestContext& context);

	// False when either name does not resolve; behaviour checks then skip rather than guess.
	bool SchemaOffset(const char* class_name, const char* field_name,
	                  std::size_t& offset);
	bool SchemaOffsetAny(const char* const* class_names, const char* field_name,
	                     std::size_t& offset);

	// Bots are CCSPlayerController entities with a zero m_steamID. `pawn` stays null until the bot has spawned.
	bool FindBotPair(CEntityInstance*& controller, CEntityInstance*& pawn, std::string& name);

	// Matches the C++ class name, not the designer name EntityInstanceByClassIter_t uses.
	CEntityInstance* FindEntityByCppClassname(const char* cpp_class_name);

	void ExerciseVtableSlots(TestContext& context);

	// Null unless the slot's pointer lands inside the server module: a stale slot number past the
	// table end must not be called. Every behavioural vtable row goes through here first.
	void* VtableSlotInServer(TestContext& context, const void* object, long long slot);

	VerifierSlot FindSlotCheck(const std::string& name);

	const char* BotMissingReason() const;

	void VerifyChangeTeamSlot(TestContext& context, const std::string& table, long long slot);
	void VerifyRespawnSlot(TestContext& context, const std::string& table, long long slot);
	void VerifyGiveNamedItemSlot(TestContext& context, const std::string& table, long long slot);
	void VerifyDropActiveWeaponSlot(TestContext& context, const std::string& table,
	                                long long slot);
	void VerifyRemoveWeaponsSlot(TestContext& context, const std::string& table, long long slot);
	void VerifyGetSkeletonInstanceSlot(TestContext& context, const std::string& table,
	                                   long long slot);
	void VerifyFindPickerEntitySlot(TestContext& context, const std::string& table,
	                                long long slot);
	void VerifyIsPlayerPawnSlot(TestContext& context, const std::string& table, long long slot);
	void VerifyCommitSuicideSlot(TestContext& context, const std::string& table, long long slot);
	void VerifyTeleportSlot(TestContext& context, const std::string& table, long long slot);
	void VerifySetStateChangedSlot(TestContext& context, const std::string& table,
	                               long long slot);

	// vtables.CServerSideClient is not a slot but the vtable discriminator CSS's RTTI lookup takes;
	// requires exactly one CServerSideClient vtable in engine2's RTTI.
	void VerifyServerSideClientRtti(TestContext& context, const TomlData::Entry& entry);

	void ExerciseStructOffsets(TestContext& context);
	void VerifyTakeDamageHitGroup(TestContext& context, long long offset);

	TomlData data_;
	bool data_loaded_ = false;

	void* resource_service_ = nullptr;

	// ServerCommand is the bot_add route; null is not fatal.
	IVEngineServer2* engine_ = nullptr;

	ISchemaSystem* schema_ = nullptr;
	CSchemaSystemTypeScope* server_scope_ = nullptr;
	std::string server_scope_key_;

	// By key name (no "signatures." prefix); filled before any row is written so a row can call
	// another key's function. Reset on every run.
	std::map<std::string, ScanHit> scans_;

	std::string row_location_;

	CEntityInstance* bot_controller_ = nullptr;
	CEntityInstance* bot_pawn_ = nullptr;
	std::string bot_name_;

	std::string bot_skip_reason_;

	void* item_services_ = nullptr;

	void* weapon_ = nullptr;

	bool bot_pawn_dead_ = false;

	bool signatures_verified_ = false;
};

} // namespace cs2st

#endif /* CS2SDKTEST_SUITES_GAMEDATASUITE_H_ */
