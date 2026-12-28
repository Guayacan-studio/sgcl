# SGCL

[![Coverage](tests/coverage/badge.svg)](tests/coverage/README.md)

SGCL (Smart Garbage Collection Library) is a concurrent, non-moving mark-and-sweep garbage collector for C++20.
Objects are allocated with `make_tracked`, referenced through `tracked_ptr`, and destroyed by a background collector
thread once nothing reaches them, reference cycles included. A cheap write barrier keeps the collector concurrent
and pause-free.

This fork narrows SGCL to one small, fully specified surface. **[SPEC.md](SPEC.md) is the contract**: the supported
types and functions, the design of every primitive, and the behaviour of every operation when user code throws,
memory runs out or a precondition is broken. Anything SPEC.md does not list is an implementation detail.

```cpp
#include "sgcl/state_impl.h"   // in exactly one translation unit; others include "sgcl/sgcl.h"

struct Node {
    int value;
    sgcl::tracked_ptr<Node> next;
    explicit Node(int v) : value(v) {}
};

int main() {
    sgcl::tracked_ptr<Node> a = sgcl::make_tracked<Node>(1);
    a->next = sgcl::make_tracked<Node>(2);
    a->next->next = a;              // a cycle: collected once `a` goes away
    a = nullptr;
    sgcl::collector::force_collect(true);
    sgcl::collector::terminate();   // before the process exits
}
```

Exactly one translation unit of the program must include `sgcl/state_impl.h`, which defines the process-wide state
(SPEC.md §3.8).

## Tests

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug && cmake --build build -j8
build/tests/tests && build/tests/static_init_test && build/tests/multi_image/multi_image_test
```

The `external/googletest` submodule is needed for the tests only.

`tests/random.cpp` runs random programs against a model that knows, without SGCL, what must still be alive. Two
variables extend it: `SGCL_TEST_ROUNDS=100` runs a hundred times as many programs, and `SGCL_TEST_SEED=<n>` starts from
another one (a failure prints its seed). CI repeats every test under AddressSanitizer, UndefinedBehaviorSanitizer and
ThreadSanitizer, the last with [`tests/sanitizers/tsan.supp`](tests/sanitizers/tsan.supp).

CI fails a change that leaves more lines or conditions untested than [`tests/coverage/`](tests/coverage/README.md)
records, over macOS, Linux and Windows together. The tool is NatPy's `tools/coverage_gate.py`, and its rules are in
[testing.md §11](https://github.com/Guayacan-studio/NatPy/blob/main/docs/04-compiler-internals/testing.md). To run it
here, with Clang and a checkout of NatPy beside this one:

```bash
python3 tests/coverage/run.py check     # compare this machine with the baseline
python3 tests/coverage/run.py update    # record it: a deliberate rise, or less code left untested
```

## Performance

[`tests/performance/benchmarks.cpp`](tests/performance/benchmarks.cpp) times allocation, pointer stores, the containers,
the collection of live objects and of garbage, and what a program waits while the collector works.

```bash
python3 tests/performance/run.py show                        # the nanoseconds of every operation
python3 tests/performance/run.py compare --base origin/main  # fails when an operation became slower
python3 tests/performance/run.py growth                      # fails when it costs more the larger the heap is
```

CI runs the last two. `compare` builds and runs both versions on the same machine, by turns, so no recorded time can go
stale. A slowdown on purpose goes in [`accepted.txt`](tests/performance/accepted.txt) with its reason.

## License

Apache-2.0; see [LICENSE](LICENSE).
