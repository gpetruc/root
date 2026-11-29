# Multi-threaded RDataFrame graph construction: C++ races and fixes

## Scope

Making this work from several threads, concurrently and crash-free:

```cpp
auto df = ROOT::RDataFrame("Events", file_i);   // independent graphs, different files
auto h  = df.Define("x", "f(MET_pt)")          // jitted expressions
             .Filter("x > 5")
             .Histo1D({"h", "h", 20, 0, 200}, "x", "genWeight");
```

This is the use case of analyses that build many independent computation
graphs (one per sample/era/channel) in parallel before running them
(e.g. CMGRDF with the parallel `_attachPrebooked`). It failed with segfaults,
aborts, hangs and spurious JIT errors both from Python and from plain C++.

All fixes are in this repository; the test programs used to find and validate
them are in [`mt-repro/`](mt-repro/). The changes touch only four files:

```
core/base/src/TROOT.cxx          core/thread/src/TThread.cxx
core/base/src/TPluginManager.cxx tree/dataframe/src/RLoopManager.cxx
```

Review with: `git diff <base> -- core/base/src/TROOT.cxx core/thread/src/TThread.cxx core/base/src/TPluginManager.cxx tree/dataframe/src/RLoopManager.cxx`
(the fix commits are the two topmost ones; `git log --oneline -3`).

## Symptoms observed before the fixes

From `mt-repro/mt_rdf_define.cc` (independent graphs, jitted `Define`/`Filter`,
`std::thread`s), even with only **2** threads:

* JIT name races:
  `input_line_28:32:8: error: redefinition of 'jitNodeRegistrator_7'`
  and `error: use of undeclared identifier 'x_5_0'` inside
  `auto func2() { return x_5_0 > 5 ... }` (a `Filter` jitted before/while the
  `Define` it depends on), followed by
  `RDataFrame: An error occurred during just-in-time compilation ...`.
* `terminate called after throwing an instance of 'std::out_of_range': _Map_base::at`
  (lost JIT-helper ids, see bug 4 below).
* Cold-start races (before any event loop):
  `Fatal in <TClass::TClass>: gInterpreter not initialized`,
  crashes in `TPluginManager::LoadHandlersFromPluginDirs` → `THashList::Add`
  (`malloc(): unaligned tcache chunk detected`,
  `TBufferFile::ReadClass: ... got object of wrong class`).
* Deadlocks (all threads stuck in `TReentrantRWLock::WriteLock`).

## Root causes and fixes

### 1. Lazy global initialization races and no-op locks — `core/base/src/TROOT.cxx`

* `ROOT::Internal::GetROOT2()` used a non-atomic
  `static Bool_t initInterpreter` check-then-set: two threads first-touching
  `gROOT` concurrently could both run `TROOT::InitInterpreter()`, and a thread
  could reach `TClass::TClass` while `gInterpreter` was still being created
  (`Fatal ... gInterpreter not initialized`).
  **Fix**: a `std::recursive_mutex` plus an atomic three-state flag
  (`NotStarted/InProgress/Done`). A plain `std::call_once` is *not* usable:
  `InitInterpreter`/`InitThreads` re-enter `GetROOT2()` on the same thread
  (e.g. via `TCling::GetInterpreter`), which deadlocks a `once_flag`.
  Same-thread re-entry now skips the block, other threads wait.
* The global mutexes `gGlobalMutex`, `gCoreMutex`, `gInterpreterMutex`,
  `gROOTMutex` were only created by `TThread::Init`, i.e. only if
  `ROOT::EnableThreadSafety()`/`EnableImplicitMT()` had been called. Before
  that, every `R__LOCKGUARD(gCoreMutex)`-style guard in ROOT (TClass,
  TCling, RDataFrame JIT, ...) was silently a **no-op**. `GetROOT2()` now
  calls `ROOT::EnableThreadSafety()` (idempotent) during initialization, so
  the guards are always real locks.
* `EnableThreadSafety()` and `GetSymInLibImt()` used dynamically initialized
  function-local statics (`static void (*sym)() = GetSymInLibImt(...)`,
  `const static bool loadSuccess = ... gSystem->Load("libImt")`) which can be
  re-entered on the same thread during their own initialization (through
  `TSystem::Load` → `TInterpreter::Instance` → `GetROOT2` → `InitThreads` →
  `EnableThreadSafety`): `__gnu_cxx::recursive_init_error` → abort.
  **Fix**: trivially-initialized statics with lazy assignment and an
  "in progress" state that makes the re-entrant call a no-op.

### 2. `TThread::Initialize` idempotence race — `core/thread/src/TThread.cxx`

`TThread::Init()` starts with `if (fgThreadImp || fgIsTearDown) return;`, a
check-then-act that two threads could pass simultaneously, double-initialising
the global mutexes. `Initialize()` now takes a `std::recursive_mutex` (recursive
because `Init` re-enters `Initialize` through `ROOT::GetROOT`).

### 3. Unlocked plugin-manager bookkeeping — `core/base/src/TPluginManager.cxx`

`LoadHandlersFromPluginDirs` mutates `fBasesLoaded`/`fHandlers` (THashList of
TObjString/TPluginHandler), `AddHandler`/`RemoveHandler` mutate `fHandlers`, and
`FindHandler` iterates it with `TIter` — all without any lock, so a concurrent
`TFile::Open` (plugin lookup) could corrupt the lists
(`malloc(): unaligned tcache chunk detected`, `TBufferFile::ReadClass: got
object of wrong class`). **Fix**: `R__LOCKGUARD`/`R__READ_LOCKGUARD(gCoreMutex)`
around these four functions.

### 4. RDataFrame JIT bookkeeping races — `tree/dataframe/src/RLoopManager.cxx`

* `RLoopManager::RegisterJitHelperCall` used a read-lock *check* followed by a
  separate write-lock *insert* (TOCTOU). On the insert-collision path the
  `assert(res.second)` is compiled out in Release builds, so:
  - two threads registering the same function body could both create
    registrators: the ids are assigned from `map.size()`, so the failed insert
    makes the next registration reuse a name →
    `error: redefinition of 'jitNodeRegistrator_N'` at JIT time, and/or
  - a `fJitHelperCalls` entry points to an id that is never filled in
    `GetJitHelperFuncMap()` → `std::out_of_range` in `RunDeferredCalls`.
  **Fix**: a single write-locked find-or-insert; the id assignment, the map
  insertion and the append to the global declaration buffer are atomic with
  respect to other registrations.
* `RLoopManager::Jit()` took a read lock to check the global code buffers and
  then a nested write lock (an upgrade) to move them out: two threads could
  both pass the check and move/append concurrently, losing or duplicating
  jitted code. **Fix**: one write lock for the whole method.
* `RunDeferredCalls` terminated the process with an uncaught
  `std::out_of_range` if a helper id was missing; it now throws an informative
  `std::runtime_error`.

## Validation

Test programs (see `mt-repro/`):

* `mt_rdf_define.cc` — the main reproducer: `MODE NTHREADS NGRAPHS [warm] [tsafe]`
  with `MODE` in `distinct|sameexpr|declare|vary|nojit|getvalue`.
* `mt_mutex_test.cc` — exercises `ROOT::gCoreMutex` itself (exclusion,
  recursion, read→write upgrade as used by `Jit()`).
* `mt_register_pattern.cc` — standalone replica of the
  `RegisterJitHelperCall` locking pattern, which demonstrates the duplicate-id
  corruption (`insertFailures`, `mismatches` in the output).

Before the fixes: `distinct`/`sameexpr` crash at 2 threads (8/8 runs), plus the
cold-start fatal/crashes above. After the fixes, `mt-repro/run_cpp_sweep.sh`
gives **72/72 PASS**:

| mode | threads | cold/warm | ±`EnableThreadSafety` | result |
|---|---|---|---|---|
| distinct, sameexpr | 2, 4, 8 | both | both | PASS |
| declare, vary, nojit, getvalue | 4–8 | both | both | PASS |

(The tests use small local NanoAOD-like files produced by
`mt-repro/python/mkminidata.py`; `getvalue` runs several event loops from
parallel threads and checks the integrals for consistency.)

Note for reviewers: with these fixes the ROOT global mutexes always exist once
`gROOT` is used (see bug 1), so `R__LOCKGUARD(gCoreMutex)` etc. are no longer
no-ops even without an explicit `EnableThreadSafety()` call. This is a
behavioural change (the locks become real for everyone) and is intentional:
without it, "thread-safe" ROOT code paths were unsynchronized.

## How to reproduce

Prerequisites: the environment of this checkout (ROOT built here; the
free-threaded Python in this image is only needed for the Python-layer tests,
the C++ tests run standalone).

```bash
cd /scratch/gpetrucc/root314
source env_newroot.sh          # ROOTSYS/PATH/LD_LIBRARY_PATH of the local build
# if the environment is gone, rebuild with:
#   cd root_src && git submodule update --init --recursive   # not needed here
#   cmake -S root_src -B root_build <flags> && cmake --build root_build --target install -j 64
#   (the exact cmake flags used are the ones of the container Dockerfile,
#    Dockerfile.el9-py314t-root-master of cms-analysis/general/cmgrdf/docker-base)

cd root_src/mt-repro
g++ -std=c++17 -O1 -g $(root-config --cflags) mt_rdf_define.cc -o mt_rdf_define \
    $(root-config --libs) -lROOTDataFrame -pthread
g++ -std=c++17 -O1 -g $(root-config --cflags) mt_mutex_test.cc -o mt_mutex_test \
    $(root-config --libs) -pthread

# generate 8 x 20k-event test files into /tmp/pt/data (paths are hardcoded in the tests)
python3 python/mkminidata.py /tmp/pt/data 20000 8

# the main reproducer, in the exact configurations used for the validation table:
for cfg in "distinct 2 10" "distinct 4 10" "distinct 8 10" "sameexpr 2 10" "sameexpr 8 10" \
           "declare 4 10" "vary 4 10" "nojit 8 10" "getvalue 8 10"; do
  for opts in "" "warm" "tsafe" "warm tsafe"; do
     timeout 180 ./mt_rdf_define $cfg $opts | tail -1   # expect: RESULT: PASS
  done
done
```

To see the original failures, check out the code without the fix commits
(`git stash` or `git checkout ca2d53dd4 -- core tree`), rebuild
(`cmake --build root_build --target install -j 64`), and run the same commands:
`distinct`/`sameexpr` fail at 2 threads within a few seconds.

## Notes / caveats

* The fix serializes interpreter use at the ROOT level (`gInterpreterMutex`
  guards in `TCling`, `TClass`, ...), which is the only possible correctness
  model for cling; graph building is still parallel in the parts that do not
  touch the interpreter.
* This is about *graph construction*. Running several event loops
  concurrently (`GetValue` from many threads) is exercised by the `getvalue`
  mode and passes, but ROOT's documented model is one event loop at a time
  plus `EnableImplicitMT` within it.
