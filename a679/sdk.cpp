#include "stages.hpp"
#include "zyx/zyx.hpp"
#include "graph/debug/PerfTrace.hpp"
#include <algorithm>
#include <csignal>
#include <cstdint>
#include <dlfcn.h>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <ucontext.h>
#include <unistd.h>
#include <vector>
#include <ctime>

static volatile std::sig_atomic_t samples = 0;
static uintptr_t counters[16384];
static void sample(int, siginfo_t *, void *frame) {
    const auto index = samples;
    if (index < 16384) {
        counters[index] = static_cast<ucontext_t *>(frame)->uc_mcontext.gregs[REG_RIP];
        samples = index + 1;
    }
}
static void check(bool ok) { if (!ok) throw std::runtime_error("A678 assertion"); }
static uint64_t ns(clockid_t clock) {
    timespec t{};
    check(clock_gettime(clock, &t) == 0);
    return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}
int main(int argc, char **argv) try {
    check(argc == 7);
    const std::string mode = argv[2];
    const bool profiling = mode == "sample";
    const int columns = std::stoi(argv[5]);
    std::vector<std::vector<int64_t>> expected;
    std::ifstream in(argv[4]);
    check(in.good());
    int64_t value;
    while (in >> value) {
        std::vector<int64_t> row{value};
        for (int i = 1; i < columns; ++i) {
            check(bool(in >> value));
            row.push_back(value);
        }
        expected.push_back(std::move(row));
    }
    std::sort(expected.begin(), expected.end());
    timer_t timer{};
    if (profiling) {
        struct sigaction action{};
        action.sa_sigaction = sample;
        action.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&action.sa_mask);
        check(sigaction(SIGPROF, &action, nullptr) == 0);
        sigevent event{};
        event.sigev_notify = SIGEV_THREAD_ID;
        event.sigev_signo = SIGPROF;
        event._sigev_un._tid = gettid();
        check(timer_create(CLOCK_THREAD_CPUTIME_ID, &event, &timer) == 0);
    }
    zyx::Database db(argv[1]);
    db.setThreadPoolSize(1);
    auto start = ns(CLOCK_MONOTONIC);
    check(db.openIfExists());
    auto opened = ns(CLOCK_MONOTONIC);
    auto tx = db.beginReadOnlyTransaction();
    auto began = ns(CLOCK_MONOTONIC);
    std::cout << "OPEN " << opened-start << ' ' << began-opened << std::endl;
    using Trace = graph::debug::PerfTrace;
    for (int j = 0; j < std::stoi(argv[6]); ++j) {
        samples = 0;
        if (mode == "counts") { Trace::reset(); Trace::setValueCollectionEnabled(true); }
        std::vector<std::vector<int64_t>> rows;
        if (profiling) {
            itimerspec spec{{0, 251003}, {0, 35001 + (getpid()+j*3167)%198000}};
            check(timer_settime(timer, 0, &spec, nullptr) == 0);
        }
        auto wall = ns(CLOCK_MONOTONIC), cpu = ns(CLOCK_THREAD_CPUTIME_ID);
        if(mode=="stages")a679::start();
        auto result = tx.execute(argv[3]);
        if(mode=="stages")a679::stop();
        auto returned = ns(CLOCK_MONOTONIC), cpuReturned = ns(CLOCK_THREAD_CPUTIME_ID);
        if (profiling) {
            itimerspec stop{};
            check(timer_settime(timer, 0, &stop, nullptr) == 0);
        }
        if (!result.isSuccess()) throw std::runtime_error(result.getError());
        check(result.getColumnCount() == columns);
        while (result.hasNext()) {
            result.next();
            auto &row = rows.emplace_back();
            for (int k = 0; k < columns; ++k) row.push_back(std::get<int64_t>(result.get(k)));
        }
        auto complete = ns(CLOCK_MONOTONIC), cpuComplete = ns(CLOCK_THREAD_CPUTIME_ID);
        std::sort(rows.begin(), rows.end());
        check(rows == expected);
        std::cout << "RUN " << j << ' ' << returned-wall << ' ' << complete-returned << ' '
                  << cpuReturned-cpu << ' ' << cpuComplete-cpuReturned << ' ' << rows.size() << ' '
                  << samples << std::endl;
        if(mode=="stages") {
            std::cout << "WORK " << a679::directCandidates << ' ' << a679::rowsBuilt << ' '
                      << a679::batchRows << ' ' << a679::rejected << ' ' << a679::delivered << ' '
                      << a679::directFilteredCandidates << ' ' << a679::directFilteredPassed << ' ' << a679::referenceCandidates << '\n';
            for(size_t i=0;i<a679::stats.size();++i) {
                const auto &v=a679::stats[i];
                std::cout << "STAGE " << i << ' ' << v.wall << ' ' << v.cpu << ' ' << v.entries << ' '
                          << v.checked << ' ' << v.nowChecked << ' ' << v.rowBytes << '\n';
            }
        }
        if (profiling) for (int i = 0; i < samples; ++i) {
            Dl_info dl{};
            const auto pc = counters[i];
            const bool found = dladdr(reinterpret_cast<void *>(pc), &dl);
            std::cout << "PC " << std::hex << pc << std::dec << ' '
                      << (found && dl.dli_fname ? dl.dli_fname : "?") << ' '
                      << (found && dl.dli_sname ? dl.dli_sname : "?") << '\n';
        }
        if (mode == "counts") {
            Trace::setValueCollectionEnabled(false);
            for (const auto &[key, v] : Trace::snapshotAndReset())
                if (v.valueCalls) std::cout << "TRACE " << key << ' ' << v.valueCalls << ' '
                                            << v.totalValue << ' ' << v.maximumValue << '\n';
        }
    }
    tx.rollback();
    db.close();
    if (profiling) check(timer_delete(timer) == 0);
} catch (const std::exception &err) {
    std::cerr << err.what() << '\n';
    return 1;
}
