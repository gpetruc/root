# Free-threaded Python (3.14t) support: cppjit/cpyrt binding-layer races and fixes

## Scope

The previous commit (`MT_FIXES_CPP.md`) makes concurrent *C++* construction of
independent jitted `RDataFrame` graphs safe. This one addresses the
**Python binding layer** (`bindings/pyroot/cppjit/`, i.e. the cppjit/cpyrt
Python↔C++ bridge used by PyROOT in this build), which is what free-threaded
CPython (PEP 703, `sys._is_gil_enabled() == False`, as in this container)
exposes: with the GIL gone, several Python threads call into the bindings
concurrently and the layer corrupts its own state, crashes or deadlocks.

Target workload: several Python threads each building an independent RDF graph
(`RDataFrame(...).Define(...).Filter(...).Histo1D(...)`) with jitted string
expressions, as done by CMGRDF's parallel target booking
(`Processor._attachPrebooked` with `ThreadPoolExecutor`).

## Symptoms observed before the fixes

* Segfault/abort/`SIGILL` inside `libCling` or `libcpyrt`
  (`double free or corruption`, `malloc(): unaligned tcache chunk detected`).
* Hangs: all threads blocked in `RInterOpMutex::lock()` →
  `TReentrantRWLock::WriteLock`, while one thread is inside
  `stop_the_world` (free-threaded CPython GC) called from Python code run
  under the lock (`Pythonize` → module import).
* JIT corruption leaking into RDF: `use of undeclared identifier 'x_0_2'` for a
  column that was just `Define`d, `redefinition of 'jitNodeRegistrator_N'`.
* Dispatch corruption: `TypeError: takes at least 3 arguments (0 given)` for a
  call that passed 3 arguments, `ReferenceError: no C++ object available`,
  `TypeError: unbound method TInterpreter::ProcessLine must be called with a
  TInterpreter instance`, `TypeError: object mismatch (std::string expected)`.

Minimal reproducers (in `mt-repro/python/`, all deterministic enough to fail
within a few runs before the fixes):

* `micro_rdf.py MODE NTHREADS NPER [REPS]` — pure ROOT, no CMGRDF:
  N threads building independent graphs with jitted `Define`/`Filter`.
  Fails at **2 threads** (8/8 runs) before the fixes.
* `micro_cppyy.py MODE NTHREADS NITER` — pure cppyy, no RDF
  (`TObjString`, `std::map`, `TF1`): shows the corruption is in the binding
  layer itself.
* `cmgrdf_case.py CASE PARALLEL` — full CMGRDF workflows
  (`basic|declare|corr|vary|snapshot|all`) through the real
  `Processor._attachPrebooked` code path (needs the CMGRDF package on
  `PYTHONPATH`).

## Root causes and fixes

All in `bindings/pyroot/cppjit/src/`; `RInterOpMutex` is the recursive
interpreter lock taken around every `interop::` entry point (it wraps ROOT's
`gInterpreterMutex` plus a private recursive mutex).

### 1. GC "stop the world" deadlock — `interop/interop_wrapper.cxx`

A thread blocked on a C++ mutex *while attached to the interpreter* never
reaches a Python safepoint; free-threaded CPython's garbage collector (and
type-version bumps such as `func_set_name`) call `stop_the_world`, which waits
for every attached thread → permanent deadlock. This was the cause of most
hangs. **Fix**: `RInterOpMutex::lock()` now detaches the thread state
(`PyEval_SaveThread`/`RestoreThread`) around the blocking waits.

### 2. No serialization of the binding layer

Reflection/dispatch/proxy state (scope-proxy caches, overload resolution,
argument converters, pythonizations, name caches) was mutated concurrently.
**Fix**: a recursive `InterpGuard` (see `cpyrt/InterpGuard.h`) at the
Python-facing entry points: `CPPMethod::Call`/`GetPriority`,
`CPPConstructor::Call`, `CPPFunction::Call`, `CPPClassMethod::Call`,
`mp_vectorcall`, `tpp_vectorcall`, `meta_getattro`, `meta_getcppname`,
`meta_repr`, `meta_setattro`, `pt_new`, `CPPDataMember` get/set,
`CreateScopeProxy`, `BindCppObject*`, `Pythonize`, the `API.cxx` entry points,
and the `CustomPyTypes` slots (`tptc_call`, `im_call`, `im_descr_get`, ...).

### 3. Shared-object lifetime races

* `CPPOverload::MethodInfo_t::fRefCount` was a plain `int*` incremented
  (`mp_meth_func`, `mp_descr_get`) and decremented/deleted (`mp_dealloc`) with
  no synchronization; the copies are created and destroyed from arbitrary
  Python decrefs on any thread. **Fix**: `std::atomic<int>` plus `InterpGuard`
  in `mp_descr_get`/`mp_dealloc`/`mp_meth_func`.
* The static freelists of `CPPOverload` and `CustomInstanceMethod`
  (`free_list`/`numfree`, push in `*_dealloc`, pop in `*New`) were
  unsynchronized. **Fix**: same guards.

### 4. Deadlock with RDataFrame event loops — `cpyrt/CPPMethod.cxx` etc.

Holding the interpreter lock across the actual C++ call deadlocks with
`RLoopManager::RunDeferredCalls`, which takes `R__READ_LOCKGUARD(gCoreMutex)`
on the **TBB workers** of `ROOT::RDF::RunGraphs` while the Python thread waits
for those workers. **Fix**: `InterpSuspender`
(`interop::SuspendInterpreter`/`ResumeInterpreter`, implemented with
`RInterOpMutex::Suspend/Resume`) releases *all* recursion levels of the lock
around the user-code invocation in `CPPMethod::Call`, `CPPConstructor::Call`,
`CPPFunction::Call`, `CPPClassMethod::Call`; the design intent of the layer
(resolve/jit under the lock, run user code without it) is preserved.

## Validation

Measured with the reproducers above (8 threads, free-threaded Python):

| test | before | after |
|---|---|---|
| `micro_rdf.py defines 8 20` (independent graphs, jitted defines) | 0/8 (crash/exception) | up to 10/10 (see caveats) |
| `micro_rdf.py declare/declareonly/correction/snapshot/nojit/getvalue 8` | 0/3–0/5 | 3/3 |
| `micro_cppyy.py all 8 50` (pure cppyy) | crashes, `malloc(): unaligned tcache chunk` | mostly PASS, see caveats |
| CMGRDF `run_simple_data_ttH.py` with GIL disabled | segfault in booking | still fails, see caveats |
| CMGRDF `run_simple_data_ttH.py` with `PYTHON_GIL=1` | PASS | PASS (7 plots) |

## Known remaining issues (NOT fixed)

1. **Residual dispatch corruption under free-threading**: rare
   `TypeError: takes at least N arguments (0 given)`,
   `ReferenceError: no C++ object available`, wrong values from
   `std::map` proxies. It persists even when *all* cpyrt entry points are
   serialized (verified with a cross-thread overlap detector in `InterpGuard`)
   and with the GC disabled, i.e. it is an object-lifetime interplay of the
   hand-rolled proxy types (`CPPInstance`, `CPPOverload`, `TemplateProxy`,
   `CustomInstanceMethod`) with the free-threaded runtime (deferred/biased
   reference counting, dealloc from GC contexts). Proper free-threading
   support of the binding layer (per-call converter state, allocation only in
   attached states, `tp_dealloc`/`tp_clear` safe from GC contexts) is needed.
2. **`Pythonize` + GC hang**: `Pythonize` runs Python code while the
   interpreter lock is held; if a GC `stop_the_world` starts there while other
   threads queue on the lock, a hang was observed in some configurations.
   Adding more interop-level locks made it worse; the extra locks on
   `GetGlobalOperator`/`ResolveName` were therefore tried and removed again
   (see `git log -p` of the last commit).
3. **Pre-existing bug (not from these changes)**: `Vary` with string
   expressions fails even single-threaded:
   `ValueError: cannot allocate the temporary returned by 'Vary<std::string>':
   the size of its return type is unknown` (return-type resolution for that
   template overload in the cppjit call machinery).

## Practical guidance (e.g. for CMGRDF's parallel booking)

Until item 1 above is solved upstream: do **not** build/attach RDF graphs from
several Python threads on a free-threaded interpreter. Either keep the booking
single-threaded (CMGRDF: `Processor._threads = None`, i.e. do not enable the
parallel `_attachPrebooked`) or run with the GIL (`PYTHON_GIL=1`), which makes
all these paths safe and is validated end-to-end.

## How to review

* `git show <this commit>` — the binding changes are 17 files under
  `bindings/pyroot/cppjit/src/`; the interesting ones:
  `interop/interop_wrapper.cxx` (`RInterOpMutex`, `SuspendInterpreter`),
  `cpyrt/InterpGuard.h`, `cpyrt/CPPMethod.cxx`, `cpyrt/CPPOverload.{h,cxx}`,
  `cpyrt/CustomPyTypes.cxx`.
* The commit message lists the bug classes; each guarded function contains a
  one-line comment saying why it is guarded.

## How to reproduce

```bash
cd /scratch/gpetrucc/root314
source env_tests.sh                  # local ROOT build + python test env
# (if the environment is gone: source env_newroot.sh and set PYTHONPATH/LD_LIBRARY_PATH
#  to the cmgrdf-newroot copy as in env_tests.sh)

# generate test data once
python3 root_src/mt-repro/python/mkminidata.py /tmp/pt/data 20000 8

cd root_src/mt-repro/python

# 1. parallel construction of independent graphs with jitted defines
for i in 1 2 3 4 5; do python3 micro_rdf.py defines 8 20 1; done

# 2. pure binding layer
for i in 1 2 3; do python3 micro_cppyy.py all 8 50; done

# 3. CMGRDF end-to-end (needs CMGRDF on PYTHONPATH and its data files:
#    the case uses /tmp/pt/data from mkminidata.py)
python3 cmgrdf_case.py basic 1     # parallel booking (Processor._threads = 8)
python3 cmgrdf_case.py basic 0    # serial booking (must always pass)
python3 cmgrdf_case.py corr 0     # correctionlib + variations, serial

# 4. A/B on a real example (from cmgrdf-prototype/examples):
#    PYTHON_GIL=1 python3 run_simple_data_ttH.py   -> PASS
#    python3 run_simple_data_ttH.py                -> fails in free-threaded mode
```

`run_case.sh` wraps `micro_rdf.py` in a repetition loop and records failure
logs; set `PYTHON_GIL=1` to reproduce the "everything works" reference
behaviour.
