#ifndef CS2SDKTEST_SUITES_NETWORKMESSAGESSUITE_H_
#define CS2SDKTEST_SUITES_NETWORKMESSAGESSUITE_H_

#include "testkit/ITestSuite.h"

class INetworkMessages;
struct NetMessageInfo_t;
class CNetMessage;

namespace cs2st
{

class NetworkMessagesSuite : public ITestSuite
{
public:
	const char* Id() const override { return "netmessages"; }
	const char* DisplayName() const override
	{
		return "INetworkMessages / protobuf bindings";
	}
	const char* Description() const override
	{
		return "The registry every net message lives in, and whether it still "
		       "agrees with the protobufs the SDK ships";
	}

	bool Acquire(TestContext& context) override;
	void ExerciseCalls(TestContext& context) override;

private:
	void ResolveMessages(TestContext& context);
	void ExerciseRegistryLookups(TestContext& context);
	void ExerciseBindingMatrix(TestContext& context);
	void ExerciseAllocation(TestContext& context);
	void ExerciseRoundTrip(TestContext& context);
	void ExerciseMiscReadonly(TestContext& context);
	void InspectLoggingChannel(TestContext& context);
	void NoteSkippedWrites(TestContext& context);

	void message_free_section(TestContext& context, CNetMessage* message,
	                          CNetMessage* typed_target, CNetMessage* from_stream);

	INetworkMessages* messages_ = nullptr;

	// CNETMsg_Tick registry entry, re-resolved each sweep. Scalar-only protobuf fields, so a value can be planted,
	// serialised and read back without a string allocation crossing the module boundary.
	NetMessageInfo_t* tick_message_ = nullptr;

	// Whether the engine's AsProto() agrees with this build's ToPB<T>() offset on the allocated message; the round trip
	// refuses to write until it holds.
	bool proto_offsets_agree_ = false;
};

} // namespace cs2st

#endif /* CS2SDKTEST_SUITES_NETWORKMESSAGESSUITE_H_ */
