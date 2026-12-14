#pragma once
#include <memory_resource>
namespace pintrial {
// Synchronous, non-owning marker for stack-local verification containers.
// Only the explicit preparation operation installs this prepaid workspace.
struct Scratch final {
 inline static thread_local std::pmr::memory_resource* current=nullptr;
 std::pmr::memory_resource* prior=current;
 explicit Scratch(std::pmr::memory_resource *resource){current=resource;}
 Scratch(const Scratch&)=delete;
 ~Scratch(){current=prior;}
};
}
