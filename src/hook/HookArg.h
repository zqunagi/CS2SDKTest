// Vetting a hook argument that cannot be trusted.
//
// A hook callback receives whatever sits in the register the signature says holds a pointer. If
// the signature is stale it may be a float, a bool or a struct field, and touching it faults in
// the callback that was meant to report the problem. A hook runs in the engine's own frame,
// where CallGuard is not armed: a fault there takes the server down instead of giving CRASHED.
//
// A null check is not enough (a float's bit pattern is almost never null), so the address is
// vetted for plausibility, and string callers cap the length ("%.63s") so a missing terminator
// cannot run off a page. A plausible address can still be unmapped; there is no portable way to
// know short of reading it.
//
// Separate from StructInspector's pointer check on purpose: these run on the tick path and must
// stay a handful of compares with no cross-module coupling.

#ifndef CS2SDKTEST_HOOK_HOOKARG_H_
#define CS2SDKTEST_HOOK_HOOKARG_H_

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace cs2st
{

/**
 * True if `address` could be a live user-space pointer to an object.
 *
 * The first 64 KiB is the null guard region, and user-space addresses on x86-64
 * stay under 2^47. 8-byte alignment is required as well, because anything
 * holding a pointer or a 64-bit field is aligned that way - which makes this
 * stricter than the string check below, where literals sit packed in .rodata on
 * arbitrary bytes.
 */
inline bool LooksLikeObjectPointer(const void* address)
{
	const std::uintptr_t value = reinterpret_cast<std::uintptr_t>(address);

	return value >= 0x10000
		&& value < (std::uintptr_t(1) << 47)
		&& (value % 8) == 0;
}

/**
 * Returns something safe to hand to "%s".
 *
 * `scratch` holds the rendering of a rejected pointer, so it must outlive the
 * format call that consumes the result.
 */
template <std::size_t N>
const char* SafeStringArg(const char* text, char (&scratch)[N])
{
	if (text == nullptr)
	{
		return "(null)";
	}

	const std::uintptr_t value = reinterpret_cast<std::uintptr_t>(text);

	if (value < 0x10000 || value >= (std::uintptr_t(1) << 47))
	{
		std::snprintf(scratch, N, "<bad ptr 0x%llx>",
			static_cast<unsigned long long>(value));
		return scratch;
	}

	return text;
}

} // namespace cs2st

#endif /* CS2SDKTEST_HOOK_HOOKARG_H_ */
