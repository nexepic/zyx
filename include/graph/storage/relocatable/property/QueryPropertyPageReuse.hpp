#pragma once
// Isolated diagnostic: copy only already authenticated pinned property pages.
// No speculative fetch, no retained buffer pool pin, unchanged source order.
#include "graph/storage/relocatable/allocation/SlottedPagePool.hpp"
#include "graph/storage/relocatable/metadata/RelocatableMetadataStore.hpp"
#include "graph/query/execution/MaterializedByteBudget.hpp"
#include "graph/utils/OwnedPmrAllocator.hpp"
#include "graph/debug/PerfTrace.hpp"
#include <array>
#include <algorithm>
#include <memory>
#include <limits>
namespace graph::storage {
class QueryPropertyPageReuse {
public:
 struct Entry {
  std::array<std::byte,RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES> bytes{};
  std::optional<SlottedPageReadView> view;
  Entry(const PageOwnerHeader& owner,std::span<const std::byte> payload) {
   if(payload.size()>bytes.size())throw std::logic_error("authenticated property page payload exceeds fixed frame");
   std::copy(payload.begin(),payload.end(),bytes.begin());
   view.emplace(SlottedPageReadView::open(owner,std::span<const std::byte>(bytes.data(),payload.size())));
  }
 };
private:
 struct Bank {
  std::array<uint64_t,1024> ids{},ages{};
  std::array<std::shared_ptr<const Entry>,1024> entries{};
  uint64_t clock=0;
 };
 size_t capacity_;
 QueryPropertyPageReuse* previous_;
 const void* store_=nullptr;const MetadataSnapshotPin* pin_=nullptr;
 DatabaseId db_{};Generation generation_{};
 uint64_t epoch_=0;
 std::shared_ptr<std::pmr::memory_resource> owner_;
 std::shared_ptr<Bank> bank_;
 bool ready(const void* store,const MetadataSnapshotPin& pin,uint64_t epoch) {
  if(!capacity_||!pin.isValid())return false;
  auto owner=utils::OwnedAllocationScope::owner();
  auto budget=dynamic_cast<const query::execution::MaterializedByteBudget*>(owner.get());
  if(store_&&(store_!=store||pin_!=&pin||db_!=pin.superblock().database_id||generation_!=pin.superblock().generation||epoch_!=epoch||owner_.get()!=owner.get())){
   bank_.reset();capacity_=0;return false;
  }
  if(!budget||epoch==std::numeric_limits<uint64_t>::max()||budget->availableWithParent()<8U*1024U*1024U){
   bank_.reset();return false;
  }
  if(!store_){store_=store;pin_=&pin;db_=pin.superblock().database_id;generation_=pin.superblock().generation;epoch_=epoch;owner_=owner;}
  if(!bank_)try{bank_=std::allocate_shared<Bank>(utils::OwnedPmrAllocator<Bank>(owner_));}
  catch(const query::execution::detail::ResourceAdmissionDenied&){return false;}
  catch(const query::execution::MaterializedByteLimitExceeded&){return false;}
  catch(const std::bad_alloc&){return false;}
  return bool(bank_);
 }
public:
 inline static thread_local QueryPropertyPageReuse* current=nullptr;
 explicit QueryPropertyPageReuse(size_t cap)noexcept:capacity_(cap==512||cap==1024?cap:0),previous_(current){current=this;}
 ~QueryPropertyPageReuse(){bank_.reset();current=previous_;}
 QueryPropertyPageReuse(const QueryPropertyPageReuse&)=delete;
 QueryPropertyPageReuse&operator=(const QueryPropertyPageReuse&)=delete;
 std::shared_ptr<const Entry> find(const void* store,const MetadataSnapshotPin& pin,uint64_t epoch,PageId id){
  if(!ready(store,pin,epoch))return {};
  const auto end=bank_->ids.begin()+capacity_;
  const auto i=std::find(bank_->ids.begin(),end,id.value());
  if(i==end){debug::PerfTrace::addValue("property_page_reuse.miss",1);return {};}
  auto n=size_t(i-bank_->ids.begin());bank_->ages[n]=++bank_->clock;
  debug::PerfTrace::addValue("property_page_reuse.hit",1);return bank_->entries[n];
 }
 void remember(const void* store,const MetadataSnapshotPin& pin,uint64_t epoch,PageId id,const SlottedPagePinnedRead& read){
  if(!ready(store,pin,epoch))return;
  const auto n=size_t(std::min_element(bank_->ages.begin(),bank_->ages.begin()+capacity_)-bank_->ages.begin());
  bank_->entries[n].reset();bank_->ids[n]=0;bank_->ages[n]=0;
  try{
   auto saved=std::allocate_shared<Entry>(utils::OwnedPmrAllocator<Entry>(owner_),read.contents.owner,read.contents.payload());
   if(saved->view->pageId()!=id)throw std::logic_error("authenticated property page identity changed");
   bank_->entries[n]=std::move(saved);bank_->ids[n]=id.value();bank_->ages[n]=++bank_->clock;debug::PerfTrace::addValue("property_page_reuse.retained",1);
  }catch(const query::execution::detail::ResourceAdmissionDenied&){bank_.reset();}
  catch(const query::execution::MaterializedByteLimitExceeded&){bank_.reset();}
  catch(const std::bad_alloc&){bank_.reset();}
 }
};
}
