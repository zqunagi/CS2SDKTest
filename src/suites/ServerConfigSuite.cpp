#include "suites/ServerConfigSuite.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <appframework/iappsystem.h>
#include <const.h>
#include <engine2/isource2serverconfig.h>
#include <icvar.h>
#include <interfaces/interfaces.h>
#include <steam/steamuniverse.h>
#include <tier0/buffer_string.h>
#include <tier0/convar.h>
#include <tier0/utlstring.h>
#include <tier0/utlvector.h>

#include "core/Log.h"
#include "testkit/PrivateField.h"

// CUtlString::Get() folds null and empty together; m_pString distinguishes
// "callee did not write" from "callee wrote an empty list".
CS2ST_PRIVATE_FIELD(kUtlStringM_pString, CUtlString, char*, m_pString);

namespace cs2st
{
namespace
{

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

const char* LoopModeName(HostStateLoopModeType_t mode)
{
	switch (mode)
	{
		case HOST_STATE_LOOP_MODE_IDLE:             return "IDLE";
		case HOST_STATE_LOOP_MODE_GAME:             return "GAME";
		case HOST_STATE_LOOP_MODE_SOURCETV_RELAY:   return "SOURCETV_RELAY";
		default:                                    return "<out of range>";
	}
}

// The out-parameters are real objects inside the guarded body, not fake pointers,
// so a crash in the row is attributable to the callee.
void ProbeLoopMode(TestContext& context, ISource2ServerConfig* config,
                   HostStateLoopModeType_t mode)
{
	// Built outside the macro argument: a comma in a CS2ST_CALL target splits the macro arguments.
	char label[96];
	std::snprintf(label, sizeof(label),
		"ISource2ServerConfig::GetHostStateLoopModeInfo [%s]", LoopModeName(mode));

	CS2ST_CALL(context, label, {
		CUtlString loop_mode_name;
		KeyValues* loop_mode_options = nullptr;
		config->GetHostStateLoopModeInfo(mode, loop_mode_name, &loop_mode_options);
		context.Detail("-> name \"%s\", options %p",
			loop_mode_name.Get() != nullptr ? loop_mode_name.Get() : "(null)",
			static_cast<void*>(loop_mode_options));
	});
}

/**
 * ICvar as a tool, not a subject (ConVarSuite owns it): the tick-rate convar
 * is the second source for the tick-interval cross-check. tier0 first then
 * anywhere, mirroring the lookup order the other "tool" uses share.
 */
ICvar* Cvar(TestContext& context)
{
	ICvar* cvar = static_cast<ICvar*>(
		context.QueryInterface("tier0", CVAR_INTERFACE_VERSION));
	if (cvar == nullptr)
	{
		cvar = static_cast<ICvar*>(context.QueryInterfaceAnywhere(CVAR_INTERFACE_VERSION));
	}
	return cvar;
}

/**
 * Reads a convar's value as text into `out`. False when ICvar, the convar or
 * its data is unavailable - the caller then records the row without an oracle.
 */
bool ReadConVarString(TestContext& context, const char* name, CBufferStringN<256>& out)
{
	ICvar* cvar = Cvar(context);
	if (cvar == nullptr)
	{
		return false;
	}
	ConVarRefAbstract ref(cvar->FindConVar(name, true));
	if (!ref.IsConVarDataAvailable())
	{
		return false;
	}
	ref.GetValueAsString(out);
	return true;
}

} // namespace

bool ServerConfigSuite::Acquire(TestContext& context)
{
	config_ = static_cast<ISource2ServerConfig*>(
		context.QueryInterface("server", INTERFACEVERSION_SERVERCONFIG));

	if (config_ == nullptr)
	{
		const Module& server_module = context.GetModule("server");
		if (!server_module.IsValid())
		{
			context.UnavailableCall("ISource2ServerConfig", "the server module is not loaded");
		}
		else
		{
			context.UnavailableCall("ISource2ServerConfig",
				"server is loaded but does not answer '%s'",
				INTERFACEVERSION_SERVERCONFIG);
		}
		return false;
	}

	context.Note("interface at %p (%s)", static_cast<void*>(config_),
		INTERFACEVERSION_SERVERCONFIG);
	return true;
}

void ServerConfigSuite::ExerciseCalls(TestContext& context)
{
	ExerciseAppSystem(context);
	ExerciseConfigQueries(context);
	ExerciseTailSlots(context);
	NoteSideEffectingCalls(context);
}

void ServerConfigSuite::ExerciseAppSystem(TestContext& context)
{
	context.Note("[IAppSystem] base slots - if these are wrong, nothing below means anything");

	CS2ST_CALL(context, "IAppSystem::GetTier", {
		const AppSystemTier_t tier = config_->GetTier();
		// Compared as int: the enum's underlying type may be unsigned.
		const int tier_value = static_cast<int>(tier);
		context.Detail("-> %s (%d)", TierName(tier), tier_value);
		if (tier_value < 0 || tier_value > static_cast<int>(APP_SYSTEM_TIER_OTHER))
		{
			context.Fail("tier %d is outside the enum; slot 7 is probably not GetTier",
				tier_value);
		}
	});

	CS2ST_CALL(context, "IAppSystem::IsSingleton", {
		const bool singleton = config_->IsSingleton();
		context.Detail("-> %s", singleton ? "true" : "false");
		if (!singleton)
		{
			context.Fail("the server config is a singleton; false here suggests a "
			             "slot shift");
		}
	});

	CS2ST_CALL(context, "IAppSystem::GetBuildType", {
		const BuildType_t build = config_->GetBuildType();
		context.Detail("-> %d", static_cast<int>(build));
		if (build != kBuildTypeRelease)
		{
			context.Fail("expected kBuildTypeRelease (%d)", static_cast<int>(kBuildTypeRelease));
		}
	});

	CS2ST_CALL(context, "IAppSystem::GetDependencies", {
		const AppSystemInfo_t* deps = config_->GetDependencies();
		if (deps == nullptr)
		{
			context.Detail("-> none");
			return;
		}

		// Capped so a garbage pointer cannot turn into a hang.
		int count = 0;
		while (count < 64 && deps[count].m_pModuleName != nullptr)
		{
			++count;
		}
		context.Detail("-> %p, %d entr%s%s", static_cast<const void*>(deps),
			count, count == 1 ? "y" : "ies", count == 64 ? " (capped)" : "");
		for (int i = 0; i < count && i < 16; ++i)
		{
			context.Detail("   [%d] module \"%s\", interface \"%s\"", i,
				deps[i].m_pModuleName,
				deps[i].m_pInterfaceName != nullptr ? deps[i].m_pInterfaceName : "(null)");
		}
	});

	CS2ST_CALL(context, "IAppSystem::QueryInterface", {
		void* self = config_->QueryInterface(INTERFACEVERSION_SERVERCONFIG);
		context.Detail("-> %p%s", self,
			(self == static_cast<void*>(config_)) ? " (itself)" : "");
		// Recorded, not judged: this is the AppSystem-internal lookup, not the
		// CreateInterface one; observed to return null for its own version string here.
	});

	CS2ST_CALL(context, "IAppSystem::QueryInterface (unknown name)", {
		void* none = config_->QueryInterface("CS2SDKTestNoSuchInterface001");
		context.Detail("-> %p", none);
		if (none != nullptr)
		{
			context.Suspect("an interface name nobody registered resolved to a pointer");
		}
	});

	context.SkipCall("IAppSystem::Connect", "would re-run game DLL startup");
	context.SkipCall("IAppSystem::Init", "would re-run game DLL startup");
	context.SkipCall("IAppSystem::Reconnect", "would rebind engine interfaces");
	context.SkipCall("IAppSystem::PreShutdown", "would begin game DLL shutdown");
	context.SkipCall("IAppSystem::Shutdown", "would shut the game DLL down");
	context.SkipCall("IAppSystem::Disconnect", "would tear down game DLL interfaces");
}

void ServerConfigSuite::ExerciseConfigQueries(TestContext& context)
{
	context.Note("[ISource2ServerConfig] the startup questions; the tick interval "
	             "is what NetworkServerSuite's GetTime formula consumes");

	CS2ST_CALL(context, "ISource2ServerConfig::GetGameDescription", {
		const char* description = config_->GetGameDescription();
		context.Detail("-> \"%s\"", description != nullptr ? description : "(null)");
		if (description == nullptr)
		{
			// Not Fail: the SDK only promises "a string describing the .dll".
			context.Suspect("no game description; the browser list shows one");
		}
	});

	CS2ST_CALL(context, "ISource2ServerConfig::GetNetworkVersion", {
		// No second source for this number in the SDK: recorded, not judged.
		const int version = config_->GetNetworkVersion();
		context.Detail("-> %d", version);
	});

	CS2ST_CALL(context, "ISource2ServerConfig::GetPlayerLimits", {
		// Seeded negative so "did not write" differs from "wrote a zero".
		int min_players = -31337;
		int max_players = -31337;
		int default_max = -31337;
		bool is_multiplayer = false;
		config_->GetPlayerLimits(min_players, max_players, default_max, is_multiplayer);
		context.Detail("-> min %d, max %d, default %d, multiplayer %s",
			min_players, max_players, default_max,
			is_multiplayer ? "yes" : "no");

		const bool wrote_counts =
			min_players != -31337 && max_players != -31337 && default_max != -31337;
		if (!wrote_counts)
		{
			context.Fail("at least one limit out-parameter was not written");
			return;
		}
		if (min_players < 1 || max_players < 1 || default_max < 1)
		{
			context.Fail("a player limit below 1 is not a limit the engine can act on");
		}
		else if (min_players > ABSOLUTE_PLAYER_LIMIT || max_players > ABSOLUTE_PLAYER_LIMIT
			|| default_max > ABSOLUTE_PLAYER_LIMIT)
		{
			context.Fail("a player limit above ABSOLUTE_PLAYER_LIMIT (%d) exceeds the "
			             "engine-wide slot budget", ABSOLUTE_PLAYER_LIMIT);
		}
		else
		{
			// The SDK calls min "lower bound for same", so min <= max is part of the declaration.
			if (min_players > max_players)
			{
				context.Fail("minplayers %d is above maxplayers %d; it is declared as "
				             "the lower bound", min_players, max_players);
			}
			if (default_max < min_players || default_max > max_players)
			{
				context.Suspect("defaultMaxPlayers %d is outside [%d, %d]",
					default_max, min_players, max_players);
			}
		}

		// A static-configuration getter must repeat; a change means an out-parameter was uninitialised.
		int min2 = -31337;
		int max2 = -31337;
		int def2 = -31337;
		bool multi2 = false;
		config_->GetPlayerLimits(min2, max2, def2, multi2);
		if (min2 != min_players || max2 != max_players || def2 != default_max
			|| multi2 != is_multiplayer)
		{
			context.Suspect("a second GetPlayerLimits call answered differently "
			                "(min %d, max %d, default %d, multiplayer %s)",
				min2, max2, def2, multi2 ? "yes" : "no");
		}
	});

	CS2ST_CALL(context, "ISource2ServerConfig::GetMaxSplitscreenPlayers", {
		const int splits = config_->GetMaxSplitscreenPlayers();
		context.Detail("-> %d", splits);
		// 1 == "no splits", which the SDK documents as the expected value on CS2.
		if (splits < 1 || splits > ABSOLUTE_PLAYER_LIMIT)
		{
			context.Fail("a splitscreen slot count outside [1, %d] is not a count",
				ABSOLUTE_PLAYER_LIMIT);
		}
	});

	CS2ST_CALL(context, "ISource2ServerConfig::GetMaxHumanPlayers", {
		const int humans = config_->GetMaxHumanPlayers();
		// The SDK documents -1 as "can't determine or don't care".
		context.Detail("-> %d%s", humans, humans == -1 ? " (can't determine)" : "");
		if (humans != -1 && (humans < 1 || humans > ABSOLUTE_PLAYER_LIMIT))
		{
			context.Fail("a human-slot count outside {-1} ∪ [1, %d] is not a count "
			             "this SDK describes", ABSOLUTE_PLAYER_LIMIT);
		}
		else if (humans != -1)
		{
			// Second path: GetPlayerLimits' maxplayers. The SDK does not say the two share a
			// source, so a contradiction is Suspect.
			int min_players = 0;
			int max_players = 0;
			int default_max = 0;
			bool is_multiplayer = false;
			config_->GetPlayerLimits(min_players, max_players, default_max, is_multiplayer);
			if (humans > max_players)
			{
				context.Suspect("%d human slots exceeds GetPlayerLimits maxplayers %d",
					humans, max_players);
			}
		}
	});

	CS2ST_CALL(context, "ISource2ServerConfig::ShouldNotifyLocalClientConnectionStateChanges", {
		context.Detail("-> %s",
			config_->ShouldNotifyLocalClientConnectionStateChanges() ? "true" : "false");
	});

	// One row per mode: a fault mid-loop would abandon the remaining iterations without rows.
	ProbeLoopMode(context, config_, HOST_STATE_LOOP_MODE_IDLE);
	ProbeLoopMode(context, config_, HOST_STATE_LOOP_MODE_GAME);
	ProbeLoopMode(context, config_, HOST_STATE_LOOP_MODE_SOURCETV_RELAY);

	CS2ST_CALL(context, "ISource2ServerConfig::GetConVarPrefixesToResetToDefaults", {
		CUtlString prefixes;
		config_->GetConVarPrefixesToResetToDefaults(prefixes);
		// Raw m_pString: null means never written, "" means the callee ran with nothing to say.
		const std::size_t m_pString_offset =
			PrivateFieldOffset<kUtlStringM_pString>(&prefixes);
		if (m_pString_offset == static_cast<std::size_t>(-1))
		{
			context.Detail("-> \"%s\" (m_pString unreachable: field not captured)",
				prefixes.Get());
			return;
		}
		const char* raw = nullptr;
		std::memcpy(&raw, reinterpret_cast<const unsigned char*>(&prefixes)
			+ m_pString_offset, sizeof(raw));
		context.Detail("-> \"%s\" (m_pString %p, %s)",
			raw != nullptr ? raw : "",
			static_cast<const void*>(raw),
			raw == nullptr ? "not written" : "written");
		if (raw == nullptr)
		{
			// Not Fail: the SDK promises nothing about the value, and the engine may have no prefixes.
			context.Suspect("the out-parameter was not written; an empty reset "
			                "list would have been a written empty string");
		}
	});

	CS2ST_CALL(context, "ISource2ServerConfig::AllowDedicatedServers", {
		// Metamod's loader intercepts this interface's Connect() and consults this method;
		// on a dedicated server the public universe must be allowed.
		const bool allowed = config_->AllowDedicatedServers(k_EUniversePublic);
		context.Detail("-> %s for k_EUniversePublic", allowed ? "true" : "false");
		if (!allowed)
		{
			context.Fail("the game DLL does not allow dedicated servers in the public "
			             "universe, yet this sweep is running on one");
		}
	});

	// Which universes a build accepts is policy: recorded, not judged.
	CS2ST_CALL(context, "ISource2ServerConfig::AllowDedicatedServers [k_EUniverseBeta]", {
		context.Detail("-> %s", config_->AllowDedicatedServers(k_EUniverseBeta) ? "true" : "false");
	});
	CS2ST_CALL(context, "ISource2ServerConfig::AllowDedicatedServers [k_EUniverseInternal]", {
		context.Detail("-> %s", config_->AllowDedicatedServers(k_EUniverseInternal) ? "true" : "false");
	});
	CS2ST_CALL(context, "ISource2ServerConfig::AllowDedicatedServers [k_EUniverseDev]", {
		context.Detail("-> %s", config_->AllowDedicatedServers(k_EUniverseDev) ? "true" : "false");
	});

	CS2ST_CALL(context, "ISource2ServerConfig::AllowSaveRestore", {
		context.Detail("-> %s", config_->AllowSaveRestore() ? "true" : "false");
	});
}

void ServerConfigSuite::ExerciseTailSlots(TestContext& context)
{
	CS2ST_CALL(context, "ISource2ServerConfig::ShouldSendSerializedEntities [slot 22, bool]", {
		context.Detail("-> %s", config_->ShouldSendSerializedEntities() ? "true" : "false");
	});

	CS2ST_CALL(context, "ISource2ServerConfig::IsCommandQueueEnabled [slot 23, bool]", {
		const bool enabled = config_->IsCommandQueueEnabled();
		context.Detail("-> %s", enabled ? "true" : "false");

		// Second path: the cq_enable convar the implementation reads. The SDK
		// does not state the link (it came from reversing), so Suspect.
		CBufferStringN<256> value(false);
		if (ReadConVarString(context, "cq_enable", value))
		{
			const bool convar_on = std::atoi(value.Get()) != 0
				|| std::strcmp(value.Get(), "true") == 0;
			context.Detail("   cq_enable \"%s\"", value.Get());
			if (convar_on != enabled)
			{
				context.Suspect("IsCommandQueueEnabled and cq_enable disagree");
			}
		}
		else
		{
			context.Detail("   cq_enable is not readable; no second path");
		}
	});

	// Slots 23/24 (command queue): the implementations read cq_enable / cq_dilation_percentage
	// through holders near unk_29B3800 / unk_29B37F0; the probe returned the convar defaults
	// (true / 5.0). The other tail slots are byte-identical mov eax,1 stubs.
	// A wrong slot mapping reads a stale XMM0, so the raw bits go into the detail:
	// 0x00000000 means the callee never touched XMM0.
	CS2ST_CALL(context, "ISource2ServerConfig::GetCommandQueueDilationPercentage [slot 24, float]", {
		const float value = config_->GetCommandQueueDilationPercentage();
		unsigned int bits = 0;
		std::memcpy(&bits, &value, sizeof(bits));
		context.Detail("-> %f (bits 0x%08X)", value, bits);

		CBufferStringN<256> text(false);
		if (ReadConVarString(context, "cq_dilation_percentage", text))
		{
			const double convar_value = std::atof(text.Get());
			context.Detail("   cq_dilation_percentage \"%s\"", text.Get());
			if (std::fabs(convar_value - static_cast<double>(value)) > 0.001)
			{
				context.Suspect("GetCommandQueueDilationPercentage %f and "
				                "cq_dilation_percentage %f disagree",
					static_cast<double>(value), convar_value);
			}
		}
		else
		{
			context.Detail("   cq_dilation_percentage is not readable; no second path");
		}
	});

	CS2ST_CALL(context, "ISource2ServerConfig::ShouldMapCommandChangeLevel [slot 25, bool]", {
		context.Detail("-> %s", config_->ShouldMapCommandChangeLevel() ? "true" : "false");
	});

	CS2ST_CALL(context, "ISource2ServerConfig::ShouldAllocateNewClients [slot 26, bool]", {
		context.Detail("-> %s", config_->ShouldAllocateNewClients() ? "true" : "false");
	});

	CS2ST_CALL(context, "ISource2ServerConfig::Uses64TickInterval [slot 27, bool]", {
		context.Detail("-> %s", config_->Uses64TickInterval() ? "true" : "false");
	});

	// Slot 28 resolves GameEventSystem through the caller's factory (cached in a libserver.so
	// global), then registers this DLL's game events (sub_1779D60 tail); the probe returned 0x1.
	// Observed idempotent with a warm cache; called with engine2's own factory.
	const Module& engine_module = context.GetModule("engine2");
	if (!engine_module.IsValid() || engine_module.factory() == nullptr)
	{
		context.UnavailableCall("ISource2ServerConfig::InitGameEvents [slot 28]",
			"the engine2 module or its CreateInterface factory is not available");
	}
	else
	{
		const CreateInterfaceFn factory =
			reinterpret_cast<CreateInterfaceFn>(engine_module.factory());
		CS2ST_CALL(context, "ISource2ServerConfig::InitGameEvents [slot 28, bool]", {
			const bool ok = config_->InitGameEvents(factory);
			context.Detail("-> %s (engine2 factory %p)", ok ? "true" : "false",
				reinterpret_cast<void*>(factory));
			if (!ok)
			{
				context.Suspect("the registration hook reported failure with the "
				                "engine's own factory");
			}
		});
	}
}

void ServerConfigSuite::NoteSideEffectingCalls(TestContext& context)
{
	context.SkipCall("ISource2ServerConfig::OnClientFullyConnect",
		"an engine-to-game callback; calling it would tell the game a client "
		"finished connecting when none did");
}

} // namespace cs2st
