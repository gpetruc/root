// Test ROOT::gCoreMutex (TReentrantRWLock<std::mutex, RecurseCountsTBBUnique>) from std::threads:
//  1. mutual exclusion of a plain counter under write lock
//  2. recursive write lock in the same thread
//  3. read->write upgrade in the same thread (the pattern of RLoopManager::Jit)
//  4. concurrent readers + writer
#include <ROOT/TIOFeatures.hxx>  // for ROOT::EnableThreadSafety decl on old versions
#include <TVirtualRWMutex.h>
#include <TROOT.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

extern TVirtualMutex *gGlobalMutex;

int main(int argc, char **argv) {
    std::string mode = argc > 1 ? argv[1] : "exclusion";
    int nthreads = argc > 2 ? atoi(argv[2]) : 8;
    int niters = argc > 3 ? atoi(argv[3]) : 20000;
    ROOT::EnableThreadSafety();
    auto *m = ROOT::gCoreMutex;
    std::printf("mode=%s threads=%d iters=%d mutex=%p\n", mode.c_str(), nthreads, niters, (void *)m);
    std::fflush(stdout);

    if (mode == "exclusion") {
        long counter = 0; // plain, racy unless the lock works
        std::vector<std::thread> ts;
        for (int t = 0; t < nthreads; ++t)
            ts.emplace_back([&] {
                for (int i = 0; i < niters; ++i) {
                    R__WRITE_LOCKGUARD(ROOT::gCoreMutex);
                    long v = counter;
                    std::this_thread::yield();
                    counter = v + 1;
                }
            });
        for (auto &th : ts) th.join();
        long expect = (long)nthreads * niters;
        std::printf("counter=%ld expect=%ld -> %s\n", counter, expect, counter == expect ? "PASS" : "FAIL");
    } else if (mode == "recursion") {
        // nested write locks in one thread must not deadlock
        std::thread th([&] {
            R__WRITE_LOCKGUARD(ROOT::gCoreMutex);
            R__WRITE_LOCKGUARD(ROOT::gCoreMutex);
            std::printf("nested write ok\n");
        });
        th.join();
        std::printf("RESULT: PASS\n");
    } else if (mode == "upgrade") {
        // the RLoopManager::Jit pattern: hold read lock, then take write lock,
        // concurrently in several threads
        std::vector<std::thread> ts;
        std::atomic<int> done{0};
        for (int t = 0; t < nthreads; ++t)
            ts.emplace_back([&] {
                for (int i = 0; i < niters; ++i) {
                    R__READ_LOCKGUARD(ROOT::gCoreMutex);
                    R__WRITE_LOCKGUARD(ROOT::gCoreMutex);
                    done++;
                }
            });
        for (auto &th : ts) th.join();
        std::printf("done=%d expect=%d -> %s\n", done.load(), nthreads * niters, done == nthreads * niters ? "PASS" : "FAIL");
    } else if (mode == "rwexcl") {
        // detect readers overlapping a writer: readers mark themselves present,
        // the writer checks that no reader is present while it holds the lock
        std::atomic<long> readersInside{0};
        std::atomic<bool> writerInside{false};
        std::atomic<long> violations{0};
        std::vector<std::thread> ts;
        for (int t = 0; t < nthreads; ++t)
            ts.emplace_back([&] {
                for (int i = 0; i < niters; ++i) {
                    R__READ_LOCKGUARD(ROOT::gCoreMutex);
                    readersInside++;
                    std::this_thread::yield();
                    if (writerInside.load())
                        violations++;
                    readersInside--;
                }
            });
        std::thread w([&] {
            for (int i = 0; i < niters / 2; ++i) {
                R__WRITE_LOCKGUARD(ROOT::gCoreMutex);
                writerInside = true;
                std::this_thread::yield();
                if (readersInside.load() != 0)
                    violations++;
                writerInside = false;
            }
        });
        for (auto &th : ts) th.join();
        w.join();
        std::printf("violations=%ld -> %s\n", violations.load(), violations == 0 ? "PASS" : "FAIL");
    } else if (mode == "readwrite") {
        std::atomic<long> counter{0};
        std::atomic<bool> stop{false};
        std::vector<std::thread> ts;
        for (int t = 0; t < nthreads; ++t)
            ts.emplace_back([&] {
                for (int i = 0; i < niters; ++i) {
                    R__READ_LOCKGUARD(ROOT::gCoreMutex);
                    (void)counter.load();
                }
            });
        std::thread w([&] {
            for (int i = 0; i < niters / 10; ++i) {
                R__WRITE_LOCKGUARD(ROOT::gCoreMutex);
                counter++;
            }
        });
        for (auto &th : ts) th.join();
        w.join();
        std::printf("RESULT: PASS (writes %ld)\n", counter.load());
    }
    return 0;
}
