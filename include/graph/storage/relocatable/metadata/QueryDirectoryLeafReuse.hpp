#pragma once
// Isolation-only bounded same-snapshot directory leaf diagnostic.
// Positive, complete two-ID hits only; misses use the original cursor.
#include "graph/storage/relocatable/metadata/LocationDirectory.hpp"
#include "graph/storage/relocatable/metadata/MetadataPageReadContext.hpp"
#include "graph/query/execution/MaterializedByteBudget.hpp"
#include "graph/utils/OwnedPmrAllocator.hpp"
#include "graph/debug/PerfTrace.hpp"
#include <array>
#include <algorithm>
#include <memory>
#include <limits>
namespace graph::storage {
class QueryDirectoryLeafReuse final {
 struct Leaf {
  bool valid=false; MetadataDirectoryType type{}; uint64_t ordinal=0,age=0;
  size_t count=0; std::array<LocationLeafEntry,RSS_LOCATION_LEAF_MAX_ENTRIES> entries{};
 };
 struct Bank { std::array<Leaf,4> leaves{}; uint64_t clock=0; };
 bool enabled_; bool single_enabled_; QueryDirectoryLeafReuse* previous_;
 struct SingleBank {std::array<Leaf,256> leaves{};};
 std::shared_ptr<SingleBank> single_bank_;
 const StorageIO* io_=nullptr; const void* store_=nullptr;
 std::shared_ptr<MetadataPageReadContext> context_;
 std::shared_ptr<std::pmr::memory_resource> owner_;
 std::shared_ptr<Bank> bank_;
 uint64_t epoch_=0;
 void clear() noexcept {single_bank_.reset();bank_.reset();}
 bool ready(const void*store,const StorageIO&io,const Superblock&sb) {
  if(!enabled_)return false;
  auto c=MetadataPageReadContext::Scope::currentOwner(io);
  auto o=utils::OwnedAllocationScope::owner();
  const auto* budget=dynamic_cast<const query::execution::MaterializedByteBudget*>(o.get());
  const auto epoch=io.dataMutationEpoch();
  if(!c||!c->authenticates(sb)||!budget||epoch==std::numeric_limits<uint64_t>::max()) {clear();return false;}
  if(store_&&(store_!=store||io_!=&io||context_.get()!=c.get()||owner_.get()!=o.get()||epoch_!=epoch)){clear();enabled_=false;return false;}
  if(budget->availableWithParent()<4U*1024U*1024U){clear();return false;}
  if(!store_){store_=store;io_=&io;context_=std::move(c);owner_=std::move(o);epoch_=epoch;}
  if(!bank_)try{bank_=std::allocate_shared<Bank>(utils::OwnedPmrAllocator<Bank>(owner_));}
  catch(const query::execution::detail::ResourceAdmissionDenied&){return false;}
  return true;
 }
 Leaf* find(MetadataDirectoryType type,uint64_t ordinal) {
  for(auto &p:bank_->leaves)if(p.valid&&p.type==type&&p.ordinal==ordinal){p.age=++bank_->clock;return &p;}return nullptr;
 }
public:
 explicit QueryDirectoryLeafReuse(bool enabled,bool singleton=false)noexcept:enabled_(enabled),single_enabled_(singleton),previous_(current){current=this;}
 ~QueryDirectoryLeafReuse(){clear();current=previous_;}
 QueryDirectoryLeafReuse(const QueryDirectoryLeafReuse&)=delete;
 QueryDirectoryLeafReuse&operator=(const QueryDirectoryLeafReuse&)=delete;
 inline static thread_local QueryDirectoryLeafReuse* current=nullptr;
 // Called only after original positive leaf read/route validation, not from
 // caller-provided logical location or speculative read.
 void remember(const void*store,const StorageIO&io,const Superblock&sb,MetadataDirectoryType type,uint64_t ordinal,
               const LocationLeafPage&page) {
  if(page.entries.empty()||page.entries.size()>RSS_LOCATION_LEAF_MAX_ENTRIES||page.directory_type!=type||!ready(store,io,sb))return;
  auto* p=find(type,ordinal);
  if(!p)p=&*std::min_element(bank_->leaves.begin(),bank_->leaves.end(),[](const auto&a,const auto&b){return (!a.valid?0:a.age)<(!b.valid?0:b.age);});
  p->valid=true;p->type=type;p->ordinal=ordinal;p->age=++bank_->clock;p->count=page.entries.size();
  std::copy(page.entries.begin(),page.entries.end(),p->entries.begin());
  debug::PerfTrace::addValue("directory_leaf_diag.retained",1);
 }
 // Positive singleton Node lookups only, independently gated; direct-map slots
 // bounded by actual admitted owned allocation, no negative cache or prefetch.
 void rememberSingle(const void*store,const StorageIO&io,const Superblock&sb,MetadataDirectoryType type,uint64_t ordinal,const LocationLeafPage&page) {
  if(!single_enabled_||type!=MetadataDirectoryType::MDT_NODE_ENTITY||page.entries.empty()||page.entries.size()>RSS_LOCATION_LEAF_MAX_ENTRIES||page.directory_type!=type||!ready(store,io,sb))return;
  if(!single_bank_)try{single_bank_=std::allocate_shared<SingleBank>(utils::OwnedPmrAllocator<SingleBank>(owner_));}
  catch(const query::execution::detail::ResourceAdmissionDenied&){return;}
  auto &p=single_bank_->leaves[ordinal%256];p.valid=true;p.type=type;p.ordinal=ordinal;p.count=page.entries.size();
  std::copy(page.entries.begin(),page.entries.end(),p.entries.begin());
  debug::PerfTrace::addValue("directory_single_diag.retained",1);
 }
 bool findSingle(const void*store,const StorageIO&io,const Superblock&sb,MetadataDirectoryType type,
               std::span<const uint64_t>ids,std::span<std::optional<EntityPageLocation>> results,
               const CancellationCheckpoint* cancellation) {
  if(!single_enabled_||ids.size()!=1||type!=MetadataDirectoryType::MDT_NODE_ENTITY||!ready(store,io,sb)||!single_bank_)return false;
  if(cancellation)cancellation->check();
  auto ordinal=(ids[0]-1)/RSS_LOCATION_LEAF_MAX_ENTRIES;auto &p=single_bank_->leaves[ordinal%256];
  if(!p.valid||p.type!=type||p.ordinal!=ordinal){debug::PerfTrace::addValue("directory_single_diag.miss",1);return false;}
  auto end=p.entries.begin()+p.count;
  auto it=std::lower_bound(p.entries.begin(),end,ids[0],[](const auto&e,uint64_t id){return e.logical_id<id;});
  if(it==end||it->logical_id!=ids[0])return false;
  const EntityPageLocation staged={ids[0],PageId(it->segment_id.value()),it->first_page,static_cast<uint32_t>(it->generation.value())};
  if(cancellation)cancellation->check();
  if(io.dataMutationEpoch()!=epoch_){clear();enabled_=false;return false;}
  results[0]=staged;debug::PerfTrace::addValue("directory_single_diag.hit",1);return true;
 }
 bool findPair(const void*store,const StorageIO&io,const Superblock&sb,MetadataDirectoryType type,
               std::span<const uint64_t>ids,std::span<std::optional<EntityPageLocation>> results,
               const CancellationCheckpoint* cancellation) {
  if(ids.size()!=2||!ready(store,io,sb))return false;
  if(cancellation)cancellation->check();
  std::array<EntityPageLocation,2> staged{};
  for(size_t i=0;i<2;++i){
   const auto ordinal=(ids[i]-1)/RSS_LOCATION_LEAF_MAX_ENTRIES;auto*p=find(type,ordinal);
   if(!p)return false;
   auto end=p->entries.begin()+p->count;
   auto it=std::lower_bound(p->entries.begin(),end,ids[i],[](const auto&e,uint64_t id){return e.logical_id<id;});
   if(it==end||it->logical_id!=ids[i])return false; // no negative cache
   staged[i]={ids[i],PageId(it->segment_id.value()),it->first_page,static_cast<uint32_t>(it->generation.value())};
  }
  if(cancellation)cancellation->check();
  if(io.dataMutationEpoch()!=epoch_){clear();enabled_=false;return false;}
  for(size_t i=0;i<2;++i)results[i]=staged[i];
  debug::PerfTrace::addValue("directory_leaf_diag.hit",1);return true;
 }
};
}
