// Process-level operations that differ per platform, kept out of Entry.cpp because that
// includes SDK headers, which do not mix with <Windows.h>.

#ifndef CS2SDKTEST_CORE_PROCESS_H_
#define CS2SDKTEST_CORE_PROCESS_H_

#include <cstddef>
#include <vector>

namespace cs2st
{
namespace proc
{

// Is this process the executable called `stem`? "cs2" matches .../cs2 and ...\cs2.exe (case-insensitive on Windows).
bool IsExecutable(const char* stem);

// Stores `value` into the pointer-sized slot at `slot`, which may sit in a read-only page
// (a vtable in .rdata / .data.rel.ro); the protection is restored afterwards. Returns false,
// leaving the slot alone, if the page could not be made writable.
bool PatchPointerSlot(void** slot, void* value);

// Starts of every function that takes the address of the C string `text` (a `lea reg,
// [rip+disp32]` in executable code), for the image at [base, base + size). Found from the string
// outwards: locate the string in readable data, find the instructions pointing at it, map each to
// its function via the image's unwind tables (.pdata on Windows, .eh_frame_hdr on Linux).
//
// `known_starts` are addresses the caller knows to be function starts (vtable slots, say).
// Windows does not need them. A Linux build may carry unwind records for few of its functions
// (libserver.so: 8328 for 25 MB of code, none for GameFrame), so there they are merged with the
// unwind table: a reference belongs to the nearest known or recorded start at or below it.
//
// Returns false when the image cannot be described (not found, or no usable unwind table), `out`
// untouched. Returns true with an empty `out` when nothing matched.
bool FunctionsReferencingString(const void* base, std::size_t size, const char* text,
	const std::vector<const void*>& known_starts, std::vector<const void*>& out);

// Ends the process now, without DLL detach routines or static destructors. On Windows exit()
// and _exit() both go through ExitProcess, which unloads every module in whatever state the
// engine is in, and engine DLLs fault doing that mid-run. TerminateProcess does not.
[[noreturn]] void Terminate(int code);

} // namespace proc
} // namespace cs2st

#endif /* CS2SDKTEST_CORE_PROCESS_H_ */
