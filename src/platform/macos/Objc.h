#pragma once

// AppKit from C++: the Objective-C runtime's own C interface (objc_msgSend,
// classes made at run time), so the macOS shell is the same language as the
// rest and needs no second compiler. Every message is sent through a
// function type spelled out at the call, since objc_msgSend has none of its
// own; a rectangle comes back through memory on x86-64 and in registers on
// arm64, which rect() hides.

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <objc/message.h>
#include <objc/runtime.h>

#include <string>
#include <string_view>
#include <type_traits>

extern "C" {
void* objc_autoreleasePoolPush(void);
void objc_autoreleasePoolPop(void*);
}

namespace sashfold::platform::objc {

inline SEL sel(char const* name)
{
    return sel_registerName(name);
}

inline id cls(char const* name)
{
    return reinterpret_cast<id>(objc_getClass(name));
}

// A CoreFoundation object as the Objective-C object it also is.
inline id as_id(CFTypeRef object)
{
    return reinterpret_cast<id>(const_cast<void*>(object));
}

template <typename Signature>
struct Msg;
template <typename R, typename... A>
struct Msg<R(A...)> {
    static R call(id object, char const* selector, std::type_identity_t<A>... arguments)
    {
        using Function = R (*)(id, SEL, A...);
        return reinterpret_cast<Function>(objc_msgSend)(object, sel(selector), arguments...);
    }
};

template <typename... A>
CGRect rect(id object, char const* selector, std::type_identity_t<A>... arguments)
{
    using Function = CGRect (*)(id, SEL, A...);
#if defined(__x86_64__)
    return reinterpret_cast<Function>(objc_msgSend_stret)(object, sel(selector), arguments...);
#else
    return reinterpret_cast<Function>(objc_msgSend)(object, sel(selector), arguments...);
#endif
}

// Objects made in a scope are let go at its end.
class Pool {
public:
    Pool()
        : m_pool(objc_autoreleasePoolPush())
    {
    }
    ~Pool() { objc_autoreleasePoolPop(m_pool); }
    Pool(Pool const&) = delete;
    Pool& operator=(Pool const&) = delete;

private:
    void* m_pool;
};

// UTF-8 as an NSString the pool lets go of.
inline id string(std::string_view utf8)
{
    CFStringRef const made = CFStringCreateWithBytes(nullptr, reinterpret_cast<UInt8 const*>(utf8.data()),
        static_cast<CFIndex>(utf8.size()), kCFStringEncodingUTF8, false);
    if (!made)
        return as_id(CFSTR(""));
    return Msg<id()>::call(as_id(made), "autorelease");
}

// An NSString (or nil) as UTF-8.
inline std::string utf8(id string)
{
    if (!string)
        return {};
    char const* const bytes = Msg<char const*()>::call(string, "UTF8String");
    return bytes ? std::string(bytes) : std::string();
}

template <typename Function>
void add_method(Class to, char const* selector, Function function, char const* types)
{
    class_addMethod(to, sel(selector), reinterpret_cast<IMP>(function), types);
}

}
