// Offsets of private members without #define private public, for StructInspector.
// [temp.spec]/6: access checking does not apply to names in explicit instantiations,
// so `&Class::m_private` is well-formed there. The pointer-to-member is captured in a
// static and later turned into an offset against a live object (field - base).
//
//     CS2ST_PRIVATE_FIELD(TagName, ConVarData, const char*, m_pszName);
//     const std::size_t offset = PrivateFieldOffset<TagName>(data);
//
// Limits: needs a live object (the offset is a difference of two real addresses);
// cannot name array members cleanly - reach them through an accessor instead.

#ifndef CS2SDKTEST_TESTKIT_PRIVATEFIELD_H_
#define CS2SDKTEST_TESTKIT_PRIVATEFIELD_H_

#include <cstddef>

namespace cs2st
{

// One static per tag.
template <typename Tag>
struct PrivateFieldStash
{
	typedef typename Tag::MemberPtr MemberPtr;
	static MemberPtr pointer;
};

template <typename Tag>
typename PrivateFieldStash<Tag>::MemberPtr PrivateFieldStash<Tag>::pointer;

// Explicit instantiation suspends access checking on the template argument; the
// static member's constructor files the pointer away during static initialisation.
template <typename Tag, typename Tag::MemberPtr Ptr>
struct PrivateFieldBind
{
	PrivateFieldBind()
	{
		PrivateFieldStash<Tag>::pointer = Ptr;
	}

	static PrivateFieldBind instance;
};

template <typename Tag, typename Tag::MemberPtr Ptr>
PrivateFieldBind<Tag, Ptr> PrivateFieldBind<Tag, Ptr>::instance;

// Offset of the captured member within `object`; SIZE_MAX if the pointer was never
// captured (missing explicit instantiation).
template <typename Tag>
std::size_t PrivateFieldOffset(const typename Tag::Owner* object)
{
	if (object == nullptr || PrivateFieldStash<Tag>::pointer == nullptr)
	{
		return static_cast<std::size_t>(-1);
	}

	const unsigned char* base = reinterpret_cast<const unsigned char*>(object);
	const unsigned char* field = reinterpret_cast<const unsigned char*>(
		&(object->*PrivateFieldStash<Tag>::pointer));

	return static_cast<std::size_t>(field - base);
}

} // namespace cs2st

// Must appear at namespace scope in a namespace enclosing cs2st (an anonymous
// namespace nested inside cs2st does not work). `type` must not contain a top-level
// comma; typedef multi-argument templates first.
#define CS2ST_PRIVATE_FIELD(tag, owner, type, member) \
	struct tag \
	{ \
		typedef owner Owner; \
		typedef type Owner::*MemberPtr; \
	}; \
	template struct ::cs2st::PrivateFieldBind<tag, &owner::member>

#endif /* CS2SDKTEST_TESTKIT_PRIVATEFIELD_H_ */
