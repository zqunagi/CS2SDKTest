// Windows entry point. cst_run.exe creates cs2.exe suspended and has Detours add this DLL
// to its import table, so DllMain runs before cs2.exe's own entry point (as LD_PRELOAD does).
//
// DllMain runs under the loader lock: it only reads the environment, opens the log and starts
// one thread. Anything that loads a module or waits on another thread belongs in the worker.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include "Entry.h"

BOOL APIENTRY DllMain(HINSTANCE module, DWORD reason, LPVOID /*reserved*/)
{
	if (reason == DLL_PROCESS_ATTACH)
	{
		::DisableThreadLibraryCalls(module);
		cs2st::Start();
	}
	return TRUE;
}

// Detours imports this DLL by ordinal 1 (exports.def), so the export must exist or the loader
// refuses to start the process. Also Detours' helper entry for a target of the other bitness;
// never called here, both are x64.
extern "C" void CALLBACK CstDetoursOrdinal1(HWND, HINSTANCE, LPSTR, int)
{
}
