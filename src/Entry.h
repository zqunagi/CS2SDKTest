// Called by the loader entry points (constructor in Entry.cpp on Linux, DllMain on
// Windows). Returns at once unless the process is cs2 and CST_RUN=1.

#ifndef CS2SDKTEST_ENTRY_H_
#define CS2SDKTEST_ENTRY_H_

namespace cs2st
{

void Start();

} // namespace cs2st

#endif /* CS2SDKTEST_ENTRY_H_ */
