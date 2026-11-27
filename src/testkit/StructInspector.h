// Falsifier, not a prover: a field outside its own C++ type's legal range proves the
// offset is wrong, but all-green only means "no contradiction found". Blind to swapped
// same-typed fields, to ints (every bit pattern is legal) and to fields appended past
// the declared size.
// Offsets must come from offsetof() so the assumption tracks the SDK headers.

#ifndef CS2SDKTEST_TESTKIT_STRUCTINSPECTOR_H_
#define CS2SDKTEST_TESTKIT_STRUCTINSPECTOR_H_

#include <cstddef>
#include <cstdint>
#include <string>

#include "testkit/TestContext.h"

namespace cs2st
{

enum FieldFlags : unsigned
{
	kFieldNone = 0,

	// The engine may never write this field. Several SDK structs have empty constructors
	// (CGlobalVarsBase's is `{}`), so an unused field holds allocator leftovers.
	// A violation is printed as a detail line and the row stays OK.
	// Mark only when the surrounding fields prove the layout; an isolated violation
	// between correct fields cannot be misalignment.
	kMayBeUninitialized = 1u << 0,
};

class StructInspector
{
public:
	// `size` is the SDK's sizeof(); reads are bounds-checked against it, but the bound
	// is itself an assumption if the game grew the struct.
	StructInspector(TestContext& context, const char* type_name,
	                const void* base, std::size_t size);

	void Bool(const char* field, std::size_t offset, unsigned flags = kFieldNone);

	// Null, or canonical, past the null guard region and 8-aligned.
	void Pointer(const char* field, std::size_t offset, unsigned flags = kFieldNone);

	// Plausible pointer, and when non-null the bytes must read as printable and
	// terminated. No alignment requirement: string literals sit packed in .rodata.
	void String(const char* field, std::size_t offset, unsigned flags = kFieldNone);

	// Must be finite and of a magnitude a game value could have.
	void Float(const char* field, std::size_t offset, unsigned flags = kFieldNone);
	void Double(const char* field, std::size_t offset, unsigned flags = kFieldNone);

	// No general-purpose check for integers; the no-range overloads only report the
	// value. Pass a range only where the type implies one, not where game semantics do.
	void Int32(const char* field, std::size_t offset);
	void Int32(const char* field, std::size_t offset, std::int64_t min, std::int64_t max);
	void UInt8(const char* field, std::size_t offset);
	void UInt16(const char* field, std::size_t offset);
	void Int16(const char* field, std::size_t offset);
	void UInt32(const char* field, std::size_t offset);
	void Int64(const char* field, std::size_t offset);
	void UInt64(const char* field, std::size_t offset);

	void Enum(const char* field, std::size_t offset, std::int64_t min, std::int64_t max);

	void Raw(const char* field, std::size_t offset, std::size_t width);

	// Hex plus ASCII dump. Dumps `extra_bytes` past the SDK's sizeof on purpose, fetched
	// through the fault guard as a separate step so a real end of instance only
	// truncates the dump. Rows past the boundary carry a suffix.
	void HexDump(std::size_t extra_bytes = 64, std::size_t max_bytes = 1024);

	void Summarize();

	std::size_t checked() const { return checked_; }
	std::size_t failed() const { return failed_; }
	std::size_t suspect() const { return suspect_; }

private:
	std::string Target(const char* field) const;
	const unsigned char* BytesAt(std::size_t offset) const;
	bool InBounds(const std::string& target, std::size_t offset, std::size_t width);

	void Violation(unsigned flags, const char* format, ...) CS2ST_PRINTF_FMT(3, 4);

	void Check(const std::string& target, std::size_t offset, std::size_t width,
	           const std::function<void()>& body);

	TestContext& context_;
	const char* type_name_;
	const void* base_;
	std::size_t size_;

	std::size_t checked_ = 0;
	std::size_t failed_ = 0;
	std::size_t suspect_ = 0;
	std::size_t first_failure_offset_ = SIZE_MAX;
	std::string first_failure_field_;
};

} // namespace cs2st

#endif /* CS2SDKTEST_TESTKIT_STRUCTINSPECTOR_H_ */
