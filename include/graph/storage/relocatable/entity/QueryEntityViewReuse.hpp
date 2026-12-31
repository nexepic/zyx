#pragma once
// Isolation-only diagnostic: reuse a previously authenticated copied page view,
// never prefetch/reorder, never hold BufferPool pins across source calls.
#include "graph/storage/relocatable/entity/EntityPage.hpp"
#include "graph/storage/relocatable/metadata/RelocatableMetadataStore.hpp"
#include "graph/query/execution/MaterializedByteBudget.hpp"
#include "graph/utils/OwnedPmrAllocator.hpp"
#include "graph/debug/PerfTrace.hpp"
#include <array>
#include <memory>
#include <optional>
#include <variant>
#include <type_traits>
#include <algorithm>
#include <utility>
namespace graph::storage {
class QueryEntityViewReuse final {
public:
 struct Entry final {
  PageId id; EntityPageRecordKind kind;
  std::array<std::byte,RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES> payload{};
  std::optional<EntityPageReadView> view;
  Entry(PageId page,EntityPageRecordKind k,const PageOwnerHeader& owner,std::span<const std::byte> bytes):id(page),kind(k){
   if(bytes.size()!=payload.size())throw std::logic_error("validated entity page payload size changed");
   std::copy(bytes.begin(),bytes.end(),payload.begin());
   view.emplace(EntityPageReadView::open(owner,payload));
  }
 };
 explicit QueryEntityViewReuse(bool on,bool wider=false) noexcept:enabled_(on),previous_(current),slots_(wider?16U:8U){current=this;}
 ~QueryEntityViewReuse(){clear();current=previous_;}
 QueryEntityViewReuse(const QueryEntityViewReuse&)=delete;QueryEntityViewReuse&operator=(const QueryEntityViewReuse&)=delete;
 inline static thread_local QueryEntityViewReuse* current=nullptr;
 bool available(const void* store,const MetadataSnapshotPin& pin){
  if(!enabled_||!pin.isValid())return false;
  auto owner=utils::OwnedAllocationScope::owner();
  const auto* budget=dynamic_cast<const query::execution::MaterializedByteBudget*>(owner.get());
  if(store_&&(store_!=store||pin_!=&pin||db_!=pin.superblock().database_id||gen_!=pin.superblock().generation||owner_.get()!=owner.get())){
   clear();enabled_=false;return false;
  }
  if(!budget||budget->availableWithParent()<4U*1024U*1024U){clear();return false;}
  if(!store_){store_=store;pin_=&pin;db_=pin.superblock().database_id;gen_=pin.superblock().generation;owner_=std::move(owner);}
  return true;
 }
 std::shared_ptr<const Entry> lookup(PageId id,EntityPageRecordKind kind){
  for(size_t i=0;i<slots_;++i)if(entries_[i]&&entries_[i]->id==id&&entries_[i]->kind==kind){
   age_[i]=++clock_;debug::PerfTrace::addValue("entity_view_diag.hit",1);return entries_[i];
  }
  debug::PerfTrace::addValue("entity_view_diag.miss",1);return {};
 }
 std::shared_ptr<const Entry> retain(PageId id,EntityPageRecordKind kind,const PageOwnerHeader& header,std::span<const std::byte> bytes){
  if(!enabled_||!owner_)return {};
  const size_t slot=static_cast<size_t>(std::min_element(age_.begin(),age_.begin()+slots_)-age_.begin());
  entries_[slot].reset();age_[slot]=0;
  try{
   auto e=std::allocate_shared<Entry>(utils::OwnedPmrAllocator<Entry>(owner_),id,kind,header,bytes);
   entries_[slot]=e;age_[slot]=++clock_;debug::PerfTrace::addValue("entity_view_diag.retained",1);return e;
  }catch(const query::execution::detail::ResourceAdmissionDenied&){clear();return {};}
 }
private:
 void clear()noexcept{for(auto&e:entries_)e.reset();age_.fill(0);clock_=0;}
 bool enabled_;QueryEntityViewReuse*previous_;const void*store_=nullptr;const MetadataSnapshotPin*pin_=nullptr;
 DatabaseId db_{};Generation gen_{};std::shared_ptr<std::pmr::memory_resource>owner_;
 size_t slots_=8U;std::array<std::shared_ptr<const Entry>,16> entries_{};std::array<uint64_t,16>age_{};uint64_t clock_=0;
};
template<class Loaded>class DiagnosticEntityReadPage final {
 std::variant<Loaded,std::shared_ptr<const QueryEntityViewReuse::Entry>> held_;
public:
 explicit DiagnosticEntityReadPage(Loaded&& v):held_(std::in_place_index<0>,std::move(v)){}
 explicit DiagnosticEntityReadPage(std::shared_ptr<const QueryEntityViewReuse::Entry> v):held_(std::in_place_index<1>,std::move(v)){}
 const EntityPageReadView& view()const {if(held_.index()==0)return std::get<0>(held_).page;return *std::get<1>(held_)->view;}
};
template<class Loader>auto diagnosticEntityReadPage(const void* store,const MetadataSnapshotPin& pin,PageId id,EntityPageRecordKind kind,Loader&&loader){
 using Loaded=std::invoke_result_t<Loader>;
 auto* scope=QueryEntityViewReuse::current;
 const bool active=scope&&scope->available(store,pin);
 if(active)if(auto cached=scope->lookup(id,kind))return DiagnosticEntityReadPage<Loaded>(std::move(cached));
 auto page=loader(); // original complete route/page/owner/CRC/layout checks on first access
 if(active&&scope->available(store,pin)){
  std::shared_ptr<const QueryEntityViewReuse::Entry> saved;
  if(page.pinned_contents)saved=scope->retain(id,kind,page.pinned_contents->owner,page.pinned_contents->payload());
  else if(page.copied_contents)saved=scope->retain(id,kind,page.copied_contents->contents.owner,page.copied_contents->contents.payload);
  if(saved)return DiagnosticEntityReadPage<Loaded>(std::move(saved)); // no BufferPool pin retained
 }
 return DiagnosticEntityReadPage<Loaded>(std::move(page));
}
}
