#ifndef CPPJIT_CPYRT_INTERP_GUARD_H
#define CPPJIT_CPYRT_INTERP_GUARD_H

// RAII lock for the Python-facing entry points of cpyrt.
//
// The reflection/meta state of cpyrt (scope proxies, method overloads and their
// lazily-initialized argument converters, pythonizations, name caches) and the
// C++ interpreter it drives are not thread-safe: when Python is used without the
// GIL (free-threaded CPython), several threads can be inside these paths at the
// same time (e.g. building independent ROOT.RDataFrame graphs concurrently) and
// corrupt each other's state. Serializing on the interop lock (which also takes
// ROOT's gInterpreterMutex, so that cpyrt is serialized against TCling users
// such as RDataFrame's own jitting) makes such usage safe. The lock is
// recursive, so nested calls through these entry points are fine.

#include "cppjit_interop.h"

#include <atomic>
#include <cstdio>
#include <thread>

namespace cppjit {
namespace cpyrt {

// temporary instrumentation: detect overlapping entries from different threads
inline std::atomic<int> &InterpGuardDepth() {
   static std::atomic<int> depth{0};
   return depth;
}
inline std::atomic<const void *> &InterpGuardOwner() {
   static std::atomic<const void *> owner{nullptr};
   return owner;
}

// Temporarily release the interpreter lock around potentially long C++ calls
// (e.g. RDataFrame event loops, whose TBB workers take ROOT's gCoreMutex and
// would deadlock against a Python thread holding this lock).
struct InterpSuspender {
   size_t fDepth;
   InterpSuspender() : fDepth(interop::SuspendInterpreter()) {}
   ~InterpSuspender() { interop::ResumeInterpreter(fDepth); }
   InterpSuspender(const InterpSuspender &) = delete;
   InterpSuspender &operator=(const InterpSuspender &) = delete;
};

struct InterpGuard {
   InterpGuard() {
      interop::LockInterpreter();
      const void *self = (const void *)std::hash<std::thread::id>{}(std::this_thread::get_id());
      int d = ++InterpGuardDepth();
      const void *prev = InterpGuardOwner().exchange(self);
      if (d > 1 && prev != self && prev != nullptr)
         std::fprintf(stderr, "[InterpGuard] CROSS-THREAD OVERLAP depth=%d\n", d);
      if (d == 1)
         InterpGuardOwner().store(self);
   }
   ~InterpGuard() {
      --InterpGuardDepth();
      interop::UnlockInterpreter();
   }
   InterpGuard(const InterpGuard &) = delete;
   InterpGuard &operator=(const InterpGuard &) = delete;
};

} // namespace cpyrt
} // namespace cppjit

#endif
