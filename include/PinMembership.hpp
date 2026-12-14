#pragma once
#include <stop_token>
#include "MembershipScratch.hpp"
#include "graph/query/execution/PrepaidMemoryResource.hpp"
#include "graph/query/execution/MaterializedByteBudget.hpp"
#include "graph/debug/PerfTrace.hpp"
#include <memory_resource>
#include <vector>
#include <memory>
namespace pintrial {
namespace rd=graph::query::execution::detail;
// Bound each allocate_shared request, including its implementation control block.
template<class T> struct Bootstrap {
 using value_type=T;
 static constexpr size_t limit=512;
 Bootstrap()=default;
 template<class U> Bootstrap(const Bootstrap<U>&) noexcept {}
 T* allocate(size_t n){
  if(n!=1||sizeof(T)>limit)throw rd::ResourceAdmissionDenied();
  return std::allocator<T>{}.allocate(n);
 }
 void deallocate(T*p,size_t n)noexcept{std::allocator<T>{}.deallocate(p,n);}
 template<class U>bool operator==(const Bootstrap<U>&)const noexcept{return true;}
};
using Budget=graph::query::execution::MaterializedByteBudget;
struct Builder {
 static constexpr size_t workspaceBytes=64U<<10;
 std::shared_ptr<rd::PrepaidMemoryResource> scratch;
 std::shared_ptr<Budget> mem;
 std::pmr::vector<uint64_t> bits;
 std::weak_ptr<void> ctx;
 const void* pin=nullptr;
 size_t built=0;
 static constexpr size_t allowance=131072;
 explicit Builder(const std::shared_ptr<rd::ResourceAccount>&a):
 scratch(std::allocate_shared<rd::PrepaidMemoryResource>(Bootstrap<rd::PrepaidMemoryResource>{},a,workspaceBytes)),
 mem(std::allocate_shared<Budget>(Bootstrap<Budget>{},a->maximum(),a)),bits(mem.get()){}
};
struct Table {
 rd::ResourceLease::Resident grant;
 std::unique_ptr<uint64_t[]> bits;
 std::weak_ptr<void> ctx;
 const void* pin=nullptr;
 size_t built=0,peak=0,retained=0,words=0; bool singleSlot=false;
 mutable std::shared_ptr<void> session;
 bool has(uint64_t id)const{return id/64<words&&(bits[id/64]>>(id%64)&1);}
};
struct Provider {
 virtual ~Provider()=default;virtual void resetTrial()=0;
 virtual bool prepare(Builder&,std::stop_token)const=0;
 const Table* active=nullptr;
};
struct Scope {
 Provider *provider;
 Scope(Provider *p,const Table*t):provider(p){if(p)p->active=t;}
 ~Scope(){if(provider){provider->resetTrial();provider->active=nullptr;}}
};
}
