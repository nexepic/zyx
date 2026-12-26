#include <time.h>
#include "graph/core/PropertyDecodeAllocationScope.hpp"
#include "graph/storage/LogicalGraphTransactionOverlay.hpp"
#include "graph/storage/LogicalGraphTransactionMemoryProvider.hpp"
thread_local bool nativeRead=false; struct ReadScope{bool prev=nativeRead;ReadScope(){nativeRead=true;}~ReadScope(){nativeRead=prev;}};
#include <sstream>
#include "graph/storage/relocatable/schema/SystemCatalog.hpp"
#include "graph/storage/relocatable/metadata/RelocatableMetadataStore.hpp"
#include <functional>
namespace b334 {
using namespace graph::storage;
using Kind=SystemCatalogSchemaTokenKind;
inline constexpr auto rel=Kind::SCSTK_RELATIONSHIP_TYPE;
[[noreturn]] inline void invalid(const char* why){
 throw FormatException(FormatError::FERR_INVALID_STATE,why);
}
// Borrow the transaction's one existing session. Caller validates and finishes it once.
struct Stage {
 SystemCatalogWriteSession& tx;
 uint64_t edge(std::string_view name) const {return tx.ensureSchemaToken(rel,name);}
 uint64_t label(std::string_view name) const {return tx.ensureSchemaToken(Kind::SCSTK_LABEL,name);}
 ConstraintDefinition create(std::string_view name,ConstraintDefinition requested) const {
  if(requested.entity_kind!=ConstraintDefinitionEntityKind::CDEK_EDGE || requested.constraint_id || requested.schema_token_id)
   invalid("expected unbound edge constraint");
  requested.schema_token_id=edge(name);
  return tx.createConstraintDefinition(std::move(requested));
 }
};
// Construct only under the pinned read's admission scope. Never resolve with the writer's newer pin.
class Pinned {
 const SystemCatalog& cat;
 const MetadataSnapshotPin& pin;
 const Superblock& root;
 const std::function<void(size_t)>& admit;
 void check() const {
  if(!pin.isValid() || !cat.metadataStore().ownsSnapshot(pin) || pin.superblock()!=root || !admit)
   invalid("unbound B snapshot");
 }
public:
 Pinned(const SystemCatalog& c,const MetadataSnapshotPin& p,const Superblock& r,
        const std::function<void(size_t)>& a):cat(c),pin(p),root(r),admit(a){check();}
 Pinned(const SystemCatalog&,const MetadataSnapshotPin&,const Superblock&,std::function<void(size_t)>&&)=delete;
 std::string name(uint64_t id) const {
  check();
  if(!id)invalid("relocatable native logical reader has an invalid relationship-type resolver state");
  auto t=cat.findSchemaToken(pin,rel,id,admit);
  if(!t || t->name.empty())invalid("relocatable native logical reader found an unknown relationship-type Token");
  admit(t->name.capacity());
  return std::move(t->name);
 }
 ConstraintDefinition constraint(std::span<const std::byte> raw,uint64_t owner) const {
  check();
  auto d=ConstraintDefinitionCodec::decode(raw);
  if(d.constraint_id!=owner || d.entity_kind!=ConstraintDefinitionEntityKind::CDEK_EDGE)
   invalid("invalid B constraint owner");
  auto actual=cat.findConstraintDefinitionById(pin,owner);
  if(!actual || !(*actual==d))invalid("B constraint disagrees with catalog");
  (void)name(d.schema_token_id);
  return d;
 }
};
}

#include "graph/query/QueryGuard.hpp"
#include "graph/query/api/QueryEngine.hpp"
#include "graph/query/execution/ResourceCoordinator.hpp"
#include "graph/storage/relocatable/backend/RelocatableStorageBackend.hpp"
#include "graph/debug/PerfTrace.hpp"
#include <iostream>
#include <thread>
using namespace graph;
using T=debug::PerfTrace;
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <zlib.h>
#include <bit>
using namespace storage;
using namespace query::execution::detail;
using namespace std;
using U=uint64_t;
void ck(bool ok,const char*s="B307 invalid",int line=__builtin_LINE()){if(!ok)throw runtime_error(string(s)+to_string(line));}
#include "zyx/zyx.hpp"
#include "graph/storage/relocatable/schema/ConstraintMutationValidator.hpp"
#include "graph/storage/relocatable/schema/SystemCatalog.hpp"
#include "graph/query/execution/PrepaidMemoryResource.hpp"
using I=int64_t;
#include <filesystem>
// Isolated executable only. PMR upstream goes directly to libc to avoid double counting.
struct Direct:pmr::memory_resource{
 void* do_allocate(size_t n,size_t a)override{void*p;if(posix_memalign(&p,max(a,sizeof(void*)),n))throw bad_alloc();return p;}
 void do_deallocate(void*p,size_t,size_t)override{free(p);}
 bool do_is_equal(const pmr::memory_resource&r)const noexcept override{return this==&r;}
};
struct Admission {
 void* prior;
 inline static thread_local void* gate=nullptr;
 Admission(void*m):prior(gate){gate=m;}
 ~Admission(){gate=prior;}
};
// Only native prepaid admission and direct upstream run inside this boundary.
using Owner354=shared_ptr<graph::utils::UnmanagedAllocationResource>;
static thread_local Owner354* account354=nullptr;
struct Charge354{
 Owner354 hold;Owner354*prev=account354;
 Charge354(shared_ptr<pmr::memory_resource> m):hold(dynamic_pointer_cast<graph::utils::UnmanagedAllocationResource>(m)){ck(bool(hold));account354=&hold;}
 ~Charge354(){account354=prev;}
};
struct Head{void*raw;Owner354 owner;size_t n;};
void* measured(size_t n,size_t a){
 a=max(a,alignof(max_align_t));
 if(n>SIZE_MAX-sizeof(Head)-a-1)throw bad_alloc();
 auto total=max(n,size_t(1))+sizeof(Head)+a-1;
 Owner354 t;
 if(account354&&!nativeRead&&!Admission::gate){t=*account354;auto prev=exchange(account354,nullptr);try{t->reserveUnmanaged(total);}catch(...){(void)0;account354=prev;throw;}account354=prev;}
 void*r=malloc(total);if(!r){if(t)t->releaseUnmanaged(total);throw bad_alloc();}
 auto h=(Head*)(((uintptr_t)r+sizeof(Head)+a-1)&~(a-1))-1;
 new(h)Head{r,move(t),total};return h+1;
}
void unmeasure(void*p)noexcept{
 if(!p)return;auto h=((Head*)p)-1;auto t=move(h->owner);auto n=h->n;auto raw=h->raw;h->~Head();free(raw);if(t)t->releaseUnmanaged(n);
}
#define AX(B) void* operator new B(size_t n){return measured(n,alignof(max_align_t));} \
void* operator new B(size_t n,align_val_t a){return measured(n,size_t(a));} \
void operator delete B(void*p)noexcept{unmeasure(p);} \
void operator delete B(void*p,size_t)noexcept{unmeasure(p);} \
void operator delete B(void*p,align_val_t)noexcept{unmeasure(p);} \
void operator delete B(void*p,size_t,align_val_t)noexcept{unmeasure(p);}
AX()
AX([])

class Private368 final : public utils::UnmanagedAllocationResource {
std::mutex admission_;
 bool closed_=false;
public:
 // Only called after the publication and its allocation scopes unwind.
 // Remaining objects keep the lease through their final deallocation.
 void closeForAllocation() noexcept {
  std::lock_guard lock(admission_);
  closed_=true;
  auto retained=used();
  if(!grant_.trySet(retained))std::terminate();
  (void)0;
 }
	Private368(std::shared_ptr<ResourceAccount> account, size_t capacity,
		std::pmr::memory_resource *upstream = std::pmr::get_default_resource())
		: grant_(std::move(account)), capacity_(capacity), upstream_(upstream) {
		if (!upstream || capacity == 0U) throw std::invalid_argument("prepaid allocation requires a finite positive grant and upstream");
		grant_.set(capacity);
	}
	~Private368() override {
#ifdef ZYX_ENABLE_STORAGE_TEST_HOOKS
        ciTrace().summary(used(), peakAdmitted(), capacity_, grant_.bytes());
#endif
		// Refunding a grant while its allocated buffers remain live would let a
		// later owner reuse the same quota. Such lifetime misuse must fail closed.
		if (used_.load(std::memory_order_relaxed) != 0U) std::terminate();
	}
	Private368(const Private368 &) = delete;
	Private368 &operator=(const Private368 &) = delete;
    // Reserve an audited upper bound before adopting an existing non-PMR
    // buffer. Declare this owner before the buffer so teardown frees the
    // buffer first. These bytes are admitted capacity, not an RSS measurement.
    class ExternalReservation final {
    public:
        ExternalReservation(std::shared_ptr<Private368> resource, size_t bytes)
            : resource_(std::move(resource)), bytes_(bytes) {
            if (!resource_) throw std::invalid_argument("external buffer reservation requires an allocation grant");
            resource_->reserveBytes(bytes_);
        }
        ~ExternalReservation() { if (resource_) resource_->releaseBytes(bytes_); }
        ExternalReservation(const ExternalReservation &) = delete;
        ExternalReservation &operator=(const ExternalReservation &) = delete;
        ExternalReservation(ExternalReservation &&other) noexcept
            : resource_(std::move(other.resource_)), bytes_(std::exchange(other.bytes_, 0U)) {}
        ExternalReservation &operator=(ExternalReservation &&) = delete;
        // Growing admission is transactional; shrinking is only valid after
        // the caller has freed the corresponding external storage.
        void set(size_t bytes) {
            if (!resource_) throw std::logic_error("cannot resize a moved external reservation");
            if (bytes > bytes_) resource_->reserveBytes(bytes - bytes_);
            else resource_->releaseBytes(bytes_ - bytes);
            bytes_ = bytes;
        }
        [[nodiscard]] size_t bytes() const noexcept { return bytes_; }
    private:
        std::shared_ptr<Private368> resource_;
        size_t bytes_;
    };
	[[nodiscard]] size_t capacity() const noexcept { return capacity_; }
	[[nodiscard]] size_t used() const noexcept { return used_.load(std::memory_order_relaxed); }
	[[nodiscard]] size_t peakAdmitted() const noexcept { return peak_.load(std::memory_order_relaxed); }
	[[nodiscard]] size_t denials() const noexcept { return denials_.load(std::memory_order_relaxed); }
    void reserveUnmanaged(size_t bytes) override { reserveBytes(bytes); }
    void releaseUnmanaged(size_t bytes) noexcept override { releaseBytes(bytes); }
private:
	void reserveBytes(size_t bytes) {
  std::lock_guard lock(admission_);
  if(closed_) throw ResourceAdmissionDenied();
		size_t prior = used_.load(std::memory_order_relaxed);
		for (;;) {
			if (bytes > capacity_ - prior) {
				denials_.fetch_add(1U, std::memory_order_relaxed);
#ifdef ZYX_ENABLE_STORAGE_TEST_HOOKS
                if (ciTrace().allow()) {
                    std::(void)0;
                    std::fflush(stderr);
                }
#endif
				throw ResourceAdmissionDenied();
			}
			if (used_.compare_exchange_weak(prior, prior + bytes, std::memory_order_relaxed)) break;
		}
		size_t peak = peak_.load(std::memory_order_relaxed);
		while (peak < prior + bytes && !peak_.compare_exchange_weak(peak, prior + bytes, std::memory_order_relaxed)) {}
	}
	void releaseBytes(size_t bytes) noexcept {
        const auto previous = used_.fetch_sub(bytes, std::memory_order_relaxed);
#ifdef ZYX_ENABLE_STORAGE_TEST_HOOKS
        if (bytes && ciTrace().active() && ciTrace().allow()) {
            std::(void)0;
            std::fflush(stderr);
        }
#else
        (void)previous;
#endif
    }
	void *do_allocate(size_t bytes, size_t alignment) override {
		reserveBytes(bytes);
		try { return upstream_->allocate(bytes, alignment); }
		catch (...) { releaseBytes(bytes); throw; }
	}
	void do_deallocate(void *pointer, size_t bytes, size_t alignment) override {
		upstream_->deallocate(pointer, bytes, alignment);
		releaseBytes(bytes);
	}
	bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override { return this == &other; }
	// Last member destroyed, after the allocation counters and upstream binding.
	ResourceLease grant_;
	const size_t capacity_;
	std::pmr::memory_resource *upstream_;
	std::atomic<size_t> used_{0U}, peak_{0U}, denials_{0U};
#ifdef ZYX_ENABLE_STORAGE_TEST_HOOKS
    debug::CiBudgetTrace ciTrace() const noexcept { return {this,"prepaid"}; }
#endif
};
[[nodiscard]] std::shared_ptr<Private368> grant368(
                const std::shared_ptr<query::execution::detail::DatabaseResourceBudget> &domain) {
            using namespace query::execution::detail;
            // Private COW/B+Tree decode must not fall back to the snapshot's
            // CACHE owner. Prepay outside the publication gate using the existing
            // WRITE allowance. Root admission already protects maintenance and
            // subtracts every staged/concurrent owner; do not add an arbitrary
            // smaller COW limit that rejects an otherwise admitted rebuild.
            const size_t maximum = domain->classMaximum(ResourceClass::RCK_WRITE);
            if (!maximum) throw ResourceAdmissionDenied();
            auto account = std::make_shared<ResourceAccount>(domain, ResourceClass::RCK_WRITE, maximum);
            const size_t available = account->available();
            // Logical-ID capability nodes use a separate WRITE owner; leave
            // their bounded publication metadata room before taking the gate.
            constexpr size_t capabilityHeadroom = 4096U;
            if (available <= capabilityHeadroom) throw ResourceAdmissionDenied();
            // Keep concurrent transaction staging separate from the private
            // publication workspace (at most 96MiB of the default 128MiB class).
            const size_t stagingHeadroom = (std::min)(size_t{32U * 1024U * 1024U}, available / 4U);
            if (available - stagingHeadroom <= capabilityHeadroom) throw ResourceAdmissionDenied();
            const size_t capacity = available - stagingHeadroom - capabilityHeadroom;
            return std::make_shared<Private368>(std::move(account), capacity, std::pmr::new_delete_resource());
        }

struct Gate368:pmr::memory_resource{
 Private368*m;
 explicit Gate368(Private368*p):m(p){}
 void* do_allocate(size_t n,size_t a)override{Admission g(m);try{return m->allocate(n,a);}catch(...){(void)0;throw;}}
 void do_deallocate(void*p,size_t n,size_t a)override{m->deallocate(p,n,a);}
 bool do_is_equal(const pmr::memory_resource&r)const noexcept override{return this==&r;}
};

using Support=ConstraintSupportTree;
using Batch=LogicalGraphMutationBatch;
using K=LogicalGraphMutationEntityKind;
using PV=PropertyValue;
#include "graph/storage/relocatable/metadata/MetadataSnapshotRegistry.hpp"
#include "graph/storage/relocatable/metadata/MetadataPagePool.hpp"
#include "graph/storage/relocatable/metadata/MetadataWriteBatch.hpp"
#include "graph/storage/relocatable/format/SuperblockFile.hpp"
#include <fstream>
#include <bitset>
#include "graph/storage/relocatable/allocation/AllocatorDirectory.hpp"
#include "graph/storage/relocatable/allocation/SharedPagePool.hpp"
#include "graph/storage/relocatable/metadata/MetadataPageFile.hpp"
#include "graph/storage/relocatable/allocation/SharedPagePoolAllocator.hpp"
#include "graph/storage/relocatable/allocation/PhysicalSegmentAllocator.hpp"
#include "graph/storage/relocatable/metadata/MetadataPoolOwnership.hpp"
#include "graph/storage/relocatable/metadata/MetadataPageRouteDirectory.hpp"
namespace graph::storage{
 class SharedPagePoolAllocatorTestAccess{
 public:
 static U available(StorageIO&io,U off,const CatalogEntry&c){return SharedPagePoolAllocator::availableFrameCountUnderWrite(io,off,c);}
 static void append350(StorageIO&io,U offset,const CatalogEntry&c,SharedPagePoolPreparedAppend&a,PageLocation&l,LogSequenceNumber lsn){
 SharedPagePoolAllocator::prepareAppendPagesUnderWrite(io,offset,c,{&a,1},{&l,1},lsn);
 }
 static void stage(StorageIO&io,U offset,CatalogEntry&c,SharedPagePoolPreparedAppend&app,PageLocation&l,LogSequenceNumber lsn,U f){
 SharedPagePoolAllocator::prepareNewPoolPagesUnderWrite(io,offset,c,{&app,1},{&l,1},lsn,f);
 }
 };
}
namespace graph::storage{
 PageDirectoryBootstrapCodec::Bytes encodeB328(const PageDirectoryBootstrap&,span<const uint64_t,18>);
 
 
 
 BufferPoolPageKey bKey(const Superblock&sb){
  auto ref=sb.page_directory_root;ck(ref.isValid());
  return {PhysicalSegmentAllocator::checkedSlotOffset(sb.data_region_offset,ref.physical_slot)+4096*ref.frame_index,ref.generation.value()};
 }
 void checkRoot347(shared_ptr<StorageIO>,const Superblock&);
 // Strictly local to a single writer, never shared across I/O objects or writes.
 struct Proof374 {
  StorageIO& io;
  MetadataWriteBatch& batch;
  optional<Superblock> roots[2];
  U epochs[2]{};
  U hits=0,miss=0;
  inline static thread_local Proof374* active=nullptr;
  Proof374(StorageIO& i,MetadataWriteBatch& b):io(i),batch(b){ck(!active);active=this;}
  Proof374(const Proof374&)=delete;
  ~Proof374(){active=nullptr;(void)0;}
 };
}
#include "Scope.hpp"
namespace graph::storage {
 void validateB328(StorageIO&io,const Superblock&sb){
 fprintf(stderr,"validate %p %lu %lu %lu %p\n",(void*)&io,sb.generation.value(),sb.checkpoint_lsn.value(),io.dataMutationEpoch(),__builtin_return_address(0));
  if(!sb.usesPageDirectoryBootstrap()||!sb.page_directory_root.isValid())return;
  array<byte,4096> raw{};ck(io.readAt(bKey(sb),raw.data(),4096)==4096);
  auto decoded=PageDirectoryBootstrapCodec::decode(raw);
  if(LittleEndianCodec::readU16(raw,4)!=0xb329)return;
  ck(decoded.generation==sb.generation&&decoded.committed_lsn==sb.checkpoint_lsn,"B recovery context");
  if(auto x=Open401::active;x && x->io==&io && x->epoch!=UINT64_MAX &&
      io.dataMutationEpoch()==x->epoch && x->root==sb) return;
  auto p=Proof374::active;
  int slot=-1;
  const U epoch=io.dataMutationEpoch();
  if(p && &p->io==&io&&epoch!=UINT64_MAX){
   if(sb==p->batch.current())slot=0;
   else if(sb.generation==p->batch.generation()&&sb.checkpoint_lsn==p->batch.checkpointLsn())slot=1;
  }
  if(slot>=0&&p->roots[slot]&&*p->roots[slot]==sb&&p->epochs[slot]==epoch){
   fprintf(stderr,"hit %d\n",slot);++p->hits;(void)0;return;
  }
  checkRoot347(shared_ptr<StorageIO>(shared_ptr<StorageIO>{},&io),sb);
  if(slot>=0&&io.dataMutationEpoch()==epoch){
   p->roots[slot]=sb;p->epochs[slot]=epoch;++p->miss;
   (void)0;
  }
 }
}
namespace graph::storage{
 using K366=array<byte,48>;
struct R366{U id,f,stamp,len,seg,gen;array<byte,40> low;
 K366 key() const {K366 v{};U domain=(f&0xffffffff00000000ULL)|(len>>32);for(int i=0;i<8;i++)v[i]=byte(domain>>(56-i*8));memcpy(v.data()+8,low.data(),40);return v;}};
static_assert(sizeof(R366)==88);
static vector<byte> route383(U owner,span<const byte> k,U rid){
 array<byte,40> salt{};memcpy(salt.data(),&owner,8);memcpy(salt.data()+8,k.data(),32);
 return Support::entryKey(salt,rid);
}
static K366 key366(const byte*p,U family){
 K366 result{};
 if(family==3){U bytes;memcpy(&bytes,p,8);ck(bytes==40||bytes>=(U(6)<<61));if(bytes!=40)for(int k=0;k<8;k++)result[k]=byte(bytes>>(56-8*k));memcpy(result.data()+8,p+8,40);}
 else for(int n=0;n<2;++n){U v;memcpy(&v,p+8*n,8);for(int h=0;h<8;++h)result[8+n*8+h]=byte(v>>(56-h*8));}
 return result;
}
struct Branch356{PageLocation loc;U lsn;U code=0,fence=0;K366 sep{};};
 struct Chain382 {U bytes=0,version=0;vector<U> ids;};
struct Delta382 {bool ddl=false;
 map<U,Chain382> pending;
 vector<U> drop;
 function<vector<byte>(U)> encode;
 bool detach=false;
};
using Routes356=array<vector<Branch356>,8>;
 struct Change350{MetadataWriteBatch* batch;PageLocation before,after;array<PageLocation,3> prev{},post{}; const vector<PageLocation>* routes=nullptr;U added=0;const vector<uint64_t>* removed=nullptr;bool ddl=false;};
 inline thread_local Change350* change350=nullptr;
 bool preserveB329(MetadataPageFile&pages,MetadataWriteBatch&mb,PhysicalPageRef ref,const PageDirectoryBootstrap&head){
  auto&io=*pages.storageIO();auto&cur=mb.current();array<byte,4096> raw{};
  ck(io.readAt(bKey(cur),raw.data(),4096)==4096);
  auto old=PageDirectoryBootstrapCodec::decode(raw);
  if(LittleEndianCodec::readU16(raw,4)==RSS_PAGE_DIRECTORY_BOOTSTRAP_VERSION)return false;
  ck(LittleEndianCodec::readU16(raw,4)==0xb329);
  validateB328(io,cur);
  old.generation=mb.generation();old.committed_lsn=mb.checkpointLsn();
  ck(mb.ownsAllocatedPage(ref)&&ref!=cur.page_directory_root);
  auto next=mb.candidate();next.page_directory_root=ref;
  bool changing=change350&&change350->batch==&mb;ck(next.graph_revision==cur.graph_revision+changing&&next.schema_revision==cur.schema_revision+(changing&&change350->ddl)&&next.node_entity_directory_root==cur.node_entity_directory_root);
  array<U,18> z{};memcpy(z.data(),raw.data()+160,sizeof z);
  if(changing){ck(change350->before.page_id.value()==z[5]&&change350->before.page_index==z[8]&&change350->after.page_id==change350->before.page_id);if(change350->routes){z[12]+=change350->added;if(change350->removed){ck(z[12]>=6+change350->removed->size());z[12]-=change350->removed->size();}}z[8]=change350->after.page_index;z[16]=mb.checkpointLsn().value();}
  z[3]=mb.generation().value();z[4]=mb.checkpointLsn().value();
  auto sb=SuperblockCodec::encode(next);z[11]=crc32(0,(Bytef*)sb.data(),sb.size());
  // New route branches may relocate metadata, never silently replace identities.
  ck(head.generation==next.generation&&head.committed_lsn==next.checkpoint_lsn);
  ck(next.database_id==cur.database_id && !next.edge_entity_directory_root.isValid());
  // Only an unchanged graph/schema is eligible. Authenticate both trees and
  // resolve every mapped page through each final directory, not a digest.
  auto bytes=encodeB328(head,z);
  io.writeAt(bKey(next),bytes.data(),bytes.size());
  io.flushStream();
  validateB328(io,next);
  auto handle=pages.storageIO();
  MetadataPagePoolAllocator proof(handle,next,MetadataPagePoolOpenMode::CPOM_DISCOVER_ONLY);
  MetadataPageFile a(handle,cur),b(handle,next);
  LocationDirectory la(a,proof),lb(b,proof);
  CatalogTree ca(a,proof),cb(b,proof);
  AllocatorDirectory aa(a,proof),ab(b,proof);
  ck(la.findIndexRoot(cur,RSS_SYSTEM_CATALOG_INDEX_ID)==lb.findIndexRoot(next,RSS_SYSTEM_CATALOG_INDEX_ID));
  U count=0,total=0,gone=0;
  la.visitPages(cur,[&](const PageLocation&x){
    if(changing&&change350->removed&&binary_search(change350->removed->begin(),change350->removed->end(),x.page_id.value())){
      ck((x.page_id.value()>=z[5]+6||(x.page_id.value()>=z[5]+4&&x.page_id.value()<=z[5]+5&&!lb.findPageOptional(next,PageId(z[5]+4))&&!lb.findPageOptional(next,PageId(z[5]+5))))&&!lb.findPageOptional(next,x.page_id));
      auto p=ca.find(cur,x.segment_id),q=cb.find(next,x.segment_id);
      ck(p.kind==SegmentKind::SGK_B_POOL&&p.owner_id==z[5]&&p.generation==x.generation&&p.segment_id==x.segment_id&&q.segment_id==p.segment_id&&q.kind==p.kind&&q.owner_id==p.owner_id&&q.physical_slot==p.physical_slot&&q.generation==p.generation&&q.committed_lsn==p.committed_lsn&&q.state==p.state&&aa.isAllocated(cur,p.physical_slot)&&ab.isAllocated(next,q.physical_slot));++gone;return;
    }
    auto y=lb.findPage(next,x.page_id);if(changing&&x==change350->before)ck(y==change350->after);else if(changing&&x.page_id.value()>z[5]&&x.page_id.value()<=z[5]+3&&change350->prev[0].page_id.isValid()){auto k=x.page_id.value()-z[5]-1;ck(x==change350->prev[k]&&y==change350->post[k]);}else if(changing&&change350->routes&&ca.find(cur,x.segment_id).kind==SegmentKind::SGK_B_POOL&&x.page_id.value()>=z[5]+6){
   auto& edits=*change350->routes;
   auto it=lower_bound(edits.begin(),edits.end(),x.page_id,[](const auto&e,auto id){return e.page_id<id;});
   ck(y==(it!=edits.end()&&it->page_id==x.page_id?*it:x));
  }else ck(x==y);
    auto p=ca.find(cur,x.segment_id),q=cb.find(next,y.segment_id);
    if(x.segment_id!=y.segment_id){
      ck(changing&&change350->routes&&x.page_id==y.page_id&&x.page_id.value()>=z[5]+6);
      auto retained=cb.find(next,x.segment_id);
      ck(retained.segment_id==p.segment_id&&retained.physical_slot==p.physical_slot&&retained.generation==p.generation&&retained.owner_id==p.owner_id&&retained.kind==p.kind&&retained.state==p.state&&retained.committed_lsn==p.committed_lsn&&ab.isAllocated(next,p.physical_slot));
      ck(p.segment_id==x.segment_id&&q.segment_id==y.segment_id&&p.physical_slot!=q.physical_slot&&
        p.generation==x.generation&&q.generation==y.generation&&p.owner_id==z[5]&&q.owner_id==z[5]&&
        p.kind==SegmentKind::SGK_B_POOL&&p.kind==q.kind&&p.state==SegmentState::SGS_SEALED&&q.state==p.state&&
        p.committed_lsn<=cur.checkpoint_lsn&&q.committed_lsn<=next.checkpoint_lsn);
    }else ck(p.segment_id==q.segment_id&&p.physical_slot==q.physical_slot&&p.generation==q.generation&&p.owner_id==q.owner_id&&p.kind==q.kind&&p.committed_lsn==q.committed_lsn&&p.state==q.state);
    ck(aa.isAllocated(cur,p.physical_slot)&&ab.isAllocated(next,q.physical_slot));++count;
  });
  lb.visitPages(next,[&](const PageLocation&){++total;});ck(gone==(changing&&change350->removed?change350->removed->size():0));ck(total==count+(changing?change350->added:0)&&count>=8);
  (void)0;

  (void)0;
  return true;
 }
}
namespace graph::storage{
 void requireOrdinaryBootstrap(MetadataPageFile&pages,const Superblock&cur){
  array<byte,4096> raw{};
  ck(pages.storageIO()->readAt(bKey(cur),raw.data(),4096)==4096);
  (void)PageDirectoryBootstrapCodec::decode(raw);
  if(LittleEndianCodec::readU16(raw,4)!=RSS_PAGE_DIRECTORY_BOOTSTRAP_VERSION)
   throw FormatException(FormatError::FERR_UNSUPPORTED_VERSION,"B329 route change requires explicit descriptor migration");
 }
}
#include "graph/storage/relocatable/allocation/SlottedPagePool.hpp"
#include "graph/storage/relocatable/entity/NativeGraphWritePlanner.hpp"
#include "graph/storage/relocatable/index/BTreePageStore.hpp"
#include "graph/storage/relocatable/property/PropertyCollectionRootStore.hpp"
#include "graph/storage/relocatable/entity/EntityPageStore.hpp"
#include "graph/storage/relocatable/entity/EntityLabelSetStore.hpp"

namespace graph::storage{
void boundary349(const Superblock& current,const Superblock& next){
 if(next.graph_revision==current.graph_revision)return;
 ck(change350 && next==change350->batch->candidate() && current==change350->batch->current() && next.graph_revision==current.graph_revision+1 && next.schema_revision==current.schema_revision+change350->ddl);
}
static void record349(shared_ptr<StorageIO> io,const Superblock&c){
 MetadataPagePoolAllocator proof(io,c,MetadataPagePoolOpenMode::CPOM_DISCOVER_ONLY);
 proof.validateReachability(c);
}
class HybridPropertyNativeWriteTestAccess {
public:
 static void publish353(RelocatableMetadataStore&,const Superblock&,const array<PageLocation,4>&,CatalogEntry,array<SharedPagePoolPreparedAppend,4>&,size_t,Routes356&,array<vector<U>,4>&,const vector<const LogicalGraphEdge*>&,const function<void(int,U,U,vector<byte>&)>& emit,const function<array<U,7>(U)>& fields391,const function<void()>& releaseEncoding,Delta382&);
 static void commit350(RelocatableMetadataStore&,const Superblock&,U,PageLocation,CatalogEntry,SharedPagePoolPreparedAppend&);
};
inline void stamp(const char*stage){timespec t;clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t);fprintf(stderr,"stage %s %ld %ld\n",stage,chrono::steady_clock::now().time_since_epoch().count(),t.tv_sec*1000000000L+t.tv_nsec);}
constexpr bool stream371=true;
using Ix383=vector<pair<vector<byte>,U>>;
using Defs384=map<U,ConstraintDefinition>;
constexpr U magic390=0x42434f4c00000001ULL;
struct Col390 {
 const byte*p;U n,t,tag;
 U first390{},src390{},dst390{},num390{},arg390{};
 Col390(U f,U l,U s,U d,U tp,U num,U tg,U arg):p(nullptr),n(l-f+1),t(tp),tag(tg),first390(f),src390(s),dst390(d),num390(num),arg390(arg){}
 unique_lock<mutex> hold390;

 U word(U off)const{U x;memcpy(&x,p+off,8);return x;}
 Col390(const byte*q,U size):p(q){
  ck(size>=32&&word(0)==magic390);
  n=word(8);t=word(16);tag=word(24);
  ck(t&&tag<=2&&n&&n<=(3980-32)/32&&size==32+n*32+(tag==2?n*8:tag?8*((n+63)/64):0));
  if(tag==1&&n%64)ck((word(32+n*32+8*(n/64))>>(n%64))==0);
 }
 U col(U j,U i)const{ck(i<n&&j<4);if(!p)return j==0?first390+i:j==1?src390:j==2?dst390:num390+i;return word(32+8*(j*n+i));}
 U arg(U i)const{ck(i<n);if(!p)return arg390;return tag==1?(word(32+n*32+8*(i/64))>>(i%64))&1:tag==2?word(32+n*32+i*8):0;}
 U slot(U id)const{U l=0,h=n;while(l<h){U m=(l+h)/2;if(col(0,m)<id)l=m+1;else h=m;}ck(l<n&&col(0,l)==id);return l;}
};
struct Data350 {
 struct Range {U first,last,addr,gen,id,stamp,k,len;};
 vector<Range> ranges;
 shared_ptr<StorageIO> io390;
 mutable vector<byte> buf390;
 mutable U saved390=0,epoch390=0;
 U folded=0;
 const Range* range(U rid)const{
  auto it=lower_bound(ranges.begin(),ranges.end(),rid,[](const Range&a,U k){return a.last<k;});
  return it!=ranges.end()&&it->first<=rid?&*it:nullptr;
 }
 U size387()const{return edges.size()+folded;}
bool inactive=false;Defs384 extra;map<U,Ix383> support;U legacy=0;map<U,Chain382> chains;Routes356 routes; bool grouped378=true,scalar396=true;
 array<PageLocation,4> locs{};array<PageOwnerHeader,4> heads{};map<U,string> labels;map<U,vector<U>> dirs[2];
 CatalogEntry pool{};PageLocation root{};PageOwnerHeader owner{};vector<byte> body;
 ConstraintDefinition def;map<U,string> types;string keys[2];map<U,U> offset;
 vector<LogicalGraphEdge> edges;vector<pair<vector<byte>,U>> index;
};
void decode350(shared_ptr<StorageIO> io,const Superblock&c,Data350* data,bool compact=false){stamp("decode");
 if(!c.usesPageDirectoryBootstrap()||!c.page_directory_root.isValid())return;
 array<byte,4096> bootBytes{};ck(io->readAt(bKey(c),bootBytes.data(),4096)==4096);
 auto header=PageDirectoryBootstrapCodec::decode(bootBytes);
 bool marked=LittleEndianCodec::readU16(bootBytes,4)==0xb329;
 MetadataPagePoolAllocator pools(io,c,MetadataPagePoolOpenMode::CPOM_DISCOVER_ONLY);
 MetadataPageFile pages(io,c);AllocatorDirectory alloc(pages,pools);CatalogTree cat(pages,pools);LocationDirectory loc(pages,pools);
 optional<CatalogEntry> found;map<U,CatalogEntry> allPools;map<U,U> masks;
 cat.visit(c,[&](const CatalogEntry& x){if(x.kind==SegmentKind::SGK_B_POOL){ck(allPools.emplace(x.segment_id.value(),x).second);}});
 bool retired382=false;
bool inactive=false;Defs384 extra384;map<pair<U,U>,vector<byte>> verify385;map<U,U> counts384;
map<U,vector<LogicalGraphPropertyEntry>> extra382;
map<U,vector<byte>> alt382;
struct Row{U rid,s,d,t,num,tag,arg;string text;};
 bool tree366=false;U support366=0;vector<Row> rows;vector<pair<vector<byte>,U>> keys;U textRid=0;string fields[2];
  if(!marked){ck(allPools.empty());return;}
 auto nr=c.node_entity_directory_root;
 auto sb=SuperblockCodec::encode(c);array<U,18> z{};memcpy(z.data(),bootBytes.data()+160,sizeof z);
 ck(header.generation==c.generation&&header.committed_lsn==c.checkpoint_lsn&&!c.edge_entity_directory_root.isValid());
 found=allPools.at(z[6]);ck(found&&z[2]==c.database_id.value()&&z[5]==found->owner_id&&z[6]==found->segment_id.value()&&z[7]==found->physical_slot.value()&&z[8]>=1&&z[8]<=31&&z[9]==found->generation.value()&&z[10]+1==z[9]&&z[11]==crc32(0,(Bytef*)sb.data(),sb.size())&&z[12]>=6&&z[12]<c.next_logical_page_id&&((z[12]-1)/31)<allPools.size()&&z[13]==nr.physical_slot.value()&&z[14]==nr.frame_index&&z[15]==nr.generation.value()&&z[16]>=found->committed_lsn.value()&&z[16]<=c.checkpoint_lsn.value());
 auto idx=loc.findIndexRoot(c,RSS_SYSTEM_CATALOG_INDEX_ID);
 map<U,string> types,labels;
 ConstraintDefinition def;
 {
 auto l=loc.findPage(c,idx.root_page_id);
  auto pool=cat.find(c,l.segment_id);
  ck(l.page_id==idx.root_page_id&&l.generation==idx.root_generation&&pool.segment_id==l.segment_id&&pool.generation==l.generation&&pool.state==SegmentState::SGS_SEALED&&pool.kind==SegmentKind::SGK_INDEX_PAGE_POOL&&alloc.isAllocated(c,pool.physical_slot));
  auto pos=PhysicalSegmentAllocator::checkedSlotOffset(c.data_region_offset,pool.physical_slot);
  vector<byte> buf(4096);
  auto get=[&](uint64_t off){ck(io->readAt({off,pool.generation.value()},buf.data(),buf.size())==buf.size());};
  get(pos);auto p=buf.data();auto env=SegmentEnvelopeCodec::decode({p,64});
  ck(env.kind==pool.kind&&env.owner_id==pool.owner_id&&env.state==pool.state&&env.generation==pool.generation&&env.segment_id==pool.segment_id&&env.committed_lsn==pool.committed_lsn);
  auto a=SharedPagePoolHeaderCodec::decode({p+64,64}),b=SharedPagePoolHeaderCodec::decode({p+128,64});
  auto h=a.control_sequence>b.control_sequence?a:b;
  ck(h.segment_id==pool.segment_id&&h.generation==pool.generation&&h.committed_lsn<=c.checkpoint_lsn&&SharedPagePoolFrameMap::isAllocated(h,l.page_index));
  get(pos+4096*l.page_index);
  auto owner=PageOwnerHeaderCodec::decode({p,RSS_PAGE_OWNER_HEADER_BYTES});
  ck(owner.page_id==l.page_id&&owner.generation==l.generation&&owner.kind==PageOwnerKind::POK_INDEX&&owner.owner_id==idx.index_id&&owner.committed_lsn<=c.checkpoint_lsn&&owner.payload_bytes==RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES&&!(owner.flags&RSS_PAGE_OWNER_FLAG_RETIRED));
  auto page=SlottedPage::open(owner,{p+RSS_PAGE_OWNER_HEADER_BYTES,owner.payload_bytes});
  ck(page.stats().contiguous_free_bytes==l.free_bytes);
  auto tree=BTreePage::open(move(page));ck(tree.header().kind==BTreeNodeKind::BPN_LEAF);
  auto entries=tree.entries();
  auto verify=[&](const auto& k,uint64_t v){ck(count_if(entries.begin(),entries.end(),[&](auto& x){return x.key==k&&x.value_or_child==v;})==1);};
 for(auto&x:entries){
 auto&k=x.key;ck(k.size());U v=x.value_or_child;
 if(k[0]==byte{3}&&k.size()>2){
 auto kind=SystemCatalogSchemaTokenKind(k[1]);string name((char*)k.data()+2,k.size()-2);
 verify(SystemCatalogTokenKeyCodec::schemaNameKeyOwned(kind,name),v);
 verify(SystemCatalogTokenKeyCodec::schemaTokenKeyOwned(kind,v,name),v);
 (void)0;
 if(kind==SystemCatalogSchemaTokenKind::SCSTK_LABEL)ck(labels.emplace(v,name).second);else if(kind==b334::rel)ck(types.emplace(v,name).second);
 }else if(k[0]==byte{9}){
 ck(k.size()>9&&!def.constraint_id);def=ConstraintDefinitionCodec::decode({k.data()+9,k.size()-9});U id=0;
 for(int a=1;a<=8;a++)id=(id<<8)|to_integer<unsigned>(k[a]);ck(id==v&&id==def.constraint_id&&v);
 }}
 }
 U uid=def.constraint_id;
 ck(uid&&types.contains(def.schema_token_id)&&def.kind==ConstraintDefinitionKind::CDK_UNIQUE&&def.entity_kind==ConstraintDefinitionEntityKind::CDEK_EDGE&&def.property_names.size()==1);
 (void)types.at(def.schema_token_id);
 auto pool=found.value();U first=0;
  ck(isSharedPagePoolSegmentKind(pool.kind));
  (void)0;
  ck(pool.owner_id&&pool.kind==SegmentKind::SGK_B_POOL&&pool.state==SegmentState::SGS_SEALED&&pool.generation<=c.generation&&pool.committed_lsn<=c.checkpoint_lsn&&alloc.isAllocated(c,pool.physical_slot));
  auto pos=PhysicalSegmentAllocator::checkedSlotOffset(c.data_region_offset,pool.physical_slot);
  vector<byte> buf(4096);auto p=buf.data();auto read=[&](U off){ck(io->readAt({off,pool.generation.value()},p,4096)==4096);};read(pos);
  auto env=SegmentEnvelopeCodec::decode({p,64});ck(env.segment_id==pool.segment_id&&env.owner_id==pool.owner_id&&env.kind==pool.kind&&env.generation==pool.generation&&env.committed_lsn==pool.committed_lsn&&env.state==pool.state);
  U hits372=0,checked372=0;
  U longRead=0;
  auto x=SharedPagePoolHeaderCodec::decode({p+64,64}),y=SharedPagePoolHeaderCodec::decode({p+128,64});auto h=x.control_sequence>y.control_sequence?x:y;
  ck(h.segment_id==pool.segment_id&&h.generation==pool.generation&&h.committed_lsn==pool.committed_lsn);
  U reached=0; U used=0;
// Only detached, immutable 365+366 snapshots. First traversal verifies every page,
// ordinal, bound, row and endpoint. Next passes merge each ordered index with
// the corresponding authenticated ID range. Keep one charged leaf and root.
bool lazy=false;
using R371=array<U,7>;
vector<R371> top371;
vector<byte> scratch371;
U seen371=0,lastRID=0,longSize=0,depth371=0,lsn371=0,seeks=0,loads=0,routes371=0,lo371=0,hi371=0,size371=0;
// Local to one authenticated traversal. The bootstrap was decoded and
// copied above. Reuse its storage for exact runs of checked projections.
// Every member is observed; no interpolation over holes. No page pin
// survives this call and no evidence transfers to a different root.
using Run386=array<U,7>; // first, last, source, destination, type, first value, tag
U n386=0;
const U epoch386=io->dataMutationEpoch();
auto run386=[&](U i){
 Run386 a;memcpy(&a,bootBytes.data()+i*sizeof(a),sizeof(a));return a;
};
auto record386=[&](const Row&r){
 if(n386){
  auto a=run386(n386-1);
  if(a[1]<r.rid&&r.rid-a[1]==1&&r.s==a[2]&&r.d==a[3]&&r.t==a[4]&&r.tag==a[6]&&r.num>=a[5]&&r.num-a[5]==r.rid-a[0]){
   a[1]=r.rid;memcpy(bootBytes.data()+(n386-1)*sizeof(a),&a,sizeof(a));return;
  }
 }
 if(n386<bootBytes.size()/sizeof(Run386)){
  Run386 a{r.rid,r.rid,r.s,r.d,r.t,r.num,r.tag};
  memcpy(bootBytes.data()+n386*sizeof(a),&a,sizeof(a));++n386;
 }
};
auto seek371=[&](U rid)->Row{
 ++seeks;
 if(n386&&epoch386!=UINT64_MAX&&io->dataMutationEpoch()==epoch386){
  U l=0,h=n386;
  while(l<h){U mid=l+(h-l)/2;auto a=run386(mid);
   if(rid<a[0])h=mid;
   else if(rid>a[1])l=mid+1;
   else return Row{rid,a[2],a[3],a[4],a[5]+(rid-a[0]),a[6],0,{}};
  }
 }
 if(rid<lo371 || rid>=hi371){
  U high=c.next_logical_edge_id,depth=depth371;
  ck(!top371.empty()&&rid<high&&rid>=top371.front()[3]);
  auto it=upper_bound(top371.begin(),top371.end(),rid,[](U x,const R371&r){return x<r[3];});
  if(it!=top371.end())high=(*it)[3];
  R371 ref=*prev(it);
  scratch371.resize(4096);
  for(;;){
   auto [id,f,stamp,start,sz,seg,gen]=ref;
   ck(start<=rid&&rid<high&&sz&&sz<=3980&&f&&f<=31);
   auto& target=allPools.at(seg);
   ck(target.owner_id==pool.owner_id&&target.generation.value()==gen&&target.kind==SegmentKind::SGK_B_POOL&&target.state==SegmentState::SGS_SEALED);
   const auto bits=seg==pool.segment_id.value()?used:masks.at(seg);
   ck(bits&(1u<<f)); // already authenticated by the physical traversal
   // Only called AFTER complete, exact location validation by read365.
   // The immutable root's proof set is unique per (segment, frame).
   // Reauthenticate the actual physical ID against the same reference on
   // every load. This proof ends before loc.visitPages consumes the bits.
   ck(id>=pool.owner_id+6 && id<c.next_logical_page_id);
   auto addr=PhysicalSegmentAllocator::checkedSlotOffset(c.data_region_offset,target.physical_slot);
   auto p=scratch371.data();ck(io->readAt({addr+4096*f,gen},p,4096)==4096);
   auto hdr=PageOwnerHeaderCodec::decode({p,64});
   ck(hdr.page_id.value()==id&&hdr.generation==target.generation&&hdr.kind==PageOwnerKind::POK_B_PRIVATE&&!hdr.flags&&hdr.owner_id==pool.owner_id&&hdr.committed_lsn.value()==stamp&&hdr.committed_lsn>=target.committed_lsn&&stamp<=lsn371&&hdr.payload_bytes==sz+52);
   U meta[]={1356,pool.owner_id,depth?4UL:0UL,gen,stamp};
   unsigned crc;memcpy(&crc,p+112+sz,4);ck(!memcmp(p+64,meta,40)&&crc==crc32(0,(Bytef*)p+64,48+sz));
   if(!depth){++loads;lo371=start;hi371=high;size371=sz;break;}
   ++routes371;ck(sz%56==0);--depth;
   for(U i=0;i<sz;i+=56){R371 next;memcpy(&next,p+112+i,56);
    if(!i)ck(next[3]==start);
    if(next[3]>rid){high=next[3];break;}ref=next;}
  }
 }
 const auto p=scratch371.data()+112;
 auto word=[&](U i){U x;ck(i<=size371&&size371-i>=8);memcpy(&x,p+i,8);return x;};
 if(word(0)==magic390){Col390 z(p,size371);U ix=z.slot(rid);return Row{rid,z.col(1,ix),z.col(2,ix),z.t,z.col(3,ix),z.tag,z.arg(ix),{}};}
 U n=word(0),a=0,b=n;ck(n&&n<=(size371-8)/8);
 while(a<b){U mid=(a+b)/2;auto off=word(8+8*mid);if(word(off)<rid)a=mid+1;else b=mid;}
 ck(a<n);auto off=word(8+8*a);ck(off<=size371&&size371-off>=48&&word(off)==rid);
 return Row{rid,word(off+8),word(off+16),word(off+24),word(off+32),word(off+40),0,{}};
};

 U visits386=0,reads386=0;
 auto start386=chrono::steady_clock::now();
 U frames[]={z[8],2,3,4,5,6};U lsns[]={z[16],z[9],z[9],z[9],z[9],z[9]};for(int a=1;a<6;a++)lsns[a]=pool.committed_lsn.value();for(U j=0;j<(retired382?4:6);j++){
 auto emit386=[&](void*){auto t=chrono::steady_clock::now();fprintf(stderr,"P %lu %d %lu %lu %lu %lu %lu %lu %ld\n",c.generation.value(),int(!!data),j,reads386,seeks,loads,routes371,visits386,long(chrono::duration_cast<chrono::microseconds>(t-start386).count()));start386=chrono::steady_clock::now();};
 unique_ptr<void,decltype(emit386)> report(&reads386,emit386);
   auto l=loc.findPage(c,PageId(pool.owner_id+j));
   ck(l.segment_id==pool.segment_id&&l.generation==pool.generation&&l.page_index==frames[j]&&SharedPagePoolFrameMap::isAllocated(h,l.page_index));
   ck(++reached<=z[12]&&l.page_index<32&&!(used&(1u<<l.page_index)));used|=1u<<l.page_index;
   read(pos+4096*l.page_index);auto o=PageOwnerHeaderCodec::decode({p,64});
   ck(o.page_id.value()==pool.owner_id+j&&o.kind==PageOwnerKind::POK_B_PRIVATE&&o.owner_id==pool.owner_id&&o.generation==pool.generation&&o.committed_lsn.value()==lsns[j]&&!o.flags&&o.payload_bytes>=44&&o.payload_bytes<=RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES);
   // Typed oracle over authenticated page, independent of encoder offsets.
   auto q=p+RSS_PAGE_OWNER_HEADER_BYTES;size_t limit=o.payload_bytes-4,off=0;
   unsigned crc;memcpy(&crc,q+limit,4);ck(crc32(0,(Bytef*)q,limit)==crc);
   vector<byte> joined;
   if(j<4){
    U code;memcpy(&code,q,8);
    if(lazy&&j)ck(code==366);
    if(j==3&&tree366&&code!=366){
 for(auto&r:rows)if(r.t==def.schema_token_id){PV key(bit_cast<int64_t>(r.num));keys.emplace_back(Support::entryKey(Support::canonicalKey(span(&key,1)),r.rid),r.rid);}
}
if(code==366){

ck(j>=1&&j<=3&&limit>=72);
auto get=[&](size_t at){U v;ck(at+8<=limit);memcpy(&v,q+at,8);return v;};
ck(get(8)==pool.owner_id&&get(16)==j&&get(24)==pool.generation.value()&&get(32)==o.committed_lsn.value());
U depth=get(40),count=get(48),prefix=get(56),idle=get(64);
ck(depth<=z[12]&&depth<=sizeof(U)*8&&count<=limit/88&&prefix==(j==3?56+16*extra384.size():40)&&limit>=72+prefix&&idle<=limit/88&&limit==72+prefix+(count+idle)*88);
ck(get(72)==346&&get(80)==pool.owner_id&&get(88)==j&&get(96)==pool.generation.value()&&!get(104));
if(data){data->locs[j]=l;data->heads[j]=o;}
U expected=lazy?seen371:rows.size()+(compact?data->folded:0);
if(j==3){
 expected=tree366?support366:keys.size();ck(get(112)==uid&&get(120)==expected);
 U at384=128;
 for(auto&[id,d]:extra384){ck(get(at384)==id&&get(at384+8)==counts384[id]);at384+=16;}
 expected+=verify385.size();
  if(!tree366)sort(keys.begin(),keys.end());
}
vector<R366> refs(count+idle);if(refs.size())memcpy(refs.data(),q+72+prefix,88*refs.size());
U cursor=0,ordinal=0,secondary383=0;
K366 last{};
auto walk=[&](auto&&self,const R366&ref,U level,bool parked)->void{
 auto [id,f,stamp,sz,seg,gen,narrow]=ref;
 auto start=ref.key();if(j!=3)ck(!(f>>32)&&!(sz>>32));f&=UINT32_MAX;sz&=UINT32_MAX;
 ck(f&&f<=31&&sz<=3980&&id>=pool.owner_id+6&&id<c.next_logical_page_id&&++reached<=z[12]);
 ck(parked?!sz:(sz&&last<start));
 U branch=j+(level?4:0);
 auto&temp=buf;
 auto&target=allPools.at(seg);ck(target.generation.value()==gen&&target.owner_id==pool.owner_id&&target.state==SegmentState::SGS_SEALED&&target.kind==SegmentKind::SGK_B_POOL&&target.generation<=c.generation&&target.committed_lsn<=c.checkpoint_lsn&&alloc.isAllocated(c,target.physical_slot));
 U&mask357=seg==pool.segment_id.value()?used:masks[seg];ck(!(mask357&(1u<<f)));mask357|=1u<<f;
 auto addr=PhysicalSegmentAllocator::checkedSlotOffset(c.data_region_offset,target.physical_slot);
 if(seg!=pool.segment_id.value()){
  ck(target.physical_slot!=pool.physical_slot&&(reads386++,true)&&io->readAt({addr,gen},temp.data(),4096)==4096);
  auto r=temp.data();auto en=SegmentEnvelopeCodec::decode({r,64});
  ck(en.segment_id==target.segment_id&&en.generation==target.generation&&en.owner_id==target.owner_id&&en.kind==target.kind&&en.state==target.state&&en.committed_lsn==target.committed_lsn);
  auto a=SharedPagePoolHeaderCodec::decode({r+64,64}),b=SharedPagePoolHeaderCodec::decode({r+128,64});auto hh=a.control_sequence>b.control_sequence?a:b;
  ck(hh.segment_id==target.segment_id&&hh.generation==target.generation&&hh.committed_lsn==target.committed_lsn&&SharedPagePoolFrameMap::isAllocated(hh,f));
 }else ck(SharedPagePoolFrameMap::isAllocated(h,f));
 
 auto leaf=loc.findPage(c,PageId(id));
 ck(leaf.page_id.value()==id&&leaf.segment_id==target.segment_id&&leaf.generation==target.generation&&leaf.page_index==f);
 ++reads386;ck(io->readAt({addr+4096*f,gen},temp.data(),4096)==4096);
 auto top=PageOwnerHeaderCodec::decode({temp.data(),64});
 ck(top.page_id==leaf.page_id&&top.generation==target.generation&&top.kind==PageOwnerKind::POK_B_PRIVATE&&!top.flags&&top.owner_id==pool.owner_id&&top.committed_lsn.value()==stamp&&top.committed_lsn>=target.committed_lsn&&top.committed_lsn<=o.committed_lsn&&top.payload_bytes==sz+52&&top.payload_bytes<=RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES);
 auto v=temp.data()+64;
 unsigned sum;memcpy(&sum,v+48+sz,4);ck(sum==crc32(0,(Bytef*)v,48+sz));
 U meta[]={1356,pool.owner_id,branch,gen,stamp,level};
 ck(!memcmp(v,meta,48));


 if(data&&!compact)data->routes[branch].push_back({leaf,stamp,level+1,(j==3?sz/(level?88:56):0),parked?K366{}:start});
 (void)0;
 if(parked)return;
 if(level){
  ck(sz%88==0&&sz<=3980);
  vector<R366> child(sz/88);memcpy(child.data(),v+48,sz);ck(child[0].key()==start);
  for(U a=0;a<sz/88;++a)self(self,child[a],level-1,false);
  return;
 }
 U stride=j==3?56:16;
 ck(!(sz%stride)&&sz<=3980);
 for(U a=0;a<sz;a+=stride){
  auto src=v+48+a;auto k=key366(src,j);
  ck((a||k==start)&&last<k);if(lazy&&j==3&&cursor)ck(memcmp(last.data(),k.data(),40)!=0);last=k;
  U rid,node;memcpy(&rid,src+(j==3?48:8),8);
  auto run=compact?data->range(rid):nullptr;++visits386;Row row371{};Row* r=nullptr;if(lazy||(run&&run->id)){row371=seek371(rid);r=&row371;}else{auto found371=lower_bound(rows.begin(),rows.end(),run?run->first:rid,[](const auto& row,U id){return row.rid<id;});
  ck(found371!=rows.end());r=&*found371;if(run){ck(r->rid==run->first);row371=*r;row371.rid=rid;row371.num=run->addr+rid-run->first;r=&row371;}}ck(r->rid==rid&&cursor<expected);
  if(j==3){
   U tag383;memcpy(&tag383,src,8);
   if(tag383!=40){ck(extra384.contains(tag383)&&r->t==extra384.at(tag383).schema_token_id);
     auto it=verify385.find({tag383,rid});ck(it!=verify385.end()&&!memcmp(src+8,it->second.data(),40));
 if(data&&!compact)data->support.at(tag383).emplace_back(move(it->second),rid);verify385.erase(it);++cursor;continue;}
   ck(r->t==def.schema_token_id);PV value(bit_cast<int64_t>(r->num));
   ck(r->tag!=7&&r->tag!=8);auto key=r->tag>=9?alt382.at(rid):Support::entryKey(Support::canonicalKey(span(&value,1)),rid);
   ck(key.size()==40&&!memcmp(src+8,key.data(),40));
   if(!tree366)ck(keys.at(cursor).second==rid&&keys.at(cursor).first==key);
   else if(data&&!compact)keys.emplace_back(move(key),rid);
   (void)0;
  }else{
   memcpy(&node,src,8);ck(node==(j==1?r->s:r->d));
   if(data){auto&dst=data->dirs[j-1][node];if(!run||dst.empty()||dst.back()<run->first)dst.push_back(rid);}(void)0;
  }
  ++cursor;
 }
};
for(U n=0;n<count;n++)walk(walk,refs[n],depth,false);
for(U n=count;n<refs.size();n++){
 auto&x=refs[n];U lev=to_integer<unsigned>(x.low[0]);array<byte,40> tag{};tag[0]=byte(lev);ck(x.low==tag&&lev<=sizeof(U)*8);walk(walk,x,lev,true);
}
ck(cursor==expected);if(j==3){ck(verify385.empty());}stamp(j==3?"proof_unique":"proof_direction");
(void)0;
continue;

    }
    if(code==365){
// Explicit opt-in only for closed-world 365/366 B fixtures.
lazy=(stream371||true)&&!data;compact=compact&&data;
if(data){data->locs[j]=l;data->heads[j]=o;}
U prev390=0;bool fold390=false;U advertised=0;auto consume=[&](const byte*q,size_t limit,U lower,U upper,bool header){
 size_t off=0;
   auto take=[&](){U x;ck(off+8<=limit);memcpy(&x,q+off,8);off+=8;return x;};

 U version=j?346:355;
 if(header){
 ck(take()==version&&take()==pool.owner_id&&take()==j&&take()==pool.generation.value()&&!take());
 if(!j){
 if(data){data->pool=pool;data->root=l;data->owner=o;data->body.assign(q,q+min<size_t>(limit,88));}
    auto nr=c.node_entity_directory_root;ck(take()==c.database_id.value()&&take()==nr.physical_slot.value()&&take()==nr.frame_index&&take()==nr.generation.value()&&take()==pool.segment_id.value()&&take()==6);
    U mask;first=take();ck(first&&(version==355?first<c.next_logical_edge_id:(first<=UINT64_MAX-5&&first+5<=c.next_logical_edge_id))&&(mask=take())&&take()==uid);(void)0;
    for(U f=1;f<=5;f++)ck(take()==pool.owner_id+f);
    for(auto&name:fields){auto n=take();ck(n&&n<=limit-off);name.assign((char*)q+off,n);off+=n;}
    ck(fields[0]==def.property_names[0].c_str()&&fields[0]!=fields[1]);
    U extra=0;if(version==353||version==355){for(int a=1;a<=3;a++){frames[a]=take();lsns[a]=take();ck(frames[a]>=1&&frames[a]<=31&&lsns[a]>=pool.committed_lsn.value()&&lsns[a]<=z[16]);}if(version==353)extra=take();ck(!extra||(extra>=first+64&&extra<c.next_logical_edge_id));}

 if(limit-off>=8){U mark;memcpy(&mark,q+off,8);if(mark==386){take();ck(take()==uid);inactive=true;if(data)data->inactive=true;}}
 while(limit-off>=8){U mark;memcpy(&mark,q+off,8);if(mark!=385)break;{
 take();U bytes=take();ck(bytes<=limit-off);auto second=ConstraintDefinitionCodec::decode({q+off,bytes});off+=bytes;
 ck(second.constraint_id>uid&&(inactive||second.name!=def.name)&&types.contains(second.schema_token_id)&&second.kind==ConstraintDefinitionKind::CDK_UNIQUE&&second.entity_kind==def.entity_kind&&second.property_names.size()==1);
 auto name=second.property_names[0].c_str();ck(fields[0]!=name||inactive);
 for(auto&[id,v]:extra384)ck(v.name!=second.name&&(v.schema_token_id!=second.schema_token_id||v.property_names!=second.property_names));
 ck(extra384.emplace(second.constraint_id,second).second);
 if(data){data->extra.emplace(second.constraint_id,second);data->support.try_emplace(second.constraint_id);}
 }}
 if(off!=limit){ck(take()==382&&off==limit);retired382=true;
 ck(!loc.findPageOptional(c,PageId(pool.owner_id+4))&&!loc.findPageOptional(c,PageId(pool.owner_id+5)));}
 advertised=mask;
 }else ck(false);
 }else{
 U n=take();optional<Col390> cols;
 if(n==magic390){cols.emplace(q,limit);n=cols->n;off=limit;}
 else ck(n&&n<=(limit-8)/8);
 auto at=[&](U k){U x;memcpy(&x,q+8*(1+k),8);return x;};if(!cols)off+=n*8;
 // Two endpoint proofs, local to this body leaf. This activation belongs to one immutable
 // snapshot and one already authenticated body leaf. No borrowed page escapes.
 struct Proof372 {U node,page,slot,generation,labels;};
 Proof372 prior[2]{};
 U epoch388=io->dataMutationEpoch();
 for(U ix=0;ix<n;++ix){
 Row r{};
 if(cols)r=Row{cols->col(0,ix),cols->col(1,ix),cols->col(2,ix),cols->t,cols->col(3,ix),cols->tag,cols->arg(ix),{}};
 else{ck(off==at(ix));r=Row{take(),take(),take(),take(),take(),take(),0,{}};}
     ck(r.rid>=lower&&r.rid<upper&&(lazy?(seen371?lastRID<r.rid:first==r.rid):(rows.empty()?r.rid==first:(compact?lastRID:rows.back().rid)<r.rid))&&r.rid<c.next_logical_edge_id&&types.contains(r.t)&&r.tag<=10);
     unsigned which=0;
     for(U n:{r.s,r.d}){
      // The same node resolution and label check is performed for either role.
      // Reuse only the exact verified same-leaf identity. Neither a snapshot nor
      // a proof survives this invocation. A storage mutation discards both.
      auto current388=io->dataMutationEpoch();
      if(epoch388==UINT64_MAX||current388!=epoch388){
       prior[0]={};prior[1]={};epoch388=current388;
      }
      if(n && prior[which].node!=n && prior[1-which].node==n)
       swap(prior[0],prior[1]);
      auto&proof=prior[which++];++checked372;
      if(n && proof.node==n){
       ck(proof.page&&proof.generation);
       ++hits372;
       (void)0;
       continue;
      }
      auto el=loc.findNodePageLocationOptional(c,n).value();ck(n&&el.entity_id==n&&el.slot_generation);
      auto nl=loc.findPage(c,el.page_id);auto np=cat.find(c,nl.segment_id);
      ck(nl.page_id==el.page_id&&nl.segment_id==np.segment_id&&np.kind==SegmentKind::SGK_ENTITY_PAGE_POOL&&np.state==SegmentState::SGS_SEALED&&np.generation==nl.generation&&np.committed_lsn<=c.checkpoint_lsn&&alloc.isAllocated(c,np.physical_slot));
      auto base=PhysicalSegmentAllocator::checkedSlotOffset(c.data_region_offset,np.physical_slot);
      vector<byte> frame(4096);auto load=[&](U f){++reads386;ck(io->readAt({base+4096*f,np.generation.value()},frame.data(),4096)==4096);};load(0);
      auto raw=frame.data();auto ne=SegmentEnvelopeCodec::decode({raw,64});
      ck(ne.segment_id==np.segment_id&&ne.generation==np.generation&&ne.owner_id==np.owner_id&&ne.kind==np.kind&&ne.state==np.state&&ne.committed_lsn==np.committed_lsn);
      auto ha=SharedPagePoolHeaderCodec::decode({raw+64,64}),hb=SharedPagePoolHeaderCodec::decode({raw+128,64});auto nh=ha.control_sequence>hb.control_sequence?ha:hb;
      ck(nh.segment_id==np.segment_id&&nh.generation==np.generation&&nh.committed_lsn<=c.checkpoint_lsn&&SharedPagePoolFrameMap::isAllocated(nh,nl.page_index));
      load(nl.page_index);auto no=PageOwnerHeaderCodec::decode({raw,64});
      ck(no.page_id==el.page_id&&no.generation==nl.generation&&no.kind==PageOwnerKind::POK_ENTITY&&no.owner_id==np.owner_id&&!no.flags&&no.payload_bytes==RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES&&no.committed_lsn<=c.checkpoint_lsn);
      auto ep=EntityPage::open(no,{raw+64,no.payload_bytes});ck(ep.header().record_kind==EntityPageRecordKind::EPRK_NODE);
      auto node=ep.findNode(el.slot_id,el.slot_generation,n).value();ck(node.label_overflow.isEmpty());
      for(unsigned k=0;k<node.inline_label_count;k++)ck(labels.contains(node.inline_label_ids[k]));
      // No endpoint set: the pinned proof below is independent of graph size.
      proof={n,el.page_id.value(),U(el.slot_id),U(el.slot_generation),U(node.inline_label_count)};
      (void)0;
     }
     if(r.tag>=1&&r.tag<=4)for(auto&[id,v]:extra384)ck(r.t!=v.schema_token_id||fields[1]!=v.property_names[0].c_str());
     if(!cols&&data&&!compact&&r.tag==1)data->offset.emplace(r.rid,off);if(!cols&&r.tag)r.arg=take();
     if(r.tag==4){ck(r.arg<=limit-off);if(data)r.text.assign((char*)q+off,r.arg);off+=r.arg;}if(r.tag==1)ck(r.arg<2);
     if(r.tag==3){ck(!retired382&&!textRid&&take()==pool.owner_id+4);textRid=r.rid;if(data)data->legacy=r.rid;}
     if(r.tag>=5){
       bool chain=!(r.tag&1),absent=r.tag==7||r.tag==8,alternate=r.tag>=9;
       if(absent||alternate){ck(!r.num);if(data)data->scalar396=false;}
       vector<byte> bytes;span<const byte> encoded;
       if(!chain){ck(r.arg<=limit-off);encoded={q+off,size_t(r.arg)};off+=r.arg;}
       else{
        U id=take(),version=take();ck(r.arg>0&&version&&version<=o.committed_lsn.value());
        Chain382 ch{r.arg,version,{}};array<byte,4096> tmp{};
        while(id){
         ck(id>=pool.owner_id+6&&id<c.next_logical_page_id&&++reached<=z[12]);
         auto l=loc.findPage(c,PageId(id));auto& target=allPools.at(l.segment_id.value());U f=l.page_index;
         ck(l.page_id.value()==id&&f>0&&f<=31&&l.generation==target.generation&&l.segment_id==target.segment_id&&target.owner_id==pool.owner_id&&target.kind==SegmentKind::SGK_B_POOL&&target.state==SegmentState::SGS_SEALED&&target.generation<=c.generation&&target.committed_lsn<=c.checkpoint_lsn&&alloc.isAllocated(c,target.physical_slot));
         auto& mask=target.segment_id==pool.segment_id?used:masks[target.segment_id.value()];ck(!(mask&(1u<<f)));mask|=1u<<f;
         auto addr=PhysicalSegmentAllocator::checkedSlotOffset(c.data_region_offset,target.physical_slot);
         auto p=tmp.data();++reads386;ck(io->readAt({addr,l.generation.value()},p,4096)==4096);
         auto en=SegmentEnvelopeCodec::decode({p,64});ck(en.segment_id==target.segment_id&&en.generation==target.generation&&en.kind==target.kind&&en.owner_id==target.owner_id&&en.committed_lsn==target.committed_lsn&&en.state==target.state);
         auto a=SharedPagePoolHeaderCodec::decode({p+64,64}),b=SharedPagePoolHeaderCodec::decode({p+128,64}),h=a.control_sequence>b.control_sequence?a:b;
         ck(h.segment_id==target.segment_id&&h.generation==target.generation&&h.committed_lsn==target.committed_lsn&&SharedPagePoolFrameMap::isAllocated(h,f));
         ++reads386;ck(io->readAt({addr+4096*f,l.generation.value()},p,4096)==4096);
         auto ph=PageOwnerHeaderCodec::decode({p,64});
         ck(ph.page_id==l.page_id&&ph.generation==target.generation&&ph.kind==PageOwnerKind::POK_B_PRIVATE&&!ph.flags&&ph.owner_id==pool.owner_id&&ph.committed_lsn.value()==version&&ph.committed_lsn>=target.committed_lsn&&ph.payload_bytes>68&&ph.payload_bytes<=RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES);
         U words[8];memcpy(words,p+64,64);unsigned crc;U n=ph.payload_bytes-68;memcpy(&crc,p+128+n,4);
         ck(crc==crc32(0,(Bytef*)p+64,n+64)&&words[0]==382&&words[1]==r.rid&&words[2]==r.arg&&words[3]==bytes.size()&&words[4]==version&&words[5]==id&&words[6]==n&&n<=r.arg-bytes.size());
         bytes.insert(bytes.end(),p+128,p+128+n);ch.ids.push_back(id);id=words[7];ck(bool(id)==(bytes.size()<r.arg));
        }
        ck(bytes.size()==r.arg);encoded=bytes;if(data)ck(data->chains.emplace(r.rid,move(ch)).second);
       }
       size_t at=0;set<string> names;bool got=false;
       while(at<encoded.size()){
        U n;ck(encoded.size()-at>=8);memcpy(&n,encoded.data()+at,8);at+=8;ck(n&&n<=encoded.size()-at);
        string name((const char*)encoded.data()+at,n);at+=n;ck(names.insert(name).second);
        auto value=CanonicalPropertyValueCodec::decodeNext(encoded,at);
        if(name==fields[0]){ck(alternate);got=true;if(r.t==def.schema_token_id)alt382[r.rid]=Support::entryKey(Support::canonicalKey(span(&value,1)),r.rid);}
        for(auto&[id,second]:extra384)if(name!=fields[0]&&r.t==second.schema_token_id&&name==second.property_names[0].c_str()&&value.getType()!=PropertyType::NULL_TYPE){
 auto original=Support::entryKey(Support::canonicalKey(span(&value,1)),r.rid);
 ck(verify385.emplace(pair{id,r.rid},move(original)).second);++counts384[id];}
 if(data)extra382[r.rid].push_back({move(name),move(value)});
       }
       ck(got==alternate);
     }
     if(r.t==def.schema_token_id&&r.tag!=7&&r.tag!=8){PV key(bit_cast<int64_t>(r.num));auto bytes=r.tag>=9?alt382.at(r.rid):Support::entryKey(Support::canonicalKey(span(&key,1)),r.rid);ck(bytes.size()==40);if(!inactive)++support366;
 else for(auto&[id,v]:extra384)if(v.schema_token_id==r.t&&v.property_names[0].c_str()==fields[0]){ck(verify385.emplace(pair{id,r.rid},bytes).second);++counts384[id];}}
     if(lazy){
      record386(r);lastRID=r.rid;ck(++seen371<=advertised);if(r.tag==3)longSize=r.arg;
      (void)0;
      continue;
     }
     if(compact){
      U prev=lastRID;lastRID=r.rid;
      if(!cols&&!rows.empty()&&r.tag<=2&&r.rid-prev==1){
       auto&a=rows.back();auto&runs=data->ranges;
       if(a.tag==r.tag&&a.arg==r.arg&&a.t==r.t&&a.s==r.s&&a.d==r.d&&r.num>=a.num&&r.num-a.num==r.rid-a.rid){
        if(prev==a.rid&&runs.size()<512&&(runs.empty()||runs.back().last<prev)){
         runs.push_back({a.rid,r.rid,a.num,a.t,0,a.tag,a.arg,0});++data->folded;continue;
        }
        if(!runs.empty()&&!runs.back().id&&runs.back().first==a.rid&&runs.back().last==prev){runs.back().last=r.rid;++data->folded;continue;}
       }
      }
      if(r.t==def.schema_token_id){if(prev390>r.s)data->grouped378=false;prev390=r.s;}
      if(cols&&fold390&&ix){++data->folded;continue;}
     }
     if(rows.size()==rows.capacity()&&rows.size()<advertised)rows.reserve(min<U>(advertised,2*rows.size()+1));
     rows.push_back(move(r));


 }
 }
 ck(off==limit);
};
ck(j==0&&limit>=72);
auto get=[&](U at){U x;ck(at+8<=limit);memcpy(&x,q+at,8);return x;};
ck(get(8)==pool.owner_id&&get(16)==0&&get(24)==pool.generation.value()&&get(32)==o.committed_lsn.value());
U depth=get(40),count=get(48),prefix=get(56),idle=get(64);
ck(depth<=4&&count&&count<=limit/56&&prefix<=limit-72&&idle<=z[12]&&72+prefix+count*56+idle*64==limit);
consume(q+72,prefix,0,0,true);
vector<byte> root(q+72+prefix,q+limit);
using Ref=array<U,7>;
array<U,5> indices{};
auto walk=[&](auto&&self,Ref ref,U level,U upper,bool parked)->void{
 auto [id,f,stamp,start,sz,seg,gen]=ref;
 ck(level<=4&&sz<=3980&&f&&f<=31&&id>=pool.owner_id+6&&id<c.next_logical_page_id&&++reached<=z[12]);
 ck(parked?(!start&&!sz):(start&&start<upper));
 U branch=level?4:0,k=level*256+indices[level]++;
 auto&temp=buf;
 auto&target=allPools.at(seg);ck(target.generation.value()==gen&&target.owner_id==pool.owner_id&&target.state==SegmentState::SGS_SEALED&&target.kind==SegmentKind::SGK_B_POOL&&target.generation<=c.generation&&target.committed_lsn<=c.checkpoint_lsn&&alloc.isAllocated(c,target.physical_slot));
 U&mask357=seg==pool.segment_id.value()?used:masks[seg];ck(!(mask357&(1u<<f)));mask357|=1u<<f;
 auto addr=PhysicalSegmentAllocator::checkedSlotOffset(c.data_region_offset,target.physical_slot);
 if(seg!=pool.segment_id.value()){
  ck(target.physical_slot!=pool.physical_slot&&(reads386++,true)&&io->readAt({addr,gen},temp.data(),4096)==4096);
  auto r=temp.data();auto en=SegmentEnvelopeCodec::decode({r,64});
  ck(en.segment_id==target.segment_id&&en.generation==target.generation&&en.owner_id==target.owner_id&&en.kind==target.kind&&en.state==target.state&&en.committed_lsn==target.committed_lsn);
  auto a=SharedPagePoolHeaderCodec::decode({r+64,64}),b=SharedPagePoolHeaderCodec::decode({r+128,64});auto hh=a.control_sequence>b.control_sequence?a:b;
  ck(hh.segment_id==target.segment_id&&hh.generation==target.generation&&hh.committed_lsn==target.committed_lsn&&SharedPagePoolFrameMap::isAllocated(hh,f));
 }else ck(SharedPagePoolFrameMap::isAllocated(h,f));
 
 auto leaf=loc.findPage(c,PageId(id));
 ck(leaf.page_id.value()==id&&leaf.segment_id==target.segment_id&&leaf.generation==target.generation&&leaf.page_index==f);
 ++reads386;ck(io->readAt({addr+4096*f,gen},temp.data(),4096)==4096);
 auto top=PageOwnerHeaderCodec::decode({temp.data(),64});
 ck(top.page_id==leaf.page_id&&top.generation==target.generation&&top.kind==PageOwnerKind::POK_B_PRIVATE&&!top.flags&&top.owner_id==pool.owner_id&&top.committed_lsn.value()==stamp&&top.committed_lsn>=target.committed_lsn&&top.committed_lsn<=o.committed_lsn&&top.payload_bytes==sz+52&&top.payload_bytes<=RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES);
 auto v=temp.data()+64;
 unsigned sum;memcpy(&sum,v+48+sz,4);ck(sum==crc32(0,(Bytef*)v,48+sz));
 U stored391;memcpy(&stored391,v+40,8);
 if(!level&&!parked&&(stored391>>63)){ck(start<(U(1)<<63)&&stored391==((U(1)<<63)|start));k=stored391;}
 U meta[]={1356,pool.owner_id,branch,gen,stamp,k};
 ck(!memcmp(v,meta,48));

 if(data&&!compact)data->routes[branch].push_back({leaf,stamp,k,start});
 (void)0;
 if(parked)return;
 if(!level){
  if(sz&&data&&compact){U first;memcpy(&first,v+48,8);fprintf(stderr,"leaf %lu %lu %lu %lu %lu %lu %lu %lu %lu\n",id,f,stamp,seg,gen,sz,start,first,addr+4096*f);}
  fold390=false;
  if(sz){U key=0;ck(sz>=8);memcpy(&key,v+48,8);
   if(key==magic390&&compact&&data->ranges.size()<32768/sizeof(Data350::Range)){
    Col390 cols(v+48,sz);
    data->ranges.push_back({cols.col(0,0),cols.col(0,cols.n-1),addr+4096*f,gen,id,stamp,k,sz});
    data->io390=io;data->buf390.resize(4096);fold390=true;
   }
   consume(v+48,sz,start,upper,false);
  }return;
 }
 ck(sz&&sz%56==0&&sz<=3980);
 vector<Ref> a(sz/56);memcpy(a.data(),v+48,sz);ck(a[0][3]==start);
 for(U pos=0;pos<sz/56;++pos){U hi=pos+1==sz/56?upper:a[pos+1][3];ck(hi<=upper);self(self,a[pos],level-1,hi,false);}
};
vector<Ref> topRefs(count);memcpy(topRefs.data(),root.data(),count*56);
for(U k=0;k<count;k++){U hi=k+1==count?c.next_logical_edge_id:topRefs[k+1][3];ck(hi<=c.next_logical_edge_id);walk(walk,topRefs[k],depth,hi,false);}
for(U k=0;k<idle;k++){
 auto b=root.data()+count*56+k*64;Ref r;U tag;memcpy(&r,b,56);memcpy(&tag,b+56,8);
 ck(tag/256<=4&&tag%256==indices[tag/256]);walk(walk,r,tag/256,0,true);
}
if(compact){top371=move(topRefs);depth371=depth;lsn371=o.committed_lsn.value();}
 if(lazy){ck(seen371==advertised);top371=move(topRefs);depth371=depth;lsn371=o.committed_lsn.value();}
else ck(rows.size()+(compact?data->folded:0)==advertised);tree366=true;stamp("proof_body");
(void)0;
continue;

    }
    if(code==364){
struct Span364{U lo,bits,pos;};vector<Span364> spans;U ix=0,remain=0,cursor=0;
vector<pair<U,U>> order;
if(data){data->locs[j]=l;data->heads[j]=o;}
auto consume=[&](const byte*q,size_t limit,U start,bool header){
 size_t off=0;
   auto take=[&](){U x;ck(off+8<=limit);memcpy(&x,q+off,8);off+=8;return x;};

 U version=j?346:355;
 if(header){
 ck(take()==version&&take()==pool.owner_id&&take()==j&&take()==pool.generation.value()&&!take());
 if(!j){
 if(data){data->pool=pool;data->root=l;data->owner=o;data->body.assign(q,q+min<size_t>(limit,88));}
    auto nr=c.node_entity_directory_root;ck(take()==c.database_id.value()&&take()==nr.physical_slot.value()&&take()==nr.frame_index&&take()==nr.generation.value()&&take()==pool.segment_id.value()&&take()==6);
    U mask;first=take();ck(first&&(version==355?first<c.next_logical_edge_id:(first<=UINT64_MAX-5&&first+5<=c.next_logical_edge_id))&&(mask=take())&&take()==uid);(void)0;
    for(U f=1;f<=5;f++)ck(take()==pool.owner_id+f);
    for(auto&name:fields){auto n=take();ck(n&&n<=limit-off);name.assign((char*)q+off,n);off+=n;}
    ck(fields[0]==def.property_names[0].c_str()&&fields[0]!=fields[1]);
    U extra=0;if(version==353||version==355){for(int a=1;a<=3;a++){frames[a]=take();lsns[a]=take();ck(frames[a]>=1&&frames[a]<=31&&lsns[a]>=pool.committed_lsn.value()&&lsns[a]<=z[16]);}if(version==353)extra=take();ck(!extra||(extra>=first+64&&extra<c.next_logical_edge_id));}

 ck(mask==(limit-off)/24);
 for(U k=0;k<mask;k++){
  U lo=take(),bits=take(),pos=take();
  ck(!(lo&63)&&bits&&(lo||!(bits&1))&&lo+63-countl_zero(bits)<c.next_logical_edge_id);
  ck(k?(spans.back().lo<lo&&spans.back().pos<pos):(lo+countr_zero(bits)==first&&pos==limit));
  spans.push_back({lo,bits,pos});
 }
 }else if(j<=2){for(auto&r:rows)order.emplace_back(j==1?r.s:r.d,r.rid);sort(order.begin(),order.end());}
 else{ck(take()==uid&&take()==keys.size());sort(keys.begin(),keys.end());}
 }else while(off<limit){
 if(!j){
 if(!remain){ck(ix<spans.size()&&spans[ix].pos==start+off);remain=spans[ix++].bits;}
 U expected=spans[ix-1].lo+countr_zero(remain);remain&=remain-1;
     Row r{take(),take(),take(),take(),take(),take(),0,{}};
     ck(r.rid==expected&&r.rid<c.next_logical_edge_id&&types.contains(r.t)&&r.tag<=(version>=353?4:3));
     for(U n:{r.s,r.d}){
      auto el=loc.findNodePageLocationOptional(c,n).value();ck(n&&el.entity_id==n&&el.slot_generation);
      auto nl=loc.findPage(c,el.page_id);auto np=cat.find(c,nl.segment_id);
      ck(nl.page_id==el.page_id&&nl.segment_id==np.segment_id&&np.kind==SegmentKind::SGK_ENTITY_PAGE_POOL&&np.state==SegmentState::SGS_SEALED&&np.generation==nl.generation&&np.committed_lsn<=c.checkpoint_lsn&&alloc.isAllocated(c,np.physical_slot));
      auto base=PhysicalSegmentAllocator::checkedSlotOffset(c.data_region_offset,np.physical_slot);
      vector<byte> frame(4096);auto load=[&](U f){++reads386;ck(io->readAt({base+4096*f,np.generation.value()},frame.data(),4096)==4096);};load(0);
      auto raw=frame.data();auto ne=SegmentEnvelopeCodec::decode({raw,64});
      ck(ne.segment_id==np.segment_id&&ne.generation==np.generation&&ne.owner_id==np.owner_id&&ne.kind==np.kind&&ne.state==np.state&&ne.committed_lsn==np.committed_lsn);
      auto ha=SharedPagePoolHeaderCodec::decode({raw+64,64}),hb=SharedPagePoolHeaderCodec::decode({raw+128,64});auto nh=ha.control_sequence>hb.control_sequence?ha:hb;
      ck(nh.segment_id==np.segment_id&&nh.generation==np.generation&&nh.committed_lsn<=c.checkpoint_lsn&&SharedPagePoolFrameMap::isAllocated(nh,nl.page_index));
      load(nl.page_index);auto no=PageOwnerHeaderCodec::decode({raw,64});
      ck(no.page_id==el.page_id&&no.generation==nl.generation&&no.kind==PageOwnerKind::POK_ENTITY&&no.owner_id==np.owner_id&&!no.flags&&no.payload_bytes==RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES&&no.committed_lsn<=c.checkpoint_lsn);
      auto ep=EntityPage::open(no,{raw+64,no.payload_bytes});ck(ep.header().record_kind==EntityPageRecordKind::EPRK_NODE);
      auto node=ep.findNode(el.slot_id,el.slot_generation,n).value();ck(node.label_overflow.isEmpty());
      for(unsigned k=0;k<node.inline_label_count;k++)ck(labels.contains(node.inline_label_ids[k]));
      // No endpoint set: the pinned proof below is independent of graph size.
      (void)0;
     }
     if(r.tag>=1&&r.tag<=4)for(auto&[id,v]:extra384)ck(r.t!=v.schema_token_id||fields[1]!=v.property_names[0].c_str());
     if(data&&r.tag==1)data->offset.emplace(r.rid,start+off);if(r.tag)r.arg=take();
     if(r.tag==4){ck(r.arg<=limit-off);if(data)r.text.assign((char*)q+off,r.arg);off+=r.arg;}if(r.tag==1)ck(r.arg<2);
     if(r.tag==3){ck(!textRid&&take()==pool.owner_id+4);textRid=r.rid;}
     if(r.t==def.schema_token_id){PV key(bit_cast<int64_t>(r.num));keys.emplace_back(Support::entryKey(Support::canonicalKey(span(&key,1)),r.rid),r.rid);}
     rows.push_back(move(r));

 }else if(j<=2){ck(cursor<order.size());auto [node,rid]=order[cursor++];ck(take()==node&&take()==rid);if(data)data->dirs[j-1][node].push_back(rid);(void)0;}
 else{ck(cursor<keys.size());auto&[k,rid]=keys[cursor++];ck(take()==k.size()&&k.size()<=limit-off&&!memcmp(q+off,k.data(),k.size()));off+=k.size();ck(take()==rid);(void)0;}
 }
 ck(off==limit);
};
auto get=[&](size_t at){U x;ck(at+8<=limit);memcpy(&x,q+at,8);return x;};
ck(get(8)==pool.owner_id&&get(16)==j&&get(24)==pool.generation.value()&&get(32)==o.committed_lsn.value());
U stride=code>=358?56:40;U n=get(40),length=get(48);U prefix=get(56);ck(limit>=64&&prefix>=40&&prefix<=length&&prefix<=limit-64&&(limit-64-prefix)%72==0&&n<=z[12]&&n<=((limit-64-prefix)/72)*16&&length-prefix<=3980*n);
consume(q+64,prefix,0,true);U progress=prefix;
vector<byte> topRefs(q+64+prefix,q+limit);
auto topGet=[&](size_t at){U x;ck(at>=64+prefix&&at+8<=limit);memcpy(&x,topRefs.data()+at-64-prefix,8);return x;};
auto resolve362=[&](U branch,U count,U expected,vector<byte>&out,auto get){
 auto&temp=buf;
for(U k=0;k<count;k++){
 U t=64+prefix+k*(branch>=4?72:stride),id=get(t),f=get(t+8),stamp=get(t+16),start=get(t+24),sz=get(t+32);
 ck(id>=pool.owner_id+6&&id<c.next_logical_page_id&&++reached<=z[12]&&start==(branch>=4?out.size():progress)&&start<=expected&&sz<=expected-start&&f&&f<=31);
 U seg=code>=358?get(t+40):pool.segment_id.value(), gen=code>=358?get(t+48):pool.generation.value();
 auto&target=allPools.at(seg);ck(target.generation.value()==gen&&target.owner_id==pool.owner_id&&target.state==SegmentState::SGS_SEALED&&target.kind==SegmentKind::SGK_B_POOL&&target.generation<=c.generation&&target.committed_lsn<=c.checkpoint_lsn&&alloc.isAllocated(c,target.physical_slot));
 U&mask357=seg==pool.segment_id.value()?used:masks[seg];ck(!(mask357&(1u<<f)));mask357|=1u<<f;
 auto addr=PhysicalSegmentAllocator::checkedSlotOffset(c.data_region_offset,target.physical_slot);
 if(seg!=pool.segment_id.value()){
  ck(target.physical_slot!=pool.physical_slot&&(reads386++,true)&&io->readAt({addr,gen},temp.data(),4096)==4096);
  auto r=temp.data();auto en=SegmentEnvelopeCodec::decode({r,64});
  ck(en.segment_id==target.segment_id&&en.generation==target.generation&&en.owner_id==target.owner_id&&en.kind==target.kind&&en.state==target.state&&en.committed_lsn==target.committed_lsn);
  auto a=SharedPagePoolHeaderCodec::decode({r+64,64}),b=SharedPagePoolHeaderCodec::decode({r+128,64});auto hh=a.control_sequence>b.control_sequence?a:b;
  ck(hh.segment_id==target.segment_id&&hh.generation==target.generation&&hh.committed_lsn==target.committed_lsn&&SharedPagePoolFrameMap::isAllocated(hh,f));
 }else ck(SharedPagePoolFrameMap::isAllocated(h,f));
 
 auto leaf=loc.findPage(c,PageId(id));
 ck(leaf.page_id.value()==id&&leaf.segment_id==target.segment_id&&leaf.generation==target.generation&&leaf.page_index==f);
 ++reads386;ck(io->readAt({addr+4096*f,gen},temp.data(),4096)==4096);
 auto top=PageOwnerHeaderCodec::decode({temp.data(),64});
 ck(top.page_id==leaf.page_id&&top.generation==target.generation&&top.kind==PageOwnerKind::POK_B_PRIVATE&&!top.flags&&top.owner_id==pool.owner_id&&top.committed_lsn.value()==stamp&&top.committed_lsn>=target.committed_lsn&&top.committed_lsn<=o.committed_lsn&&top.payload_bytes==sz+52&&top.payload_bytes<=RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES);
 auto v=temp.data()+64;
 unsigned sum;memcpy(&sum,v+48+sz,4);ck(sum==crc32(0,(Bytef*)v,48+sz));
 U meta[]={1356,pool.owner_id,branch,gen,stamp,k};
 ck(!memcmp(v,meta,48));
 if(branch>=4)ck(sz<=16*56&&sz%56==0);if(branch>=4)out.insert(out.end(),v+48,v+48+sz);else{consume(v+48,sz,start,false);progress+=sz;}
 if(data&&!compact)data->routes[branch].push_back({leaf,stamp});
 (void)0;
}

};
if(code==364){
 vector<byte> route;route.reserve(n*56);
 U branches=(limit-64-prefix)/72;
 ck(branches<=z[12]&&bool(branches)==bool(n));
 resolve362(j+4,branches,n*56,route,topGet);ck(route.size()==n*56);
 U lo=prefix;
 for(U g=0;g<branches;++g){
  U at=64+prefix+72*g,a=topGet(at+24),z=a+topGet(at+32);
  ck(topGet(at+56)==lo&&z<=route.size());
  for(U pos=a;pos<z;pos+=56){
   U from,size;memcpy(&from,route.data()+pos+24,8);memcpy(&size,route.data()+pos+32,8);
   ck(from==lo&&size<=length-lo);lo+=size;
  }
  ck(topGet(at+64)==lo&&lo-topGet(at+56)<=4096);
 }ck(lo==length);vector<byte>{}.swap(topRefs);
 resolve362(j,n,length,joined,[&](U t){U a=t-64-prefix,x;ck(a+8<=route.size());memcpy(&x,route.data()+a,8);return x;});

}
ck(progress==length);
ck(!j?(ix==spans.size()&&!remain):cursor==(j==3?keys.size():rows.size()));
(void)0;
continue;

    }
    if(code==357||code==358||code==363){
auto get=[&](size_t at){U x;ck(at+8<=limit);memcpy(&x,q+at,8);return x;};
ck(get(8)==pool.owner_id&&get(16)==j&&get(24)==pool.generation.value()&&get(32)==o.committed_lsn.value());
U stride=code>=358?56:40;U n=get(40),length=get(48);U prefix=get(56);ck((j?(prefix>=40&&prefix<=length):(!prefix&&n))&&n<=25&&length>=40&&length<=16384&&limit>=64+prefix&&(code==363?((limit-64-prefix)%72==0):limit==64+prefix+n*stride));
joined.reserve(length+4);joined.insert(joined.end(),q+64,q+64+prefix);
vector<byte> temp(4096);
auto resolve362=[&](U branch,U count,U expected,vector<byte>&out,auto get){
for(U k=0;k<count;k++){
 U t=64+prefix+k*(branch>=4?72:stride),id=get(t),f=get(t+8),stamp=get(t+16),start=get(t+24),sz=get(t+32);
 ck(id>=pool.owner_id+6&&id<c.next_logical_page_id&&++reached<=z[12]&&start==out.size()&&start<=expected&&sz<=expected-start&&f&&f<=31);
 U seg=code>=358?get(t+40):pool.segment_id.value(), gen=code>=358?get(t+48):pool.generation.value();
 auto&target=allPools.at(seg);ck(target.generation.value()==gen&&target.owner_id==pool.owner_id&&target.state==SegmentState::SGS_SEALED&&target.kind==SegmentKind::SGK_B_POOL&&target.generation<=c.generation&&target.committed_lsn<=c.checkpoint_lsn&&alloc.isAllocated(c,target.physical_slot));
 U&mask357=seg==pool.segment_id.value()?used:masks[seg];ck(!(mask357&(1u<<f)));mask357|=1u<<f;
 auto addr=PhysicalSegmentAllocator::checkedSlotOffset(c.data_region_offset,target.physical_slot);
 if(seg!=pool.segment_id.value()){
  ck(target.physical_slot!=pool.physical_slot&&(reads386++,true)&&io->readAt({addr,gen},temp.data(),4096)==4096);
  auto r=temp.data();auto en=SegmentEnvelopeCodec::decode({r,64});
  ck(en.segment_id==target.segment_id&&en.generation==target.generation&&en.owner_id==target.owner_id&&en.kind==target.kind&&en.state==target.state&&en.committed_lsn==target.committed_lsn);
  auto a=SharedPagePoolHeaderCodec::decode({r+64,64}),b=SharedPagePoolHeaderCodec::decode({r+128,64});auto hh=a.control_sequence>b.control_sequence?a:b;
  ck(hh.segment_id==target.segment_id&&hh.generation==target.generation&&hh.committed_lsn==target.committed_lsn&&SharedPagePoolFrameMap::isAllocated(hh,f));
 }else ck(SharedPagePoolFrameMap::isAllocated(h,f));
 
 auto leaf=loc.findPage(c,PageId(id));
 ck(leaf.page_id.value()==id&&leaf.segment_id==target.segment_id&&leaf.generation==target.generation&&leaf.page_index==f);
 ++reads386;ck(io->readAt({addr+4096*f,gen},temp.data(),4096)==4096);
 auto top=PageOwnerHeaderCodec::decode({temp.data(),64});
 ck(top.page_id==leaf.page_id&&top.generation==target.generation&&top.kind==PageOwnerKind::POK_B_PRIVATE&&!top.flags&&top.owner_id==pool.owner_id&&top.committed_lsn.value()==stamp&&top.committed_lsn>=target.committed_lsn&&top.committed_lsn<=o.committed_lsn&&top.payload_bytes==sz+52&&top.payload_bytes<=RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES);
 auto v=temp.data()+64;
 unsigned sum;memcpy(&sum,v+48+sz,4);ck(sum==crc32(0,(Bytef*)v,48+sz));
 U meta[]={1356,pool.owner_id,branch,gen,stamp,k};
 ck(!memcmp(v,meta,48));
 if(branch>=4)ck(sz<=16*56&&sz%56==0);out.insert(out.end(),v+48,v+48+sz);
 if(data&&!compact)data->routes[branch].push_back({leaf,stamp});
 (void)0;
}

};
if(code==363){
 vector<byte> route;route.reserve(n*56);
 U branches=(limit-64-prefix)/72;
 ck(branches<=25&&bool(branches)==bool(n));
 resolve362(j+4,branches,n*56,route,get);ck(route.size()==n*56);
 U lo=prefix;
 for(U g=0;g<branches;++g){
  U at=64+prefix+72*g,a=get(at+24),z=a+get(at+32);
  ck(get(at+56)==lo&&z<=route.size());
  for(U pos=a;pos<z;pos+=56){
   U from,size;memcpy(&from,route.data()+pos+24,8);memcpy(&size,route.data()+pos+32,8);
   ck(from==lo&&size<=length-lo);lo+=size;
  }
  ck(get(at+64)==lo&&lo-get(at+56)<=4096);
 }ck(lo==length);
 resolve362(j,n,length,joined,[&](U t){U a=t-64-prefix,x;ck(a+8<=route.size());memcpy(&x,route.data()+a,8);return x;});
}else resolve362(j,n,length,joined,get);
ck(joined.size()==length);
if(j){U saved;memcpy(&saved,joined.data()+32,8);ck(saved==0);saved=o.committed_lsn.value();memcpy(joined.data()+32,&saved,8);}limit=length;joined.resize(length+4);q=joined.data();o.payload_bytes=length+4;

    }
   }
   auto take=[&](){U x;ck(off+8<=limit);memcpy(&x,q+off,8);off+=8;return x;};
   if(data&&j<4){data->locs[j]=l;data->heads[j]=o;}auto version=take();ck((version==346||(j==0&&(version==353||version==355)))&&take()==pool.owner_id&&take()==j&&take()==pool.generation.value()&&take()==o.committed_lsn.value());
   if(!j){
    if(data){data->pool=pool;data->root=l;data->owner=o;data->body.assign(q,q+o.payload_bytes);}
    auto nr=c.node_entity_directory_root;ck(take()==c.database_id.value()&&take()==nr.physical_slot.value()&&take()==nr.frame_index&&take()==nr.generation.value()&&take()==pool.segment_id.value()&&take()==6);
    U mask;first=take();ck(first&&(version==355?first<c.next_logical_edge_id:(first<=UINT64_MAX-5&&first+5<=c.next_logical_edge_id))&&(mask=take())&&take()==uid);(void)0;
    for(U f=1;f<=5;f++)ck(take()==pool.owner_id+f);
    for(auto&name:fields){auto n=take();ck(n&&n<=limit-off);name.assign((char*)q+off,n);off+=n;}
    ck(fields[0]==def.property_names[0].c_str()&&fields[0]!=fields[1]);
    U extra=0;if(version==353||version==355){for(int a=1;a<=3;a++){frames[a]=take();lsns[a]=take();ck(frames[a]>=1&&frames[a]<=31&&lsns[a]>=pool.committed_lsn.value()&&lsns[a]<=z[16]);}if(version==353)extra=take();ck(!extra||(extra>=first+64&&extra<c.next_logical_edge_id));}
    U pending=0,route=off,prev=0,advertised=first;
    auto at=[&](size_t i){U v;ck(i<=limit&&limit-i>=8);memcpy(&v,q+i,8);return v;};
    if(version==355){pending=mask;ck(pending<=(limit-off)/24);off+=pending*24;mask=0;(void)0;}
    while(mask||extra||pending){
     if(!mask&&pending){
      first=at(route);mask=at(route+8);ck(mask&&!(first&63)&&at(route+16)==off);
      ck(prev?first>prev:first+countr_zero(mask)==advertised);
      if(!first)ck(!(mask&1));
      prev=first+63;route+=24;--pending;
      (void)0;
     }
     U expected=mask?first+countr_zero(mask):exchange(extra,U{});mask&=mask-1;
     Row r{take(),take(),take(),take(),take(),take(),0,{}};
     ck(r.rid==expected&&r.rid<c.next_logical_edge_id&&types.contains(r.t)&&r.tag<=(version>=353?4:3));
     for(U n:{r.s,r.d}){
      auto el=loc.findNodePageLocationOptional(c,n).value();ck(n&&el.entity_id==n&&el.slot_generation);
      auto nl=loc.findPage(c,el.page_id);auto np=cat.find(c,nl.segment_id);
      ck(nl.page_id==el.page_id&&nl.segment_id==np.segment_id&&np.kind==SegmentKind::SGK_ENTITY_PAGE_POOL&&np.state==SegmentState::SGS_SEALED&&np.generation==nl.generation&&np.committed_lsn<=c.checkpoint_lsn&&alloc.isAllocated(c,np.physical_slot));
      auto base=PhysicalSegmentAllocator::checkedSlotOffset(c.data_region_offset,np.physical_slot);
      vector<byte> frame(4096);auto load=[&](U f){++reads386;ck(io->readAt({base+4096*f,np.generation.value()},frame.data(),4096)==4096);};load(0);
      auto raw=frame.data();auto ne=SegmentEnvelopeCodec::decode({raw,64});
      ck(ne.segment_id==np.segment_id&&ne.generation==np.generation&&ne.owner_id==np.owner_id&&ne.kind==np.kind&&ne.state==np.state&&ne.committed_lsn==np.committed_lsn);
      auto ha=SharedPagePoolHeaderCodec::decode({raw+64,64}),hb=SharedPagePoolHeaderCodec::decode({raw+128,64});auto nh=ha.control_sequence>hb.control_sequence?ha:hb;
      ck(nh.segment_id==np.segment_id&&nh.generation==np.generation&&nh.committed_lsn<=c.checkpoint_lsn&&SharedPagePoolFrameMap::isAllocated(nh,nl.page_index));
      load(nl.page_index);auto no=PageOwnerHeaderCodec::decode({raw,64});
      ck(no.page_id==el.page_id&&no.generation==nl.generation&&no.kind==PageOwnerKind::POK_ENTITY&&no.owner_id==np.owner_id&&!no.flags&&no.payload_bytes==RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES&&no.committed_lsn<=c.checkpoint_lsn);
      auto ep=EntityPage::open(no,{raw+64,no.payload_bytes});ck(ep.header().record_kind==EntityPageRecordKind::EPRK_NODE);
      auto node=ep.findNode(el.slot_id,el.slot_generation,n).value();ck(node.label_overflow.isEmpty());
      for(unsigned k=0;k<node.inline_label_count;k++)ck(labels.contains(node.inline_label_ids[k]));
      // No endpoint set: the pinned proof below is independent of graph size.
      (void)0;
     }
     if(r.tag>=1&&r.tag<=4)for(auto&[id,v]:extra384)ck(r.t!=v.schema_token_id||fields[1]!=v.property_names[0].c_str());
     if(data&&!compact&&r.tag==1)data->offset.emplace(r.rid,off);if(r.tag)r.arg=take();
     if(r.tag==4){ck(r.arg<=limit-off);if(data)r.text.assign((char*)q+off,r.arg);off+=r.arg;}if(r.tag==1)ck(r.arg<2);
     if(r.tag==3){ck(!textRid&&take()==pool.owner_id+4);textRid=r.rid;}
     if(r.t==def.schema_token_id){PV key(bit_cast<int64_t>(r.num));keys.emplace_back(Support::entryKey(Support::canonicalKey(span(&key,1)),r.rid),r.rid);}
     rows.push_back(move(r));
    }
   }else if(j<=2){
    vector<pair<U,U>> order;for(auto&r:rows)order.emplace_back(j==1?r.s:r.d,r.rid);
    sort(order.begin(),order.end());for(auto [node,rid]:order){ck(take()==node&&take()==rid);if(data)data->dirs[j-1][node].push_back(rid);(void)0;}
   }else if(j==3){
    ck(take()==uid&&take()==keys.size());sort(keys.begin(),keys.end());
    for(auto&[k,rid]:keys){ck(take()==k.size()&&k.size()<=limit-off&&!memcmp(q+off,k.data(),k.size()));off+=k.size();ck(take()==rid);(void)0;}
   }else{
    ck(take()==textRid&&take()==longRead);
 if(lazy){ck(longRead<=longSize&&limit-off<=longSize-longRead);longRead+=limit-off;off=limit;}else{auto iter=find_if(rows.begin(),rows.end(),[&](auto&r){return r.rid==textRid;});ck(textRid&&iter!=rows.end());auto&r=*iter;
    ck(limit-off<=r.arg-longRead);if(data)r.text.append((char*)q+off,limit-off);longRead+=limit-off;off=limit;}
   }
   ck(off==limit);(void)0;
  }
 if(lazy){ck(longRead==longSize);}
 ck(reached==z[12]);U mapped=0;
 loc.visitPages(c,[&](const PageLocation&l){
   auto seg=l.segment_id.value();if(!allPools.contains(seg))return;
   ck(l.generation==allPools.at(seg).generation&&l.page_index>0&&l.page_index<=31);
   U& bits=seg==pool.segment_id.value()?used:masks.at(seg);
   U b=U(1)<<l.page_index;ck(bits&b);bits^=b;++mapped;
 });
 // No current page-map entry, no reachable page. Retain previous generations.
 for(auto& [seg,t]:allPools)if(seg!=pool.segment_id.value()&&!masks.contains(seg)){
   ck(t.owner_id==pool.owner_id&&t.kind==SegmentKind::SGK_B_POOL&&t.state==SegmentState::SGS_SEALED&&t.generation<=c.generation&&t.committed_lsn<=c.checkpoint_lsn&&alloc.isAllocated(c,t.physical_slot));
   for(auto&[other,o]:allPools)if(seg!=other)ck(t.physical_slot!=o.physical_slot);
   auto addr=PhysicalSegmentAllocator::checkedSlotOffset(c.data_region_offset,t.physical_slot);
   ck(io->readAt({addr,t.generation.value()},p,4096)==4096);
   auto e=SegmentEnvelopeCodec::decode({p,64});
   ck(e.segment_id==t.segment_id&&e.generation==t.generation&&e.owner_id==t.owner_id&&e.kind==t.kind&&e.state==t.state&&e.committed_lsn==t.committed_lsn);
   auto a=SharedPagePoolHeaderCodec::decode({p+64,64}),b=SharedPagePoolHeaderCodec::decode({p+128,64});auto hh=a.control_sequence>b.control_sequence?a:b;
   ck(hh.segment_id==t.segment_id&&hh.generation==t.generation&&hh.committed_lsn==t.committed_lsn);
   (void)0;
   masks.emplace(seg,0);
 }
 ck(!used&&mapped==reached&&allPools.size()==masks.size()+1);
 for(auto&[seg,b]:masks)ck(!b);
 (void)0;
 if(data){data->labels=labels;data->def=def;data->types=types;data->keys[0]=fields[0];data->keys[1]=fields[1];data->index=move(keys);data->edges.reserve(rows.size());U previousSource378=0;
 for(auto&r:rows){
 vector<LogicalGraphPropertyEntry> props{{fields[0],PV(bit_cast<int64_t>(r.num))}};
 if(r.tag>=5){if(r.tag>=7)props.clear();for(auto&p:extra382[r.rid])props.push_back(move(p));}else if(r.tag)props.push_back({fields[1],r.tag==1?PV(bool(r.arg)):r.tag==2?PV(bit_cast<double>(r.arg)):PV(r.text)});
 if(r.t==def.schema_token_id){
  if(previousSource378>r.s)data->grouped378=false;
  previousSource378=r.s;
 }
 data->edges.emplace_back(r.rid,r.s,r.d,types.at(r.t),move(props));
 }}
 for(auto&r:rows){if(r.tag==3)ck(longRead==r.arg&&(!data||r.text.size()==r.arg));
 (void)types.at(r.t);}
 if(data)fprintf(stderr,"owned %d %lu %lu %lu %lu %lu\n",int(compact),data->edges.size(),data->folded,data->ranges.size(),data->index.size(),data->offset.size());

}
void checkRoot347(shared_ptr<StorageIO> io,const Superblock&c){decode350(io,c,nullptr);}
}
#include "graph/core/GuardedPropertyCopy.hpp"
#include "graph/storage/detail/ScopedPropertyBuffers.hpp"
#include "graph/storage/relocatable/property/PropertyValueCodec.hpp"
#include "graph/storage/relocatable/entity/PageBackedLogicalGraphReadAdapter.hpp"
#include "graph/storage/relocatable/entity/PageBackedGraphReadAdapter.hpp"
#include "graph/storage/relocatable/property/LargeValueStore.hpp"
#include "query/execution/ProcessResourceDomains.hpp"
namespace graph::storage {
using Apps353=array<SharedPagePoolPreparedAppend,4>;
void HybridPropertyNativeWriteTestAccess::publish353(RelocatableMetadataStore&m,const Superblock&base,const array<PageLocation,4>&loc,CatalogEntry pool,Apps353&app,size_t child,Routes356&prior,array<vector<U>,4>&cuts,const vector<const LogicalGraphEdge*>&records,const function<void(int,U,U,vector<byte>&)>& emit,const function<array<U,7>(U)>& fields391,const function<void()>& releaseEncoding,Delta382& delta382){
 stamp("writer");auto writer=m.beginWrite();auto cur=m.bootstrap_.recover();ck(cur==base);
 ck(m.allocator_.isAllocated(cur,pool.physical_slot));validateB328(*m.io_,cur);
 // One publication can replace at most the four first-level roots.
 // No private append or metadata batch exists at this point.
 auto room369=[&]{return SharedPagePoolAllocatorTestAccess::available(*m.io_,cur.data_region_offset,pool);};
 const auto before369=room369();
 if(before369<loc.size()){
   // Existing writer excludes another private batch. Require both physical
   // roots to validate before invoking normal protected native reconciliation.
   for(int z:{0,1}){
     auto sb=SuperblockCodec::decode(m.bootstrap_.readSlot(z));
     ck(sb.database_id==cur.database_id && sb.data_region_offset==cur.data_region_offset);
     if(sb!=cur)validateB328(*m.io_,sb);
   }
   stamp("reconcile_start");
   m.recoverNativePoolFrames(writer,cur);
   ck(m.bootstrap_.recover()==cur);
   stamp("reconcile_done");
   (void)0;
 }
 MetadataWriteBatch batch(m.metadata_page_pool_,cur,LogSequenceNumber(cur.checkpoint_lsn.value()+1));
 batch.markGraphChanged();if(delta382.ddl)batch.markSchemaChanged();U lsn=batch.checkpointLsn().value();
 vector<CatalogEntry> fresh;
 map<U,U> prefixes;
 // Exclusive native writer after reconciliation. Appends can only set bits.
 // Skip only the exhausted prefix of this immutable ordered prior list.
 // Reprobe selected pool (including header) before every append.
 array<pair<size_t,size_t>,2> seek373{{{0,0},{4,0}}};
 U probes373=0,requests373=0;
 optional<CatalogEntry> reuse412;bool exhausted412=false;
 auto leafPool=[&](int role)->CatalogEntry{
   ++requests373;
   for(int pass=0;pass<2;++pass){
    int side=role^pass;auto&[i373,k373]=seek373[side];
    for(;i373<4*(side+1);++i373,k373=0){
     auto&r=prior[i373];
     for(;k373<r.size();++k373){
      auto&b=r[k373];if(b.loc.segment_id==pool.segment_id)continue;
      ++probes373;
      auto x=m.catalog_.find(cur,b.loc.segment_id);
      ck(x.owner_id==pool.owner_id&&x.kind==SegmentKind::SGK_B_POOL);
      if(SharedPagePoolAllocatorTestAccess::available(*m.io_,cur.data_region_offset,x))return x;
     }
    }
   }
   for(auto &x:fresh){auto p=prefixes.at(x.segment_id.value());if((!false||p/64==role)&&p%64<RSS_PAGE_POOL_DATA_FRAME_COUNT)return x;}
    // The current tree cannot enumerate sealed pools with no current refs.
    // Keep just one pool cursor. Under the writer, existing masks only grow.
    if(reuse412 && SharedPagePoolAllocatorTestAccess::available(*m.io_,cur.data_region_offset,*reuse412))return *reuse412;
    reuse412.reset();
    if(!exhausted412){
      m.catalog_.visit(cur,[&](const CatalogEntry& x){
        if(reuse412||x.kind!=SegmentKind::SGK_B_POOL||x.owner_id!=pool.owner_id||x.segment_id==pool.segment_id)return;
        ck(x.state==SegmentState::SGS_SEALED && x.generation<=cur.generation && x.committed_lsn<=cur.checkpoint_lsn && m.allocator_.isAllocated(cur,x.physical_slot));
        if(SharedPagePoolAllocatorTestAccess::available(*m.io_,cur.data_region_offset,x))reuse412=x;
      });
      if(reuse412)return *reuse412;
      exhausted412=true;
    }
    U eof=m.io_->fileSize();auto stride=PhysicalSegmentAllocator::checkedSlotOffset(cur.data_region_offset,PhysicalSlotId(2))-PhysicalSegmentAllocator::checkedSlotOffset(cur.data_region_offset,PhysicalSlotId(1));
    ck(eof>=cur.data_region_offset&&stride);
    PhysicalSlotId cursor(1+(eof-cur.data_region_offset+stride-1)/stride);
    stamp("before_pool");auto free=m.allocator_.findFirstFree(cur,cursor,PhysicalSlotId(UINT64_MAX));ck(free&&!batch.isDataSlotReserved(*free)&&!batch.isMetadataPoolSlot(*free));
    ck(PhysicalSegmentAllocator::checkedSlotOffset(cur.data_region_offset,*free)>=eof);
    for(int z:{0,1})ck(!m.allocator_.isAllocated(SuperblockCodec::decode(m.bootstrap_.readSlot(z)),*free));
    batch.reserveDataSlot(*free);m.allocator_.prepareSetAllocated(batch,*free,true);
    auto extension=CatalogEntry{batch.allocateLogicalSegmentId(),*free,SegmentKind::SGK_B_POOL,pool.owner_id,batch.generation(),SegmentState::SGS_SEALED,batch.checkpointLsn()};
    fresh.push_back(extension);prefixes.emplace(extension.segment_id.value(),64*role);
    (void)0;
    stamp("after_pool");return extension;
 };
 vector<uint64_t> removed=move(delta382.drop);
 auto omit=[&](const Branch356&b){
  auto id=b.loc.page_id;ck(id.value()>=pool.owner_id+6&&m.locations_.findPage(cur,id)==b.loc);
  removed.push_back(id.value());
  (void)0;
 };
 auto dst=loc;vector<U> emitted;U added=0;vector<PageLocation> changed;
 if(delta382.detach){
  for(U k:{4,5}){auto l=m.locations_.findPage(cur,PageId(pool.owner_id+k));ck(l.segment_id==pool.segment_id&&l.page_index==k+1);removed.push_back(l.page_id.value());}
 }
 for(auto&[rid,ch]:delta382.pending){
  auto bytes=delta382.encode(rid);ck(bytes.size()==ch.bytes);
  constexpr U cap=RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES-68;
  ch.version=lsn;U at=0;auto id=batch.allocateLogicalPageIdRange(1);
  while(at<ch.bytes){
   U n=min(cap,ch.bytes-at);auto next=at+n==ch.bytes?PageId{}:batch.allocateLogicalPageIdRange(1);
   U words[]={382,rid,ch.bytes,at,lsn,id.value(),n,at+n==ch.bytes?0:next.value()};
   auto target=leafPool(0);PageLocation l{id,target.segment_id,0,target.generation,0};
   SharedPagePoolPreparedAppend part;auto&buf=part.payload;buf.resize(n+68);
   memcpy(buf.data(),words,64);memcpy(buf.data()+64,bytes.data()+at,n);unsigned crc=crc32(0,(Bytef*)buf.data(),64+n);memcpy(buf.data()+64+n,&crc,4);
   part.owner={id,pool.owner_id,PageOwnerKind::POK_B_PRIVATE,0,uint32_t(buf.size()),target.generation,batch.checkpointLsn()};
   if(prefixes.contains(target.segment_id.value()))SharedPagePoolAllocatorTestAccess::stage(*m.io_,base.data_region_offset,target,part,l,batch.checkpointLsn(),(prefixes.at(target.segment_id.value())++)%64);
   else SharedPagePoolAllocatorTestAccess::append350(*m.io_,base.data_region_offset,target,part,l,batch.checkpointLsn());
   ch.ids.push_back(id.value());changed.push_back(l);++added;at+=n;id=next;
  }
 }
 for(int i:{1,2,3,0}){
  ck(m.locations_.findPage(cur,loc[i].page_id)==loc[i]);
  stamp(i==1?"forward":i==2?"reverse":i==3?"unique":"body");auto&v=app[i].payload;ck(v.size()<=16384);
  if(!i)for(int j=1;j<4;j++){U f=dst[j].page_index;memcpy(v.data()+child+16*(j-1),&f,8);U stamp=app[j].owner.committed_lsn.value();memcpy(v.data()+child+16*(j-1)+8,&stamp,8);}
if(!i){
using Ref=array<U,7>;
auto prefix=move(v);v.clear();U last=prefix.size();
U ordinal367=0;auto append=[&](U level,U k,U key,const byte* chunk,U len){
 auto put=[](auto&dst,U x){auto n=dst.size();dst.resize(n+8);memcpy(dst.data()+n,&x,8);};
 U branch=level?4:0,tag=level?level*256+k:ordinal367++;if(!level&&key<(U(1)<<63))tag=(U(1)<<63)|key;
 Branch356*prevPtr=nullptr;
 if(!level&&k<prior[0].size())prevPtr=&prior[0][k];
 if(level){U nth=0;for(auto&b:prior[4])if((b.code?b.code/256:1)==level&&nth++==k){prevPtr=&b;break;}}
 bool existed=prevPtr;
   PageId id=existed?prevPtr->loc.page_id:batch.allocateLogicalPageIdRange(1);
   if(!existed)++added;
   auto target=existed?m.catalog_.find(cur,prevPtr->loc.segment_id):leafPool(level!=0);
   ck(target.owner_id==pool.owner_id&&target.kind==SegmentKind::SGK_B_POOL);
   PageLocation l{id,target.segment_id,0,target.generation,0};
   U stamp=lsn;
   bool reuse=false;
   if(existed){
    auto&prev=*prevPtr;ck(m.locations_.findPage(cur,id)==prev.loc);
    vector<byte> raw(4096);auto addr=PhysicalSegmentAllocator::checkedSlotOffset(cur.data_region_offset,target.physical_slot)+4096*prev.loc.page_index;
    ck(m.io_->readAt({addr,target.generation.value()},raw.data(),4096)==4096);
    auto h=PageOwnerHeaderCodec::decode({raw.data(),64});
    ck(h.page_id==id&&h.owner_id==pool.owner_id&&h.committed_lsn.value()==prev.lsn&&h.generation==target.generation&&h.kind==PageOwnerKind::POK_B_PRIVATE);
    if(prevPtr->code==tag&&h.payload_bytes==len+52&&(!len||!memcmp(raw.data()+112,chunk,len))){reuse=true;l=prev.loc;stamp=prev.lsn;}
   }
   if(!reuse){
    if(existed&&!SharedPagePoolAllocatorTestAccess::available(*m.io_,cur.data_region_offset,target)){auto oldSeg=target.segment_id;target=leafPool(level!=0);ck(target.segment_id!=oldSeg);l={id,target.segment_id,0,target.generation,0};(void)0;}
    SharedPagePoolPreparedAppend part;auto&buf=part.payload;buf.reserve(len+52);
    for(U x:array<U,6>{1356,pool.owner_id,U(branch),target.generation.value(),stamp,tag})put(buf,x);
    if(len)buf.insert(buf.end(),chunk,chunk+len);
    unsigned sum=crc32(0,(Bytef*)buf.data(),buf.size());buf.resize(len+52);memcpy(buf.data()+48+len,&sum,4);
    part.owner={id,pool.owner_id,PageOwnerKind::POK_B_PRIVATE,0,uint32_t(buf.size()),target.generation,batch.checkpointLsn()};
    if(prefixes.contains(target.segment_id.value()))SharedPagePoolAllocatorTestAccess::stage(*m.io_,base.data_region_offset,target,part,l,batch.checkpointLsn(),(prefixes.at(target.segment_id.value())++)%64);
    else SharedPagePoolAllocatorTestAccess::append350(*m.io_,base.data_region_offset,target,part,l,batch.checkpointLsn());changed.push_back(l);
   }

 if(level)emitted.push_back(tag);
 (void)0;
 return Ref{id.value(),l.page_index,stamp,key,len,l.segment_id.value(),l.generation.value()};
};
vector<Ref> children;vector<array<U,8>> idle;
U start=0,idx=0;
constexpr U maxBytes=RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES-52;
// Price candidate slots from their actual logical shape. Only one neighbour
// participates, and a split never consumes the next leaf's identity.
struct Shape391{U count=0,type=0,tag=0,len=0;bool same=true;};
auto grow391=[&](Shape391& shape,U end){
 auto r=fields391(end);auto tmp=shape;
 if(!tmp.count){tmp.type=r[3];tmp.tag=r[5];}
 tmp.same=tmp.same&&r[3]==tmp.type&&r[5]==tmp.tag&&tmp.tag<=2;
 U n=++tmp.count;
 tmp.len=tmp.same&&n>=2?32+32*n+(tmp.tag==2?8*n:tmp.tag?8*((n+63)/64):0)
                     :8+n*8+cuts[0].at(end)-last;
 if(tmp.len>maxBytes)return false;
 shape=tmp;return true;
};
while(start<records.size()){
 U end=start;
 bool existing=idx<prior[0].size()&&(!idx||records[start]->edge_id>=prior[0][idx].fence);
 U next=idx+U(existing);
 U boundary=next<prior[0].size()?prior[0][next].fence:0;
 Shape391 shape;
 while(end<records.size()&&(!boundary||records[end]->edge_id<boundary)&&grow391(shape,end))++end;
 if(end==start){ck(existing&&boundary&&records[start]->edge_id>=boundary);omit(prior[0][idx++]);continue;}
 if(!delta382.ddl&&existing&&boundary&&end<records.size()&&records[end]->edge_id>=boundary){
  U high=next+1<prior[0].size()?prior[0][next+1].fence:0;
  auto trial=shape;U z=end;
  while(z<records.size()&&(!high||records[z]->edge_id<high)&&grow391(trial,z))++z;
  if(z==records.size()||(high&&records[z]->edge_id>=high)){shape=trial;end=z;omit(prior[0][next++]);}
 }
 U count=end-start;ck(count==shape.count);
 vector<byte> payload;
 if(shape.same&&count>=2){
  payload.resize(shape.len);
  auto put=[&](U i,U x){ck(i<payload.size()/8);memcpy(payload.data()+8*i,&x,8);};
  put(0,magic390);put(1,count);put(2,shape.type);put(3,shape.tag);
  U bits=0;
  for(U i=0;i<count;++i){
   auto r=fields391(start+i);ck(r[3]==shape.type&&r[5]==shape.tag&&r[0]==records[start+i]->edge_id);
   for(U j=0;j<4;j++)put(4+count*j+i,r[j==3?4:j]);
   if(shape.tag==1){ck(r[6]<=1);bits|=r[6]<<(i%64);
    if(i%64==63||i+1==count){put(4+4*count+i/64,bits);bits=0;}}
   if(shape.tag==2)put(4+4*count+i,r[6]);
  }
 }else{
  payload.resize((1+count)*8);memcpy(payload.data(),&count,8);
  for(U a=start;a<end;a++){U at=(count+1)*8+(a==start?0:cuts[0][a-1]-last);memcpy(payload.data()+8*(1+a-start),&at,8);}
  emit(0,start,end,payload);
 }
 ck(payload.size()==shape.len&&shape.len<=maxBytes);
 U fence=records[start]->edge_id;
 if(existing&&prior[0][idx].fence&&prior[0][idx].fence<=fence&&(!start||prior[0][idx].fence>records[start-1]->edge_id))fence=prior[0][idx].fence;
 ck(fence&&fence<=records[start]->edge_id);
 children.push_back(append(0,existing?idx:prior[0].size(),fence,payload.data(),payload.size()));
 last=cuts[0][end-1];start=end;idx=next;
}
for(U k=idx;k<prior[0].size();++k)omit(prior[0][k]);
U depth=0;
constexpr U fan=maxBytes/sizeof(Ref);
while(children.size()>(RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES-4-72-prefix.size())/sizeof(Ref)){
 ++depth;vector<Ref> up;
 // Preserve inherited route partitions by lower key, including on a local split.
 U nth=0;
 auto boundary391=[&](U ordinal)->U{U j=0;for(auto&b:prior[4])if((b.code?b.code/256:1)==depth&&j++==ordinal)return b.fence;return 0;};
 for(U a=0;a<children.size();){
  U hi=boundary391(nth+1);
  while(hi&&hi<=children[a][3])hi=boundary391(++nth+1);
  U n=1;
  while(n<fan&&a+n<children.size()&&(!hi||children[a+n][3]<hi))++n;
  up.push_back(append(depth,up.size(),children[a][3],reinterpret_cast<const byte*>(children.data()+a),n*sizeof(Ref)));
  a+=n;
 }
 children.swap(up);
}
U oldIndex=0;
for(auto&b:prior[4]){
 U tag=b.code?b.code:256+oldIndex; ++oldIndex;
 if(find(emitted.begin(),emitted.end(),tag)==emitted.end())omit(b);
}
U hdr[]={365,pool.owner_id,0,pool.generation.value(),lsn,depth,children.size(),prefix.size(),idle.size()};
auto push=[&](const void*ptr,U bytes){ck(bytes<=4028-v.size());if(bytes){auto b=(const byte*)ptr;v.insert(v.end(),b,b+bytes);}};
push(hdr,sizeof hdr);push(prefix.data(),prefix.size());push(children.data(),children.size()*sizeof(Ref));push(idle.data(),idle.size()*64);
(void)0;

  }else{

auto prefix=move(v);v.clear();
vector<R366> retired;
auto appendIdx=[&](U level,Branch356*prevPtr,K366 key,const byte*chunk,U len){
 U branch=i+(level?4:0);bool existed=prevPtr;
 auto put=[](auto&dst,U x){auto n=dst.size();dst.resize(n+8);memcpy(dst.data()+n,&x,8);};
   PageId id=existed?prevPtr->loc.page_id:batch.allocateLogicalPageIdRange(1);
   if(!existed)++added;
   auto target=existed?m.catalog_.find(cur,prevPtr->loc.segment_id):leafPool(level!=0);
   ck(target.owner_id==pool.owner_id&&target.kind==SegmentKind::SGK_B_POOL);
   PageLocation l{id,target.segment_id,0,target.generation,0};
   U stamp=lsn;
   bool reuse=false;
   if(existed){
    auto&prev=*prevPtr;ck(m.locations_.findPage(cur,id)==prev.loc);
    vector<byte> raw(4096);auto addr=PhysicalSegmentAllocator::checkedSlotOffset(cur.data_region_offset,target.physical_slot)+4096*prev.loc.page_index;
    ck(m.io_->readAt({addr,target.generation.value()},raw.data(),4096)==4096);
    auto h=PageOwnerHeaderCodec::decode({raw.data(),64});
    ck(h.page_id==id&&h.owner_id==pool.owner_id&&h.committed_lsn.value()==prev.lsn&&h.generation==target.generation&&h.kind==PageOwnerKind::POK_B_PRIVATE);
    if(prevPtr->code==level+1&&h.payload_bytes==len+52&&(!len||!memcmp(raw.data()+112,chunk,len))){reuse=true;l=prev.loc;stamp=prev.lsn;}
   }
   if(!reuse){
    if(existed&&!SharedPagePoolAllocatorTestAccess::available(*m.io_,cur.data_region_offset,target)){auto oldSeg=target.segment_id;target=leafPool(level!=0);ck(target.segment_id!=oldSeg);l={id,target.segment_id,0,target.generation,0};(void)0;}
    SharedPagePoolPreparedAppend part;auto&buf=part.payload;buf.reserve(len+52);
    for(U x:array<U,6>{1356,pool.owner_id,U(branch),target.generation.value(),stamp,level})put(buf,x);
    if(len)buf.insert(buf.end(),chunk,chunk+len);
    unsigned sum=crc32(0,(Bytef*)buf.data(),buf.size());buf.resize(len+52);memcpy(buf.data()+48+len,&sum,4);
    part.owner={id,pool.owner_id,PageOwnerKind::POK_B_PRIVATE,0,uint32_t(buf.size()),target.generation,batch.checkpointLsn()};
    if(prefixes.contains(target.segment_id.value()))SharedPagePoolAllocatorTestAccess::stage(*m.io_,base.data_region_offset,target,part,l,batch.checkpointLsn(),(prefixes.at(target.segment_id.value())++)%64);
    else SharedPagePoolAllocatorTestAccess::append350(*m.io_,base.data_region_offset,target,part,l,batch.checkpointLsn());changed.push_back(l);
   }


 
 (void)0;
 U domain=0;for(int i=0;i<8;i++)domain=(domain<<8)|to_integer<U>(key[i]);
 R366 item{id.value(),U(l.page_index)|(domain&0xffffffff00000000ULL),stamp,len|(domain<<32),l.segment_id.value(),l.generation.value(),{}};
 memcpy(item.low.data(),key.data()+8,40);ck(item.key()==key);return item;
};
U stride=i==3?56:16;
vector<R366> children;
auto buildIndex=[&](auto&&self,U level)->U{
 U n=level?children.size():cuts[i].at(0),cap=(RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES-52)/(level?sizeof(R366):stride);
 U family=i+(level?4:0);
 vector<Branch356*> old,spares;
 for(auto&b:prior[family]){
  if((b.code?b.code-1:U(level!=0))!=level)continue;
  (b.sep==K366{}?spares:old).push_back(&b);
 }
 auto key=[&](U k){
  if(level)return children.at(k).key();
  vector<byte>x;emit(i,k,k+1,x);ck(x.size()==stride);return key366(x.data(),i);
 };
 struct Group{U from,to;Branch356* before;};
 vector<Group> groups;
 U a=0;
 for(U r=0;r<max<size_t>(1,old.size());++r){
  U end=a;
  while(end<n&&(r+1>=old.size()||key(end)<old[r+1]->sep))++end;
  auto *prev=old.empty()?nullptr:old[r];
  // Pair only two adjacent growing fences. A new separator never
  // reaches a third old interval or crosses a constraint domain.
  if(i==3&&prev&&r+1<old.size()&&end-a>prev->fence&&end-a<2*cap){
   auto* right=old[r+1];
   U stop=end;
   while(stop<n&&stop-a<=2*cap&&(r+2==old.size()||key(stop)<old[r+2]->sep))++stop;
   if(stop-a<=2*cap&&stop-end>right->fence&&(end-a>cap||stop-end>cap)){
    auto first=key(a);
    if(!memcmp(first.data(),prev->sep.data(),8)&&!memcmp(first.data(),right->sep.data(),8)&&
       !memcmp(first.data(),key(stop-1).data(),8)){
     U mid=a+(stop-a+1)/2;
     groups.push_back({a,mid,prev});groups.push_back({mid,stop,right});
     a=stop;++r;continue;
    }
   }
  }
  if(a==end&&prev)spares.push_back(prev);
  while(a<end){
   U stop=min(a+cap,end);
   if(i==3&&!level){
    auto lane=key(a);for(U k=a+1;k<stop;++k)if(memcmp(lane.data(),key(k).data(),8)){stop=k;break;}
    // Split only the overflowing stable separator interval. Do not
    // leave a tiny right fragment that will consume a healthy neighbour.
    if(prev&&stop==a+cap&&stop<end&&!memcmp(lane.data(),key(stop).data(),8)){
     U last=stop+1;
     while(last<end&&last<a+2*cap&&!memcmp(lane.data(),key(last).data(),8))++last;
     if(last==end||memcmp(lane.data(),key(last).data(),8))stop=a+(last-a+1)/2;
    }
    if(prev&&memcmp(lane.data(),prev->sep.data(),8)){spares.push_back(prev);prev=nullptr;}
   }else if(prev&&end-a>cap&&end-a<=2*cap)stop=a+(end-a+1)/2;
   groups.push_back({a,stop,prev});a=stop;prev=nullptr;
  }
 }
 ck(a==n);
 for(size_t k=1;k<groups.size();){
  auto&left=groups[k-1];auto&right=groups[k];
  const auto under=[&](const Group& g){
   auto count=g.to-g.from;
   return g.before&&count<g.before->fence&&count*3<=cap;
  };
  if((i!=3||under(left)||under(right))&&(i!=3||!memcmp(key(left.from).data(),key(right.from).data(),8))&&n<old.size()*cap&&right.to-left.from<=cap&&min(left.to-left.from,right.to-right.from)*3<=cap){
   if(right.before)spares.push_back(right.before);
   left.to=right.to;groups.erase(groups.begin()+k);
  }else ++k;
 }
 vector<R366> next;
 for(auto&g:groups){
  if(!g.before&&!spares.empty()){g.before=spares.back();spares.pop_back();}
  vector<byte> payload;
  if(level){
   auto p=reinterpret_cast<const byte*>(&children[g.from]);
   payload.assign(p,p+sizeof(R366)*(g.to-g.from));
  }else emit(i,g.from,g.to,payload);
  ck(payload.size()==(g.to-g.from)*(level?sizeof(R366):stride));
  next.push_back(appendIdx(level,g.before,level?children.at(g.from).key():key366(payload.data(),i),payload.data(),payload.size()));
 }
 for(auto*b:spares){omit(*b);}
 children.swap(next);
 ck(!level||children.size()<n);
 if(children.size()<=(RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES-4-72-prefix.size())/sizeof(R366))return level;
 return self(self,level+1);
};
U depth=buildIndex(buildIndex,0);
for(auto&b:prior[i+4])if((b.code?b.code-1:1)>depth){
 U level=b.code?b.code-1:1;
 omit(b);
}
U hdr[]={366,pool.owner_id,U(i),pool.generation.value(),app[i].owner.committed_lsn.value(),depth,children.size(),prefix.size(),retired.size()};
auto push=[&](const void*ptr,U bytes){ck(bytes<=4028-v.size());if(bytes){auto b=(const byte*)ptr;v.insert(v.end(),b,b+bytes);}};
push(hdr,sizeof hdr);push(prefix.data(),prefix.size());push(children.data(),children.size()*88);push(retired.data(),retired.size()*88);
vector<byte> raw(4096);
auto pos=PhysicalSegmentAllocator::checkedSlotOffset(cur.data_region_offset,pool.physical_slot)+4096*loc[i].page_index;
ck(m.io_->readAt({pos,pool.generation.value()},raw.data(),4096)==4096);
auto owner=PageOwnerHeaderCodec::decode({raw.data(),64});
ck(owner.page_id==loc[i].page_id&&owner.generation==pool.generation&&owner.owner_id==pool.owner_id&&owner.committed_lsn==app[i].owner.committed_lsn);
bool samePrefix=owner.payload_bytes==v.size()+4&&!memcmp(raw.data()+64,v.data(),v.size());
(void)0;

  if(samePrefix){(void)0;continue;}}
  memcpy(v.data()+32,&lsn,8);unsigned crc=crc32(0,(Bytef*)v.data(),v.size());v.resize(v.size()+4);memcpy(v.data()+v.size()-4,&crc,4);
  app[i].owner.committed_lsn=batch.checkpointLsn();app[i].owner.payload_bytes=v.size();
  dst[i].page_index=0;SharedPagePoolAllocatorTestAccess::append350(*m.io_,base.data_region_offset,pool,app[i],dst[i],batch.checkpointLsn());
  for(auto l:loc)ck(l.page_index!=dst[i].page_index);
  (void)0;
 }
 (void)0;stamp("before_release");releaseEncoding();vector<U>{}.swap(emitted);for(auto&a:app)decltype(a.payload){}.swap(a.payload);
 stamp("released");if(!fresh.empty())m.catalog_.prepareUpsert(batch,{fresh.data(),fresh.size()});
 stamp("catalog");for(int i=0;i<4;i++)if(dst[i]!=loc[i])changed.push_back(dst[i]);sort(changed.begin(),changed.end(),[](auto&a,auto&b){return a.page_id.value()<b.page_id.value();});for(size_t k=1;k<changed.size();++k)ck(changed[k-1].page_id<changed[k].page_id);
 if(removed.empty())m.locations_.prepareUpsertPages(batch,changed);
 else{
  sort(removed.begin(),removed.end());ck(adjacent_find(removed.begin(),removed.end())==removed.end());
  for(auto&l:changed)ck(!binary_search(removed.begin(),removed.end(),l.page_id.value()));
  m.locations_.prepareReplacePages(batch,changed,removed);
 }
 decltype(fresh){}.swap(fresh);decltype(prefixes){}.swap(prefixes);
 stamp("map");Change350 delta{&batch,loc[0],dst[0]};delta.ddl=delta382.ddl;delta.routes=&changed;delta.removed=&removed;delta.added=added;for(int i=1;i<=3;i++){delta.prev[i-1]=loc[i];delta.post[i-1]=dst[i];}
 ck(!change350);change350=&delta;struct Reset{~Reset(){change350=nullptr;}}reset;
 { Proof374 scope(*m.io_,batch);stamp("proof");m.prepareBatchPublication(batch);stamp("verified");record349(m.io_,cur);record349(m.io_,batch.candidate());}
 MetadataPublishOptions opts{};opts.logical_graph_change=true;stamp("publish");m.publishBatch(batch,writer,opts);stamp("published");
}

void HybridPropertyNativeWriteTestAccess::commit350(RelocatableMetadataStore&m,const Superblock&base,U offset,PageLocation before,CatalogEntry pool,SharedPagePoolPreparedAppend&app){
 stamp("writer");auto writer=m.beginWrite();auto cur=m.bootstrap_.recover();ck(cur==base);
 ck(m.locations_.findPage(cur,before.page_id)==before&&m.allocator_.isAllocated(cur,pool.physical_slot));
 validateB328(*m.io_,cur);
 MetadataWriteBatch batch(m.metadata_page_pool_,cur,LogSequenceNumber(cur.checkpoint_lsn.value()+1));
 batch.markGraphChanged();
 auto& v=app.payload;ck(offset+8<v.size());U lsn=batch.checkpointLsn().value();
 memcpy(v.data()+32,&lsn,8);unsigned crc=crc32(0,(Bytef*)v.data(),v.size()-4);memcpy(v.data()+v.size()-4,&crc,4);
 app.owner.committed_lsn=batch.checkpointLsn();
 auto after=before;after.page_index=0;
 SharedPagePoolAllocatorTestAccess::append350(*m.io_,base.data_region_offset,pool,app,after,batch.checkpointLsn());
 ck(after.page_index>0&&after.page_index<=31&&after.page_index!=before.page_index&&after.segment_id==pool.segment_id&&after.generation==pool.generation);for(U j=0;j<6;j++){auto live=m.locations_.findPage(cur,PageId(pool.owner_id+j));ck(live.segment_id==pool.segment_id&&live.generation==pool.generation&&live.page_index!=after.page_index);}
 m.locations_.prepareUpsertPages(batch,{&after,1});
 Change350 delta{&batch,before,after};ck(!change350);change350=&delta;
 struct Reset{~Reset(){change350=nullptr;}}reset;
 m.prepareBatchPublication(batch);
 record349(m.io_,cur);record349(m.io_,batch.candidate());
 for(auto a:batch.allocatedMetadataPages())(void)0;
 (void)0;
 MetadataPublishOptions opts{};opts.logical_graph_change=true;
 stamp("publish");m.publishBatch(batch,writer,opts);stamp("published");
}
struct Read350:LogicalGraphReadSnapshot{
 bool readonly378=false;
 mutable mutex mux390;
 Col390 leaf390(const Data350::Range&a)const{
  ck(pin&&pin->isValid());
  if(!a.id){
   auto e=lower_bound(d.edges.begin(),d.edges.end(),a.first,[](auto&x,U k){return x.edge_id<k;});
   ck(e!=d.edges.end()&&e->edge_id==a.first);return Col390(a.first,a.last,e->source_node_id,e->target_node_id,a.gen,a.addr,a.stamp,a.k);
  }
  unique_lock<mutex> guard(mux390);
  ck(d.io390&&d.buf390.size()==4096);auto&c=pin->superblock();
  ++visits390;U epoch=d.io390->dataMutationEpoch();auto p=d.buf390.data();
  if(epoch==UINT64_MAX||d.epoch390!=epoch||d.saved390!=a.id){
   ++miss390;d.saved390=0;
   ck(d.io390->readAt({a.addr,a.gen},p,4096)==4096);
   auto h=PageOwnerHeaderCodec::decode({p,64});
   ck(h.page_id.value()==a.id&&h.generation.value()==a.gen&&h.owner_id==d.pool.owner_id&&h.kind==PageOwnerKind::POK_B_PRIVATE&&!h.flags&&h.committed_lsn.value()==a.stamp&&h.committed_lsn<=c.checkpoint_lsn&&h.payload_bytes==a.len+52);
   U meta[]={1356,d.pool.owner_id,0,a.gen,a.stamp,a.k};unsigned crc;memcpy(&crc,p+112+a.len,4);
   ck(!memcmp(p+64,meta,48)&&crc==crc32(0,(Bytef*)p+64,48+a.len));
   if(epoch==d.io390->dataMutationEpoch()){d.saved390=a.id;d.epoch390=epoch;}
  }
  Col390 leaf(p+112,a.len);leaf.hold390=move(guard);return leaf;
 }
 U value390(const Data350::Range&a,U id)const{auto z=leaf390(a);return z.col(3,z.slot(id));}

 // Only called by the separately gated terminal operator, not advertised
 // to the general overlay or property prefetch paths.
 void readEdgePropertyCellsSortedWithAdmission(span<const U> ids,span<const string_view> keys,const PropertyCellSink& sink,const function<void(size_t)>& admit) const override {
  ck(readonly378&&pin&&pin->isValid()&&keys.size()==1&&keys.front()==d.keys[0]&&sink&&admit);
  fprintf(stderr,"cells396 %zu\n",ids.size());auto pos=d.edges.begin();U prior=0;size_t rel=0;const Data350::Range* current396=nullptr;U slot396=0;
  for(auto id:ids){
   ck(id>prior);prior=id;
   if(!current396||id>current396->last){current396=d.range(id);slot396=0;}
   if(auto a=current396){
    PV value;
    {auto z=leaf390(*a);
     if(slot396>=z.n||z.col(0,slot396)!=id)slot396=z.slot(id);
     ck(z.col(0,slot396)==id);
     value=PV(bit_cast<int64_t>(z.col(3,slot396++)));
    }
    auto n=CanonicalPropertyValueCodec::encodedSize(value);ck(n<=SIZE_MAX-sizeof(uint32_t));
    admit(n+sizeof(uint32_t));
    if(auto*sc=property_decode::AllocationScope::current()){auto checkpoint=[sc]{sc->checkpoint();};sc->admit(CanonicalPropertyValueCodec::guardedCopyHeapUpper(value,checkpoint));}
    sink(rel++,0,graph::property_copy::copyPropertyValueGuarded(value,[&]{admit(0);}));continue;
   }
   if(pos==d.edges.end()||pos->edge_id!=id)
    pos=lower_bound(pos,d.edges.end(),id,[](const auto&e,U k){return e.edge_id<k;});
   ck(pos!=d.edges.end()&&pos->edge_id==id&&pos->source_node_id&&pos->target_node_id);
   ck(!pos->properties.empty()&&pos->properties.front().key==keys.front());
   const auto& value=pos->properties.front().value;
   auto n=CanonicalPropertyValueCodec::encodedSize(value);ck(n<=SIZE_MAX-sizeof(uint32_t));
   admit(n+sizeof(uint32_t));
   if(auto*sc=property_decode::AllocationScope::current()){auto checkpoint=[sc]{sc->checkpoint();};sc->admit(CanonicalPropertyValueCodec::guardedCopyHeapUpper(value,checkpoint));}
   sink(rel++,0,graph::property_copy::copyPropertyValueGuarded(value,[&]{admit(0);}));
   ++pos;
  }
 }

 bool supportsPropertyReadAdmission()const override{return true;}
 vector<vector<PV>> readNodePropertyColumnsSortedWithAdmission(span<const U> ids,span<const string_view> keys,const function<void(size_t)>&cb)const override{
 ck(bool(cb));return nodes->readNodePropertyColumnsSorted(*pin,ids,keys,nullptr,&cb);}
 vector<vector<PV>> readEdgePropertyColumnsSortedWithAdmission(span<const U> ids,span<const string_view> keys,const function<void(size_t)>&cb)const override{
 single395+=ids.size();ck(bool(cb));vector<vector<PV>> out(keys.size());for(auto&c:out)c.reserve(ids.size());U last=0;
 for(auto id:ids){ck(id>last);last=id;auto run=d.range(id);auto base=run?run->first:id;auto e=lower_bound(d.edges.begin(),d.edges.end(),base,[](auto&x,U k){return x.edge_id<k;});ck(e!=d.edges.end()&&e->edge_id==base);
 for(size_t j=0;j<keys.size();++j){ck(!keys[j].empty());auto p=find_if(e->properties.begin(),e->properties.end(),[&](auto&x){return x.key==keys[j];});
 if(p==e->properties.end()){out[j].emplace_back();continue;}
 PV actual; if(run){auto z=leaf390(*run);auto ix=z.slot(id);if(p==e->properties.begin())actual=PV(bit_cast<int64_t>(z.col(3,ix)));else{ck(z.tag);actual=z.tag==1?PV(bool(z.arg(ix))):PV(bit_cast<double>(z.arg(ix)));}}
 const auto& value=run?actual:p->value;
 auto n=CanonicalPropertyValueCodec::encodedSize(value);ck(n<=SIZE_MAX-sizeof(uint32_t));cb(n+sizeof(uint32_t));if(auto*sc=property_decode::AllocationScope::current()){auto checkpoint=[sc]{sc->checkpoint();};sc->admit(CanonicalPropertyValueCodec::guardedCopyHeapUpper(value,checkpoint));}out[j].push_back(graph::property_copy::copyPropertyValueGuarded(value,[&]{cb(0); }));
 }}return out;}
 Data350 d; PageBackedLogicalGraphReadAdapter* nodes{};MetadataSnapshotPin* pin{};
 // The old Data350 node set was populated but never queried. Retain only
 // successful existence results, bound to this Tx350 and its sole pin.
 // Not a materialized node read. No negatives, inferred IDs or cross-root use.
 mutable std::atomic<U> positive[2]{};
 mutable std::atomic<U> probes{},misses{};
 ~Read350(){fprintf(stderr,"supply %lu %lu %lu %lu %lu\n",pages395,slots395,full395,from395,single395);fprintf(stderr,"cursor %lu %lu\n",visits390,miss390);} mutable U pages395=0,slots395=0,full395=0,from395=0,single395=0,visits390=0,miss390=0;
 bool containsNode(U id)const override{
   
   auto &slot=positive[id%2];
   if(id && pin->isValid() && slot.load()==id)return true;
   
   auto node=readNode(id);
   ck(node.node_id==id);
   if(id&&pin->isValid())slot.store(id);
   return true;
 } bool supportsNodeExistenceProbes()const override{return true;}
 LogicalGraphMutationFence f; optional<LogicalGraphMutationFence> mutationFence()const override{return f;}
 LogicalGraphEdge fromSlot392(const Col390& z,U ix,U id)const{++from395;
 ck(ix<z.n&&z.col(0,ix)==id);
 vector<LogicalGraphPropertyEntry> props{{d.keys[0],PV(bit_cast<int64_t>(z.col(3,ix)))}};
 if(z.tag)props.push_back({d.keys[1],z.tag==1?PV(bool(z.arg(ix))):PV(bit_cast<double>(z.arg(ix)))});
 return LogicalGraphEdge(id,z.col(1,ix),z.col(2,ix),d.types.at(z.t),move(props));}
  LogicalGraphEdge readEdge(U id)const override{++full395;
 if(auto a=d.range(id)){auto z=leaf390(*a);U ix=z.slot(id);return fromSlot392(z,ix,id);}
 auto e=lower_bound(d.edges.begin(),d.edges.end(),id,[](auto&x,U k){return x.edge_id<k;});if(e!=d.edges.end()&&e->edge_id==id)return *e;throw logic_error("missing edge");}
 LogicalGraphNode readNode(U id)const override{return nodes->readNode(*pin,id);}
 void visitEdges(size_t cap,const function<bool(const LogicalGraphEdge&)>&v)const override{ck(cap>=d.size387());for(auto&e:d.edges){if(auto a=d.range(e.edge_id)){for(U ix=0;;ix++){U rid;{auto z=leaf390(*a);if(ix>=z.n)break;rid=z.col(0,ix);}if(!v(readEdge(rid)))return;}}else if(!v(e))return;}}
 void visitNodes(size_t,const function<bool(const LogicalGraphNode&)>&)const override{throw logic_error("nodes unsupported");}
 LogicalGraphNodePage scanNodesAfter(U id,size_t n,size_t mx)const override{return nodes->scanNodesAfter(*pin,id,n,mx);}
 template<bool topo> auto batch395(U id,LogicalGraphReadDirection dir,optional<LogicalGraphAdjacencyContinuation> cont,size_t n)const {
 conditional_t<topo,LogicalGraphAdjacencyTopologyPage,LogicalGraphAdjacencyPage> p;++pages395;ck(n&&containsNode(id));auto&index=d.dirs[dir==LogicalGraphReadDirection::LGRD_OUTGOING?0:1];if(!index.contains(id)){ck(!cont);return p;}auto&ids=index.at(id);size_t k=0;
 U col=dir==LogicalGraphReadDirection::LGRD_OUTGOING?1:2;
 U prev=cont?cont->previous_edge_id:0;
 if(cont){auto a=d.range(prev);U lo=a?a->first:prev;k=lower_bound(ids.begin(),ids.end(),lo)-ids.begin();ck(k<ids.size());if(a){ck(ids[k]<=prev);auto z=leaf390(*a);ck(z.col(col,z.slot(prev))==id);}else{ck(ids[k]==prev);++k;}}
 auto push=[&](U rid){if(cont){ck(cont->next_edge_id==rid);cont.reset();}
  if(p.edges.size()==n){p.continuation=LogicalGraphAdjacencyContinuation{p.edges.back().edge_id,rid};return false;}
  ++slots395;if constexpr(topo){
  auto e=lower_bound(d.edges.begin(),d.edges.end(),rid,[](auto&x,U k){return x.edge_id<k;});
  if(e==d.edges.end()||e->edge_id!=rid)throw logic_error("missing edge");
  p.edges.push_back({rid,e->source_node_id,e->target_node_id,e->type});
 }else p.edges.push_back(readEdge(rid));return true;};
 for(;k<ids.size();++k){
  if(auto a=d.range(ids[k])){
   auto z=leaf390(*a);
   U i=z.slot(ids[k]);
   if(prev>=ids[k])i=z.slot(prev)+1;
   for(;i<z.n;++i){
    ck(pin&&pin->isValid());
    if(a->id&&(!d.saved390||d.io390->dataMutationEpoch()!=d.epoch390)){
     z.hold390.unlock();
     z=leaf390(*a);
     ck(i<z.n);
    }
    U rid=z.col(0,i);
    if(rid<=prev||z.col(col,i)!=id)continue;
    if(cont){ck(cont->next_edge_id==rid);cont.reset();}
    if(p.edges.size()==n){p.continuation=LogicalGraphAdjacencyContinuation{p.edges.back().edge_id,rid};return p;}
    ++slots395;if constexpr(topo){
     ck(i<z.n&&z.col(0,i)==rid);
     p.edges.push_back({rid,z.col(1,i),z.col(2,i),d.types.at(z.t)});
    }else p.edges.push_back(fromSlot392(z,i,rid));
   }
  }
  else if(!push(ids[k]))return p;
 }
 ck(!cont);
 return p;}
 LogicalGraphAdjacencyPage scanAdjacentEdges(U id,LogicalGraphReadDirection dir,optional<LogicalGraphAdjacencyContinuation> cont,size_t n)const override{
  return batch395<false>(id,dir,cont,n);
 }
 LogicalGraphAdjacencyTopologyPage scanAdjacentEdgeTopologies(U id,LogicalGraphReadDirection dir,optional<LogicalGraphAdjacencyContinuation> cont,size_t n)const override{
  if(!readonly378)return LogicalGraphReadSnapshot::scanAdjacentEdgeTopologies(id,dir,cont,n);
  return batch395<true>(id,dir,cont,n);
 }
 void visitAdjacentEdges(U,LogicalGraphReadDirection,size_t,const function<bool(const LogicalGraphEdge&)>&)const override{throw logic_error("adj unsupported");}
};
const LogicalGraphReadSnapshot& pinned378(const LogicalGraphReadSnapshot&);
bool provider378(const LogicalGraphReadSnapshot& snapshot){
 auto r=dynamic_cast<const Read350*>(&pinned378(snapshot));return r&&r->readonly378&&r->pin&&r->pin->isValid();
}
bool certified378(const LogicalGraphReadSnapshot& snapshot,string_view type,string_view key,size_t nodes,size_t edges,size_t perNode){
 if(!provider378(snapshot))return false;
 const auto& r=dynamic_cast<const Read350&>(pinned378(snapshot));
 auto& d=r.d;
 auto t=d.types.find(d.def.schema_token_id);
 return d.scalar396&&!snapshot.supportsNativeRelationshipTypeTokens(type)&&t!=d.types.end()&&type==t->second&&key==d.keys[0]&&
  r.pin->superblock().next_logical_node_id<=nodes&&d.size387()<edges&&d.size387()<perNode;
}
bool ordered396(const LogicalGraphReadSnapshot& snap,const function<bool(U)>& visit){
 auto& r=dynamic_cast<const Read350&>(pinned378(snap));
 if(r.d.grouped378)return false;
 for(const auto& entry:r.d.dirs[0]){
  ck(r.pin&&r.pin->isValid());
  if(!visit(entry.first))break;
 }
 return true;
}
struct Names352:PageBackedGraphNameResolver {
 SystemCatalog* cat;Data350* d;
 string resolvePropertyKey(const MetadataSnapshotPin&s,uint32_t id)const override{auto n=cat->findPropertyName(s,id).value();ck(cat->findPropertyToken(s,n)==id);return n;}
 string resolveNodeLabelToken(const MetadataSnapshotPin&s,U id)const override{auto n=d->labels.at(id);ck(cat->findSchemaToken(s,SystemCatalogSchemaTokenKind::SCSTK_LABEL,n)==id);return n;}
 string resolveRelationshipTypeToken(const MetadataSnapshotPin&s,U id)const override{auto n=d->types.at(id);ck(cat->findSchemaToken(s,b334::rel,n)==id);return n;}
};
shared_ptr<PrepaidMemoryResource> grant354(const shared_ptr<DatabaseResourceBudget>&);
struct Tx350:LogicalGraphTransaction,LogicalGraphTransactionMemoryProvider {
 RelocatableMetadataStore& m;shared_ptr<pmr::memory_resource> resource;MetadataSnapshotPin old;static constexpr auto po=SharedPagePoolOpenMode::SPPOM_DEFER_RECONCILIATION;
 EntityPageStore store;Read350 read;SlottedPagePool slots; BTreePageStore tree;SystemCatalog cat;LargeValueStore large;PropertyCollectionRootStore props;EntityLabelSetStore labels;PageBackedGraphReadAdapter pages;Names352 names;PageBackedLogicalGraphReadAdapter nodes;Batch staged;
 LogicalGraphTransactionState st=LogicalGraphTransactionState::LGTTS_ACTIVE;
 Tx350(RelocatableMetadataStore&store,shared_ptr<pmr::memory_resource>r,shared_ptr<StorageIO> io,bool ro387=false):m(store),resource(r),old(m.openSnapshot()),store(io,m,po),slots(io,m,po),tree(slots,m),cat(tree,m),large(io,m,po),props(slots,large,m),labels(io,m,slots,po),pages(m,this->store,labels,props,tree),nodes(pages,names){names.cat=&cat;names.d=&read.d;read.pin=&old;read.nodes=&nodes;decode350(io,old.superblock(),&read.d,ro387);auto& s=old.superblock();ck(s.database_id.isValid()&&s.graph_revision&&s.schema_revision);read.f.backend_token=s.database_id.value();read.f.format_token=UINT64_C(0x564E4558544C4749);read.f.graph_state_tokens[0]=s.graph_revision;read.f.graph_state_tokens[1]=s.schema_revision;}
 shared_ptr<pmr::memory_resource> retainedWriteMemory()const override{return resource;}
 LogicalGraphTransactionState state()const override{return st;}
 bool isReadOnly()const override{return ro;}
 LogicalGraphReadSnapshot&readSnapshot()override{return read;}
 RelocatableStorageBackend* backend{};shared_ptr<DatabaseResourceBudget> domain;bool ro=true;mutable optional<Superblock> binding; mutable vector<U> issued;
  bool ddl=false;U building=0;function<void()> poll384;void apply353(){
  stamp("encoding");auto&d=read.d;auto s=m.openSnapshot();auto&base=s.superblock();auto&orig=old.superblock();
  ck(base==*binding&&base.graph_revision==orig.graph_revision&&base.schema_revision==orig.schema_revision&&base.node_entity_directory_root==orig.node_entity_directory_root);
  vector<const LogicalGraphEdge*> refs;for(auto&e:d.edges)refs.push_back(&e);
 vector<LogicalGraphEdge> created;created.reserve(issued.size());
 struct RefList{vector<const LogicalGraphEdge*>&r;const LogicalGraphEdge&back(){return *r.back();}}edges{refs};
  if(!staged.edge_creates.empty()){
   ck(staged.edge_creates.size()==issued.size());for(auto&c:staged.edge_creates){auto id=issued.at(created.size());ck(id>edges.back().edge_id&&id<base.next_logical_edge_id);
   LogicalGraphEdge e{id,c.source.value,c.target.value,c.type};
   for(auto&p:c.properties)e.properties.push_back({p.key,p.value});created.push_back(move(e));refs.push_back(&created.back());}
  }else for(auto&del:staged.edge_deletes){U id=del.edge_id;ck(erase_if(refs,[&](auto e){return e->edge_id==id;})==1);}
  array<vector<U>,4> cuts;map<U,const LogicalGraphEdge*> updates;
 vector<LogicalGraphEdge> replacements;replacements.reserve(staged.property_replacements.size());
 for(auto&r:staged.property_replacements){
  auto it=lower_bound(refs.begin(),refs.end(),r.entity.value,[](auto e,U id){return e->edge_id<id;});ck(it!=refs.end()&&(*it)->edge_id==r.entity.value);
  auto& e=replacements.emplace_back((*it)->edge_id,(*it)->source_node_id,(*it)->target_node_id,(*it)->type);
  for(auto&p:r.properties)e.properties.push_back({p.key,p.value});
  *it=&e;ck(updates.emplace(e.edge_id,&e).second);
 }
 auto retained=[&](U id){auto it=lower_bound(refs.begin(),refs.end(),id,[](auto e,U k){return e->edge_id<k;});return it!=refs.end()&&(*it)->edge_id==id&&!updates.contains(id);};
 auto extended=[&](U type){for(auto&[id,v]:d.extra)if(type==v.schema_token_id&&v.property_names[0].c_str()==d.keys[1])return true;return false;};
 Delta382 delta382;delta382.ddl=ddl;delta382.detach=d.legacy&&(!retained(d.legacy)||any_of(refs.begin(),refs.end(),[&](auto e){return e->edge_id==d.legacy&&extended(cat.findSchemaToken(old,b334::rel,e->type).value());}));
 for(auto&[rid,ch]:d.chains)if(!retained(rid))delta382.drop.insert(delta382.drop.end(),ch.ids.begin(),ch.ids.end());
 auto encode382=[&](const LogicalGraphEdge&e){
  vector<byte> buf;
  for(auto&p:e.properties){
   if(p.key==d.keys[0]&&holds_alternative<int64_t>(p.value.getVariant()))continue;
   U n=p.key.size();ck(n);auto at=buf.size();buf.resize(at+8+n);memcpy(buf.data()+at,&n,8);memcpy(buf.data()+at+8,p.key.data(),n);
   CanonicalPropertyValueCodec::append(buf,p.value);
  }
  return buf;
 };
 delta382.encode=[&](U rid){auto it=lower_bound(refs.begin(),refs.end(),rid,[](auto e,U k){return e->edge_id<k;});ck(it!=refs.end()&&(*it)->edge_id==rid);return encode382(**it);};
  Apps353 a;int page=0;auto put=[&](U x){auto&v=a[page].payload;auto n=v.size();v.resize(n+8);memcpy(v.data()+n,&x,8);};
  auto add=[&](const void*p,size_t n){auto b=(const byte*)p;a[page].payload.insert(a[page].payload.end(),b,b+n);};
  for(page=0;page<4;page++){a[page].owner=d.heads[page];put(page?346:355);put(d.pool.owner_id);put(page);put(d.pool.generation.value());put(0);}
  page=0;add(d.body.data()+40,48);
  ck(!refs.empty());put(refs.front()->edge_id);put(refs.size());put(d.def.constraint_id);for(int i=1;i<=5;i++)put(d.pool.owner_id+i);
  for(auto&name:d.keys){put(name.size());add(name.data(),name.size());}
  auto off=a[0].payload.size();for(int i=0;i<3;i++){put(0);put(base.checkpoint_lsn.value()+1);} map<U,Ix383> changes;map<U,U> counts;
 if(d.inactive){put(386);put(d.def.constraint_id);}
 for(auto&[id,v]:d.extra){auto bytes=ConstraintDefinitionCodec::encode(v);put(385);put(bytes.size());add(bytes.data(),bytes.size());
 for(auto&x:d.support.at(id))if(retained(x.second))++counts[id];}
 if(!d.legacy||delta382.detach)put(382); vector<pair<vector<byte>,U>> keys;int longcount=0;
  U priorType372=0;U previous=0;
  U matches=0;
  array<vector<pair<U,U>>,2> adj;
  U pos=a[0].payload.size();
  auto decode=[&](auto ref,bool check,auto out){
   auto&e=*ref;auto rid=e.edge_id;
   ck(rid&&rid<base.next_logical_edge_id&&(!check||rid>previous));
   U type=0;
   if(check){
    if(priorType372&&d.types.at(priorType372)==e.type)type=priorType372;
    else type=cat.findSchemaToken(old,b334::rel,e.type).value();
    priorType372=type;
   }
   else for(auto&[token,name]:d.types)if(e.type==name){type=token;break;}
   ck(type);if(check)ck(d.types.at(type)==e.type&&read.containsNode(e.source_node_id)&&read.containsNode(e.target_node_id));
   bool fresh=!created.empty()&&rid>=issued.front();if(check&&fresh){adj[0].emplace_back(e.source_node_id,rid);adj[1].emplace_back(e.target_node_id,rid);}
   const PV*key=nullptr,*val=nullptr;
   for(auto&p:e.properties){if(p.key==d.keys[0]){ck(!key);key=&p.value;}else if(p.key==d.keys[1])val=&p.value;}
   if(check&&poll384)poll384();
   if(check)for(auto&[id,second]:d.extra)if(type==second.schema_token_id&&(id==building||fresh||updates.contains(rid)))
    for(auto&p:e.properties)if(p.key==second.property_names[0].c_str()&&p.value.getType()!=PropertyType::NULL_TYPE)
     {++counts[id];if(building!=id)changes[id].emplace_back(Support::entryKey(Support::canonicalKey(span(&p.value,1)),rid),rid);}
if(!d.inactive&&check&&type==d.def.schema_token_id&&key){
    auto k=Support::entryKey(Support::canonicalKey(span(key,1)),rid);ck(k.size()==40);++matches;
    if(fresh||updates.contains(rid))keys.emplace_back(move(k),rid);
   }
   U tag=0,arg=0;const string*text=nullptr;
   auto integer=key?get_if<int64_t>(&key->getVariant()):nullptr;
   bool dynamic=(val&&extended(type))||!integer||e.properties.size()!=1+bool(val);
   if(!dynamic&&val){
    auto&v=val->getVariant();
    if(auto x=get_if<bool>(&v)){tag=1;arg=*x;}
    else if(auto x=get_if<double>(&v)){tag=2;arg=bit_cast<U>(*x);}
    else if(auto x=get_if<string>(&v)){
     arg=x->size();
     if(arg<=3000){tag=4;text=x;}
     else if(d.legacy==rid&&!delta382.detach){tag=3;if(check)++longcount;}
     else dynamic=true;
    }else dynamic=true;
   }
   if(dynamic){
    tag=integer?5:key?9:7;
    if(d.chains.contains(rid)&&!updates.contains(rid)){++tag;arg=d.chains.at(rid).bytes;}
    else{
     arg=0;for(auto&p:e.properties)if(p.key!=d.keys[0]||!integer)arg+=8+p.key.size()+CanonicalPropertyValueCodec::encodedSize(p.value);
     if(arg>3000){++tag;if(check)ck(delta382.pending.emplace(rid,Chain382{arg,0,{}}).second);}
    }
   }
   out(array<U,7>{rid,e.source_node_id,e.target_node_id,type,integer?bit_cast<U>(*integer):0,tag,arg},text);
  };
  stamp("decode");cuts[0].reserve(refs.size());
  for(auto ref:refs)decode(ref,true,[&](const auto&r,auto){previous=r[0];pos+=48+(r[5]?8:0)+(r[5]==3?8:r[5]==4?r[6]:r[5]>=5?((r[5]&1)?r[6]:16):0);cuts[0].push_back(pos);});
  stamp("sort");ck(longcount==int(d.legacy&&!delta382.detach));
  for(auto&x:adj)sort(x.begin(),x.end());
  page=3;sort(keys.begin(),keys.end());put(d.def.constraint_id);put(matches);
 U baseCount=matches;
 // Exact ordered replacement proof. Each removed entry must reappear with the
 // same full canonical key and RID. No new keys or lane transitions allowed.
 bool same402=!d.inactive && baseCount==d.index.size();
 if(same402){
   U i402=0;
   for(const auto& old402:d.index)if(!retained(old402.second)){
     if(i402==keys.size()||keys[i402++]!=old402){same402=false;break;}
   }
   same402=same402&&i402==keys.size();
 }

 for(auto&[id,v]:d.extra){auto&x=changes[id];sort(x.begin(),x.end());put(id);put(counts[id]);matches+=counts[id];}
 // Repeated bounded selection over authenticated rows; no staging of the new tree.
 Ix383 window;U start385=0;
 auto select385=[&](U ordinal)->const Ix383::value_type&{
  if(ordinal<start385){start385=0;window.clear();}
  while(ordinal>=start385+window.size()){
   vector<byte> after;if(!window.empty())after=window.back().first;
   start385+=window.size();window.clear();
   auto&v=d.extra.at(building);
   for(auto e:refs){if(poll384)poll384();if(e->type!=d.types.at(v.schema_token_id))continue;
    for(auto&p:e->properties)if(p.key==v.property_names[0].c_str()&&p.value.getType()!=PropertyType::NULL_TYPE){
      auto k=Support::entryKey(Support::canonicalKey(span(&p.value,1)),e->edge_id);
      if(k<=after)continue;
      if(window.size()==71){if(window.front().first<=k)continue;pop_heap(window.begin(),window.end());window.pop_back();}
      window.emplace_back(move(k),e->edge_id);push_heap(window.begin(),window.end());
    }}
   ck(!window.empty());sort_heap(window.begin(),window.end());
  }
  return window.at(ordinal-start385);
 };
 U lane385=0;size_t retained385=0,delta385=0;
  auto kept=[&](U rid){auto it=lower_bound(refs.begin(),refs.end(),rid,[](auto e,U id){return e->edge_id<id;});return it!=refs.end()&&(*it)->edge_id==rid;};
  int active=0;U index=0,delta=0,sub=0,oldkey=0,secondary383=0;
  auto it=d.dirs[0].begin();
  array<byte,56> current{};
  U steps373=0,resets373=0; auto at=[&](int family,U want){
   if(active!=family||want+1<index){
    ++resets373;active=family;index=delta=sub=oldkey=secondary383=lane385=0;
    if(family!=3)it=d.dirs[family-1].begin();
   }
   if(same402&&family==3&&index<baseCount)index=min(baseCount,want);
   while(index<=want){++steps373;
    if(family==3){
     U len=40;const Ix383::value_type* selected=nullptr;
     if(index<baseCount){
      if(same402)selected=&d.index[index];
      else{
      while(oldkey<d.index.size()&&!retained(d.index[oldkey].second))++oldkey;
      selected=oldkey<d.index.size()&&(delta==keys.size()||d.index[oldkey]<keys[delta])?&d.index[oldkey++]:&keys.at(delta++);}
     }else{
      U ordinal=index-baseCount;for(auto&[id,v]:d.extra){if(ordinal>=counts[id]){ordinal-=counts[id];continue;}
       len=id;if(lane385!=id){lane385=id;retained385=delta385=0;}
       if(id==building)selected=&select385(ordinal);
       else{auto&x=d.support.at(id);auto&y=changes.at(id);
        while(retained385<x.size()&&!retained(x[retained385].second))++retained385;
        selected=retained385<x.size()&&(delta385==y.size()||x[retained385]<y[delta385])?&x[retained385++]:&y.at(delta385++);}
       break;}
     }
     ck(selected);auto&item=*selected;ck(item.first.size()==40);
     memcpy(current.data(),&len,8);memcpy(current.data()+8,item.first.data(),40);memcpy(current.data()+48,&item.second,8);
    }else{
     auto&src=d.dirs[family-1];auto&extra=adj[family-1];
     while(it!=src.end()){
      if(sub==it->second.size()){++it;sub=0;continue;}
      if(kept(it->second.at(sub)))break;++sub;
     }
     pair<U,U> t;
     if(it!=src.end()&&(delta==extra.size()||pair<U,U>{it->first,it->second.at(sub)}<extra[delta]))t={it->first,it->second.at(sub++)};
     else t=extra.at(delta++);
     memcpy(current.data(),&t.first,8);memcpy(current.data()+8,&t.second,8);
    }
    ++index;
   }
   return current.data();
  };
  for(int j=1;j<=3;++j)cuts[j].push_back(j==3?matches:refs.size());
  auto emit=[&](int family,U first,U last,vector<byte>&dst){
   auto bytes=[&](const void*p,size_t n){ck(n<=RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES-52-dst.size());auto b=(const byte*)p;dst.insert(dst.end(),b,b+n);};
   auto num=[&](U n){bytes(&n,8);};
   for(U k=first;k<last;k++){
    if(!family)decode(refs.at(k),false,[&](const auto&r,auto text){bytes(r.data(),r[5]?56:48);if(r[5]==3)num(d.pool.owner_id+4);if(r[5]==4)bytes(text->data(),r[6]);
    if(r[5]>=5){
     if(r[5]&1){auto v=encode382(*refs.at(k));ck(v.size()==r[6]);if(!v.empty())bytes(v.data(),v.size());}
     else{auto&ch=delta382.pending.contains(r[0])?delta382.pending.at(r[0]):d.chains.at(r[0]);num(ch.ids.at(0));num(ch.version);}
    }});
    else bytes(at(family,k),family==3?56:16);
   }
  };
  stamp("planned");HybridPropertyNativeWriteTestAccess::publish353(m,base,d.locs,d.pool,a,off,d.routes,cuts,refs,emit,[&](U k){array<U,7> a;decode(refs.at(k),false,[&](const auto&r,auto){a=r;});return a;},[&]{
   fprintf(stderr,"pass402 %d %lu %lu\n",int(same402),steps373,resets373);auto clear=[](auto&v){decay_t<decltype(v)>{}.swap(v);};
   (void)0;for(auto&v:cuts)clear(v);
   for(auto&v:adj)clear(v);
   clear(keys);clear(refs);clear(updates);
   clear(created);clear(replacements);clear(delta382.pending);
 },delta382);
 }

 LogicalGraphMutationBatchResult previewMutationBatch(const Batch&b)const override{return proposal389(b,false);}
 LogicalGraphMutationBatchResult proposal389(const Batch&b,bool repeat)const{
 if(ro||st!=LogicalGraphTransactionState::LGTTS_ACTIVE)throw logic_error("not a writable active transaction");if(!b.edge_creates.empty()||!b.edge_deletes.empty()){
 ck(b.node_creates.empty()&&b.node_deletes.empty()&&b.node_label_replacements.empty()&&b.property_replacements.empty()&&(b.edge_creates.empty()||(b.edge_deletes.empty())));
 if(b.edge_creates.empty()){for(auto&del:b.edge_deletes)(void)read.readEdge(del.edge_id);binding=old.superblock();return {};}
 for(auto&c:b.edge_creates){for(auto ref:{c.source,c.target})ck(ref.entity_kind==K::LGMK_NODE&&ref.reference_kind==LogicalGraphMutationReferenceKind::LGRK_PERSISTED&&read.containsNode(ref.value));
 ck(cat.findSchemaToken(old,b334::rel,c.type).has_value());
 }
 Charge354 billing(resource);
 size_t accepted=staged.edge_creates.size();ck(issued.size()>=accepted);if(!repeat||issued.size()==accepted){issued.resize(accepted);
 auto ids=backend->reserveLogicalGraphCreationIds(0,b.edge_creates.size());
 for(auto&range:ids.edge_ranges)for(U ix=0;ix<range.count;++ix){
 U id=range.first_id+ix;ck(id&&(issued.empty()||issued.back()<id));issued.push_back(id);}
 binding=m.openSnapshot().superblock();
 (void)0;}
 ck(issued.size()-accepted==b.edge_creates.size());LogicalGraphMutationBatchResult result;result.created_edge_ids.assign(issued.begin()+accepted,issued.end());return result;
 }
 ck(!b.property_replacements.empty()&&b.edge_creates.empty()&&b.node_creates.empty()&&b.edge_deletes.empty()&&b.node_deletes.empty()&&b.node_label_replacements.empty());
 auto&d=read.d;for(auto&r:b.property_replacements){
 ck(r.entity.entity_kind==K::LGMK_EDGE&&r.entity.reference_kind==LogicalGraphMutationReferenceKind::LGRK_PERSISTED);
 auto it=lower_bound(d.edges.begin(),d.edges.end(),r.entity.value,[](auto&e,U id){return e.edge_id<id;});ck(it!=d.edges.end()&&it->edge_id==r.entity.value);
 set<string> names;for(auto&p:r.properties)ck(!p.key.empty()&&names.emplace(p.key).second);}
 return {}; } LogicalGraphMutationBatchResult validateCommit(const Batch&b)const{auto&d=read.d;ConstraintMutationValidationAdapter a;
 a.resolve_relationship_type_token=[&](string_view name)->U{for(auto&[id,t]:d.types)if(t==name)return id;throw logic_error("type");};
 a.resolve_node_label_token=[](string_view)->U{throw logic_error("label");};
 a.read_persisted_entity=[&](K k,U id){ck(k==K::LGMK_EDGE);auto x=read.readEdge(id);ConstraintValidationEntity e{k,id,{a.resolve_relationship_type_token(x.type)},{}};for(auto&p:x.properties)e.properties.emplace(p.key,p.value);return e;};
 a.visit_persisted_entities=[](K,size_t,const ConstraintValidationEntityVisitor&){throw logic_error("no scan");};
 a.has_support_tree=[&](U id){return id==d.def.constraint_id||d.extra.contains(id);};
 a.scan_support_tree=[&](U id,span<const byte> k,size_t limit){
 ck(a.has_support_tree(id)&&k.size()==40&&limit);auto&ix=id==d.def.constraint_id?d.index:d.support.at(id);utils::OwnedStdVector<BTreePageEntry> out;
 // read366 authenticates strict byte order and full 40-byte entry keys;
 // the older layout constructs the same sorted vector before comparison.
 size_t comparisons=0;
 auto start=lower_bound(ix.begin(),ix.end(),k,[&](const auto& x,auto probe){
  ++comparisons;return memcmp(x.first.data(),probe.data(),40)<0;
 });
 for(auto it=start;it!=ix.end();++it){
  auto&[bytes,rid]=*it;++comparisons;
  if(memcmp(bytes.data(),k.data(),32))break;
 auto&x=out.emplace_back();x.key.assign(bytes.begin(),bytes.end());x.value_or_child=rid;if(out.size()==limit)break;}
 (void)0;return out;};
 vector<ConstraintDefinition> defs;if(!d.inactive)defs.push_back(d.def);for(auto&[id,v]:d.extra)defs.push_back(v);stamp("validate");auto plans=ConstraintMutationValidator(a,{512,64}).validate(defs,b);
 return {};
 } LogicalGraphMutationBatchResult stageMutationBatch(Batch b)override{ck((staged.edge_creates.empty()||!b.edge_creates.empty())&&staged.edge_deletes.empty());
 if(!staged.property_replacements.empty())ck(!b.property_replacements.empty());
 auto res=proposal389(b,true);Charge354 charge(resource);
 // Complete-state statements from the overlay. Copy under the writer charge
 // before swapping so denial leaves earlier accepted statements intact.
 Batch next=staged;
 if(!next.edge_creates.empty())next.edge_creates.insert(next.edge_creates.end(),make_move_iterator(b.edge_creates.begin()),make_move_iterator(b.edge_creates.end()));else if(next.property_replacements.empty())next=b;
 else for(const auto&req:b.property_replacements){
  auto& prev=next.property_replacements;
  auto it=find_if(prev.begin(),prev.end(),[&](auto&x){return x.entity==req.entity;});
  if(it==prev.end())prev.push_back(req);else *it=req;
 }
 static_assert(is_nothrow_move_assignable_v<Batch>);staged=move(next);return res;}
 void rollback()override{staged={};old.release();st=LogicalGraphTransactionState::LGTTS_ROLLED_BACK;}
 LogicalGraphMutationBatchResult commit()override{
 ck(st==LogicalGraphTransactionState::LGTTS_ACTIVE);
 if(staged.property_replacements.empty()&&staged.edge_creates.empty()&&staged.edge_deletes.empty()){old.release();st=LogicalGraphTransactionState::LGTTS_COMMITTED;return {};}
 ck(!ro);issued.resize(staged.edge_creates.size()); auto guard=ProcessResourceDomains::defaultOwner()->lockWriteWorkspace(domain);
 auto workspace=grant368(domain);struct HeldGate:Gate368{shared_ptr<Private368> keep;HeldGate(shared_ptr<Private368> p):Gate368(p.get()),keep(p){}};auto routed=make_shared<HeldGate>(workspace);
 struct Usage{Private368&w;~Usage(){w.closeForAllocation();(void)0;}}usage{*workspace};
 utils::OwnedAllocationScope scope(routed);Charge354 charge(workspace);
 
 if(!staged.property_replacements.empty()){ck(!read.d.routes[0].empty());
  try{validateCommit(staged);}catch(const LogicalGraphMutationConflict&){rollback();st=LogicalGraphTransactionState::LGTTS_CONFLICTED;throw;}catch(...){rollback();throw;}binding=old.superblock();apply353();old.release();st=LogicalGraphTransactionState::LGTTS_COMMITTED;return {};}
 try{validateCommit(staged);}catch(const LogicalGraphMutationConflict&){rollback();st=LogicalGraphTransactionState::LGTTS_CONFLICTED;throw;}catch(...){rollback();throw;}apply353();old.release();st=LogicalGraphTransactionState::LGTTS_COMMITTED;return {.created_edge_ids=move(issued)};
 }
};
bool isB354(const shared_ptr<StorageIO>&io,const Superblock&s){
 if(!s.usesPageDirectoryBootstrap()||!s.page_directory_root.isValid())return false;
 array<byte,4096> buf{};ck(io->readAt(bKey(s),buf.data(),4096)==4096);
 auto header=PageDirectoryBootstrapCodec::decode(buf);
 return LittleEndianCodec::readU16(buf,4)==0xb329;
}
unique_ptr<LogicalGraphTransaction> startB354(RelocatableStorageBackend&backend,RelocatableMetadataStore&m,shared_ptr<StorageIO>io,bool ro,shared_ptr<pmr::memory_resource> memory,shared_ptr<DatabaseResourceBudget>d,const Superblock&expected){
 (void)0;
 Charge354 charge(memory);auto tx=make_unique<Tx350>(m,memory,io,ro);
 ck(tx->old.superblock()==expected&&tx->read.d.root.page_id.isValid());
 if(ro){Routes356{}.swap(tx->read.d.routes);} // old separators used solely by write planner
 tx->backend=&backend;tx->read.readonly378=ro;tx->ro=ro;tx->domain=d;
 return tx;
}
}

namespace graph::storage {
utils::OwnedStdVector<ConstraintDefinition> list384(shared_ptr<StorageIO>io,const Superblock&s,size_t maximum){
 Data350 d;decode350(io,s,&d);ck(d.extra.size()+!d.inactive<=maximum);utils::OwnedStdVector<ConstraintDefinition> result;if(!d.inactive)result.push_back(d.def);
 for(auto&[id,v]:d.extra)result.push_back(v);return result;
}
bool change384(RelocatableMetadataStore&m,shared_ptr<StorageIO>io,shared_ptr<pmr::memory_resource>mem,ConstraintDefinition&spec,string_view label,string_view drop,const function<void()>&poll,const function<void(size_t)>&admit,size_t maximum,size_t entries,size_t collisions,size_t pages){
 Charge354 charge(mem);Tx350 t(m,mem,io);auto&d=t.read.d;
 t.binding=t.old.superblock();t.ddl=true;t.poll384=poll;
 if(!drop.empty()){
 if(!d.inactive&&d.def.name==drop){d.inactive=true;d.index.clear();}else{
 auto pos=find_if(d.extra.begin(),d.extra.end(),[&](auto&item){return item.second.name==drop;});
 if(pos==d.extra.end())return false;
 d.support.erase(pos->first);d.extra.erase(pos);}
 }else{
 if(spec.kind!=ConstraintDefinitionKind::CDK_UNIQUE||spec.entity_kind!=d.def.entity_kind||spec.property_names.size()!=1||(spec.property_names[0].c_str()==d.keys[0]&&(!d.inactive||label!=d.types.at(d.def.schema_token_id))))throw runtime_error("unsupported B constraint");
 if(d.extra.size()+!d.inactive>=maximum||!entries||!pages||!collisions)throw runtime_error("constraint bound");
 spec.schema_token_id=t.cat.findSchemaToken(t.old,b334::rel,label).value();
 U seq=t.binding->generation.value()+1;ck(seq&&seq<(U(1)<<61));spec.constraint_id=(U(6)<<61)|seq;
 ConstraintDefinitionCodec::validate(spec);
 vector<ConstraintDefinition> defs;if(!d.inactive)defs.push_back(d.def);for(auto&[id,v]:d.extra)defs.push_back(v);
 ConstraintMutationValidationAdapter a;
 a.resolve_relationship_type_token=[&](string_view name){return t.cat.findSchemaToken(t.old,b334::rel,name).value();};
 a.resolve_node_label_token=[](string_view)->U{throw logic_error("no node scope");};
 a.read_persisted_entity=[](K,U)->ConstraintValidationEntity{throw logic_error("unexpected read");};
 a.visit_persisted_entities=[&](K kind,size_t bound,const ConstraintValidationEntityVisitor&visit){
 if(kind==K::LGMK_NODE)return;
 ck(kind==K::LGMK_EDGE&&d.edges.size()<=bound);
 for(auto&e:d.edges){
 if(poll)poll();U token=a.resolve_relationship_type_token(e.type);
 ConstraintValidationEntity item{kind,e.edge_id,{token},{}};
 size_t n=0;
 for(auto&p:e.properties){
 auto relevant=[&](const ConstraintDefinition&v){return p.key==v.property_names[0].c_str();};
 if(relevant(spec)||any_of(defs.begin(),defs.end(),relevant)){
 n+=CanonicalPropertyValueCodec::encodedSize(p.value);if(admit)admit(n);
 item.properties.emplace(p.key,p.value);}}
 visit(item);}
 };
 a.has_support_tree=[&](U id){return id==d.def.constraint_id||d.extra.contains(id);};
 a.scan_support_tree=[&](U id,span<const byte> k,size_t limit){
 ck(a.has_support_tree(id)&&k.size()==40&&limit);auto&ix=id==d.def.constraint_id?d.index:d.support.at(id);utils::OwnedStdVector<BTreePageEntry> out;
 // read366 authenticates strict byte order and full 40-byte entry keys;
 // the older layout constructs the same sorted vector before comparison.
 size_t comparisons=0;
 auto start=lower_bound(ix.begin(),ix.end(),k,[&](const auto& x,auto probe){
  ++comparisons;return memcmp(x.first.data(),probe.data(),40)<0;
 });
 for(auto it=start;it!=ix.end();++it){
  auto&[bytes,rid]=*it;++comparisons;
  if(memcmp(bytes.data(),k.data(),32))break;
 auto&x=out.emplace_back();x.key.assign(bytes.begin(),bytes.end());x.value_or_child=rid;if(out.size()==limit)break;}
 (void)0;return out;};
 (void)ConstraintMutationValidator(a,{entries,collisions}).validate(defs,{},span(&spec,1));
 for(auto&v:defs)if(v.name==spec.name||(v.entity_kind==spec.entity_kind&&v.kind==spec.kind&&v.schema_token_id==spec.schema_token_id&&v.property_names==spec.property_names))throw FormatException(FormatError::FERR_INVALID_STATE,"System Catalog constraint definition duplicates a durable name or schema");
 ck(d.extra.emplace(spec.constraint_id,spec).second);d.support.try_emplace(spec.constraint_id);t.building=spec.constraint_id;U total=0;
 for(auto&e:d.edges)if(e.type==label){if(poll)poll();for(auto&p:e.properties)if(p.key==spec.property_names[0].c_str()&&p.value.getType()!=PropertyType::NULL_TYPE)++total;}
 ck(total<=entries&&total/70<pages);
 }
 if(poll)poll();t.apply353();return true;
}
}
