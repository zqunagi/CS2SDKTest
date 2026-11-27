// Byte-pattern scanning over an already-mapped module. Pattern syntax is the gamedata
// ecosystem's: hex byte pairs separated by spaces, "?" or "??" matches any byte.
//
// Scan bounds come from Module (PE SizeOfImage / loaded program headers) and include headers
// and padding, not just code. A pattern matching twice is reported as ambiguous rather than
// resolved to the first hit.
//
// Scanning is read-only and cannot fault, but callers still run resolution inside CS2ST_CALL:
// calling the resolved address can.

#ifndef CS2SDKTEST_CORE_SIGNATURESCAN_H_
#define CS2SDKTEST_CORE_SIGNATURESCAN_H_

#include <cstddef>
#include <string>
#include <vector>

#include "core/Module.h"

namespace cs2st
{

struct BytePattern
{
	std::vector<unsigned char> bytes;
	std::vector<bool> wildcard;

	bool empty() const { return bytes.empty(); }
	std::size_t size() const { return bytes.size(); }
};

struct PatternScanResult
{
	// Number of matches in the scanned range (capped at kMaxMatches).
	std::size_t matches = 0;

	const void* first = nullptr;

	const void* second = nullptr;
};

const char* ParseBytePattern(const std::string& text, BytePattern& out);

// Never returns a guess: with matches > 1, first/second are set so the caller can report it.
PatternScanResult ScanModule(const Module& module, const BytePattern& pattern);

} // namespace cs2st

#endif /* CS2SDKTEST_CORE_SIGNATURESCAN_H_ */
