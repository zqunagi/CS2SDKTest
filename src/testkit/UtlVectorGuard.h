#ifndef CS2SDKTEST_TESTKIT_UTLVECTORGUARD_H_
#define CS2SDKTEST_TESTKIT_UTLVECTORGUARD_H_

#include "core/Platform.h"

// Keeps a CUtlVector's destructor from freeing its buffer on Windows. The vector grows
// through tier0's UtlVectorMemory_Alloc (engine heap) but releases with the plugin's
// CRT free(); on Windows these are different heaps, so free() corrupts the heap and
// the process dies with a fast-fail the SEH guard cannot catch. Same for a buffer the
// game filled in. On Linux both resolve to the glibc heap.
// Declare right after the vector: the destructor destroys the elements (CUtlString
// frees through tier0), then on Windows Detach()es the buffer, leaking it on purpose.
template <typename TVector>
class UtlVectorGuard
{
public:
	explicit UtlVectorGuard(TVector& vector) : vector_(vector) {}
	~UtlVectorGuard()
	{
#if CS2ST_WINDOWS
		vector_.RemoveAll();
		(void)vector_.Detach();
#endif
	}

	UtlVectorGuard(const UtlVectorGuard&) = delete;
	UtlVectorGuard& operator=(const UtlVectorGuard&) = delete;

private:
	TVector& vector_;
};

#endif /* CS2SDKTEST_TESTKIT_UTLVECTORGUARD_H_ */
