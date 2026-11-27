/**
 * Library entry point. The library is injected into cs2 before the engine loads anything (LD_PRELOAD
 * on Linux; on Windows cst_run.exe starts cs2.exe suspended with this DLL in its import table, via
 * Detours), so Start() only starts a worker thread. The worker waits for the server module, finds
 * ISource2Server::GameFrame in the interface vtable by what the function does (it references the
 * string "GameFrame"), not by SDK slot number, and swaps that slot for ours; the sweep then starts
 * from the engine's main-thread frame.
 *
 * If the hook cannot be placed or the game never reaches a simulating map, the reason goes to the
 * console and the process exits rather than idling until the runner's timeout.
 *
 *   CST_RUN=1         required; without it the library does nothing
 *   CST_RUN_SUITE=id  one suite instead of all of them
 *   CST_RUN_DELAY=n   seconds of simulating map before the sweep (default 10)
 *   CST_RUN_QUIT=0    leave the server running afterwards
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "core/Platform.h"

#if CS2ST_POSIX
	#include <unistd.h>
#endif

#include <appframework/iappsystem.h>
#include <engine2/ivengineserver2.h>
#include <interfaces/interfaces.h>
#include <tier0/convar.h>
#include <tier0/icvar.h>

#include "Entry.h"
#include "core/FileSystemUtil.h"
#include "core/Log.h"
#include "core/Module.h"
#include "core/Process.h"
#include "plugin/Sweep.h"
#include "testkit/CrashRecorder.h"
#include "testkit/TestContext.h"
#include "testkit/TestRunner.h"
#include "version_gen.h"

namespace cs2st
{
namespace
{

using CreateInterfaceFn = void* (*)(const char*, int*);
using GameFrameFn = void (*)(void* self, bool simulating, bool first_tick, bool last_tick);

constexpr const char* kServerInterface = "Source2Server001";

// Waits that end in an exit with a message; the runner's own timeout is only the backstop.
constexpr int kHookWaitSeconds = 120;
constexpr int kSimulatingWaitSeconds = 300;
constexpr int kQuitGraceSeconds = 20;

const char* EnvOrNull(const char* name)
{
	const char* value = std::getenv(name);
	return (value != nullptr && value[0] != '\0') ? value : nullptr;
}

enum class State : int
{
	kWaiting,
	kRunning,
	kDone,
};

GameFrameFn g_original = nullptr;
std::atomic<State> g_state{State::kWaiting};

// Function-local, like the log path in Log.cpp: Start() can run before this file's globals exist.
std::string& Only()
{
	static std::string suite;
	return suite;
}
int g_delay_seconds = 10;
bool g_quit_when_done = true;

bool g_clock_started = false;
std::chrono::steady_clock::time_point g_clock_start;

std::atomic<bool> g_hook_placed{false};

bool g_cvar_ready = false;

[[noreturn]] void ExitNow(int code)
{
	std::fflush(nullptr);
	proc::Terminate(code);
}

/**
 * Takes the probe convars and commands back out of ICvar and clears g_pCVar.
 *
 * Each file-scope CConVar / ConCommand unregisters itself from its destructor through g_pCVar.
 * Those run at process exit, after the engine has torn down the cvar system, and the first one
 * faults inside libtier0. Unregistering here, while the cvar system is alive, and clearing
 * g_pCVar leaves them nothing to call. The SDK's unregister path is a no-op for an invalid ref
 * or null g_pCVar, so running it twice is harmless.
 *
 * Call once, from the main thread, after the sweep and before the quit command is queued.
 */
void ReleaseCvarSystem()
{
	if (!g_cvar_ready)
	{
		return;
	}
	ConVar_Unregister();
	g_pCVar = nullptr;
	g_cvar_ready = false;
	CS2ST_LOG_INFO("run: probe convars unregistered, g_pCVar released\n");
}

void Quit()
{
	TestContext context;
	auto* engine = static_cast<IVEngineServer2*>(
		context.QueryInterface("engine2", INTERFACEVERSION_VENGINESERVER));
	CrashRecorder::SetPhase("quitting");
	if (engine == nullptr)
	{
		CS2ST_LOG_WARN("run: IVEngineServer2 not available, the server will not quit by itself\n");
		return;
	}
	CS2ST_LOG_INFO("run: quitting\n");
	engine->ServerCommand("quit\n");
}

void Execute()
{
	static TestRunner runner = TestRunner::CreateDefault();

	if (!Only().empty() && runner.Find(Only()) == nullptr)
	{
		CS2ST_LOG_ERROR("run: no test suite named '%s'\n", Only().c_str());
		return;
	}
	if (runner.size() == 0)
	{
		CS2ST_LOG_WARN("run: no test suites registered in this build\n");
		return;
	}

	CS2ST_LOG_INFO("run: starting call sweep\n");
	RunCallSweep(runner, Only(), "run");
	CS2ST_LOG_INFO("run: sweep finished\n");
}

/**
 * Sets the SDK's g_pCVar and registers the convars and commands declared at file scope (the
 * ConVarSuite probe convars); a plugin framework such as Metamod would do this at load, but this
 * library is preloaded or injected. Needs a live ICvar and a thread allowed to call it: the
 * engine's main thread in the first simulating frame.
 *
 * The callbacks are null on purpose: ConVar_Register's RegisterAll already hands every queued
 * convar to ICvar::RegisterConVar.
 */
bool InitCvarSystem()
{
	if (g_cvar_ready)
	{
		return true;
	}

	TestContext context;
	auto* icvar = static_cast<ICvar*>(context.QueryInterface("tier0", CVAR_INTERFACE_VERSION));
	if (icvar == nullptr)
	{
		icvar = static_cast<ICvar*>(context.QueryInterfaceAnywhere(CVAR_INTERFACE_VERSION));
	}
	if (icvar == nullptr)
	{
		CS2ST_LOG_ERROR("run: ICvar (%s) not available; the probe convars cannot be registered\n",
			CVAR_INTERFACE_VERSION);
		return false;
	}

	g_pCVar = icvar;
	ConVar_Register(FCVAR_RELEASE | FCVAR_GAMEDLL);
	g_cvar_ready = true;
	CS2ST_LOG_INFO("run: cvar system ready (ICvar at %p), probe convars registered\n",
		static_cast<void*>(icvar));
	return true;
}

void OnFrame(bool simulating)
{
	if (g_state.load() != State::kWaiting || !simulating)
	{
		return;
	}

	const auto now = std::chrono::steady_clock::now();
	if (!g_clock_started)
	{
		g_clock_started = true;
		g_clock_start = now;
		// First simulating frame, on the main thread; the sweep is a delay away, so registration is done by then.
		InitCvarSystem();
		CrashRecorder::SetPhase("map_simulating");
		CS2ST_LOG_INFO("run: map is simulating, sweeping in %ds\n", g_delay_seconds);
	}
	if (now - g_clock_start < std::chrono::seconds(g_delay_seconds))
	{
		return;
	}

	// Set first: the sweep runs inside this frame and a second GameFrame must not re-enter it.
	g_state.store(State::kRunning);
	CrashRecorder::SetPhase("sweep");
	Execute();
	g_state.store(State::kDone);
	CrashRecorder::SetPhase("sweep_done");

	if (g_quit_when_done)
	{
		ReleaseCvarSystem();
		Quit();
	}
}

void HookedGameFrame(void* self, bool simulating, bool first_tick, bool last_tick)
{
	OnFrame(simulating);
	g_original(self, simulating, first_tick, last_tick);
}

bool InModule(const Module& module, const void* address)
{
	const auto* base = static_cast<const unsigned char*>(module.base());
	const auto* p = static_cast<const unsigned char*>(address);
	return p >= base && p < base + module.size();
}

enum class HookResult
{
	kNotYet,
	kPlaced,
	kFailed,
};

HookResult TryPlaceHook()
{
	const Module server = Module::Find("server");
	if (!server.IsValid())
	{
		return HookResult::kNotYet;
	}
	// Module::Find returns Metamod's loader (also built as server, mapped first) while the game's
	// own copy is not mapped yet. That is the wrong module to hook: wait for the real one.
	const std::string& server_path = server.path();
	if (server_path.find("/addons/") != std::string::npos ||
	    server_path.find("\\addons\\") != std::string::npos)
	{
		return HookResult::kNotYet;
	}
	if (server.base() == nullptr || server.size() == 0)
	{
		CS2ST_LOG_ERROR("run: cannot work out where %s is mapped\n", server.name().c_str());
		return HookResult::kFailed;
	}

	const CreateInterfaceFn create = server.factory();
	if (create == nullptr)
	{
		CS2ST_LOG_ERROR("run: %s has no CreateInterface export\n", server.name().c_str());
		return HookResult::kFailed;
	}

	int code = 0;
	void* iface = create(kServerInterface, &code);
	if (iface == nullptr)
	{
		CS2ST_LOG_ERROR("run: CreateInterface(%s) returned null (rc=%d)\n", kServerInterface, code);
		return HookResult::kFailed;
	}

	void** vtable = *static_cast<void***>(iface);
	if (!InModule(server, vtable[0]))
	{
		CS2ST_LOG_ERROR("run: vtable slot 0 is not inside %s\n", server.name().c_str());
		return HookResult::kFailed;
	}

	// Where this class's table ends is where a slot stops pointing into the module; the slots are
	// also function starts for the search.
	std::vector<const void*> slots;
	for (int i = 0; i < 128 && InModule(server, vtable[i]); ++i)
	{
		slots.push_back(vtable[i]);
	}

	// From the string outwards: the functions that name "GameFrame", then the slot that points at
	// one of them. No function body is read, so nothing guesses where a function ends.
	std::vector<const void*> referencing;
	if (!proc::FunctionsReferencingString(server.base(), server.size(), "GameFrame", slots, referencing))
	{
		CS2ST_LOG_ERROR("run: cannot read %s's unwind table to find the functions that "
		                "reference \"GameFrame\"; not patching\n", server.name().c_str());
		return HookResult::kFailed;
	}

	// Offsets from the module base, so a line can be looked up in a disassembler.
	std::string referencing_text;
	for (const void* start : referencing)
	{
		char buffer[32];
		std::snprintf(buffer, sizeof(buffer), "+0x%llx",
			static_cast<unsigned long long>(static_cast<const unsigned char*>(start) -
			                                static_cast<const unsigned char*>(server.base())));
		referencing_text += (referencing_text.empty() ? "" : ", ") + std::string(buffer);
	}
	CS2ST_LOG_INFO("run: %d function(s) in %s reference \"GameFrame\": %s\n",
		static_cast<int>(referencing.size()), server.name().c_str(), referencing_text.c_str());

	int match = -1;
	std::string matched;
	int matches = 0;
	const int scanned = static_cast<int>(slots.size());
	for (int i = 0; i < scanned; ++i)
	{
		bool references = false;
		for (const void* start : referencing)
		{
			references = references || start == vtable[i];
		}
		if (references)
		{
			match = i;
			++matches;
			matched += (matched.empty() ? "" : ", ") + std::to_string(i);
		}
	}
	if (matches != 1)
	{
		CS2ST_LOG_ERROR("run: %d vtable slot(s) reference \"GameFrame\" (%s), need exactly 1; "
		                "%d slot(s) scanned, %d referencing function(s); not patching\n",
			matches, matched.c_str(), scanned, static_cast<int>(referencing.size()));
		return HookResult::kFailed;
	}

	void** slot = &vtable[match];
	g_original = reinterpret_cast<GameFrameFn>(*slot);
	if (!proc::PatchPointerSlot(slot, reinterpret_cast<void*>(&HookedGameFrame)))
	{
		g_original = nullptr;
		CS2ST_LOG_ERROR("run: could not make the vtable page writable\n");
		return HookResult::kFailed;
	}

	CS2ST_LOG_INFO("run: GameFrame is vtable slot %d of %s\n", match, kServerInterface);
	return HookResult::kPlaced;
}

void WorkerMain()
{
	for (int waited = 0;; ++waited)
	{
		const HookResult result = TryPlaceHook();
		if (result == HookResult::kPlaced)
		{
			break;
		}
		if (result == HookResult::kFailed)
		{
			CS2ST_LOG_ERROR("run: hook not placed, exiting\n");
			ExitNow(3);
		}
		if (waited >= kHookWaitSeconds)
		{
			CS2ST_LOG_ERROR("run: the server module did not appear within %ds, exiting\n", kHookWaitSeconds);
			ExitNow(3);
		}
		std::this_thread::sleep_for(std::chrono::seconds(1));
	}

	g_hook_placed.store(true);
	CrashRecorder::SetPhase("run_armed");
	CS2ST_LOG_INFO("run: armed (suite=%s, delay=%ds, quit=%s)\n",
		Only().empty() ? "all" : Only().c_str(), g_delay_seconds, g_quit_when_done ? "yes" : "no");

	// Watch for a game that never gets going; a hang inside the sweep is the runner's timeout to report.
	for (int waited = 0; g_state.load() == State::kWaiting; ++waited)
	{
		if (waited >= g_delay_seconds + kSimulatingWaitSeconds)
		{
			CS2ST_LOG_ERROR("run: no simulating map after %ds, exiting\n", waited);
			ExitNow(4);
		}
		std::this_thread::sleep_for(std::chrono::seconds(1));
	}

	// An ignored quit would leave the server idling until the runner's timeout, which reads as a hang.
	while (g_state.load() != State::kDone)
	{
		std::this_thread::sleep_for(std::chrono::seconds(1));
	}
	if (g_quit_when_done)
	{
		std::this_thread::sleep_for(std::chrono::seconds(kQuitGraceSeconds));
		CS2ST_LOG_WARN("run: still running %ds after quit, exiting\n", kQuitGraceSeconds);
		ExitNow(0);
	}
}

} // namespace

// Runs in whatever process loaded the library (LD_PRELOAD reaches every process the launcher starts;
// cst_run.exe injects only into cs2.exe). Acts only in the game, and only when CST_RUN is set.
void Start()
{
	const char* enabled = EnvOrNull("CST_RUN");
	if (enabled == nullptr || std::strcmp(enabled, "1") != 0 || !proc::IsExecutable("cs2"))
	{
		return;
	}

	if (const char* suite = EnvOrNull("CST_RUN_SUITE"))
	{
		Only() = suite;
	}
	if (const char* delay = EnvOrNull("CST_RUN_DELAY"))
	{
		const int parsed = std::atoi(delay);
		g_delay_seconds = parsed < 0 ? 0 : (parsed > 600 ? 600 : parsed);
	}
	if (const char* quit = EnvOrNull("CST_RUN_QUIT"))
	{
		g_quit_when_done = std::strcmp(quit, "0") != 0;
	}

	InitLogging();

	// Open the run log now: ScopedRunLog writes into a session log that is already open, and on
	// Windows the server's console window closes with the process, so a run that ends before the
	// sweep would leave nothing to read.
	{
		const std::string log_path =
			fs::Join(fs::LogDirectory(), "run-" + fs::TimestampForFileName() + ".log");
		std::string log_error;
		if (!OpenSessionLog(log_path, log_error))
		{
			CS2ST_LOG_WARN("run: could not open the run log: %s (console only)\n", log_error.c_str());
		}
	}

	CrashRecorder::SetPhase("plugin_load");
	CrashRecorder::Install();
	CrashRecorder::SetPhase("plugin_loaded");

	// The runner's stage detection matches a pattern ending at "loaded".
	CS2ST_LOG_INFO("%s %s loaded\n", PLUGIN_DISPLAY_NAME, PLUGIN_FULL_VERSION);
	CS2ST_LOG_INFO("built against SDK '%s' (SOURCE_ENGINE=%d)\n", PLUGIN_SDK_ENGINE, PLUGIN_SDK_ENGINE_CODE);

	std::thread(WorkerMain).detach();
}

} // namespace cs2st

#if CS2ST_POSIX
// On Windows the entry point is DllMain (DllMain.cpp).
__attribute__((constructor)) static void CS2SDKTestInit()
{
	cs2st::Start();
}
#endif
