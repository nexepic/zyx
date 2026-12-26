#pragma once
#include <array>
#include <cstdint>
#include <ctime>
namespace a679 {
enum Phase { Other, Supply, Source, Select, Bind, Prefetch, Handoff, Predicate, Aggregate, Cleanup, Labels, Measure, Read, Emit, Input, PhaseCount };
struct Tick { uint64_t wall, cpu; };
inline Tick now() {
    timespec wall{}, cpu{};
    clock_gettime(CLOCK_MONOTONIC, &wall);
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu);
    return {uint64_t(wall.tv_sec)*1000000000+wall.tv_nsec,uint64_t(cpu.tv_sec)*1000000000+cpu.tv_nsec};
}
struct Count {
    uint64_t wall{},cpu{},entries{},checked{},nowChecked{},rowBytes{};
};
inline thread_local std::array<Count,PhaseCount> stats;
inline thread_local Phase current=Other;
inline thread_local Tick last{};
inline thread_local bool active=false;
inline thread_local uint64_t referenceCandidates{},directCandidates{},rowsBuilt{},batchRows{},rejected{},delivered{},directFilteredCandidates{},directFilteredPassed{};
inline void change(Phase next) {
    const auto time=now();
    stats[current].wall+=time.wall-last.wall;
    stats[current].cpu+=time.cpu-last.cpu;
    last=time;
    current=next;
}
struct Stage {
    Phase prior=PhaseCount;
    explicit Stage(Phase phase) {
        if (active && current!=phase) {
            prior=current;
            change(phase);
            ++stats[phase].entries;
        }
    }
    ~Stage() { if (prior!=PhaseCount)change(prior); }
};
inline void start() {
    stats={};current=Other;
    referenceCandidates=directCandidates=rowsBuilt=batchRows=rejected=delivered=directFilteredCandidates=directFilteredPassed=0;
    last=now();active=true;
}
inline void stop() { change(Other);active=false; }
}
